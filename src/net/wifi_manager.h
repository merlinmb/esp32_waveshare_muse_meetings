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
