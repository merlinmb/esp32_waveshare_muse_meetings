#include "muse_store.h"
#include "hw/flash_safe.h"
#include <Preferences.h>
#include <esp_system.h>
#include <esp_mac.h>
#include "muse_util.h"
#include "settings.h"

static MuseIdentity s_id;
static bool s_id_ready = false;
static SemaphoreHandle_t s_mx;

static void lock() {
  if (!s_mx) s_mx = xSemaphoreCreateRecursiveMutex();
  xSemaphoreTakeRecursive(s_mx, portMAX_DELAY);
}
static void unlock() { xSemaphoreGiveRecursive(s_mx); }

String MuseIdentity::suffix() const {
  String m = mac;
  m.replace(":", "");
  return m.substring(m.length() - 6);
}
String MuseIdentity::ble_name() const {
  String s = suffix();
  s.toUpperCase();
  // The SDK ESP32 firmware's name (identity.c, protocols/README.md): MuseGadget-XXXXXX, the last three Wi-Fi STA MAC bytes.
  return "MuseGadget-" + s;
}

// Like the SDK's ESP32 firmware: the Wi-Fi station MAC names the device, so the BLE name and node id
// (gadget-xxxxxx) end in the same three bytes.
const MuseIdentity &muse_identity() {
  lock();
  if (!s_id_ready) {
    uint8_t o[6];
    esp_read_mac(o, ESP_MAC_WIFI_STA);
    char b[24];
    snprintf(b, sizeof b, "%02x:%02x:%02x:%02x:%02x:%02x", o[0], o[1], o[2], o[3], o[4], o[5]);
    s_id.mac = b;
    s_id_ready = true;
  }
  unlock();
  return s_id;
}

// The pairing is read often (the Muse task checks it every loop), so it is cached after the first NVS read.
static MusePairing s_cache;
static bool s_cache_loaded = false;

static String pstr(Preferences &p, const char *k) { return p.isKey(k) ? p.getString(k, "") : String(); }

static void load_from_nvs_locked() {
  flash_safe([&] {
    s_cache = MusePairing();
    Preferences p;
    if (p.begin("muse_link", false) && p.isKey("at")) {
      s_cache.access_token = pstr(p, "at");
      s_cache.refresh_token = pstr(p, "rt");
      s_cache.username = pstr(p, "user");
      s_cache.api_url = pstr(p, "api");
      s_cache.api_url_v2 = pstr(p, "api2");
      s_cache.noise_host = pstr(p, "noise");
      s_cache.preferred_vm_id = pstr(p, "pvm");
      s_cache.node_id = pstr(p, "node");
      s_cache.sdk_token_hint = pstr(p, "hint");
      s_cache.saved_at = p.getUInt("saved", 0);
    }
    p.end();
  });
  s_cache_loaded = true;
}

bool muse_pairing_load(MusePairing &r) {
  lock();
  if (!s_cache_loaded) load_from_nvs_locked();
  r = s_cache;
  unlock();
  return r.access_token.length() && r.refresh_token.length() && r.node_id.length();
}

bool muse_pairing_save(const MusePairing &r) {
  lock();
  bool ok = false;
  flash_safe([&] {
    Preferences p;
    ok = p.begin("muse_link", false);
    if (ok) {
      p.putString("at", r.access_token);
      p.putString("rt", r.refresh_token);
      p.putString("user", r.username);
      p.putString("api", r.api_url);
      p.putString("api2", r.api_url_v2);
      p.putString("noise", r.noise_host);
      p.putString("pvm", r.preferred_vm_id);
      p.putString("node", r.node_id);
      p.putString("hint", r.sdk_token_hint);
      p.putUInt("saved", r.saved_at);
      p.end();
    }
  });
  if (ok) {
    s_cache = r;
    s_cache_loaded = true;
  }
  unlock();
  return ok;
}

void muse_pairing_clear() {
  lock();
  flash_safe([&] {
    Preferences p;
    p.begin("muse_link", false);
    for (const char *k : {"at", "rt", "user", "api", "api2", "noise", "pvm", "node", "hint", "saved"}) p.remove(k);
    p.end();
  });
  s_cache = MusePairing();
  s_cache_loaded = true;
  unlock();
}

bool muse_is_paired() {
  MusePairing p;
  return muse_pairing_load(p);
}

// mgst_ plus 43 base64url characters, as issued by gadgets.muse.ai.
bool muse_sdk_token_valid(const String &t) {
  if (t.length() != 48 || !t.startsWith("mgst_")) return false;
  for (size_t i = 5; i < t.length(); i++)
    if (!isalnum((unsigned char)t[i]) && t[i] != '-' && t[i] != '_') return false;
  return true;
}

String muse_sdk_token() { return g_cfg.muse_sdk_token; }

String muse_sdk_token_hint(const String &t) { return t.length() ? t.substring(0, 12) : String("none"); }
