#pragma once
#include <Arduino.h>
#include <time.h>

bool power_begin();
int power_battery_pct();
bool power_charging();
void power_note_activity();          // resets nap timer
bool power_is_napping();
void power_set_recording(bool rec);  // blocks nap while true
void power_task(void *);             // Core 1: PMU IRQ, IMU gestures, nap state machine
void power_shutdown();

// Gestures (consume-on-read)
bool imu_take_shake();
bool imu_take_lift();

// RTC (PCF85063)
bool rtc_get(struct tm &t);
void rtc_set(const struct tm &t);
String rtc_stamp();                  // YYYYMMDD_HHMMSS
String rtc_iso();                    // YYYY-MM-DDTHH:MM:SS
