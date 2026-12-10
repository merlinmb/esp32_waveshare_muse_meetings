#include "wifi_manager.h"
#include <WiFi.h>
#include <esp_wifi.h>
#include <freertos/event_groups.h>
#include "settings.h"
#include "board_config.h"

#define EV_CONNECTED BIT0
#define EV_RECONNECT BIT1
static EventGroupHandle_t s_ev;
static volatile bool s_ap = false;
static volatile bool s_wake_pending = false;
static String s_pref_ssid, s_pref_pass, s_ap_ssid;

static void on_event(arduino_event_id_t id, arduino_event_info_t) {
  if (id == ARDUINO_EVENT_WIFI_STA_GOT_IP) xEventGroupSetBits(s_ev, EV_CONNECTED);
  else if (id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) xEventGroupClearBits(s_ev, EV_CONNECTED);
}

bool wifi_connected() { return WiFi.status() == WL_CONNECTED; }
bool wifi_ap_mode() { return s_ap; }
String wifi_ap_ssid() { return s_ap_ssid; }
String wifi_ssid() { return wifi_connected() ? WiFi.SSID() : String(); }
int wifi_rssi() { return wifi_connected() ? WiFi.RSSI() : -127; }
String wifi_ip() { return wifi_connected() ? WiFi.localIP().toString() : s_ap ? WiFi.softAPIP().toString() : String("--"); }

bool wifi_wait_ready(uint32_t timeout_ms) {
  return xEventGroupWaitBits(s_ev, EV_CONNECTED, pdFALSE, pdTRUE, pdMS_TO_TICKS(timeout_ms)) & EV_CONNECTED;
}

void wifi_on_wake() {
  s_wake_pending = true;
  xEventGroupSetBits(s_ev, EV_RECONNECT);
}

void wifi_join(const String &ssid, const String &pass) {
  wifi_creds_add(ssid, pass);
  s_pref_ssid = ssid; s_pref_pass = pass;
  xEventGroupSetBits(s_ev, EV_RECONNECT);
}

static bool try_connect(const String &ssid, const String &pass, uint32_t timeout_ms) {
  Serial.printf("WiFi: connecting to '%s'\n", ssid.c_str());
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t t0 = millis();
  while (millis() - t0 < timeout_ms) {
    wl_status_t st = WiFi.status();
    if (st == WL_CONNECTED) return true;
    if (st == WL_CONNECT_FAILED) break;  // wrong password: no point waiting for the timeout
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  return false;
}

// Order: network just picked on-screen, saved networks, then the secrets.h network as last resort.
static bool connect_any() {
  if (s_pref_ssid.length() && try_connect(s_pref_ssid, s_pref_pass, 10000)) { s_pref_ssid = ""; return true; }
  String tried[MAX_WIFI + 1];
  int n = 0;
  for (int i = 0; i < MAX_WIFI; i++) {
    String s, p;
    if (!wifi_creds_get(i, s, p)) continue;
    tried[n++] = s;
    if (try_connect(s, p, 10000)) return true;
  }
  String s, p;
  if (wifi_secret_creds(s, p)) {
    bool dup = false;
    for (int i = 0; i < n; i++) dup |= tried[i] == s;
    if (!dup && try_connect(s, p, 12000)) return true;
  }
  return false;
}

static void start_ap() {
  String ssid, pass;
  wifi_ap_creds(ssid, pass);
  // Park the station side first: a STA that keeps scanning/reconnecting forces the radio to hop
  // channels, which drops AP clients and prevents them from completing DHCP.
  WiFi.setAutoReconnect(false);
  WiFi.disconnect();
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1), IPAddress(255, 255, 255, 0));
  WiFi.softAP(ssid.c_str(), pass.length() >= 8 ? pass.c_str() : nullptr, 1, 0, 4);
  s_ap_ssid = ssid;
  s_ap = true;
  Serial.printf("WiFi: setup AP '%s' at %s\n", ssid.c_str(), WiFi.softAPIP().toString().c_str());
}

static void stop_ap() {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  s_ap = false;
}

static void wifi_task(void *) {
  uint32_t backoff = 1000;
  for (;;) {
    EventBits_t ev = xEventGroupWaitBits(s_ev, EV_RECONNECT, pdTRUE, pdFALSE, pdMS_TO_TICKS(backoff));
    bool forced = ev & EV_RECONNECT;
    if (wifi_connected() && !forced) {
      if (s_ap) stop_ap();  // joined a real network in the background; the setup AP is no longer needed
      backoff = 2000;
      continue;
    }
    // Someone is configuring the device through the setup AP: don't disturb the radio.
    if (s_ap && !forced && WiFi.softAPgetStationNum() > 0) { backoff = 3000; continue; }

    if (s_wake_pending) {
      s_wake_pending = false;
      // After light sleep the association is often stale even if status() says connected
      esp_wifi_disconnect();
      vTaskDelay(pdMS_TO_TICKS(200));
      esp_wifi_connect();
      uint32_t t0 = millis();
      while (millis() - t0 < 6000 && !wifi_connected()) vTaskDelay(pdMS_TO_TICKS(100));
      if (wifi_connected()) { backoff = 2000; continue; }
    }

    WiFi.setAutoReconnect(true);
    WiFi.disconnect();
    if (connect_any()) {
      if (s_ap) stop_ap();
      backoff = 2000;
      continue;
    }
    // Nothing worked: expose the setup AP and retry only periodically while nobody is connected to it.
    if (!s_ap) start_ap();
    else { WiFi.setAutoReconnect(false); WiFi.disconnect(); }
    backoff = min<uint32_t>(backoff * 2, 30000);  // exponential backoff
  }
}

void wifi_scan_start() { WiFi.scanNetworks(true); }

bool wifi_scan_done(std::vector<ScanItem> &out) {
  int n = WiFi.scanComplete();
  if (n < 0) return false;
  out.clear();
  for (int i = 0; i < n; i++)
    out.push_back({WiFi.SSID(i), WiFi.RSSI(i), WiFi.encryptionType(i) != WIFI_AUTH_OPEN});
  WiFi.scanDelete();
  return true;
}

void wifi_begin() {
  s_ev = xEventGroupCreate();
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(on_event);
  WiFi.mode(WIFI_STA);
  xTaskCreatePinnedToCore(wifi_task, "wifi_mgr", 6144, nullptr, 2, nullptr, CORE_NET);
  xEventGroupSetBits(s_ev, EV_RECONNECT);
}
