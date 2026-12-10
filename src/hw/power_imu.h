#pragma once
#include <Arduino.h>
#include <time.h>

bool power_begin();
int power_battery_pct();
bool power_charging();
bool power_usb_connected();          // USB power present (auto-nap is off while true)
void power_note_activity();          // resets nap timer
bool power_is_napping();
void power_set_recording(bool rec);  // blocks nap while true
void power_task(void *);             // Core 1: PMU IRQ, IMU gestures, nap state machine
void power_shutdown();

// Gestures (consume-on-read)
bool imu_take_shake();
bool imu_take_lift();

// RTC (PCF85063) holds UTC; the system clock + TZ rule give UK local time (GMT/BST).
bool rtc_get(struct tm &t);
void rtc_set(const struct tm &t);
bool rtc_load_system_time();         // boot: seed the system clock from the RTC (false if RTC invalid)
void rtc_store_system_time();        // after NTP: write the system clock (UTC) to the RTC
bool time_is_set();                  // system clock holds a plausible date
String rtc_stamp();                  // YYYYMMDD_HHMMSS local, or unsynced_NNNNN when the clock is unset
String rtc_iso();                    // YYYY-MM-DDTHH:MM:SS local, empty when the clock is unset
