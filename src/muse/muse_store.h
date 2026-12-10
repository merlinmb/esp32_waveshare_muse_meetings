#pragma once
#include <Arduino.h>

// Persistent Muse gadget state (NVS namespace "muse_link"): the device identity and the pairing
// record the Muse app hands over during setup. Mirrors the Linux SDK's identity.json / pairing.json.
struct MusePairing {
  String access_token, refresh_token, username, api_url, api_url_v2, noise_host, preferred_vm_id;
  String node_id;          // the id the tokens were issued for
  String sdk_token_hint;   // first characters of the SDK token that was in use when pairing
  uint32_t saved_at = 0;   // epoch seconds the access token was stored (0 = unknown, refresh on first use)
};

struct MuseIdentity {
  String mac;              // random locally administered MAC-shaped value, stable across unpairing
  String suffix() const;   // last six hex digits
  String node_id() const { return "gadget-" + suffix(); }
  String device_id() const { return "hatch-link:" + mac; }
  String ble_name() const;  // MuseGadget-XXXXXX
};

#define MUSE_FW_VERSION "1.0.0"
#define MUSE_MODEL_ID "musebuddy-waveshare-amoled-18"
#define MUSE_MODEL_NAME "Waveshare ESP32-S3 Touch AMOLED 1.8"

const MuseIdentity &muse_identity();               // created on first use
bool muse_pairing_load(MusePairing &p);            // false when not paired
bool muse_pairing_save(const MusePairing &p);
void muse_pairing_clear();
bool muse_is_paired();

// SDK token (mgst_...): from the web portal / NVS, else MUSE_GADGET_TOKEN in secrets.h.
String muse_sdk_token();
bool muse_sdk_token_valid(const String &t);
String muse_sdk_token_hint(const String &t);
