#pragma once
#include <Arduino.h>
#include <Preferences.h>

#define MAX_WIFI 5

struct Settings {
  String muse_sdk_token, tts_url, tts_key, tts_model, tts_voice;
  bool tts_enabled = true;
  String meetings_url, meetings_key;
  uint8_t brightness = 80, mic_gain = 6, speaker_vol = 70;
  uint16_t nap_timeout = 60;
  bool auto_sync = true;
  bool touch_sound = true;
  bool flip_screen = false;  // panel turned 180 degrees (e.g. USB port on top)
  // On-chip speech-to-text (Oido): Talk to Muse sends the transcript instead of the recording
  bool oido_stt_enabled = true;
  String oido_tnm_path = "/models/oido_v2b.tnm", oido_tlm_path = "/models/oido_v2.tlm";
  // Find My beacon (Macless-Haystack / OpenHaystack): advertisement keys from generate_keys.py on the SD card
  bool findmy_enabled = false;
  String findmy_keys_path = "/haystack/keyfile";
};

extern Settings g_cfg;
void settings_load();
void settings_save();
bool wifi_creds_get(int idx, String &ssid, String &pass);     // saved (NVS) networks only
bool wifi_creds_add(const String &ssid, const String &pass);  // replaces same SSID, else first free/oldest slot
bool wifi_secret_creds(int idx, String &ssid, String &pass);  // fallback networks compiled in from secrets.h (0, 1)
void wifi_ap_creds(String &ssid, String &pass);               // setup AP name/password (secrets.h or defaults)
