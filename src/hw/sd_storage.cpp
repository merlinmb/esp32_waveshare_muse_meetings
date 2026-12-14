#include "sd_storage.h"
#include <SD_MMC.h>
#include <ArduinoJson.h>
#include <functional>
#include "ff.h"
#include "board_config.h"
#include "display_touch.h"

static bool s_ok = false;
static bool s_disabled = false;   // set on explicit unmount (shutdown) so the watcher stays quiet
static TaskHandle_t s_watch = nullptr;
static volatile bool s_mount_pending = false;  // sd_request_mount() asked, watcher hasn't tried yet
static SemaphoreHandle_t s_mx;
#define QUEUE_PATH "/sync_queue.json"

struct Lock {
  Lock() { if (!s_mx) s_mx = xSemaphoreCreateRecursiveMutex(); xSemaphoreTakeRecursive(s_mx, portMAX_DELAY); }
  ~Lock() { xSemaphoreGiveRecursive(s_mx); }
};

static bool sd_mount_once() {
  Lock l;
  if (s_ok) return true;
  tca_set(EXIO_SD_CS, true);  // DAT3/CS idles high for SD-bus mode
  delay(20);
  SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0);
  // Retry at lower bus speeds: some cards / wiring only mount reliably slower than 20 MHz.
  const int freqs[] = {20000, 10000, 4000};
  for (int f : freqs) {
    if (SD_MMC.begin("/sdcard", true, false, f) && SD_MMC.cardType() != CARD_NONE) { s_ok = true; break; }
    SD_MMC.end();
    delay(50);
  }
  if (s_ok) {
    if (!SD_MMC.exists("/recordings")) SD_MMC.mkdir("/recordings");
    if (!SD_MMC.exists("/transcripts")) SD_MMC.mkdir("/transcripts");
    Serial.printf("SD: mounted, %llu MB\n", SD_MMC.cardSize() / (1024 * 1024));
  }
  return s_ok;
}

// Keeps trying to mount until a card is found, so inserting a card after boot works too.
static void sd_watch_task(void *) {
  for (;;) {
    if (!s_ok && !s_disabled && !sd_mount_once()) Serial.println("SD: no card / mount failed");
    s_mount_pending = false;
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s_ok ? 10000 : 5000));
  }
}

bool sd_begin() {
  if (!s_mx) s_mx = xSemaphoreCreateRecursiveMutex();
  sd_mount_once();
  Serial.printf("SD: %s\n", s_ok ? "mounted" : "FAILED (will keep retrying)");
  xTaskCreatePinnedToCore(sd_watch_task, "sd_watch", 4096, nullptr, 1, &s_watch, CORE_NET);
  return s_ok;
}
void sd_request_mount() { s_disabled = false; if (s_watch) { s_mount_pending = true; xTaskNotifyGive(s_watch); } }
bool sd_mount_pending() { return s_mount_pending; }
void sd_unmount() { Lock l; s_disabled = true; if (s_ok) SD_MMC.end(); s_ok = false; }
bool sd_ready() { return s_ok; }

bool sd_format(String &err) {
  Lock l;
  if (!s_ok) { err = "no SD card"; return false; }
  // The SD card is the only FAT volume on this device, so FatFs drive 0. Confirm by its size before
  // erasing anything: a mismatch means drive 0 is something else.
  FATFS *fs = nullptr;
  DWORD free_cl = 0;
  if (f_getfree("0:", &free_cl, &fs) != FR_OK || !fs ||
      (uint64_t)(fs->n_fatent - 2) * fs->csize * fs->ssize != SD_MMC.totalBytes()) {
    err = "could not identify the SD card volume";
    return false;
  }
  const UINT work_len = 32 * 1024;
  void *work = heap_caps_malloc(work_len, MALLOC_CAP_SPIRAM);
  if (!work) { err = "out of memory"; return false; }
  Serial.printf("SD: formatting %llu MB...\n", SD_MMC.cardSize() / (1024 * 1024));
  uint32_t t0 = millis();
  const MKFS_PARM opt = {FM_ANY, 0, 0, 0, 0};  // format type; FAT count, alignment, root entries, cluster size: defaults
  FRESULT r = f_mkfs("0:", &opt, work, work_len);
  heap_caps_free(work);
  // Remount either way: the old volume state is no longer valid after f_mkfs.
  SD_MMC.end();
  s_ok = false;
  bool mounted = sd_mount_once();  // recreates /recordings and /transcripts
  Serial.printf("SD: format %s (FatFs %d) in %lu ms, %s\n", r == FR_OK ? "done" : "FAILED", (int)r,
                (unsigned long)(millis() - t0), mounted ? "remounted" : "remount failed");
  if (r != FR_OK) { err = "format failed (FatFs error " + String((int)r) + ")"; return false; }
  if (!mounted) { err = "formatted, but the card did not mount again"; return false; }
  return true;
}
uint64_t sd_free_bytes() { return s_ok ? SD_MMC.totalBytes() - SD_MMC.usedBytes() : 0; }
String sd_wav_path(const String &b) { return "/recordings/" + b + ".wav"; }
String sd_json_path(const String &b) { return "/recordings/" + b + ".json"; }

