#pragma once
#include <Arduino.h>

// Find My beacon (Macless-Haystack / OpenHaystack): lets Apple's Find My network locate this device, like the
// ESP32 firmware of E:\Development\esp32_haystack. Advertisement keys come from generate_keys.py's PREFIX_keyfile
// copied to the SD card (one count byte, then 28-byte public keys; the private keys never reach the device).
// Like that firmware it sends short bursts, one a minute, awake or napping, and moves to the next key every
// 30 minutes; between bursts Bluetooth is off, so it holds no internal RAM and leaves Wi-Fi alone.

void findmy_apply();       // settings changed (and at boot): start, stop or reload the key file
String findmy_status();    // for the web portal
void findmy_nap_burst();   // from the nap loop, once a minute: one burst now (blocks while it runs)
void findmy_quiesce();     // before light sleep: wait for a running burst to end
