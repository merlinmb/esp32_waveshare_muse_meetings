#include <Arduino.h>
#include <WiFi.h>
#include <esp_system.h>
#include <esp_sntp.h>
#include <esp_heap_caps.h>
#include <mbedtls/platform.h>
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

static volatile bool s_ntp_synced = false;

// Keeps the clock right: NTP (UK timezone) whenever Wi-Fi is up, mirrored into the RTC (as UTC)
// so the time survives reboots and is available offline.
static void time_task(void *) {
  bool started = false;
  for (;;) {
    if (wifi_wait_ready(10000)) {
      if (!started) {
        started = true;
        sntp_set_time_sync_notification_cb([](struct timeval *) { s_ntp_synced = true; });
        configTzTime(TZ_UK, "pool.ntp.org", "time.google.com");
      }
      if (s_ntp_synced) {
        s_ntp_synced = false;
        rtc_store_system_time();
        Serial.println("[time] NTP synced, RTC updated");
      }
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// The prebuilt mbedTLS allocates every TLS buffer (~40 KB per connection) from internal RAM, which
// runs out while Wi-Fi and BLE are both up (BLE pairing -> token check). Put it in PSRAM instead,
// falling back to internal RAM if PSRAM is ever exhausted.
static void *tls_calloc(size_t n, size_t size) {
  void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM);
  return p ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_BOOT, INPUT_PULLUP);
  delay(200);
  static const char *reasons[] = {"unknown", "power-on", "external pin", "software restart", "crash (panic)",
                                   "interrupt watchdog", "task watchdog", "other watchdog", "deep sleep wake",
                                   "brownout", "SDIO"};
  int rr = static_cast<int>(esp_reset_reason());
  Serial.printf("Reset reason: %d (%s)\n", rr, rr >= 0 && rr <= 10 ? reasons[rr] : "?");
  Serial.printf("MuseBuddy boot. PSRAM free: %u\n", ESP.getFreePsram());
  mbedtls_platform_set_calloc_free(tls_calloc, heap_caps_free);

  Serial.println("[boot] Loading settings");
  settings_load();
  Serial.println("[boot] Initializing display and LVGL");
  if (!display_touch_begin()) {
    Serial.println("[boot] Display/LVGL initialization failed; stopping startup");
    Serial.flush();
    for (;;) delay(1000);
  }

  Serial.println("[boot] Initializing power, storage, and audio");
  power_begin();
  setenv("TZ", TZ_UK, 1);
  tzset();
  Serial.printf("[boot] RTC -> system clock: %s\n", rtc_load_system_time() ? rtc_iso().c_str() : "RTC not set");
  sd_begin();
  if (!audio_begin()) Serial.println("Audio init failed");

  Serial.println("[boot] Building UI");
  ui_begin();

  // Core 1: UI, touch, IMU/power. Core 0: audio, SD, network (created by each module's begin()).
  xTaskCreatePinnedToCore(lvgl_task, "lvgl", 12288, nullptr, 5, nullptr, CORE_UI);
  xTaskCreatePinnedToCore(power_task, "power", 4096, nullptr, 2, nullptr, CORE_UI);

  wifi_begin();
  muse_begin();
  meetings_begin();
  web_portal_begin();
  xTaskCreatePinnedToCore(time_task, "time", 4096, nullptr, 1, nullptr, CORE_NET);
  Serial.println("[boot] Startup complete");
}

void loop() { vTaskDelay(pdMS_TO_TICKS(1000)); }
