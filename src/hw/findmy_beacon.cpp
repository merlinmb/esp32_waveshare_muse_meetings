#include "findmy_beacon.h"
#include <NimBLEDevice.h>
#include <SD_MMC.h>
#include <esp_random.h>
#include <esp_heap_caps.h>
#include "board_config.h"
#include "settings.h"
#include "hw/sd_storage.h"
#include "hw/power_imu.h"
#include "muse/muse_ble.h"
#include "net/wifi_manager.h"

#define KEY_LEN 28
#define BURST_EVERY_MS 60000    // one burst a minute, as the Macless-Haystack ESP32 firmware (DELAY_IN_S)
#define BURST_MS 1000           // advertising time per burst
#define ADV_INTERVAL 160        // 100 ms in 0.625 ms units: about ten advertisements per burst
#define BURSTS_PER_KEY 30       // then the next key: one key per ~30 minutes (REUSE_CYCLES)
#define KEY_RETRY_MS 30000      // no SD card / no key file: look again this often

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_running = false;           // the beacon task exists
static volatile bool s_reload = false, s_nap_req = false;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_nap_done;

static uint8_t *s_keys;                  // PSRAM, s_nkeys * KEY_LEN
static uint16_t s_nkeys = 0, s_key = 0, s_uses = 0;
static uint32_t s_last_burst = 0, s_last_ok = 0, s_bursts = 0;

static SemaphoreHandle_t s_status_mx = xSemaphoreCreateMutex();
static String s_status = "Off";
static void set_status(const String &s) {
  xSemaphoreTake(s_status_mx, portMAX_DELAY);
  bool changed = s != s_status;
  s_status = s;
  xSemaphoreGive(s_status_mx);
  if (changed) Serial.printf("[findmy] %s\n", s.c_str());
}

static void free_keys() {
  heap_caps_free(s_keys);
  s_keys = nullptr;
  s_nkeys = 0;
}

static bool load_keys() {
  free_keys();
  const String &path = g_cfg.findmy_keys_path;
  if (!sd_ready()) { set_status("Waiting for the SD card"); return false; }
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) { set_status("No key file at " + path + " (copy PREFIX_keyfile from generate_keys.py there)"); return false; }
  uint8_t n = 0;
  size_t size = f.size();
  if (f.read(&n, 1) != 1 || n == 0 || size < 1 + (size_t)n * KEY_LEN) {
    f.close();
    set_status("Key file " + path + " is not a generate_keys.py keyfile");
    return false;
  }
  s_keys = (uint8_t *)heap_caps_malloc((size_t)n * KEY_LEN, MALLOC_CAP_SPIRAM);
  bool ok = s_keys && f.read(s_keys, (size_t)n * KEY_LEN) == (size_t)n * KEY_LEN;
  f.close();
  if (!ok) { free_keys(); set_status("Could not read " + path); return false; }
  s_nkeys = n;
  s_key = esp_random() % n;  // start anywhere, as the reference firmware does
  s_uses = 0;
  Serial.printf("[findmy] %u keys loaded from %s\n", (unsigned)n, path.c_str());
  return true;
}

