#include <Arduino.h>
#include <WiFi.h>
#include <esp_system.h>
#include <esp_sntp.h>
#include <esp_heap_caps.h>
#include <esp_heap_caps_init.h>
#include <mbedtls/platform.h>
#include "board_config.h"
#include "settings.h"
#include "hw/display_touch.h"
#include "hw/power_imu.h"
#include "hw/audio_codec.h"
#include "hw/sd_storage.h"
#include "hw/flash_safe.h"
#include "hw/findmy_beacon.h"
#include "net/wifi_manager.h"
#include "net/muse_unchained.h"
#include "net/meetings_sync.h"
#include "net/web_portal.h"
#include "stt/oido_stt.h"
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

// Internal RAM held back from plain malloc() (as the Muse SDK does, CONFIG_HOMEHUB_DMA_RESERVE_KB): its
// caps leave out MALLOC_CAP_DEFAULT, so only DMA / internal-only requests reach it. Hardware AES needs a
// DMA-capable internal bounce buffer for every TLS record and Noise frame, because their buffers are in
// PSRAM; without a reserve, small mallocs fill internal RAM and uploads die with
// "esp-aes: Failed to allocate memory". Must run before Wi-Fi and the UI start allocating.
#define DMA_RESERVE_KB 32
static void reserve_dma_pool() {
  static const uint32_t caps[] = {0, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL, MALLOC_CAP_8BIT | MALLOC_CAP_32BIT};
  const uint32_t src = MALLOC_CAP_DEFAULT | MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL;
  const size_t min_piece = 1024;  // smaller pieces may not make a working heap
  size_t left = DMA_RESERVE_KB * 1024;
  while (left >= min_piece) {
    size_t n = min(heap_caps_get_largest_free_block(src), left);
    void *p = n >= min_piece ? heap_caps_malloc(n, src) : nullptr;
    if (p && heap_caps_add_region_with_caps(caps, (intptr_t)p, (intptr_t)p + n - 1) != ESP_OK) {
      heap_caps_free(p);
      p = nullptr;
    }
    if (!p) break;
    left -= n;
  }
  if (left >= min_piece) Serial.printf("[boot] DMA reserve: %u bytes not reserved\n", (unsigned)left);
}

void setup() {
  Serial.begin(115200);
  reserve_dma_pool();
  flash_safe_begin();  // before the tasks that run on PSRAM stacks (muse, sync, web)
  pinMode(PIN_BOOT, INPUT_PULLUP);
  delay(200);
  static const char *reasons[] = {"unknown", "power-on", "external pin", "software restart", "crash (panic)",
                                   "interrupt watchdog", "task watchdog", "other watchdog", "deep sleep wake",
                                   "brownout", "SDIO"};
  int rr = static_cast<int>(esp_reset_reason());
  Serial.printf("Reset reason: %d (%s)\n", rr, rr >= 0 && rr <= 10 ? reasons[rr] : "?");
  Serial.printf("MuseBuddy boot. PSRAM free: %u, internal free: %u (largest %u), DMA reserve %u KB\n",
                ESP.getFreePsram(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), DMA_RESERVE_KB);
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
  findmy_apply();    // Find My beacon bursts, when enabled (keys from the SD card)
  oido_stt_begin();  // on-chip speech-to-text for Talk to Muse, when enabled (loads in its own task)
  xTaskCreatePinnedToCore(time_task, "time", 4096, nullptr, 1, nullptr, CORE_NET);
  Serial.println("[boot] Startup complete");
}

// loop() has no work: delete the Arduino loop task to give its 8 KB internal-RAM stack back.
void loop() { vTaskDelete(nullptr); }
