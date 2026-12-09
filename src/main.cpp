#include <Arduino.h>
#include <WiFi.h>
#include "board_config.h"
#include "settings.h"
#include "hw/display_touch.h"
#include "hw/power_imu.h"
#include "hw/audio_codec.h"
#include "hw/sd_storage.h"
#include "net/wifi_manager.h"
#include "net/muse_unchained.h"
#include "net/meetings_sync.h"
#include "net/web_portal.h"
#include "ui/ui_manager.h"

// Sets the PCF85063 RTC from NTP once Wi-Fi is up (only when the RTC lost power / is unset).
static void time_task(void *) {
  for (;;) {
    struct tm t;
    bool rtcOk = rtc_get(t) && t.tm_year >= 124;
    if (!rtcOk && wifi_wait_ready(10000)) {
      configTime(0, 0, "pool.ntp.org", "time.google.com");
      struct tm now;
      if (getLocalTime(&now, 10000)) rtc_set(now);
    }
    vTaskDelay(pdMS_TO_TICKS(rtcOk ? 3600 * 1000 : 30 * 1000));
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_BOOT, INPUT_PULLUP);
  delay(200);
  Serial.printf("MuseBuddy boot. PSRAM free: %u\n", ESP.getFreePsram());

  settings_load();
  if (!display_touch_begin()) { Serial.println("Display init failed"); }
  power_begin();
  sd_begin();
  if (!audio_begin()) Serial.println("Audio init failed");

  ui_begin();

  // Core 1: UI, touch, IMU/power. Core 0: audio, SD, network (created by each module's begin()).
  xTaskCreatePinnedToCore(lvgl_task, "lvgl", 12288, nullptr, 5, nullptr, CORE_UI);
  xTaskCreatePinnedToCore(power_task, "power", 4096, nullptr, 2, nullptr, CORE_UI);

  wifi_begin();
  muse_begin();
  meetings_begin();
  web_portal_begin();
  xTaskCreatePinnedToCore(time_task, "time", 4096, nullptr, 1, nullptr, CORE_NET);
}

void loop() { vTaskDelay(pdMS_TO_TICKS(1000)); }
