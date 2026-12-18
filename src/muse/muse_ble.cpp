#include "muse_ble.h"
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include "muse_api.h"
#include "muse_pairing.h"
#include "muse_store.h"
#include "net/muse_unchained.h"
#include "hw/power_imu.h"
#include "net/wifi_manager.h"
#include "board_config.h"
#include "settings.h"
#include "stt/oido_stt.h"
#include "hw/flash_safe.h"
#include <esp_heap_caps.h>

// GATT layout and framing from the muse-gadget-sdk (esp32/main/ble_server.c)
#define SERVICE_UUID "7fdd3d1c-38ea-46cf-8b46-314ecf5f240c"
#define RX_UUID "4d593029-28a2-4a6e-a1f0-3c2d5e8f9b01"
#define TX_UUID "d75dc4ca-7b2b-4e9c-8f0a-1d2e3f4a5b6c"

#define CHUNK_MAGIC 0xFE
#define MAX_PACKET_BYTES 160
#define MAX_MESSAGE_BYTES 8192
#define CHUNK_STAGGER_MS 50

static MusePairingSession s_pair;
static NimBLEServer *s_server = nullptr;
static NimBLECharacteristic *s_tx = nullptr;
static QueueHandle_t s_rxq = nullptr;
static bool s_task_alive = false;                 // the pair task runs only while a setup window is open
static portMUX_TYPE s_task_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_open = false, s_radio_on = false, s_want_start = false, s_want_stop = false;
static volatile MusePairPhase s_phase = MusePairPhase::Closed;
static volatile uint32_t s_window_end = 0, s_start_window_ms = 0, s_disconnect_at = 0;
static volatile uint16_t s_conn = 0xFFFF, s_mtu = 23;
static volatile bool s_connected = false, s_plaintext_blocked = false, s_provisioning = false;
static volatile bool s_reset_requested = false;
static volatile bool s_confirm_wait = false;      // the on-device Confirm prompt should be showing
static volatile uint8_t s_confirm_action = 0;     // 1 = confirmed on the device, 2 = dismissed

// One ATT write: up to the MTU, which the app negotiates (the SDK's rx_access takes any length up to the 512 B ATT limit).
struct RxPacket { uint16_t len; uint8_t data[512]; };

// ---- chunked framing (0xFE, index, total, payload) ---------------------------------------------

struct Assembler {
  Bytes buf;
  int total = 0, next = 0;
  void reset() { buf.clear(); total = next = 0; }
  // returns true with out set once a message is complete (or the packet was an unchunked message)
  bool feed(const uint8_t *p, size_t n, Bytes &out) {
    if (n < 3 || p[0] != CHUNK_MAGIC) { out.assign(p, p + n); return true; }
    int index = p[1], tot = p[2];
    if (tot == 0) { reset(); return false; }
    if (index == 0 || tot != total) { reset(); total = tot; }
    if (index != next || index >= total) { reset(); return false; }
    if (buf.size() + (n - 3) > MAX_MESSAGE_BYTES) { reset(); return false; }
    buf.insert(buf.end(), p + 3, p + n);
    next = index + 1;
    if (next < total) return false;
    out = buf;
    reset();
    return true;
  }
};
static Assembler s_asm;

static bool notify_packet(const uint8_t *p, size_t n) {
  if (!s_tx || !s_connected || s_tx->getSubscribedCount() == 0) return false;
  s_tx->notify(p, n);
  return true;
}

static void send_raw(const String &text) { notify_packet((const uint8_t *)text.c_str(), text.length()); }

