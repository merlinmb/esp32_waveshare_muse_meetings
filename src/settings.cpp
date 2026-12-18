#include "settings.h"
#include "hw/flash_safe.h"
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef MUSE_GADGET_TOKEN
#define MUSE_GADGET_TOKEN ""
#endif
#ifndef SECRET_TTS_URL
#define SECRET_TTS_URL ""
#endif
#ifndef SECRET_MEETINGS_URL
#define SECRET_MEETINGS_URL "https://meetings.mgbeets.com"
#endif
#ifndef SECRET_TTS_KEY
#define SECRET_TTS_KEY ""
#endif
#ifndef SECRET_MEETINGS_KEY
#define SECRET_MEETINGS_KEY ""
#endif
#ifndef SECRET_FINDMY_KEYS_PATH
#define SECRET_FINDMY_KEYS_PATH "/haystack/keyfile"
#endif

Settings g_cfg;

// Preferences logs an error for every missing key, so look first and fall back to the default quietly.
static String pstr(Preferences &p, const char *key, const String &def) { return p.isKey(key) ? p.getString(key, def) : def; }
// For values secrets.h supplies: settings_save() stores every key, so an empty value saved before the
// secret was set must not hide it.
static String pstr_set(Preferences &p, const char *key, const String &def) {
  String v = pstr(p, key, def);
  return v.length() ? v : def;
}

void settings_load() {
  Preferences p;
  p.begin("muse_auth", false);  // read-write so a missing namespace is created quietly
  g_cfg.muse_sdk_token = pstr(p, "sdk_token", MUSE_GADGET_TOKEN);  // NVS (web portal) wins over secrets.h
  p.end();
  p.begin("cfg", false);
  g_cfg.tts_url = pstr_set(p, "tts_url", SECRET_TTS_URL);
  g_cfg.tts_key = pstr_set(p, "tts_key", SECRET_TTS_KEY);
  g_cfg.tts_model = pstr(p, "tts_model", "kokoro");
  g_cfg.tts_voice = pstr(p, "tts_voice", "af_heart");
  g_cfg.tts_enabled = p.getBool("tts_enabled", true);
  g_cfg.meetings_url = pstr_set(p, "meetings_url", SECRET_MEETINGS_URL);
  g_cfg.meetings_key = pstr_set(p, "meetings_key", SECRET_MEETINGS_KEY);
  g_cfg.brightness = p.getUChar("brightness", 80);
  g_cfg.mic_gain = p.getUChar("mic_gain", 6);
  g_cfg.speaker_vol = p.getUChar("speaker_vol", 70);
  g_cfg.nap_timeout = p.getUShort("nap_timeout", 60);
  g_cfg.auto_sync = p.getBool("auto_sync", true);
  g_cfg.touch_sound = p.getBool("touch_sound", true);
  g_cfg.flip_screen = p.getBool("flip_screen", false);
  g_cfg.oido_stt_enabled = p.getBool("oido_en", true);  // NVS keys are at most 15 characters
  g_cfg.oido_tnm_path = pstr(p, "oido_tnm", "/models/oido_v2b.tnm");
  g_cfg.oido_tlm_path = pstr(p, "oido_tlm", "/models/oido_v2.tlm");
  g_cfg.findmy_enabled = p.getBool("findmy_en", false);
  g_cfg.findmy_keys_path = pstr_set(p, "findmy_keys", SECRET_FINDMY_KEYS_PATH);
  p.end();
}

void settings_save() {
  flash_safe([&] {
    Preferences p;
    p.begin("muse_auth", false);
    if (g_cfg.muse_sdk_token != MUSE_GADGET_TOKEN) p.putString("sdk_token", g_cfg.muse_sdk_token);
    p.end();
    p.begin("cfg", false);
    p.putString("tts_url", g_cfg.tts_url);
    p.putString("tts_key", g_cfg.tts_key);
    p.putString("tts_model", g_cfg.tts_model);
    p.putString("tts_voice", g_cfg.tts_voice);
    p.putBool("tts_enabled", g_cfg.tts_enabled);
    p.putString("meetings_url", g_cfg.meetings_url);
    p.putString("meetings_key", g_cfg.meetings_key);
    p.putUChar("brightness", g_cfg.brightness);
    p.putUChar("mic_gain", g_cfg.mic_gain);
    p.putUChar("speaker_vol", g_cfg.speaker_vol);
    p.putUShort("nap_timeout", g_cfg.nap_timeout);
    p.putBool("auto_sync", g_cfg.auto_sync);
    p.putBool("touch_sound", g_cfg.touch_sound);
    p.putBool("flip_screen", g_cfg.flip_screen);
    p.putBool("oido_en", g_cfg.oido_stt_enabled);
    p.putString("oido_tnm", g_cfg.oido_tnm_path);
    p.putString("oido_tlm", g_cfg.oido_tlm_path);
    p.putBool("findmy_en", g_cfg.findmy_enabled);
    p.putString("findmy_keys", g_cfg.findmy_keys_path);
    p.end();
  });
}

// Compile-time defaults from secrets.h (SECRET_WIFI_* or the older WIFI_SSID / WIFI_PASS names).
#if defined(SECRET_WIFI_SSID)
#define DEFAULT_WIFI_SSID SECRET_WIFI_SSID
#define DEFAULT_WIFI_PASS SECRET_WIFI_PASS
#elif defined(WIFI_SSID)
#define DEFAULT_WIFI_SSID WIFI_SSID
#define DEFAULT_WIFI_PASS WIFI_PASS
#endif
#ifndef SECRET_AP_SSID
#define SECRET_AP_SSID "MuseBuddy-Setup"
#endif
#ifndef SECRET_AP_PASS
#define SECRET_AP_PASS ""
#endif

bool wifi_secret_creds(int idx, String &ssid, String &pass) {
  ssid = ""; pass = "";
#ifdef DEFAULT_WIFI_SSID
  if (idx == 0) { ssid = DEFAULT_WIFI_SSID; pass = DEFAULT_WIFI_PASS; }
#endif
#ifdef SECRET_WIFI_SSID2
  if (idx == 1) { ssid = SECRET_WIFI_SSID2; pass = SECRET_WIFI_PASS2; }
#endif
  return !ssid.isEmpty();
}

void wifi_ap_creds(String &ssid, String &pass) {
  ssid = SECRET_AP_SSID;
  pass = SECRET_AP_PASS;
}

bool wifi_creds_get(int idx, String &ssid, String &pass) {
  flash_safe([&] {
    Preferences p;
    p.begin("wifi", false);
    ssid = pstr(p, ("s" + String(idx)).c_str(), "");
    pass = pstr(p, ("p" + String(idx)).c_str(), "");
    p.end();
  });
  return !ssid.isEmpty();
}

bool wifi_creds_add(const String &ssid, const String &pass) {
  flash_safe([&] {
    Preferences p;
    p.begin("wifi", false);
    int slot = -1;
    for (int i = 0; i < MAX_WIFI; i++) {
      String s = pstr(p, ("s" + String(i)).c_str(), "");
      if (s == ssid) { slot = i; break; }
      if (s.isEmpty() && slot < 0) slot = i;
    }
    if (slot < 0) slot = p.getUChar("next", 0) % MAX_WIFI;  // round-robin replace
    p.putUChar("next", (slot + 1) % MAX_WIFI);
    p.putString(("s" + String(slot)).c_str(), ssid);
    p.putString(("p" + String(slot)).c_str(), pass);
    p.end();
  });
  return true;
}
