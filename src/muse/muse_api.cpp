#include "muse_api.h"
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include "muse_ca.h"
#include "muse_store.h"
#include "net/http_util.h"

bool muse_api_allowed(const String &url) {
  return url.isEmpty() || url == "https://api.muse.ai" || url == "https://hatch-api.meta.ai";
}
bool muse_noise_host_allowed(const String &host) { return host.isEmpty() || host == MUSE_NOISE_HOST; }

String muse_api_root(const String &api_url_v2) {
  String r = muse_api_allowed(api_url_v2) && api_url_v2.length() ? api_url_v2 : String(MUSE_API_BASE);
  while (r.endsWith("/")) r.remove(r.length() - 1);
  return r;
}

static const char *UA = "MuseBuddy-ESP32S3/" MUSE_FW_VERSION;

// One request with the pinned Muse root CA; returns the HTTP status, 0 on transport failure.
static int api_request(const char *method, const String &url, const String &auth, const String &body, String &out) {
  WiFiClientSecure tls;
  tls.setCACert(MUSE_ROOT_CA);
  tls.setTimeout(15);
  HTTPClient http;
  http.setConnectTimeout(15000);
  http.setTimeout(15000);
  if (!http.begin(tls, url)) return 0;
  http.addHeader("Authorization", auth);
  http.addHeader("X-API-Version", "1.0.0");
  http.addHeader("User-Agent", UA);
  int code;
  if (body.length()) {
    http.addHeader("Content-Type", "application/json");
    code = http.sendRequest(method, (uint8_t *)body.c_str(), body.length());
  } else {
    code = http.sendRequest(method);
  }
  if (code > 0) out = http.getString();
  else {
    char eb[100] = "";
    tls.lastError(eb, sizeof eb);  // e.g. certificate not yet valid when the clock is unset
    Serial.printf("[muse-api] %s %s failed: %s (TLS: %s)\n", method, url.c_str(), HTTPClient::errorToString(code).c_str(), eb);
  }
  http.end();
  return code > 0 ? code : 0;
}

int muse_fetch_vms(const String &access_token, const String &api_root, std::vector<MuseVm> &vms) {
  vms.clear();
  String resp;
  int code = 0;
  for (int i = 0; i < 3 && (code == 0 || code >= 500); i++) {  // the first DNS lookup after Wi-Fi often fails
    code = api_request("GET", api_root + "/fetch_vms", "Bearer " + access_token, "", resp);
    if (code == 0 || code >= 500) vTaskDelay(pdMS_TO_TICKS(500 << i));
  }
  if (code != 200) { Serial.printf("[muse-api] fetch_vms HTTP %d\n", code); return code; }
  JsonDocument d(psram_alloc());
  if (deserializeJson(d, resp) || !d.is<JsonObject>()) return 0;
  if (d["error_title"].is<const char *>() || d["backend_error_code"].is<const char *>()) {
    Serial.println("[muse-api] fetch_vms returned an error object");
    return code;
  }
  for (JsonObject e : d["vm_list"].as<JsonArray>()) {
    MuseVm v;
    v.vm_url = e["vm_ws_url"] | e["vm_url"] | "";
    v.vm_token = e["vm_auth_token"] | "";
    v.vm_name = e["vm_name"] | "";
    v.vm_id = e["vm_id"] | "";
    v.is_default = e["default"] | false;
    if (v.vm_url.length() && v.vm_token.length()) vms.push_back(v);
  }
  Serial.printf("[muse-api] %d VMs\n", (int)vms.size());
  return code;
}

int muse_refresh_token(const String &refresh_token, const String &node_id, const String &api_root,
                       const String &sdk_token, String &new_access, String &new_refresh) {
  // Apps hand over refresh tokens that already carry the hatch_refresh: prefix; doubling it is rejected.
  int colon = refresh_token.lastIndexOf(':');
  String raw = colon >= 0 ? refresh_token.substring(colon + 1) : refresh_token;
  JsonDocument b;
  b["device_id"] = node_id;
  if (sdk_token.length()) b["sdk_token"] = sdk_token;
  String body;
  serializeJson(b, body);
  String resp;
  int code = api_request("POST", api_root + "/device_token/refresh", "Bearer hatch_refresh:" + raw, body, resp);
  if (code != 200) { Serial.printf("[muse-api] token refresh HTTP %d\n", code); return code; }
  JsonDocument d(psram_alloc());
  if (deserializeJson(d, resp)) return 0;
  JsonVariantConst p = d["payload"].is<JsonObjectConst>() ? d["payload"].as<JsonVariantConst>() : d.as<JsonVariantConst>();
  new_access = p["access_token"] | "";
  new_refresh = p["refresh_token"] | "";
  return new_access.length() && new_refresh.length() ? 200 : 0;
}

const MuseVm *muse_select_vm(const std::vector<MuseVm> &vms, const String &preferred) {
  if (vms.empty()) return nullptr;
  if (preferred.length())
    for (auto &v : vms)
      if (v.connect_id() == preferred) return &v;
  for (auto &v : vms)
    if (v.is_default) return &v;
  return &vms[0];
}
