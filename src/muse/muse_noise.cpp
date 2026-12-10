#include "muse_noise.h"
#include <mbedtls/ecp.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>

static const char PROTOCOL_NAME[] = "Noise_XX_25519_AESGCM_SHA256";

// ---- X25519 -------------------------------------------------------------------------------

bool x25519_keypair(uint8_t priv[32], uint8_t pub[32]) {
  mbedtls_ecp_group grp;
  mbedtls_mpi d;
  mbedtls_ecp_point Q;
  mbedtls_ecp_group_init(&grp);
  mbedtls_mpi_init(&d);
  mbedtls_ecp_point_init(&Q);
  size_t olen = 0;
  bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) == 0 &&
            mbedtls_ecdh_gen_public(&grp, &d, &Q, muse_rng, nullptr) == 0 &&
            mbedtls_mpi_write_binary_le(&d, priv, 32) == 0 &&
            mbedtls_ecp_point_write_binary(&grp, &Q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen, pub, 32) == 0 && olen == 32;
  mbedtls_ecp_group_free(&grp);
  mbedtls_mpi_free(&d);
  mbedtls_ecp_point_free(&Q);
  return ok;
}

static bool low_order(const uint8_t p[32]) {
  static const uint8_t pts[][32] = {
    {0},
    {1},
    {0xE0,0xEB,0x7A,0x7C,0x3B,0x41,0xB8,0xAE,0x16,0x56,0xE3,0xFA,0xF1,0x9F,0xC4,0x6A,0xDA,0x09,0x8D,0xEB,0x9C,0x32,0xB1,0xFD,0x86,0x62,0x05,0x16,0x5F,0x49,0xB8,0x00},
    {0x5F,0x9C,0x95,0xBC,0xA3,0x50,0x8C,0x24,0xB1,0xD0,0xB1,0x55,0x9C,0x83,0xEF,0x5B,0x04,0x44,0x5C,0xC4,0x58,0x1C,0x8E,0x86,0xD8,0x22,0x4E,0xDD,0xD0,0x9F,0x11,0x57},
    {0xEC,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F},
    {0xED,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F},
    {0xEE,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x7F},
  };
  for (auto &q : pts) if (memcmp(p, q, 32) == 0) return true;
  return false;
}

bool x25519_dh(const uint8_t priv[32], const uint8_t pub[32], uint8_t out[32]) {
  if (low_order(pub)) return false;
  mbedtls_ecp_group grp;
  mbedtls_mpi d, z;
  mbedtls_ecp_point Qp;
  mbedtls_ecp_group_init(&grp);
  mbedtls_mpi_init(&d);
  mbedtls_mpi_init(&z);
  mbedtls_ecp_point_init(&Qp);
  bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) == 0 &&
            mbedtls_mpi_read_binary_le(&d, priv, 32) == 0 &&
            mbedtls_ecp_point_read_binary(&grp, &Qp, pub, 32) == 0 &&
            mbedtls_ecdh_compute_shared(&grp, &z, &Qp, &d, muse_rng, nullptr) == 0 &&
            mbedtls_mpi_write_binary_le(&z, out, 32) == 0;
  mbedtls_ecp_group_free(&grp);
  mbedtls_mpi_free(&d);
  mbedtls_mpi_free(&z);
  mbedtls_ecp_point_free(&Qp);
  if (!ok) return false;
  static const uint8_t zero[32] = {0};
  return memcmp(out, zero, 32) != 0;
}

// ---- AES-GCM cipher state -----------------------------------------------------------------

NoiseCipher::NoiseCipher() { mbedtls_gcm_init(&g_); }
NoiseCipher::~NoiseCipher() { mbedtls_gcm_free(&g_); }

void NoiseCipher::init(const uint8_t key[32]) {
  mbedtls_gcm_free(&g_);
  mbedtls_gcm_init(&g_);
  keyed_ = mbedtls_gcm_setkey(&g_, MBEDTLS_CIPHER_ID_AES, key, 256) == 0;
  nonce_ = 0;
  dead_ = !keyed_;
}

static void make_iv(uint64_t n, uint8_t iv[12]) {
  memset(iv, 0, 4);
  for (int i = 0; i < 8; i++) iv[4 + i] = (uint8_t)(n >> (56 - 8 * i));  // 32 zero bits, then big-endian counter
}

bool NoiseCipher::encrypt(const uint8_t *ad, size_t adn, const uint8_t *in, size_t n, uint8_t *out) {
  if (dead_) return false;
  if (!keyed_) { memmove(out, in, n); return true; }
  uint8_t iv[12];
  make_iv(nonce_++, iv);
  if (mbedtls_gcm_crypt_and_tag(&g_, MBEDTLS_GCM_ENCRYPT, n, iv, 12, ad, adn, in, out, 16, out + n) != 0) {
    dead_ = true;  // never reuse a cipher after a failure
    return false;
  }
  return true;
}

