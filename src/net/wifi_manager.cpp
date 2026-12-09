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
static String s_pref_ssid, s_pref_pass;
static const char *AP_SSID = "MuseBuddy-Setup";

static void on_event(arduino_event_id_t id, arduino_event_info_t) {
  if (id == ARDUINO_EVENT_WIFI_STA_GOT_IP) xEventGroupSetBits(s_ev, EV_CONNECTED);
  else if (id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) xEventGroupClearBits(s_ev, EV_CONNECTED);
}

bool wifi_connected() { return WiFi.status() == WL_CONNECTED; }
bool wifi_ap_mode() { return s_ap; }
int wifi_rssi() { return wifi_connected() ? WiFi.RSSI() : -127; }
String wifi_ip() { return s_ap ? WiFi.softAPIP().toString() : WiFi.localIP().toString(); }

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
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t t0 = millis();
  while (millis() - t0 < timeout_ms) {
    if (WiFi.status() == WL_CONNECTED) return true;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  return false;
}

static bool connect_any() {
  if (s_pref_ssid.length() && try_connect(s_pref_ssid, s_pref_pass, 10000)) { s_pref_ssid = ""; return true; }
  for (int i = 0; i < MAX_WIFI; i++) {
    String s, p;
    if (!wifi_creds_get(i, s, p)) continue;
    if (try_connect(s, p, 10000)) return true;
  }
  return false;
}

static void start_ap() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID);
  s_ap = true;
}

static void wifi_task(void *) {
  uint32_t backoff = 1000;
  for (;;) {
    EventBits_t ev = xEventGroupWaitBits(s_ev, EV_RECONNECT, pdTRUE, pdFALSE, pdMS_TO_TICKS(backoff));
    bool forced = ev & EV_RECONNECT;
    if (wifi_connected() && !forced) { backoff = 2000; continue; }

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

    bool any = s_pref_ssid.length();
    String s, p;
    for (int i = 0; i < MAX_WIFI && !any; i++) any = wifi_creds_get(i, s, p);
    if (!any) { if (!s_ap) start_ap(); backoff = 5000; continue; }

    if (s_ap) { WiFi.softAPdisconnect(true); WiFi.mode(WIFI_STA); s_ap = false; }
    WiFi.disconnect();
    if (connect_any()) { backoff = 2000; continue; }
    backoff = min<uint32_t>(backoff * 2, 60000);  // exponential backoff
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
