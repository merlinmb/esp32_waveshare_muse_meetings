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

static volatile bool s_ble_burst = false;  // a Find My beacon burst runs: keep modem sleep on (coexistence)
static volatile bool s_hold = false;       // a setup (BLE pairing) owns the radio: no background connects/scans
static volatile bool s_busy = false;       // the manager task is inside a connect pass
static volatile uint8_t s_last_reason = 0;  // last STA disconnect reason reported by the driver

static void on_event(arduino_event_id_t id, arduino_event_info_t info) {
  if (id == ARDUINO_EVENT_WIFI_STA_GOT_IP) xEventGroupSetBits(s_ev, EV_CONNECTED);
  else if (id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    s_last_reason = info.wifi_sta_disconnected.reason;
    xEventGroupClearBits(s_ev, EV_CONNECTED);
  }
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

static const char *status_name(wl_status_t s) {
  switch (s) {
    case WL_NO_SSID_AVAIL: return "network not found (out of range, or 5 GHz only)";
    case WL_CONNECT_FAILED: return "connection refused (wrong password?)";
    case WL_CONNECTION_LOST: return "connection lost";
    case WL_DISCONNECTED: return "no answer / still disconnected";
    case WL_IDLE_STATUS: return "idle";
    default: return "unknown";
  }
}

// WiFi.disconnect() only asks the driver to leave; begin() issued before that completes can be refused
// (esp_wifi_connect fails while the old link is closing) and status() can still report the old link.
// It also aborts a connect still in flight: after a timed-out attempt the driver (auto-reconnect) keeps
// trying the previous network, and the next begin() is refused with "sta is connecting".
static void station_disconnect_and_wait() {
  WiFi.setAutoReconnect(false);
  WiFi.disconnect();
  uint32_t t0 = millis();
  while (WiFi.status() == WL_CONNECTED && millis() - t0 < 3000) vTaskDelay(pdMS_TO_TICKS(50));
  vTaskDelay(pdMS_TO_TICKS(200));  // let the driver settle into idle before the next connect
}

static bool try_connect(const String &ssid, const String &pass, uint32_t timeout_ms) {
  if (s_hold) return false;
  Serial.printf("WiFi: connecting to '%s'\n", ssid.c_str());
  station_disconnect_and_wait();  // stop the previous attempt, or the driver refuses this one
  if (s_hold) return false;
  s_last_reason = 0;
  if (WiFi.begin(ssid.c_str(), pass.c_str()) == WL_CONNECT_FAILED) {
    Serial.printf("WiFi: '%s' refused by the driver (radio busy)\n", ssid.c_str());
    return false;
  }
  uint32_t t0 = millis();
  wl_status_t st = WL_IDLE_STATUS;
  while (millis() - t0 < timeout_ms) {
    if (s_hold) return false;  // a setup needs the radio
    st = WiFi.status();
    if (st == WL_CONNECTED) { WiFi.setAutoReconnect(true); return true; }
    if (st == WL_CONNECT_FAILED) break;  // wrong password: no point waiting for the timeout
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  Serial.printf("WiFi: '%s' failed: %s (driver reason %u)\n", ssid.c_str(), status_name(st), s_last_reason);
  return false;
}

// Order: network just picked on-screen, saved networks, then the secrets.h networks (primary, then
// failover such as a phone hotspot) as last resort.
// A network is skipped only if the same SSID *and* password were already tried: a saved entry with a
// mistyped password must not hide the correct one from secrets.h.
static bool connect_any() {
  std::vector<String> tried;
  auto attempt = [&](const String &s, const String &p, uint32_t timeout_ms) {
    String key = s + "\n" + p;
    for (auto &t : tried) if (t == key) return false;
    tried.push_back(key);
    return try_connect(s, p, timeout_ms);
  };
  if (s_pref_ssid.length() && attempt(s_pref_ssid, s_pref_pass, 10000)) { s_pref_ssid = ""; return true; }
  for (int i = 0; i < MAX_WIFI; i++) {
    String s, p;
    if (!wifi_creds_get(i, s, p)) continue;
    if (attempt(s, p, 10000)) return true;
  }
  for (int i = 0; i < 2; i++) {
    String s, p;
    if (wifi_secret_creds(i, s, p) && attempt(s, p, 12000)) return true;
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
    if (s_hold) { backoff = 500; continue; }
    struct Busy { Busy() { s_busy = true; } ~Busy() { s_busy = false; } } busy;
    if (wifi_connected() && !forced) {
      if (s_ap) stop_ap();  // joined a real network in the background; the setup AP is no longer needed
      // Modem sleep stalls sustained uploads (ACKs arrive while the radio sleeps; seen with mesh APs),
      // so keep the radio awake while online. Never while BLE runs: pairing holds the manager (s_hold)
      // and switches power save back on first, as Wi-Fi + Bluetooth coexistence requires.
      if (!s_ble_burst && WiFi.getSleep()) { WiFi.setSleep(false); Serial.println("WiFi: power save off"); }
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

// ---- setup support (BLE pairing): exclusive radio use, blocking scan and join ----------------------

void wifi_setup_hold(bool hold) {
  s_hold = hold;
  // Let the manager reconnect only if we ended up offline: a forced pass drops a working link (the
  // network the pairing just joined) and breaks whatever is using it, such as the first Muse lookup.
  if (!hold && s_ev && !wifi_connected()) xEventGroupSetBits(s_ev, EV_RECONNECT);
}

static void wait_manager_idle() {
  for (int i = 0; i < 100 && s_busy; i++) vTaskDelay(pdMS_TO_TICKS(100));
}

void wifi_ble_burst(bool on) {
  s_ble_burst = on;
  if (!on) return;          // the manager turns power save off again on its next pass
  wait_manager_idle();      // it may be between checking the flag and switching power save off
  WiFi.setSleep(true);
}

void wifi_setup_disconnect() {
  wifi_setup_hold(true);
  wait_manager_idle();
  WiFi.setSleep(true);  // BLE is about to start: coexistence needs Wi-Fi modem sleep
  bool was = wifi_connected();
  station_disconnect_and_wait();
  if (was) Serial.println("WiFi: left the network for pairing");
}

int wifi_scan_sync(std::vector<ScanItem> &out) {
  wifi_setup_hold(true);
  wait_manager_idle();
  out.clear();
  // A scan fails while a connect attempt is in flight: stop one that was left half-way.
  if (!wifi_connected()) { WiFi.setAutoReconnect(false); WiFi.disconnect(); vTaskDelay(pdMS_TO_TICKS(150)); }
  int n = -1;
  for (int attempt = 0; attempt < 3 && n <= 0; attempt++) {
    n = WiFi.scanNetworks(false, true);
    if (n <= 0) { WiFi.scanDelete(); vTaskDelay(pdMS_TO_TICKS(400)); }
  }
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (s.isEmpty()) continue;
    bool dup = false;
    for (auto &o : out) if (o.ssid == s) { dup = true; if (WiFi.RSSI(i) > o.rssi) o.rssi = WiFi.RSSI(i); }
    if (!dup) out.push_back({s, WiFi.RSSI(i), WiFi.encryptionType(i) != WIFI_AUTH_OPEN});
  }
  WiFi.scanDelete();
  std::sort(out.begin(), out.end(), [](const ScanItem &a, const ScanItem &b) { return a.rssi > b.rssi; });
  Serial.printf("WiFi: scan found %d networks\n", (int)out.size());
  return (int)out.size();
}

// Why the last join failed, as the Muse apps word it (protocols/README.md, wifi_failed reasons).
static const char *join_failure_reason(wl_status_t st) {
  switch (s_last_reason) {
    case WIFI_REASON_NO_AP_FOUND: return "not_found";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_AUTH_EXPIRE: return "wrong_password";
  }
  if (st == WL_NO_SSID_AVAIL) return "not_found";
  if (st == WL_CONNECT_FAILED) return "wrong_password";
  return "timeout";
}

bool wifi_join_sync(const String &ssid, const String &pass, uint32_t timeout_ms, String &reason) {
  wifi_setup_hold(true);
  wait_manager_idle();
  Serial.printf("WiFi: setup joining '%s'\n", ssid.c_str());
  station_disconnect_and_wait();
  s_last_reason = 0;  // after the disconnect, so its own "left" event isn't taken for the join's failure
  if (WiFi.begin(ssid.c_str(), pass.c_str()) == WL_CONNECT_FAILED) Serial.println("WiFi: setup join refused by the driver");
  uint32_t t0 = millis();
  wl_status_t st = WL_IDLE_STATUS;
  while (millis() - t0 < timeout_ms) {
    st = WiFi.status();
    if (st == WL_CONNECTED) break;
    if (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL) { vTaskDelay(pdMS_TO_TICKS(1500)); st = WiFi.status(); if (st != WL_CONNECTED) break; }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  if (st != WL_CONNECTED) {
    reason = join_failure_reason(st);
    Serial.printf("WiFi: setup join of '%s' failed (%s, driver reason %u)\n", ssid.c_str(), reason.c_str(), s_last_reason);
    WiFi.disconnect();
    return false;
  }
  wifi_creds_add(ssid, pass);
  s_pref_ssid = "";
  WiFi.setAutoReconnect(true);
  Serial.printf("WiFi: setup joined '%s' (%s)\n", ssid.c_str(), WiFi.localIP().toString().c_str());
  return true;
}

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
