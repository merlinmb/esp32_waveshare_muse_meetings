#include "muse_pairing.h"
#include <mbedtls/ecp.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>

// The prebuilt mbedtls has no HKDF module, so extract/expand are done with HMAC-SHA256 (RFC 5869).
static void hmac_sha256(const uint8_t *key, size_t kn, const uint8_t *a, size_t an, const uint8_t *b, size_t bn,
                        uint8_t out[32]) {
  mbedtls_md_context_t c;
  mbedtls_md_init(&c);
  mbedtls_md_setup(&c, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
  mbedtls_md_hmac_starts(&c, key, kn);
  if (an) mbedtls_md_hmac_update(&c, a, an);
  if (bn) mbedtls_md_hmac_update(&c, b, bn);
  mbedtls_md_hmac_finish(&c, out);
  mbedtls_md_free(&c);
}
// HKDF-Expand for a single 32-byte block (all the pairing protocol needs)
static void hkdf_expand32(const uint8_t prk[32], const char *info, uint8_t out[32]) {
  const uint8_t one = 1;
  hmac_sha256(prk, 32, (const uint8_t *)info, strlen(info), &one, 1, out);
}
static void hkdf32(const uint8_t *salt, size_t sn, const uint8_t *ikm, size_t in, const char *info, uint8_t out[32]) {
  uint8_t prk[32];
  hmac_sha256(salt, sn, ikm, in, nullptr, 0, prk);
  hkdf_expand32(prk, info, out);
  memset(prk, 0, 32);
}

#define PAIRING_SUITE "p256-hkdf-sha256-aes-gcm-v1"
#define RECORD_LABEL "hatch-link ble setup v1"
#define SESSION_ID_LABEL "hatch-link session id v1"
#define CLIENT_FINISHED_TIMEOUT_MS 60000
#define CONFIRMED_TIMEOUT_MS 120000
#define CONFIRM_PRESS_WINDOW_MS 600000  // a press on the device: no short timer, the pairing window bounds it
#define PROVISIONING_TIMEOUT_MS 120000
#define MAX_CIPHERTEXT_B64 16384

static const char *ERR_HELLO = "error_pairing_invalid_hello";
static const char *ERR_DECRYPT = "error_pairing_decrypt";

static void sha256(const uint8_t *a, size_t an, const uint8_t *b, size_t bn, const uint8_t *c, size_t cn, uint8_t out[32]) {
  mbedtls_sha256_context x;
  mbedtls_sha256_init(&x);
  mbedtls_sha256_starts_ret(&x, 0);
  if (an) mbedtls_sha256_update_ret(&x, a, an);
  if (bn) mbedtls_sha256_update_ret(&x, b, bn);
  if (cn) mbedtls_sha256_update_ret(&x, c, cn);
  mbedtls_sha256_finish_ret(&x, out);
  mbedtls_sha256_free(&x);
}

MusePairingSession::MusePairingSession() {
  mx_ = xSemaphoreCreateRecursiveMutex();
  mbedtls_gcm_init(&rx_);
  mbedtls_gcm_init(&tx_);
}

void MusePairingSession::lock() { xSemaphoreTakeRecursive(mx_, portMAX_DELAY); }
void MusePairingSession::unlock() { xSemaphoreGiveRecursive(mx_); }

void MusePairingSession::configure(const String &node_id, const String &device_id, const String &mac,
                                   const String &fw, const String &sdk_token) {
  lock();
  node_id_ = node_id; device_id_ = device_id; mac_ = mac; fw_ = fw; sdk_token_ = sdk_token;
  unlock();
}

void MusePairingSession::clearLocked() {
  state_ = IDLE;
  deadline_ = 0;
  if (keys_) { mbedtls_gcm_free(&rx_); mbedtls_gcm_free(&tx_); mbedtls_gcm_init(&rx_); mbedtls_gcm_init(&tx_); }
  keys_ = false;
  armed_ = false;
  session_id_b64_ = "";
  rx_counter_ = tx_counter_ = 0;
}
void MusePairingSession::resetLocked() { generation_++; clearLocked(); }
void MusePairingSession::reset() { lock(); resetLocked(); unlock(); }

bool MusePairingSession::expireLocked() {
  if (state_ == IDLE || (int32_t)(millis() - deadline_) <= 0) return false;
  clearLocked();  // keep the generation so the session's owner can still recognise it
  return true;
}

MusePairingSession::State MusePairingSession::state() {
  lock();
  expireLocked();
  State s = state_;
  unlock();
  return s;
}
bool MusePairingSession::confirmed() { State s = state(); return s == READY || s == PROVISIONING; }
bool MusePairingSession::isCurrent(uint32_t g) { lock(); bool r = g && g == generation_; unlock(); return r; }

bool MusePairingSession::handleHello(JsonObjectConst msg, String &ready_json, String &error_status) {
  JsonVariantConst v = msg["version"];
  if (!v.is<int>() || v.as<int>() != PAIRING_VERSION || strcmp(msg["pairing_auth"] | "", "none") != 0 ||
      strcmp(msg["pairing_policy"] | "", "confirm_press") != 0) {
    error_status = ERR_HELLO;
    return false;
  }
  lock();
  resetLocked();
  bool ok = false;
  mbedtls_ecp_group grp;
  mbedtls_mpi d, z;
  mbedtls_ecp_point Q, peer;
  mbedtls_ecp_group_init(&grp);
  mbedtls_mpi_init(&d);
  mbedtls_mpi_init(&z);
  mbedtls_ecp_point_init(&Q);
  mbedtls_ecp_point_init(&peer);
  do {
    Bytes mpub, mnonce;
    if (!b64url_decode(msg["mobile_pub"] | "", mpub) || !b64url_decode(msg["mobile_nonce"] | "", mnonce) ||
        mpub.size() != 65 || mpub[0] != 0x04 || mnonce.size() != 16)
      break;
    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) != 0) break;
    if (mbedtls_ecp_point_read_binary(&grp, &peer, mpub.data(), mpub.size()) != 0 ||
        mbedtls_ecp_check_pubkey(&grp, &peer) != 0)
      break;
    if (mbedtls_ecp_gen_keypair(&grp, &d, &Q, muse_rng, nullptr) != 0) break;
    uint8_t dpub[65];
    size_t olen = 0;
    if (mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, dpub, sizeof dpub) != 0 || olen != 65) break;
    uint8_t dnonce[16];
    esp_fill_random(dnonce, 16);
    String mpubS = b64url_encode(mpub.data(), 65), dpubS = b64url_encode(dpub, 65);
    String mnS = b64url_encode(mnonce.data(), 16), dnS = b64url_encode(dnonce, 16);

    String t = "hatch-link-pairing-v" + String(PAIRING_VERSION) + "\nversion=" + String(PAIRING_VERSION) +
               "\ninitiator_role=mobile\nresponder_role=link\ndevice_id=" + device_id_ + "\nnode_id=" + node_id_ +
               "\nmac=" + mac_ + "\nmodel=hatch_link\nfirmware_version=" + fw_ +
               "\nselected_cipher_suite=" PAIRING_SUITE "\npairing_auth=none\npairing_auth_epoch=0"
               "\npairing_policy=confirm_press\nconfirm_timeout_seconds=60\nmobile_pub=" + mpubS +
               "\ndevice_pub=" + dpubS + "\nmobile_nonce=" + mnS + "\ndevice_nonce=" + dnS;
    uint8_t th[32];
    sha256((const uint8_t *)t.c_str(), t.length(), nullptr, 0, nullptr, 0, th);

    if (mbedtls_ecdh_compute_shared(&grp, &z, &peer, &d, muse_rng, nullptr) != 0) break;
    uint8_t ecdh[32];
    if (mbedtls_mpi_write_binary(&z, ecdh, 32) != 0) break;

    uint8_t salt[32], secret[32], mtx[32], mrx[32], sid[32];
    sha256(mnonce.data(), 16, dnonce, 16, th, 32, salt);
    hkdf32(salt, 32, ecdh, 32, RECORD_LABEL, secret);
    hkdf_expand32(secret, "mobile->device", mtx);
    hkdf_expand32(secret, "device->mobile", mrx);
    {
      mbedtls_sha256_context x;
      mbedtls_sha256_init(&x);
      mbedtls_sha256_starts_ret(&x, 0);
      mbedtls_sha256_update_ret(&x, (const uint8_t *)SESSION_ID_LABEL, strlen(SESSION_ID_LABEL));
      mbedtls_sha256_update_ret(&x, th, 32);
      mbedtls_sha256_update_ret(&x, ecdh, 32);
      mbedtls_sha256_finish_ret(&x, sid);
      mbedtls_sha256_free(&x);
    }
    // the device decrypts with the mobile's transmit key and encrypts with its receive key
    if (mbedtls_gcm_setkey(&rx_, MBEDTLS_CIPHER_ID_AES, mtx, 256) != 0 ||
        mbedtls_gcm_setkey(&tx_, MBEDTLS_CIPHER_ID_AES, mrx, 256) != 0)
      break;
    keys_ = true;
    session_id_b64_ = b64url_encode(sid, 16);
    rx_counter_ = tx_counter_ = 0;
    state_ = WAIT_CLIENT_FINISHED;
    deadline_ = millis() + CLIENT_FINISHED_TIMEOUT_MS;

    JsonDocument r;
    r["type"] = "pairing_ready";
    r["version"] = PAIRING_VERSION;
    r["device_id"] = device_id_;
    r["node_id"] = node_id_;
    r["mac"] = mac_;
    r["model"] = "hatch_link";
    r["firmware_version"] = fw_;
    r["pairing_auth"] = "none";
    r["pairing_auth_epoch"] = 0;
    r["pairing_policy"] = "confirm_press";
    r["device_pub"] = dpubS;
    r["device_nonce"] = dnS;
    r["transcript_hash"] = b64url_encode(th, 32);
    r["session_id"] = session_id_b64_;
    serializeJson(r, ready_json);
    memset(secret, 0, 32); memset(mtx, 0, 32); memset(mrx, 0, 32); memset(ecdh, 0, 32);
    ok = true;
  } while (false);
  mbedtls_ecp_group_free(&grp);
  mbedtls_mpi_free(&d);
  mbedtls_mpi_free(&z);
  mbedtls_ecp_point_free(&Q);
  mbedtls_ecp_point_free(&peer);
  if (!ok) { clearLocked(); error_status = ERR_HELLO; }
  unlock();
  return ok;
}