static void send_framed(const String &text) {
  // The app may write its first command a moment before it enables notifications: wait for the subscription
  // instead of dropping the answer (the app would just ask again and never get one).
  for (int i = 0; i < 60 && s_connected && s_tx && s_tx->getSubscribedCount() == 0; i++) vTaskDelay(pdMS_TO_TICKS(50));
  uint16_t mtu = s_mtu;
  if (s_server && s_connected) {
    uint16_t peer = s_server->getPeerMTU(s_conn);
    if (peer >= 23) mtu = peer;
  }
  size_t notify_max = mtu > 3 ? mtu - 3 : 20;
  if (notify_max > MAX_PACKET_BYTES) notify_max = MAX_PACKET_BYTES;
  size_t usable = notify_max - 3;
  size_t total = (text.length() + usable - 1) / usable;
  if (total == 0) total = 1;
  if (total > 255) return;
  size_t delivered = 0;
  for (size_t i = 0; i < total; i++) {
    if (i) vTaskDelay(pdMS_TO_TICKS(CHUNK_STAGGER_MS));
    size_t off = i * usable, n = min(usable, text.length() - off);
    uint8_t pkt[MAX_PACKET_BYTES + 3];
    pkt[0] = CHUNK_MAGIC; pkt[1] = (uint8_t)i; pkt[2] = (uint8_t)total;
    memcpy(pkt + 3, text.c_str() + off, n);
    if (notify_packet(pkt, n + 3)) delivered++;
  }
  Serial.printf("[pair] TX %u bytes in %u packets (mtu %u, %u sent, subscribed %u)\n", (unsigned)text.length(),
                (unsigned)total, mtu, (unsigned)delivered, s_tx ? (unsigned)s_tx->getSubscribedCount() : 0u);
}

static bool plaintext_status(const String &s) {
  return s == "error_encryption_required" || s == "error_pairing_invalid_hello" ||
         s == "error_pairing_unavailable" || s == "error_pairing_decrypt";
}

static void send_status(const char *status, uint32_t generation = 0, const char *reason = nullptr) {
  String env;
  if (s_pair.encryptStatus(status, generation, env, reason)) {
    send_framed(env);
    Serial.printf("[pair] TX status: %s%s%s\n", status, reason ? " / " : "", reason ? reason : "");
    return;
  }
  if (generation || s_plaintext_blocked || !plaintext_status(status)) return;
  send_raw(status);
}

static void send_json(JsonDocument &d) { String s; serializeJson(d, s); send_framed(s); }

static void send_encrypted_json(JsonDocument &d, uint32_t generation = 0) {
  String s, env;
  serializeJson(d, s);
  if (s_pair.encryptJson(s, generation, env)) send_framed(env);
}

static void request_disconnect(uint32_t delay_ms) { s_disconnect_at = millis() + delay_ms; }

// ---- setup commands --------------------------------------------------------------------------

static void send_device_info() {
  const MuseIdentity &id = muse_identity();
  // Same fields, in the same spirit, as the SDK's ESP32 firmware (esp32/main/app.c on_get_device_info,
  // link_pairing_add_device_info). "wifi" is absent: this device needs Wi-Fi, which is the default.
  JsonDocument d;
  d["type"] = "device_info";
  d["node_id"] = id.node_id();
  d["version"] = MUSE_FW_VERSION;
  d["device_id"] = id.device_id();
  d["mac"] = id.mac;
  d["model"] = "hatch_link";
  d["pairing_protocol"] = PAIRING_VERSION;
  d["pairing_auth"] = "none";
  d["pairing_auth_epoch"] = 0;
  d["pairing_policy"] = "confirm_press";
  d["firmware_version"] = MUSE_FW_VERSION;
  JsonArray kinds = d["wifi_auth"].to<JsonArray>();
  kinds.add("open");
  kinds.add("psk");
  kinds.add("sae");
  // getSketchMD5() reads the whole app image from flash: not from this task's PSRAM stack. Computed once.
  static String build_sha;
  if (build_sha.isEmpty()) flash_safe([] { build_sha = ESP.getSketchMD5().substring(0, 16); });
  d["build_sha"] = build_sha;
  send_json(d);
}

static std::vector<ScanItem> s_scan_cache;

