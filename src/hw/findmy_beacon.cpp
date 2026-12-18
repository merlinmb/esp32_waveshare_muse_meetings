#include "findmy_beacon.h"
#include <esp_bt.h>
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

// The beacon runs the Bluetooth controller alone, sized for one advertiser, and sends it the few HCI commands it
// needs: with NimBLE on top Bluetooth takes ~57 KB of internal RAM (measured while pairing), about all that is free
// with Wi-Fi up and speech-to-text loaded. Counted over the DMA reserve too, which the controller can use.
#define RAM_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define MIN_FREE (48 * 1024)   // the controller takes 28 KB (measured), the rest is for Wi-Fi during the burst
#define MIN_BLOCK (16 * 1024)

static SemaphoreHandle_t s_hci_done = xSemaphoreCreateBinary();
static volatile uint16_t s_hci_op;
static volatile uint8_t s_hci_status;

// Runs on the controller's task. Command Complete: 04 0e len packets opcode(2) status
static int hci_recv(uint8_t *d, uint16_t len) {
  if (len >= 7 && d[0] == 0x04 && d[1] == 0x0e && (d[4] | d[5] << 8) == s_hci_op) {
    s_hci_status = d[6];
    xSemaphoreGive(s_hci_done);
  }
  return 0;
}

static bool hci_cmd(uint16_t op, const uint8_t *params, uint8_t n) {
  uint8_t p[4 + 32] = {0x01, (uint8_t)op, (uint8_t)(op >> 8), n};
  if (n) memcpy(p + 4, params, n);
  for (int i = 0; i < 100 && !esp_vhci_host_check_send_available(); i++) vTaskDelay(1);
  if (!esp_vhci_host_check_send_available()) return false;
  xSemaphoreTake(s_hci_done, 0);  // drop a stale completion
  s_hci_op = op;
  esp_vhci_host_send_packet(p, 4 + n);
  return xSemaphoreTake(s_hci_done, pdMS_TO_TICKS(500)) == pdTRUE && s_hci_status == 0;
}

static bool controller_start() {
  esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  cfg.bluetooth_mode = ESP_BT_MODE_BLE;
  cfg.ble_max_act = 1;  // the smallest allowed values: one advertiser, no scanning
  cfg.ble_adv_dup_filt_max = 1;
  cfg.normal_adv_size = 10;
  cfg.mesh_adv_size = 10;
  static const esp_vhci_host_callback_t cb = {[]() {}, hci_recv};
  return esp_bt_controller_init(&cfg) == ESP_OK && esp_bt_controller_enable(ESP_BT_MODE_BLE) == ESP_OK &&
         esp_vhci_host_register_callback(&cb) == ESP_OK;
}

static void controller_stop() {  // each call only acts if the controller got that far
  esp_bt_controller_disable();
  esp_bt_controller_deinit();
}

// One burst: Bluetooth up, ~1 s of non-connectable Offline Finding advertisements from the key's address, down.
static void burst() {
  if (!ble_radio_take(0)) { set_status("Paused while Bluetooth pairing runs"); return; }
  const uint8_t *k = s_keys + (size_t)s_key * KEY_LEN;
  // Random static address = the key's first six bytes, top two bits set. HCI wants it least significant
  // byte first; the reference firmware's esp_bd_addr_t is most significant first.
  uint8_t addr[6];
  addr[5] = k[0] | 0xC0;
  for (int i = 1; i < 6; i++) addr[5 - i] = k[i];
  uint8_t adv[32] = {
      31,                      // data length, as LE Set Advertising Data takes it
      0x1e, 0xff, 0x4c, 0x00,  // length 30, manufacturer data, Apple
      0x12, 0x19, 0x00,        // Offline Finding, length 25, status
  };
  memcpy(&adv[8], &k[6], 22);  // the rest of the key
  adv[30] = k[0] >> 6;         // the key's two top bits, replaced by 0b11 in the address
  adv[31] = 0x00;              // hint
  static const uint8_t params[15] = {
      ADV_INTERVAL & 0xff, ADV_INTERVAL >> 8, ADV_INTERVAL & 0xff, ADV_INTERVAL >> 8,
      0x03, 0x01,              // non-connectable, from the random address
      0, 0, 0, 0, 0, 0, 0,     // no peer
      0x07, 0x00,              // all three advertising channels, no filter
  };

  wifi_ble_burst(true);  // waits for a Wi-Fi join in progress, so the check below sees the RAM that join took
  const size_t free_b = heap_caps_get_free_size(RAM_CAPS), block = heap_caps_get_largest_free_block(RAM_CAPS);
  if (free_b < MIN_FREE || block < MIN_BLOCK) {
    wifi_ble_burst(false);
    ble_radio_give();
    set_status("Burst skipped: not enough internal RAM for Bluetooth (" + String(free_b) + " free, largest block " +
               String(block) + "; retrying every minute)");
    return;
  }
  bool ok = controller_start();
  const size_t free_on = heap_caps_get_free_size(RAM_CAPS);
  static const uint8_t on = 1, off = 0;
  ok = ok && hci_cmd(0x0c03, nullptr, 0)           // Reset
       && hci_cmd(0x2005, addr, sizeof addr)       // LE Set Random Address
       && hci_cmd(0x2006, params, sizeof params)   // LE Set Advertising Parameters
       && hci_cmd(0x2008, adv, sizeof adv)         // LE Set Advertising Data
       && hci_cmd(0x200a, &on, 1);                 // LE Set Advertising Enable
  if (ok) {
    vTaskDelay(pdMS_TO_TICKS(BURST_MS));
    hci_cmd(0x200a, &off, 1);
  }
  controller_stop();
  wifi_ble_burst(false);
  ble_radio_give();

  if (!ok) { set_status("Bluetooth refused the advertisement"); return; }
  Serial.printf("[findmy] burst %u sent, key %u of %u, address %02x:%02x:%02x:%02x:%02x:%02x (internal RAM free %u, "
                "%u with Bluetooth on, %u after)\n", (unsigned)++s_bursts, s_key + 1, s_nkeys, addr[5], addr[4], addr[3],
                addr[2], addr[1], addr[0], (unsigned)free_b, (unsigned)free_on,
                (unsigned)heap_caps_get_free_size(RAM_CAPS));
  s_last_ok = millis();
  if (++s_uses >= BURSTS_PER_KEY) {
    s_uses = 0;
    s_key = (s_key + 1) % s_nkeys;
  }
  set_status("Advertising to Find My once a minute (" + String(s_nkeys) + " keys)");
}

// Internal-RAM stack: starting the controller reads PHY calibration from NVS, which a PSRAM stack cannot do.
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