static void record_nonce(int direction, uint64_t counter, uint8_t iv[12]) {
  iv[0] = (uint8_t)direction; iv[1] = iv[2] = iv[3] = 0;
  for (int i = 0; i < 8; i++) iv[4 + i] = (uint8_t)(counter >> (56 - 8 * i));
}
static String record_aad(const String &sid, bool to_device, uint64_t counter) {
  return String(RECORD_LABEL) + "|" + sid + (to_device ? "|m2d|" : "|d2m|") + String((unsigned long long)counter);
}

bool MusePairingSession::decrypt(JsonObjectConst env, String &plaintext, String &error_status) {
  lock();
  bool ok = false;
  do {
    if (expireLocked() || state_ == IDLE) break;
    if (strcmp(env["session_id"] | "", session_id_b64_.c_str()) != 0) break;
    const char *cs = env["counter"] | "";
    if (!*cs) break;
    uint64_t counter = 0;
    bool digits = true;
    for (const char *p = cs; *p; p++) {
      if (*p < '0' || *p > '9') { digits = false; break; }
      counter = counter * 10 + (*p - '0');
    }
    if (!digits || counter != rx_counter_) break;
    Bytes ct, tag;
    if (!b64url_decode(env["ciphertext"] | "", ct, MAX_CIPHERTEXT_B64) || !b64url_decode(env["tag"] | "", tag) ||
        tag.size() != 16)
      break;
    uint8_t iv[12];
    record_nonce(0, counter, iv);
    String aad = record_aad(session_id_b64_, true, counter);
    std::vector<uint8_t> out(ct.size() + 1);
    if (mbedtls_gcm_auth_decrypt(&rx_, ct.size(), iv, 12, (const uint8_t *)aad.c_str(), aad.length(), tag.data(), 16,
                                 ct.data(), out.data()) != 0)
      break;
    plaintext = "";
    plaintext.concat((const char *)out.data(), (unsigned int)ct.size());
    rx_counter_++;
    ok = true;
  } while (false);
  if (!ok) { resetLocked(); error_status = ERR_DECRYPT; }
  unlock();
  return ok;
}