static void handle_wifi_scan() {
  std::vector<ScanItem> items;
  int n = wifi_scan_sync(items);  // owns the radio while it scans; retried, as a scan fails mid-connect
  if (n > 0) s_scan_cache = items;
  else items = s_scan_cache;      // last good result rather than an empty list ("network not found")

  JsonDocument d;
  d["type"] = "wifi_scan_result";
  JsonArray nets = d["networks"].to<JsonArray>();
  String current = wifi_connected() ? wifi_ssid() : String();
  if (current.length()) {
    // Already online: offer the current connection first, marked open so the app skips the password.
    JsonObject o = nets.add<JsonObject>();
    o["ssid"] = current;
    o["rssi"] = -40;
    o["secure"] = false;
  }
  int count = 0;
  for (auto &it : items) {
    if (it.ssid == current || count >= 15) continue;
    JsonObject o = nets.add<JsonObject>();
    o["ssid"] = it.ssid;
    o["rssi"] = it.rssi;
    o["secure"] = it.secure;
    count++;
  }
  Serial.printf("[pair] wifi_scan: %d networks listed\n", (int)nets.size());
  send_encrypted_json(d);
}

static String text_of(JsonObjectConst c, const char *k) { return String(c[k].is<const char *>() ? c[k].as<const char *>() : ""); }

static void run_provision(const MusePairing &creds, const String &ssid, const String &pass, uint32_t generation) {
  send_status("wifi_connecting", generation);
  // Join the network the app sent unless the device is already on it ("use current connection").
  bool on_it = wifi_connected() && (ssid.isEmpty() || ssid == wifi_ssid());
  if (!on_it) {
    String reason;
    if (ssid.isEmpty()) reason = "not_found";
    if (ssid.isEmpty() || !wifi_join_sync(ssid, pass, 25000, reason)) {
      s_pair.extendProvisioning(generation);  // stay in provisioning so the app can try another network
      send_status("wifi_failed", generation, reason.c_str());
      return;
    }
  }
  if (!wifi_connected()) {
    s_pair.extendProvisioning(generation);
    send_status("wifi_failed", generation, "timeout");
    return;
  }
  send_status("wifi_connected", generation);

  // Checking the device token needs TLS, and TLS needs a valid date (NTP starts once Wi-Fi has an address).
  for (int i = 0; i < 200 && !time_is_set(); i++) vTaskDelay(pdMS_TO_TICKS(100));
  Serial.printf("[pair] clock %s, checking the device token\n", time_is_set() ? "set" : "NOT set");
  std::vector<MuseVm> vms;
  int code = muse_fetch_vms(creds.access_token, muse_api_root(creds.api_url_v2), vms);
  if (vms.empty()) {
    Serial.printf("[pair] device token check failed (HTTP %d)\n", code);
    if (code == 0) {
      // Joined, but Muse can't be reached over this network (no internet, TLS/clock problem): try again or another network
      s_pair.extendProvisioning(generation);
      send_status("wifi_failed", generation, "muse_unreachable");
    } else {
      send_status("auth_failed", generation);
      request_disconnect(500);
    }
    return;
  }
  if (!s_pair.provisioningValid(generation) || !muse_pairing_save(creds)) {
    send_status("error_storage", generation);
    request_disconnect(500);
    return;
  }
  send_status("auth_ok", generation);
  Serial.println("[pair] setup complete");
  s_phase = MusePairPhase::Done;
  muse_notify_pairing_changed();
  s_want_stop = true;
}