// One burst: Bluetooth up, ~1 s of non-connectable Offline Finding advertisements from the key's address, down.
static void burst() {
  if (!ble_radio_take(0)) { set_status("Paused while Bluetooth pairing runs"); return; }
  if (!ble_ram_ok()) {
    ble_radio_give();
    set_status("Burst skipped: not enough internal RAM for Bluetooth (retrying every minute)");
    return;
  }
  const uint8_t *k = s_keys + (size_t)s_key * KEY_LEN;
  // Random static address = the key's first six bytes, top two bits set. NimBLE wants it least significant
  // byte first; the reference firmware's esp_bd_addr_t is most significant first.
  uint8_t addr[6];
  addr[5] = k[0] | 0xC0;
  for (int i = 1; i < 6; i++) addr[5 - i] = k[i];
  uint8_t adv[31] = {
      0x1e, 0xff, 0x4c, 0x00,  // length 30, manufacturer data, Apple
      0x12, 0x19, 0x00,        // Offline Finding, length 25, status
  };
  memcpy(&adv[7], &k[6], 22);  // the rest of the key
  adv[29] = k[0] >> 6;         // the key's two top bits, replaced by 0b11 in the address
  adv[30] = 0x00;              // hint

  wifi_ble_burst(true);
  NimBLEDevice::init("");
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);
  NimBLEDevice::setOwnAddrType(BLE_OWN_ADDR_RANDOM);
  bool ok = ble_hs_id_set_rnd(addr) == 0;
  if (ok) {
    NimBLEAdvertising *a = NimBLEDevice::getAdvertising();
    NimBLEAdvertisementData d;
    d.addData((char *)adv, sizeof adv);
    a->setAdvertisementType(BLE_GAP_CONN_MODE_NON);
    a->setScanResponse(false);
    a->setMinInterval(ADV_INTERVAL);
    a->setMaxInterval(ADV_INTERVAL);
    a->setAdvertisementData(d);
    ok = a->start();
    if (ok) {
      vTaskDelay(pdMS_TO_TICKS(BURST_MS));
      a->stop();
    }
  }
  NimBLEDevice::deinit(true);
  NimBLEDevice::setOwnAddrType(BLE_OWN_ADDR_PUBLIC);  // a static setting: pairing must not inherit it
  wifi_ble_burst(false);
  ble_radio_give();

  if (!ok) { set_status("Bluetooth refused the advertisement"); return; }
  if (s_bursts++ == 0)
    Serial.printf("[findmy] first burst sent, key %u of %u, address %02x:%02x:%02x:%02x:%02x:%02x\n", s_key + 1,
                  s_nkeys, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
  s_last_ok = millis();
  if (++s_uses >= BURSTS_PER_KEY) {
    s_uses = 0;
    s_key = (s_key + 1) % s_nkeys;
  }
  set_status("Advertising to Find My once a minute (" + String(s_nkeys) + " keys)");
}

// Internal-RAM stack: NimBLE's init reads PHY calibration from NVS, which a PSRAM stack cannot do.
static void beacon_task(void *) {
  uint32_t last_load = 0;
  bool first = true;
  for (;;) {
    bool nap = s_nap_req;
    s_nap_req = false;
    bool want;
    portENTER_CRITICAL(&s_mux);
    want = g_cfg.findmy_enabled;
    if (!want) s_running = false;
    portEXIT_CRITICAL(&s_mux);
    if (!want) {
      free_keys();
      set_status("Off");
      if (nap) xSemaphoreGive(s_nap_done);
      vTaskDelete(nullptr);
    }
    bool may_load = nap || !power_is_napping();
    if (may_load && (s_reload || (!s_keys && (first || millis() - last_load >= KEY_RETRY_MS)))) {
      s_reload = false;
      first = false;
      last_load = millis();
      load_keys();
    }
    // Awake: every minute. Napping: only when the nap loop asks, so a burst never straddles a light sleep.
    if (s_keys && (nap || (!power_is_napping() && (!s_last_burst || millis() - s_last_burst >= BURST_EVERY_MS)))) {
      s_last_burst = millis();
      burst();
    }
    if (nap) xSemaphoreGive(s_nap_done);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
  }
}

void findmy_apply() {
  if (!s_nap_done) s_nap_done = xSemaphoreCreateBinary();
  bool start = false;
  portENTER_CRITICAL(&s_mux);
  s_reload = true;
  if (g_cfg.findmy_enabled && !s_running) s_running = start = true;
  portEXIT_CRITICAL(&s_mux);
  if (start) {
    s_last_burst = 0;
    if (xTaskCreatePinnedToCore(beacon_task, "findmy", 6144, nullptr, 1, &s_task, CORE_NET) != pdPASS) {
      s_running = false;
      set_status("Could not start: out of memory");
    }
  } else if (s_running && s_task) {
    xTaskNotifyGive(s_task);
  }
}

String findmy_status() {
  xSemaphoreTake(s_status_mx, portMAX_DELAY);
  String s = s_status;
  xSemaphoreGive(s_status_mx);
  if (s_last_ok && g_cfg.findmy_enabled) s += ", last burst " + String((millis() - s_last_ok) / 1000) + " s ago";
  return s;
}

void findmy_nap_burst() {
  if (!g_cfg.findmy_enabled || !s_running || !s_task) return;
  xSemaphoreTake(s_nap_done, 0);  // drop a stale completion
  s_nap_req = true;
  xTaskNotifyGive(s_task);
  xSemaphoreTake(s_nap_done, pdMS_TO_TICKS(15000));  // Wi-Fi may hold the burst up to ~10 s (manager pass)
}

void findmy_quiesce() {
  if (ble_radio_take(3000)) ble_radio_give();
}
