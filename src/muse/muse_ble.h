#pragma once
#include <Arduino.h>

// BLE setup ("pairing") peripheral for the Muse app. Off by default: the radio is only started
// while a setup window is open (auto-opened by the Muse task when the device is unpaired).

enum class MusePairPhase : uint8_t { Closed, Advertising, Connected, Pairing, Done, Failed };

void muse_pair_start(uint32_t window_ms = 600000);
void muse_pair_stop();
bool muse_pair_open();                          // a setup window is open
bool muse_pair_active();                        // pairing was asked for and its task still runs (waiting, open or closing)
bool muse_pair_confirm_pending();               // the app asked for a press: show the Confirm prompt
void muse_pair_confirm(bool accept);            // the user's answer on the device (true = pair)
MusePairPhase muse_pair_phase();
String muse_pair_ble_name();                    // MuseGadget-XXXXXX, what to pick in the Muse app
uint32_t muse_pair_seconds_left();

// The BLE stack has one user at a time: pairing, or a Find My beacon burst (NimBLE init/deinit are not shared).
bool ble_radio_take(uint32_t wait_ms);
void ble_radio_give();
bool ble_ram_ok();  // enough internal RAM to start the BT controller (whose init aborts the firmware otherwise)