static void handle_provision(JsonObjectConst c) {
  if (!c["ssid"].is<const char *>() || !c["password"].is<const char *>() || text_of(c, "access_token").isEmpty() ||
      text_of(c, "refresh_token").isEmpty() || text_of(c, "token_type") != "device") {
    send_status("error_missing_credentials");
    return;
  }
  if (!muse_api_allowed(text_of(c, "api_url")) || !muse_api_allowed(text_of(c, "api_url_v2")) ||
      !muse_noise_host_allowed(text_of(c, "noise_host"))) {
    Serial.println("[pair] setup named a server this firmware does not allow");
    send_status("error_invalid_host");
    return;
  }
  uint32_t generation = 0;
  const char *refusal = nullptr;
  if (s_provisioning) refusal = "error_operation_in_progress";
  else {
    generation = s_pair.markProvisioning();
    if (!generation) refusal = "error_pairing_confirm_required";
    else s_provisioning = true;
  }
  if (refusal) { send_status(refusal); return; }

  MusePairing creds;
  creds.access_token = text_of(c, "access_token");
  creds.refresh_token = text_of(c, "refresh_token");
  creds.username = text_of(c, "username");
  String api = text_of(c, "api_url"), api2 = text_of(c, "api_url_v2");
  creds.api_url = api.startsWith("https://") ? api : "";
  creds.api_url_v2 = api2.startsWith("https://") ? api2 : "";
  creds.noise_host = text_of(c, "noise_host");
  String pvm = text_of(c, "preferred_vm_id");
  bool pvm_ok = pvm.length() > 0 && pvm.length() <= 64;
  for (size_t i = 0; pvm_ok && i < pvm.length(); i++) pvm_ok = pvm[i] > ' ' && pvm[i] <= '~';
  creds.preferred_vm_id = pvm_ok ? pvm : "";
  creds.node_id = muse_identity().node_id();
  creds.sdk_token_hint = muse_sdk_token_hint(muse_sdk_token());
  creds.saved_at = time_is_set() ? (uint32_t)time(nullptr) : 0;

  s_phase = MusePairPhase::Pairing;
  run_provision(creds, text_of(c, "ssid"), text_of(c, "password"), generation);
  s_provisioning = false;
  if (s_phase == MusePairPhase::Pairing) s_phase = MusePairPhase::Connected;
}

static void handle_message(const Bytes &raw, bool decrypted);

static void handle_hello(JsonObjectConst c) {
  bool had_session = s_pair.state() != MusePairingSession::IDLE;
  String ready, err;
  if (!s_pair.handleHello(c, ready, err)) {
    // As the SDK: a hello that fails with a session up is answered in plaintext whatever came before, and the link drops.
    Serial.printf("[pair] pairing_client_hello refused: %s\n", err.c_str());
    send_raw(err);
    if (had_session) request_disconnect(300);
    return;
  }
  s_plaintext_blocked = true;
  send_framed(ready);
}

static void handle_record(JsonObjectConst env) {
  String plain, err;
  if (!s_pair.decrypt(env, plain, err)) {
    send_status(err.c_str());
    request_disconnect(300);
    return;
  }
  Bytes b(plain.begin(), plain.end());
  handle_message(b, true);
}

static bool sensitive(const String &a) {
  return a == "provision" || a == "provision_v2" || a == "wifi_scan" || a == "ota" || a == "device.ota" ||
         a == "unpair" || a == "set_wifi" || a == "set_auth";
}

static void handle_message(const Bytes &raw, bool decrypted) {
  JsonDocument doc;
  if (deserializeJson(doc, raw.data(), raw.size()) || !doc.is<JsonObject>()) {
    Serial.printf("[pair] RX invalid JSON (%u bytes)\n", (unsigned)raw.size());
    send_status("error_invalid_command");
    return;
  }
  JsonObjectConst c = doc.as<JsonObjectConst>();
  String action = text_of(c, "action");
  Serial.printf("[pair] RX action: %s%s\n", action.length() ? action.c_str() : "?", decrypted ? " (encrypted)" : "");

  if (!decrypted && action == "pairing_client_hello") handle_hello(c);
  else if (!decrypted && action == "pairing_encrypted") handle_record(c);
  else if (!decrypted && s_plaintext_blocked) Serial.println("[pair] plaintext command suppressed after pairing ready");
  else if (!decrypted && sensitive(action)) send_status("error_encryption_required");
  else if (decrypted && action == "pairing_client_finished") {
    uint32_t g = s_pair.handleClientFinished(c);
    if (!g) { send_status("error_pairing_decrypt"); request_disconnect(300); return; }
    // Like the SDK's ESP32 firmware: tell the app a press is needed, then arm the on-device prompt.
    send_status("confirm_required", g);
    if (s_pair.armConfirmation(g)) {
      s_confirm_wait = true;
      Serial.println("[pair] waiting for the on-device confirmation");
    }
  } else if (decrypted && sensitive(action) && !s_pair.confirmed()) send_status("error_pairing_confirm_required");
  else if (decrypted && action == "wifi_scan") handle_wifi_scan();
  else if (decrypted && action == "provision_v2") handle_provision(c);
  else if (decrypted) send_status("error_unknown_action");
  else if (action == "get_device_info") send_device_info();
  else send_status("error_unknown_action");
}

