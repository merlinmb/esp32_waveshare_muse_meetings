#pragma once
#include <Arduino.h>
#include <vector>

struct ScanItem { String ssid; int rssi; bool secure; };

void wifi_begin();                       // starts manager task (Core 0)
bool wifi_connected();
bool wifi_ap_mode();                     // true while the setup AP is up (no network could be joined)
String wifi_ap_ssid();
String wifi_ssid();                      // joined network name, empty when not connected
int wifi_rssi();                         // dBm, or -127
String wifi_ip();
bool wifi_wait_ready(uint32_t timeout_ms);   // block until connected (for network tasks)
void wifi_on_wake();                     // call after light-sleep wake: clean disconnect/connect cycle
void wifi_scan_start();                  // async
bool wifi_scan_done(std::vector<ScanItem> &out);
void wifi_join(const String &ssid, const String &pass);  // save to NVS + connect

// Used by BLE setup: the manager stops (re)connecting while held, so scans and joins have the radio to themselves.
void wifi_setup_hold(bool hold);
void wifi_setup_disconnect();
// A short BLE advertising burst (Find My beacon) is about to run / has ended: Wi-Fi stays connected, with modem
// sleep on meanwhile, as Wi-Fi + Bluetooth coexistence requires.
void wifi_ble_burst(bool on);  // hold the manager and leave the current network (BLE pairing start)
int wifi_scan_sync(std::vector<ScanItem> &out);          // blocking, with retries; sorted by signal
// Blocking join; saves the network on success. On failure `reason` is a Muse wifi_failed reason
// (not_found, wrong_password, timeout).
bool wifi_join_sync(const String &ssid, const String &pass, uint32_t timeout_ms, String &reason);