uint32_t MusePairingSession::handleClientFinished(JsonObjectConst command) {
  lock();
  uint32_t g = 0;
  bool exact = command.size() == 1 && strcmp(command["action"] | "", "pairing_client_finished") == 0;
  if (exact && !expireLocked() && state_ == WAIT_CLIENT_FINISHED && rx_counter_ == 1) {
    generation_++;
    state_ = CONFIRM_REQUIRED;  // now a press on the device must confirm
    armed_ = false;
    deadline_ = millis() + CONFIRM_PRESS_WINDOW_MS;
    g = generation_;
  } else {
    resetLocked();
  }
  unlock();
  return g;
}

bool MusePairingSession::confirmationRequired() {
  lock();
  bool r = !expireLocked() && state_ == CONFIRM_REQUIRED;
  unlock();
  return r;
}

// Armed only after the encrypted confirm_required went out, so an early press can't overtake it.
bool MusePairingSession::armConfirmation(uint32_t g) {
  lock();
  bool ok = g && g == generation_ && !expireLocked() && state_ == CONFIRM_REQUIRED;
  if (ok) armed_ = true;
  unlock();
  return ok;
}

uint32_t MusePairingSession::confirmPress() {
  lock();
  uint32_t g = 0;
  if (!expireLocked() && state_ == CONFIRM_REQUIRED && armed_) {
    generation_++;
    state_ = READY;
    armed_ = false;
    deadline_ = millis() + CONFIRMED_TIMEOUT_MS;
    g = generation_;
  }
  unlock();
  return g;
}