// ---- BLE plumbing ----------------------------------------------------------------------------

class SrvCb : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *, ble_gap_conn_desc *d) override {
    s_conn = d->conn_handle;
    s_connected = true;
    if (s_phase == MusePairPhase::Advertising) s_phase = MusePairPhase::Connected;
    Serial.println("[pair] BLE client connected");
  }
  void onDisconnect(NimBLEServer *) override {
    s_connected = false;
    s_conn = 0xFFFF;
    s_mtu = 23;
    s_reset_requested = true;  // worker clears the assembler / plaintext flag
    s_pair.reset();            // and the session is invalidated at once, so an in-flight provisioning can't commit
    if (s_phase == MusePairPhase::Connected || s_phase == MusePairPhase::Pairing) s_phase = MusePairPhase::Advertising;
    Serial.println("[pair] BLE client disconnected");
  }
  void onMTUChange(uint16_t mtu, ble_gap_conn_desc *) override {
    s_mtu = mtu;
    Serial.printf("[pair] ATT MTU %u\n", mtu);
  }
};

class TxCb : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic *, ble_gap_conn_desc *, uint16_t sub) override {
    Serial.printf("[pair] TX subscription: %u\n", sub);
  }
};

class RxCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *c) override {
    std::string v = c->getValue();
    if (v.empty() || v.size() > sizeof(RxPacket::data)) return;
    static RxPacket p;  // runs on the single BLE host task
    p.len = (uint16_t)v.size();
    memcpy(p.data, v.data(), v.size());
    if (xQueueSend(s_rxq, &p, 0) != pdTRUE) Serial.println("[pair] RX queue full: write dropped");
  }
};

static SrvCb s_srv_cb;
static RxCb s_rx_cb;
static TxCb s_tx_cb;

// Counted over all internal RAM Bluetooth can allocate from: the controller asks for INTERNAL|DMA and the NimBLE
// host for INTERNAL|8BIT, so both reach the DMA reserve as well as the plain-malloc heap.
#define BLE_RAM_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define BLE_JOB_STACK 8192
static size_t s_free_before_ble = 0;  // logged against the free RAM once advertising runs

// Arduino-ESP32 3.x hands the BLE controller's static RAM to the heap at boot unless a library reports BLE in
// use, and NimBLE-Arduino 1.4 does not: the controller then zeroes whatever was allocated there (the I2C bus,
// crashing the touch task) when it starts. Keep that RAM (under 1 KB on the S3) for the controller.
extern "C" bool bleInUse(void) { return true; }

// NimBLE init needs an internal stack (it reads the stored bonds from NVS) and more of it than flash_safe()'s
// shared 6 KB: the pair task's own stack is in PSRAM, so it runs on a short-lived helper task.
struct BleJob { const char *name; TaskHandle_t waiter; };
static void ble_job_task(void *arg) {
  BleJob *j = (BleJob *)arg;
  NimBLEDevice::init(j->name);
  Serial.printf("[pair] Bluetooth start used %u of %u stack bytes\n",
                (unsigned)(BLE_JOB_STACK - uxTaskGetStackHighWaterMark(nullptr)), (unsigned)BLE_JOB_STACK);
  xTaskNotifyGive(j->waiter);
  vTaskDelete(nullptr);
}
static bool ble_start(const char *name) {
  BleJob j{name, xTaskGetCurrentTaskHandle()};
  if (xTaskCreatePinnedToCore(ble_job_task, "ble_job", BLE_JOB_STACK, &j, 2, nullptr, CORE_NET) != pdPASS) {
    Serial.println("[pair] no internal RAM for the Bluetooth start task");
    return false;
  }
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  return true;
}