bool sd_sidecar_load(const String &base, JsonDocument &doc) {
  Lock l;
  if (!SD_MMC.exists(sd_json_path(base))) return false;  // a new recording: no sidecar yet
  File f = SD_MMC.open(sd_json_path(base), FILE_READ);
  if (!f) return false;
  DeserializationError e = deserializeJson(doc, f);
  f.close();
  return !e;
}

bool sd_sidecar_update(const String &base, std::function<void(JsonDocument &)> fn) {
  Lock l;
  JsonDocument doc;
  sd_sidecar_load(base, doc);
  fn(doc);
  File f = SD_MMC.open(sd_json_path(base), FILE_WRITE);
  if (!f) return false;
  serializeJson(doc, f);
  f.close();
  return true;
}

std::vector<RecInfo> sd_list_recordings() {
  Lock l;
  std::vector<RecInfo> out;
  if (!s_ok) return out;
  File dir = SD_MMC.open("/recordings");
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String n = f.name();
    if (!n.endsWith(".wav")) continue;
    RecInfo r;
    r.name = n.substring(0, n.length() - 4);
    r.size = f.size();
    r.duration_s = r.size > 44 ? (r.size - 44) / (REC_SAMPLE_RATE * 2) : 0;
    JsonDocument d;
    if (sd_sidecar_load(r.name, d)) {
      String st = d["upload_status"] | "none";
      r.sync = st == "synced" ? SyncState::Synced : st == "queued" ? SyncState::Queued
             : st == "error" ? SyncState::Error : SyncState::None;
    }
    out.push_back(r);
  }
  std::sort(out.begin(), out.end(), [](const RecInfo &a, const RecInfo &b) { return a.name > b.name; });
  return out;
}

bool sd_delete_recording(const String &base) {
  Lock l;
  SD_MMC.remove(sd_json_path(base));
  return SD_MMC.remove(sd_wav_path(base));
}

String sd_read_text(const String &path) {
  Lock l;
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) return "";
  String s = f.readString();
  f.close();
  return s;
}
bool sd_write_text(const String &path, const String &txt) {
  Lock l;
  File f = SD_MMC.open(path, FILE_WRITE);
  if (!f) return false;
  f.print(txt);
  f.close();
  return true;
}

static void queue_load(JsonDocument &d) {
  String s = sd_read_text(QUEUE_PATH);
  if (deserializeJson(d, s) || !d.is<JsonArray>()) d.to<JsonArray>();
}
bool sd_queue_add(const String &base) {
  Lock l;
  JsonDocument d; queue_load(d);
  for (JsonVariant v : d.as<JsonArray>()) if (v.as<String>() == base) return true;
  d.as<JsonArray>().add(base);
  String o; serializeJson(d, o);
  sd_sidecar_update(base, [](JsonDocument &j) { j["upload_status"] = "queued"; });
  return sd_write_text(QUEUE_PATH, o);
}
bool sd_queue_pop(String &base) {
  Lock l;
  JsonDocument d; queue_load(d);
  JsonArray a = d.as<JsonArray>();
  if (a.size() == 0) return false;
  base = a[0].as<String>();
  a.remove(0);
  String o; serializeJson(d, o);
  sd_write_text(QUEUE_PATH, o);
  return true;
}
size_t sd_queue_size() {
  Lock l;
  JsonDocument d; queue_load(d);
  return d.as<JsonArray>().size();
}