bool NoiseCipher::decrypt(const uint8_t *ad, size_t adn, const uint8_t *in, size_t n, uint8_t *out) {
  if (dead_) return false;
  if (!keyed_) { memmove(out, in, n); return true; }
  if (n < 16) { dead_ = true; return false; }
  uint8_t iv[12];
  make_iv(nonce_++, iv);
  if (mbedtls_gcm_auth_decrypt(&g_, n - 16, iv, 12, ad, adn, in + n - 16, 16, in, out) != 0) {
    dead_ = true;
    return false;
  }
  return true;
}

// ---- symmetric state ----------------------------------------------------------------------

static void hmac(const uint8_t *key, size_t kn, const uint8_t *d1, size_t n1, const uint8_t *d2, size_t n2,
                 uint8_t out[32]) {
  const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  mbedtls_md_context_t c;
  mbedtls_md_init(&c);
  mbedtls_md_setup(&c, md, 1);
  mbedtls_md_hmac_starts(&c, key, kn);
  if (n1) mbedtls_md_hmac_update(&c, d1, n1);
  if (n2) mbedtls_md_hmac_update(&c, d2, n2);
  mbedtls_md_hmac_finish(&c, out);
  mbedtls_md_free(&c);
}

// HKDF with two outputs, as Noise defines it
static void hkdf2(const uint8_t ck[32], const uint8_t *ikm, size_t n, uint8_t o1[32], uint8_t o2[32]) {
  uint8_t temp[32];
  hmac(ck, 32, ikm, n, nullptr, 0, temp);
  const uint8_t one = 1, two = 2;
  hmac(temp, 32, &one, 1, nullptr, 0, o1);
  uint8_t buf[33];
  memcpy(buf, o1, 32);
  buf[32] = two;
  hmac(temp, 32, buf, 33, nullptr, 0, o2);
}

NoiseInitiator::NoiseInitiator() {
  memset(h_, 0, 32);
  memcpy(h_, PROTOCOL_NAME, strlen(PROTOCOL_NAME));
  memcpy(ck_, h_, 32);
  mixHash(nullptr, 0);
}

void NoiseInitiator::mixHash(const uint8_t *d, size_t n) {
  mbedtls_sha256_context c;
  mbedtls_sha256_init(&c);
  mbedtls_sha256_starts_ret(&c, 0);
  mbedtls_sha256_update_ret(&c, h_, 32);
  if (n) mbedtls_sha256_update_ret(&c, d, n);
  mbedtls_sha256_finish_ret(&c, h_);
  mbedtls_sha256_free(&c);
}

void NoiseInitiator::mixKey(const uint8_t *ikm, size_t n) {
  uint8_t ck[32], k[32];
  hkdf2(ck_, ikm, n, ck, k);
  memcpy(ck_, ck, 32);
  c_.init(k);
}

bool NoiseInitiator::encryptAndHash(const uint8_t *in, size_t n, uint8_t *out) {
  if (!c_.encrypt(h_, 32, in, n, out)) return false;
  mixHash(out, n + (c_.keyed() ? 16 : 0));
  return true;
}

bool NoiseInitiator::decryptAndHash(const uint8_t *in, size_t n, uint8_t *out) {
  if (!c_.decrypt(h_, 32, in, n, out)) return false;
  mixHash(in, n);
  return true;
}

bool NoiseInitiator::begin(Bytes &msg1) {
  if (!x25519_keypair(e_priv_, e_pub_)) return false;
  mixHash(e_pub_, 32);
  uint8_t none;
  if (!encryptAndHash(&none, 0, &none)) return false;  // empty payload, not yet keyed
  msg1.assign(e_pub_, e_pub_ + 32);
  return true;
}

bool NoiseInitiator::readMsg2(const uint8_t *m, size_t n) {
  if (n < 32 + 48 + 16) return false;
  memcpy(re_, m, 32);
  mixHash(re_, 32);
  uint8_t dh[32];
  if (!x25519_dh(e_priv_, re_, dh)) return false;
  mixKey(dh, 32);
  if (!decryptAndHash(m + 32, 48, rs_)) return false;
  if (!x25519_dh(e_priv_, rs_, dh)) return false;
  mixKey(dh, 32);
  std::vector<uint8_t> payload(n - 80);
  return decryptAndHash(m + 80, n - 80, payload.data());
}

bool NoiseInitiator::writeMsg3(Bytes &msg3) {
  uint8_t s_priv[32], s_pub[32];
  if (!x25519_keypair(s_priv, s_pub)) return false;
  msg3.assign(48 + 16, 0);
  if (!encryptAndHash(s_pub, 32, msg3.data())) return false;
  uint8_t dh[32];
  if (!x25519_dh(s_priv, re_, dh)) return false;
  mixKey(dh, 32);
  uint8_t none;
  if (!encryptAndHash(&none, 0, msg3.data() + 48)) return false;
  memset(s_priv, 0, 32);
  return true;
}

void NoiseInitiator::split(NoiseCipher &send, NoiseCipher &recv) {
  uint8_t k1[32], k2[32];
  hkdf2(ck_, nullptr, 0, k1, k2);
  send.init(k1);
  recv.init(k2);
  memset(k1, 0, 32);
  memset(k2, 0, 32);
  memset(ck_, 0, 32);
  memset(h_, 0, 32);
}