static void radio_start() {
  // Pairing owns the radio: hold background Wi-Fi retries and leave the current network, so the join
  // of the network the app sends always starts from a clean, disconnected station.
  wifi_setup_disconnect();
  const MuseIdentity &id = muse_identity();
  s_pair.configure(id.node_id(), id.device_id(), id.mac, MUSE_FW_VERSION, muse_sdk_token());
  s_pair.reset();
  s_asm.reset();
  s_plaintext_blocked = false;
  const std::string name = id.ble_name().c_str();
  if (!ble_start(name.c_str())) {
    wifi_setup_hold(false);
    s_open = false;
    s_phase = MusePairPhase::Failed;
    return;
  }
  NimBLEDevice::setMTU(256);  // CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU of the SDK's Muse boards
  s_server = NimBLEDevice::createServer();
  s_server->setCallbacks(&s_srv_cb, false);  // static object: the server must not delete it on deinit
  NimBLEService *svc = s_server->createService(SERVICE_UUID);
  NimBLECharacteristic *rx = svc->createCharacteristic(RX_UUID, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  rx->setCallbacks(&s_rx_cb);
  s_tx = svc->createCharacteristic(TX_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  s_tx->setCallbacks(&s_tx_cb);
  svc->start();

  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  NimBLEAdvertisementData ad, sr;
  ad.setFlags(BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP);
  ad.setCompleteServices(NimBLEUUID(SERVICE_UUID));
  ad.setManufacturerData(std::string("\xFF\xFF\x00", 3));  // unassigned company id; byte 0 = "not paired yet"
  sr.setName(id.ble_name().c_str());
  adv->setAdvertisementData(ad);
  adv->setScanResponseData(sr);
  adv->start();
  s_radio_on = true;
  const size_t free_now = heap_caps_get_free_size(BLE_RAM_CAPS);
  Serial.printf("[pair] advertising as %s (internal RAM free %u, largest block %u; Bluetooth took %d)\n",
                id.ble_name().c_str(), (unsigned)free_now, (unsigned)heap_caps_get_largest_free_block(BLE_RAM_CAPS),
                (int)s_free_before_ble - (int)free_now);
}

static void radio_stop() {
  if (!s_radio_on) return;
  // On this task's PSRAM stack: deinit does not touch flash, and a helper task's internal stack may not fit while
  // Bluetooth is up. Skipping deinit would leave Bluetooth holding its RAM until the next reboot.
  NimBLEDevice::deinit(true);
  if (NimBLEDevice::getInitialized()) Serial.println("[pair] Bluetooth did not stop: its RAM is still in use");
  else Serial.printf("[pair] Bluetooth stopped (internal RAM free %u, largest block %u)\n",
                     (unsigned)heap_caps_get_free_size(BLE_RAM_CAPS),
                     (unsigned)heap_caps_get_largest_free_block(BLE_RAM_CAPS));
  wifi_setup_hold(false);  // after BLE is down: the manager then turns Wi-Fi power save off
  s_server = nullptr;
  s_tx = nullptr;
  s_radio_on = false;
  s_connected = false;
  s_pair.reset();
  s_asm.reset();
}

// NimBLEDevice::init() wraps esp_bt_controller_init() in ESP_ERROR_CHECK, so a failed allocation there aborts the
// whole firmware (and, while unpaired, every boot: a boot loop). Check memory first and refuse softly instead.
// On-chip STT holds internal RAM while loaded; it unloads itself once it sees muse_pair_active(), so wait for that.
#define BLE_MIN_INTERNAL (64 * 1024)   // free internal RAM, DMA reserve included, to start BLE
#define BLE_MIN_BLOCK (16 * 1024)      // largest free internal block
#define BLE_MEM_WAIT_MS 60000          // STT may be mid-load (a first install copies the model into flash)

// Task stacks are the largest holders of internal RAM: list them when Bluetooth cannot start.
static void log_task_stacks() {
  UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
  TaskStatus_t *t = (TaskStatus_t *)heap_caps_malloc(n * sizeof(TaskStatus_t), MALLOC_CAP_SPIRAM);
  if (!t) return;
  n = uxTaskGetSystemState(t, n, nullptr);
  for (UBaseType_t i = 0; i < n; i++)
    Serial.printf("[pair]   task %-16s stack in %-8s %5u bytes never used\n", t[i].pcTaskName,
                  esp_ptr_internal(t[i].pxStackBase) ? "internal" : "PSRAM", (unsigned)t[i].usStackHighWaterMark);
  heap_caps_free(t);
}

static SemaphoreHandle_t s_radio_mx = xSemaphoreCreateMutex();
static bool s_have_radio = false;  // the pair task holds the BLE stack (taken once, given when the task exits)
bool ble_radio_take(uint32_t wait_ms) { return xSemaphoreTake(s_radio_mx, pdMS_TO_TICKS(wait_ms)) == pdTRUE; }
void ble_radio_give() { xSemaphoreGive(s_radio_mx); }

static bool ble_ram_ok() {
  return heap_caps_get_free_size(BLE_RAM_CAPS) >= BLE_MIN_INTERNAL &&
         heap_caps_get_largest_free_block(BLE_RAM_CAPS) >= BLE_MIN_BLOCK;
}

static bool ble_memory_ready() {
  const uint32_t caps = BLE_RAM_CAPS;
  const uint32_t t0 = millis();
  bool said = false;
  while (oido_stt_engine_up() && millis() - t0 < BLE_MEM_WAIT_MS && !s_want_stop) {
    if (!said) { Serial.println("[pair] waiting for speech-to-text to release its memory"); said = true; }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  if (s_want_stop) return false;
  const size_t free_b = heap_caps_get_free_size(caps), block = heap_caps_get_largest_free_block(caps);
  s_free_before_ble = free_b;
  Serial.printf("[pair] internal RAM before BLE start: %u free (%u outside the DMA reserve), largest block %u%s\n",
                (unsigned)free_b, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT),
                (unsigned)block, oido_stt_engine_up() ? " (speech-to-text still loaded)" : "");
  if (ble_ram_ok()) return true;
  Serial.println("[pair] not enough internal RAM to start Bluetooth: pairing not started");
  log_task_stacks();
  return false;
}

static void pair_task(void *) {
  RxPacket p;
  for (;;) {
    if (s_want_start) {
      s_want_start = false;
      if (!s_radio_on) {
        if (!s_have_radio) { ble_radio_take(portMAX_DELAY); s_have_radio = true; }  // a beacon burst lasts ~1.5 s
        if (ble_memory_ready()) {
          s_window_end = millis() + s_start_window_ms;
          s_open = true;
          s_phase = MusePairPhase::Advertising;
          radio_start();
        } else {
          s_phase = s_want_stop ? MusePairPhase::Closed : MusePairPhase::Failed;
          s_want_stop = false;
        }
      }
    }
    if (s_radio_on) {
      if (s_reset_requested) {
        s_reset_requested = false; s_pair.reset(); s_asm.reset(); s_plaintext_blocked = false; s_confirm_wait = false;
      }
      if (s_confirm_action) {
        uint8_t act = s_confirm_action;
        s_confirm_action = 0;
        if (act == 1) {
          uint32_t g = s_pair.confirmPress();
          if (g) { Serial.println("[pair] confirmed on the device"); send_status("pairing_confirmed", g); }
        } else {
          Serial.println("[pair] confirmation dismissed on the device");
          s_pair.reset();
          request_disconnect(100);
        }
        s_confirm_wait = false;
      }
      if (s_disconnect_at && (int32_t)(millis() - s_disconnect_at) >= 0) {
        s_disconnect_at = 0;
        if (s_server && s_connected) s_server->disconnect(s_conn);
      }
      if (s_want_stop || (int32_t)(millis() - s_window_end) >= 0) {
        // give the final status notification time to reach the phone
        if (s_phase == MusePairPhase::Done) vTaskDelay(pdMS_TO_TICKS(1500));
        else if (s_phase != MusePairPhase::Failed) s_phase = MusePairPhase::Closed;
        s_want_stop = false;
        radio_stop();
        s_open = false;
        if (s_phase == MusePairPhase::Advertising || s_phase == MusePairPhase::Connected || s_phase == MusePairPhase::Pairing)
          s_phase = MusePairPhase::Closed;
      }
    }
    if (s_rxq && xQueueReceive(s_rxq, &p, pdMS_TO_TICKS(50)) == pdTRUE) {
      Serial.printf("[pair] RX write (%u bytes)\n", (unsigned)p.len);
      Bytes msg;
      if (s_asm.feed(p.data, p.len, msg)) handle_message(msg, false);
    }
    // Window closed and BLE down: exit, giving back the 20 KB stack and the RX queue.
    if (!s_radio_on) {
      QueueHandle_t q = nullptr;
      portENTER_CRITICAL(&s_task_mux);
      bool again = s_want_start;
      if (!again) { q = s_rxq; s_rxq = nullptr; s_task_alive = false; }
      portEXIT_CRITICAL(&s_task_mux);
      if (!again) {
        vQueueDeleteWithCaps(q);
        if (s_have_radio) { s_have_radio = false; ble_radio_give(); }
        oido_stt_apply();  // speech-to-text exited for the pairing: start it again
        vTaskDeleteWithCaps(nullptr);
      }
    }
  }
}

void muse_pair_start(uint32_t window_ms) {
  s_start_window_ms = window_ms;
  s_want_stop = false;
  portENTER_CRITICAL(&s_task_mux);
  s_want_start = true;
  bool spawn = !s_task_alive;
  s_task_alive = true;
  portEXIT_CRITICAL(&s_task_mux);
  if (!spawn) return;
  // Stack and RX queue in PSRAM: the internal RAM they would take (~26 KB) is what Bluetooth needs.
  // Its flash access goes through ble_start() (NimBLE init) and flash_safe() (NVS saves, firmware hash).
  s_rxq = xQueueCreateWithCaps(12, sizeof(RxPacket), MALLOC_CAP_SPIRAM);
  if (!s_rxq || xTaskCreatePinnedToCoreWithCaps(pair_task, "muse_pair", 20480, nullptr, 2, nullptr, CORE_NET,
                                                MALLOC_CAP_SPIRAM) != pdPASS) {
    Serial.println("[pair] could not start the pairing task: out of memory");
    if (s_rxq) { vQueueDeleteWithCaps(s_rxq); s_rxq = nullptr; }
    s_want_start = false;
    s_task_alive = false;
  }
}
void muse_pair_stop() { s_want_stop = true; }
bool muse_pair_open() { return s_open; }
bool muse_pair_active() { return s_task_alive; }
bool muse_pair_confirm_pending() { return s_confirm_wait && s_radio_on && s_pair.confirmationRequired(); }
void muse_pair_confirm(bool accept) { s_confirm_action = accept ? 1 : 2; }
MusePairPhase muse_pair_phase() { return s_phase; }
String muse_pair_ble_name() { return muse_identity().ble_name(); }
uint32_t muse_pair_seconds_left() {
  if (!s_open) return 0;
  int32_t ms = (int32_t)(s_window_end - millis());
  return ms > 0 ? ms / 1000 : 0;
}