uint32_t MusePairingSession::markProvisioning() {
  lock();
  if (!expireLocked() && state_ == READY) {
    generation_++;
    state_ = PROVISIONING;
    deadline_ = millis() + PROVISIONING_TIMEOUT_MS;
  }
  uint32_t g = state_ == PROVISIONING ? generation_ : 0;
  unlock();
  return g;
}

bool MusePairingSession::provisioningValid(uint32_t g) {
  lock();
  bool v = g && g == generation_ && !expireLocked() && state_ == PROVISIONING;
  unlock();
  return v;
}
bool MusePairingSession::extendProvisioning(uint32_t g) {
  lock();
  bool v = provisioningValid(g);
  if (v) deadline_ = millis() + PROVISIONING_TIMEOUT_MS;
  unlock();
  return v;
}

bool MusePairingSession::encryptJson(const String &plaintext, uint32_t generation, String &envelope) {
  lock();
  bool ok = false;
  do {
    if ((generation && generation != generation_) || expireLocked() || state_ == IDLE) break;
    uint64_t counter = tx_counter_;
    uint8_t iv[12];
    record_nonce(1, counter, iv);
    String aad = record_aad(session_id_b64_, false, counter);
    std::vector<uint8_t> ct(plaintext.length() + 1);
    uint8_t tag[16];
    if (mbedtls_gcm_crypt_and_tag(&tx_, MBEDTLS_GCM_ENCRYPT, plaintext.length(), iv, 12, (const uint8_t *)aad.c_str(),
                                  aad.length(), (const uint8_t *)plaintext.c_str(), ct.data(), 16, tag) != 0)
      break;
    tx_counter_++;
    JsonDocument e;
    e["type"] = "pairing_encrypted";
    e["session_id"] = session_id_b64_;
    e["counter"] = String((unsigned long long)counter);
    e["ciphertext"] = b64url_encode(ct.data(), plaintext.length());
    e["tag"] = b64url_encode(tag, 16);
    envelope = "";
    serializeJson(e, envelope);
    ok = true;
  } while (false);
  unlock();
  return ok;
}

bool MusePairingSession::encryptStatus(const char *status, uint32_t generation, String &envelope, const char *reason) {
  JsonDocument m;
  m["type"] = "status";
  m["status"] = status;
  if (reason && *reason) m["reason"] = reason;  // e.g. wifi_failed + not_found / wrong_password
  // Apps read only type and status; this is how Muse learns which SDK token the gadget uses.
  if (sdk_token_.length() && strcmp(status, "pairing_confirmed") == 0) m["sdk_token"] = sdk_token_;
  String s;
  serializeJson(m, s);
  return encryptJson(s, generation, envelope);
}
