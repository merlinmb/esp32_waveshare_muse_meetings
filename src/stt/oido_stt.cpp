#include "oido_stt.h"
#include <SD_MMC.h>
#include <Preferences.h>
#include <esp_partition.h>
#include <spi_flash_mmap.h>
#include <esp_heap_caps.h>
#include <esp_rom_crc.h>
#include <esp_timer.h>
#include <vector>
#include <algorithm>
#include "settings.h"
#include "board_config.h"
#include "hw/audio_codec.h"
#include "hw/sd_storage.h"
#include "muse/muse_ble.h"
#include "tasr_nemo.h"
#include "tinyasr.h"
extern "C" {
#include "tinyasr_lm.h"  // the only engine header without its own extern "C"
}

#define OIDO_PART_SUBTYPE 0x40      // partitions.csv: oido, data, 0x40
#define PSRAM_KEEP (1536 * 1024)    // left free for TLS sessions, TTS, uploads and JSON after the weights are placed
#define STREAM_STATE_EST (2200 * 1024)  // streaming caches, as the oido firmware allows; the LM is skipped without it
#define INTERNAL_KEEP (80 * 1024)   // internal RAM the engine's hot buffers must leave for Wi-Fi, TLS and stacks
#define LM_V1 1025                  // vocabulary + blank, as the oido firmware passes for every .tnm model
#define LM_BEAM 2                   // oido's real-time profile (sdkconfig.realtime): beam 2, top-k 3
#define LM_TOPK 3
#define TEXT_MAX 2048
#define FEED_BLOCK 1280             // 80 ms per feed, so partial text and yields come often

static SemaphoreHandle_t s_mx;      // guards s_status and s_last
static String s_status = "Off", s_last;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_running = false, s_ready = false, s_failed = false, s_check_paths = false;
static volatile bool s_engine_up = false;  // from the start of load() to the end of unload(): engine memory is held

// engine (STT task only)
static const void *s_map;
static spi_flash_mmap_handle_t s_map_h;
static uint8_t *s_lm_blob;
static tasr_nemo_t *s_m;
static tasr_lm_t *s_lm;
static tasr_decoder_t *s_dec;
static tasr_nemo_stream_t *s_st;
static char *s_text;
static String s_loaded_tnm, s_loaded_tlm, s_mode;
static std::vector<void *> s_allocs;  // engine allocations: tasr_*_free() don't free weights moved into PSRAM

// current utterance (written under s_mux)
static volatile uint32_t s_gen = 0;
static volatile bool s_listening = false;
static void *s_work[3];        // while lent: the stream's own (PSRAM) GEMM work buffers, swapped out
static bool s_work_lent = false;
static volatile size_t s_final_n = SIZE_MAX;
static void (*s_partial_cb)(const String &) = nullptr;
static void (*s_done_cb)(const String &) = nullptr;

// recording file job (s_file_busy, s_file_path and s_file_done are claimed under s_mux; the rest is STT task only)
static volatile bool s_file_busy = false;  // from oido_stt_file_start() until its done callback is called
static volatile int s_file_pct = 0;
static char s_file_path[96];
static void (*s_file_done)(bool, const String &) = nullptr;
static void file_end(bool ok);

static void set_str(String &dst, const String &v) {
  xSemaphoreTake(s_mx, portMAX_DELAY);
  dst = v;
  xSemaphoreGive(s_mx);
}
static String get_str(const String &s) {
  xSemaphoreTake(s_mx, portMAX_DELAY);
  String c = s;
  xSemaphoreGive(s_mx);
  return c;
}
static void set_status(const String &s) {
  set_str(s_status, s);
  Serial.printf("[stt] %s\n", s.c_str());
}
static bool fail(const String &why) {
  set_status("Off: " + why);
  return false;
}
static size_t free_psram() { return heap_caps_get_free_size(MALLOC_CAP_SPIRAM); }
static size_t free_internal() { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT); }

String oido_stt_status() { return s_mx ? get_str(s_status) : String("Off"); }
String oido_stt_last() { return s_mx ? get_str(s_last) : String(); }
bool oido_stt_ready() { return s_ready; }
bool oido_stt_loading() { return g_cfg.oido_stt_enabled && s_running && !s_ready; }
bool oido_stt_busy() { return s_listening; }
bool oido_stt_engine_up() { return s_engine_up; }

// ---- engine memory hooks ---------------------------------------------------------------------------------------
// kind 1 = hot work buffers: internal RAM while plenty is left (MALLOC_CAP_DEFAULT keeps them out of the DMA
// reserve made in main.cpp), else PSRAM like everything else.
static void *stt_alloc(size_t n, int kind) {
  const size_t sz = n ? n : 16;
  void *p = nullptr;
  if (kind == 1 && n <= 32 * 1024 && free_internal() > n + INTERNAL_KEEP)
    p = heap_caps_aligned_alloc(16, sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT | MALLOC_CAP_8BIT);
  if (!p) p = heap_caps_aligned_alloc(16, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) { Serial.printf("[stt] alloc %u (kind %d) failed\n", (unsigned)n, kind); return nullptr; }
  memset(p, 0, n);
  s_allocs.push_back(p);
  return p;
}
static void stt_free(void *p) {
  if (!p) return;
  auto it = std::find(s_allocs.begin(), s_allocs.end(), p);
  if (it != s_allocs.end()) s_allocs.erase(it);
  heap_caps_free(p);
}

// ---- model install: SD card -> 'oido' flash partition ----------------------------------------------------------

static bool read_full(File &f, uint8_t *buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    int r = f.read(buf + got, n - got);
    if (r <= 0) return false;
    got += r;
  }
  return true;
}

// The installed copy is known by its size and the CRC of its first 4 KB (kept in NVS once a copy completes), so
// the 6 MB file is only read again when it changed. Without an SD card the installed copy is used.
static bool install_model(const esp_partition_t *part, size_t &size) {
  const String path = g_cfg.oido_tnm_path;
  Preferences p;
  p.begin("oido", false);
  uint32_t inst_size = p.isKey("tnm_size") ? p.getUInt("tnm_size", 0) : 0;
  uint32_t inst_head = p.isKey("tnm_head") ? p.getUInt("tnm_head", 0) : 0;
  p.end();

  for (uint32_t t0 = millis(); !sd_ready() && millis() - t0 < 15000;) vTaskDelay(pdMS_TO_TICKS(250));
  File f = sd_ready() ? SD_MMC.open(path, FILE_READ) : File();
  if (!f) {
    if (inst_size) {
      size = inst_size;
      Serial.printf("[stt] %s not on the SD card; using the copy in flash\n", path.c_str());
      return true;
    }
    return fail(sd_ready() ? "model not found on the SD card: " + path : String("no SD card (needed once, to install the model)"));
  }
  size = f.size();
  if (size < 64 || size > part->size) { f.close(); return fail("model file too big for the 'oido' partition: " + path); }

  uint8_t *buf = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!buf) { f.close(); return fail("out of memory"); }
  size_t k = std::min<size_t>(4096, size);
  bool ok = read_full(f, buf, k);
  uint32_t head = esp_rom_crc32_le(0, buf, k);
  if (!ok || memcmp(buf, "TNM1", 4)) { heap_caps_free(buf); f.close(); return fail("not an Oido .tnm model: " + path); }
  if (inst_size == size && inst_head == head) { heap_caps_free(buf); f.close(); return true; }

  // Flash writes stall both cores briefly, which drops audio: never during a meeting recording.
  while (rec_active()) { set_str(s_status, "Waiting for the recording to stop to install the model"); vTaskDelay(pdMS_TO_TICKS(1000)); }
  p.begin("oido", false);
  p.remove("tnm_size");
  p.remove("tnm_head");
  p.end();
  Serial.printf("[stt] installing %s (%u bytes) into flash\n", path.c_str(), (unsigned)size);
  uint32_t t0 = millis(), crc = 0;
  f.seek(0);
  for (size_t off = 0; off < size && ok; off += 4096) {
    k = std::min<size_t>(4096, size - off);
    ok = read_full(f, buf, k) && esp_partition_erase_range(part, off, 4096) == ESP_OK &&
         esp_partition_write(part, off, buf, k) == ESP_OK;
    crc = esp_rom_crc32_le(crc, buf, k);
    if (off % (256 * 1024) == 0) set_str(s_status, "Installing the speech model: " + String(off * 100 / size) + "%");
    vTaskDelay(1);
  }
  heap_caps_free(buf);
  f.close();
  if (!ok) return fail("could not copy the model into flash");

  const void *map;
  spi_flash_mmap_handle_t h;
  if (esp_partition_mmap(part, 0, (size + 0xFFFF) & ~0xFFFFu, ESP_PARTITION_MMAP_DATA, &map, &h) != ESP_OK)
    return fail("could not map the model in flash");
  uint32_t check = esp_rom_crc32_le(0, (const uint8_t *)map, size);
  spi_flash_munmap(h);
  if (check != crc) return fail("the model copy in flash does not match the file");
  p.begin("oido", false);
  p.putUInt("tnm_size", size);
  p.putUInt("tnm_head", head);
  p.end();
  Serial.printf("[stt] model installed in %lu s\n", (unsigned long)((millis() - t0) / 1000));
  return true;
}

// ---- load / unload ---------------------------------------------------------------------------------------------

// Optional: without the language model the engine decodes greedily (somewhat less accurate).
static void load_lm(size_t &lm_bytes) {
  const String path = g_cfg.oido_tlm_path;
  lm_bytes = 0;
  if (path.isEmpty()) { s_mode = "no language model"; return; }
  File f = sd_ready() ? SD_MMC.open(path, FILE_READ) : File();
  if (!f) { s_mode = "no language model (not found: " + path + ")"; Serial.printf("[stt] warning: %s\n", s_mode.c_str()); return; }
  size_t n = f.size();
  if (free_psram() < n + PSRAM_KEEP + STREAM_STATE_EST || heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) < n + 64) {
    s_mode = "no language model (not enough PSRAM)";
    Serial.printf("[stt] warning: %u bytes of PSRAM free, the %u-byte language model needs %u more: greedy decoding\n",
                  (unsigned)free_psram(), (unsigned)n, (unsigned)(PSRAM_KEEP + STREAM_STATE_EST));
    f.close();
    return;
  }
  s_lm_blob = (uint8_t *)heap_caps_aligned_alloc(16, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  bool ok = s_lm_blob && read_full(f, s_lm_blob, n);
  f.close();
  s_lm = ok ? tasr_lm_load(s_lm_blob, n) : nullptr;  // weights stay in the blob (already PSRAM: no tasr_lm_to_ram)
  s_dec = s_lm ? tasr_decoder_create(s_lm, LM_V1, LM_BEAM, LM_TOPK, tasr_lm_weight(s_lm, 0.6f), tasr_lm_bonus(s_lm, 2.5f)) : nullptr;
  if (!s_dec) {
    if (s_lm) tasr_lm_free(s_lm);
    s_lm = nullptr;
    heap_caps_free(s_lm_blob);
    s_lm_blob = nullptr;
    s_mode = "no language model (could not load " + path + ")";
    Serial.printf("[stt] warning: %s\n", s_mode.c_str());
    return;
  }
  lm_bytes = n;
  s_mode = "with language model";
}

// ---- internal SRAM lent to the GEMM work buffers for one utterance ------------------------------------------------
// The engine's GEMM unpacks each 16-row weight block into a tile and multiplies it with the quantised activations; in
// PSRAM that round trip dominated the run time. ~27 KB of internal RAM is too much to hold for good (TLS for uploads and
// TTS needs it), but uploads pause during Talk to Muse and the reply's TTS starts only after the text is sent.
#define LEND_KEEP (12 * 1024)  // internal RAM left free while lent
static void work_lend() {
  if (s_work_lent || !s_st) return;
  size_t sz[3];
  tasr_nemo_stream_work_sizes(s_st, sz);
  // most-reused first: the weight tile (read once per activation row), the accumulators, then the activation rows
  size_t lent = 0;
  for (int i = 0; i < 3; i++) {
    s_work[i] = free_internal() >= sz[i] + LEND_KEEP
                    ? heap_caps_aligned_alloc(16, sz[i], MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT | MALLOC_CAP_8BIT)
                    : nullptr;
    if (s_work[i]) lent += sz[i];
  }
  if (!lent) {
    Serial.printf("[stt] work buffers stay in PSRAM: internal free %u\n", (unsigned)free_internal());
    return;
  }
  tasr_nemo_stream_swap_work(s_st, s_work);  // NULL entries stay in PSRAM
  s_work_lent = true;
  Serial.printf("[stt] lent %u of %u bytes of internal RAM to the work buffers, %u left\n", (unsigned)lent,
                (unsigned)(sz[0] + sz[1] + sz[2]), (unsigned)free_internal());
}
static void work_return() {
  if (!s_work_lent) return;
  tasr_nemo_stream_swap_work(s_st, s_work);  // s_work now holds the internal buffers (NULL where none was lent)
  for (void *p : s_work) heap_caps_free(p);  // NULL is fine
  s_work_lent = false;
}

static void unload() {
  void (*done)(const String &) = nullptr;
  portENTER_CRITICAL(&s_mux);
  s_ready = false;
  if (s_listening) done = s_done_cb;
  s_listening = false;
  s_done_cb = s_partial_cb = nullptr;
  s_final_n = SIZE_MAX;
  s_gen++;
  portEXIT_CRITICAL(&s_mux);
  if (done) done("");  // a release that was waiting for its text
  if (s_file_busy) file_end(false);

  if (s_st) { work_return(); tasr_nemo_stream_free(s_st); }
  if (s_dec) tasr_decoder_free(s_dec);
  if (s_lm) tasr_lm_free(s_lm);
  if (s_m) tasr_nemo_free(s_m);
  s_st = nullptr; s_dec = nullptr; s_lm = nullptr; s_m = nullptr;
  for (void *p : s_allocs) heap_caps_free(p);  // weights moved into PSRAM and anything else left
  s_allocs.clear();
  s_allocs.shrink_to_fit();
  heap_caps_free(s_lm_blob);
  heap_caps_free(s_text);
  s_lm_blob = nullptr; s_text = nullptr;
  if (s_map) spi_flash_munmap(s_map_h);
  s_map = nullptr;
  s_loaded_tnm = s_loaded_tlm = "";
  s_engine_up = false;
}

static bool load() {
  const uint32_t t0 = millis();
  s_engine_up = true;  // before the first allocation: BLE pairing waits until unload() clears it
  const size_t ps0 = free_psram(), in0 = free_internal();
  set_status("Loading the speech model");
  s_loaded_tnm = g_cfg.oido_tnm_path;
  s_loaded_tlm = g_cfg.oido_tlm_path;
  const esp_partition_t *part =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)OIDO_PART_SUBTYPE, "oido");
  if (!part) return fail("no 'oido' flash partition: flash this firmware over USB to update the partition table");
  size_t size = 0;
  if (!install_model(part, size)) return false;
  if (esp_partition_mmap(part, 0, (size + 0xFFFF) & ~0xFFFFu, ESP_PARTITION_MMAP_DATA, &s_map, &s_map_h) != ESP_OK) {
    s_map = nullptr;
    return fail("could not map the model in flash");
  }

  tasr_alloc = stt_alloc;
  tasr_free = stt_free;
  s_allocs.reserve(512);
  ptt_reserve();  // the 30 s PTT buffer is allocated now, so the PSRAM budget below accounts for it
  s_m = tasr_nemo_load((const uint8_t *)s_map, size);
  if (!s_m) return fail("the model in flash is not a valid .tnm model");
  if (!tasr_nemo_stream_supported(s_m)) return fail("this model can't stream: use oido_v2b.tnm or oido_v2a.tnm");
  size_t lm_bytes;
  load_lm(lm_bytes);
  s_st = tasr_nemo_stream_new(s_m, 0, 0, s_dec);  // 0, 0: the model's own chunk and left context
  s_text = (char *)heap_caps_malloc(TEXT_MAX, MALLOC_CAP_SPIRAM);
  if (!s_st || !s_text) return fail("not enough memory for the speech engine");
  const size_t ps = free_psram();
  const size_t moved = tasr_nemo_place_weights(s_m, ps > PSRAM_KEEP ? ps - PSRAM_KEEP : 0);  // the rest stays in flash

  Serial.printf("[stt] loaded in %lu ms: model %u bytes (%u weight bytes, %u in PSRAM, the rest read from flash), LM %u bytes\n",
                (unsigned long)(millis() - t0), (unsigned)size, (unsigned)tasr_nemo_weight_bytes(s_m), (unsigned)moved,
                (unsigned)lm_bytes);
  Serial.printf("[stt] PSRAM free %u -> %u, internal free %u -> %u\n", (unsigned)ps0, (unsigned)free_psram(),
                (unsigned)in0, (unsigned)free_internal());
  set_status("Ready, " + s_mode + " (" + String(moved * 100 / std::max<size_t>(1, tasr_nemo_weight_bytes(s_m))) +
             "% of the weights in PSRAM)");
  portENTER_CRITICAL(&s_mux);
  s_ready = true;
  portEXIT_CRITICAL(&s_mux);
  return true;
}

// ---- push-to-talk ----------------------------------------------------------------------------------------------

bool oido_stt_listen_start(void (*partial)(const String &)) {
  bool ok;
  portENTER_CRITICAL(&s_mux);
  ok = s_ready && !s_file_busy;
  if (ok) {
    s_partial_cb = partial;
    s_done_cb = nullptr;
    s_final_n = SIZE_MAX;
    s_gen++;
    s_listening = true;
  }
  portEXIT_CRITICAL(&s_mux);
  return ok;
}

void oido_stt_listen_cancel() {
  portENTER_CRITICAL(&s_mux);
  s_listening = false;
  s_done_cb = s_partial_cb = nullptr;
  s_gen++;
  portEXIT_CRITICAL(&s_mux);
}

bool oido_stt_listen_finish(size_t n, void (*done)(const String &)) {
  bool ok;
  portENTER_CRITICAL(&s_mux);
  ok = s_ready && s_listening;
  if (ok) {
    s_done_cb = done;
    s_final_n = n;
  }
  portEXIT_CRITICAL(&s_mux);
  return ok;
}

// One step of the current utterance; returns true while there is audio waiting to be fed.
static bool serve() {
  static uint32_t my_gen = UINT32_MAX;
  static size_t fed = 0;
  static int frames_shown = 0;
  static uint32_t release_ms = 0;
  static int64_t busy_us = 0;  // engine time spent on this utterance
  static bool lend_tried = false;
  uint32_t gen;
  bool listening;
  size_t final_n;
  void (*partial)(const String &);
  portENTER_CRITICAL(&s_mux);
  gen = s_gen; listening = s_listening; final_n = s_final_n; partial = s_partial_cb;
  portEXIT_CRITICAL(&s_mux);
  if (gen != my_gen) {  // new utterance, or cancelled
    tasr_nemo_stream_reset(s_st);
    my_gen = gen;
    fed = 0;
    frames_shown = 0;
    release_ms = 0;
    busy_us = 0;
    lend_tried = false;
  }
  if (!listening) { work_return(); return false; }  // cancelled
  if (!lend_tried) { lend_tried = true; work_lend(); }

  size_t avail;
  const int16_t *pcm = ptt_live(avail);
  if (final_n != SIZE_MAX) {
    avail = final_n;
    if (!release_ms) release_ms = millis();
  }
  if (avail > fed) {
    const size_t k = std::min<size_t>(avail - fed, FEED_BLOCK);
    const int64_t t0 = esp_timer_get_time();
    const int frames = tasr_nemo_stream_feed(s_st, pcm + fed, (int)k);
    fed += k;
    if (frames != frames_shown && partial && final_n == SIZE_MAX) {
      frames_shown = frames;
      tasr_nemo_stream_text(s_st, s_text, TEXT_MAX);
      if (s_text[0]) partial(String(s_text));
    }
    busy_us += esp_timer_get_time() - t0;
    return avail > fed || final_n != SIZE_MAX;
  }
  if (final_n == SIZE_MAX) return false;

  const int64_t t0 = esp_timer_get_time();
  tasr_nemo_stream_finish(s_st, s_text, TEXT_MAX);
  busy_us += esp_timer_get_time() - t0;
  work_return();  // before Muse is sent the text: its reply's TTS needs internal RAM for TLS
  String text = s_text;
  text.trim();
  void (*done)(const String &) = nullptr;
  portENTER_CRITICAL(&s_mux);
  if (s_gen == gen) {
    done = s_done_cb;
    s_listening = false;
    s_done_cb = s_partial_cb = nullptr;
    s_final_n = SIZE_MAX;
  }
  portEXIT_CRITICAL(&s_mux);
  const float secs = final_n / (float)REC_SAMPLE_RATE;
  Serial.printf("[stt] %.1f s of speech, %.1f s of compute (RTF %.2f), text %lu ms after release, stack left %u: \"%s\"\n",
                secs, busy_us / 1e6, busy_us / 1e6 / std::max(secs, 0.1f), (unsigned long)(millis() - release_ms),
                (unsigned)uxTaskGetStackHighWaterMark(nullptr), text.c_str());
  set_str(s_last, text);
  tasr_nemo_stream_reset(s_st);
  fed = 0;
  frames_shown = 0;
  release_ms = 0;
  if (done) done(text);
  return false;
}

// ---- recording file --------------------------------------------------------------------------------------------
// A short recording (up to FILE_MAX_SAMPLES, the length of a push-to-talk) is one stream, like an utterance. Internal
// RAM is not lent here (work_lend): uploads keep running while a recording is transcribed.
#define FILE_MAX_SAMPLES (REC_SAMPLE_RATE * 30)

static File s_file;
static int16_t *s_file_pcm;                  // FEED_BLOCK samples read from the file
static size_t s_file_total, s_file_pos;
static int64_t s_file_busy_us;

bool oido_stt_file_start(const String &wav_path, void (*done)(bool, const String &)) {
  if (wav_path.length() >= sizeof(s_file_path)) return false;
  bool ok;
  portENTER_CRITICAL(&s_mux);
  ok = s_ready && !s_listening && !s_file_busy;
  if (ok) {
    strcpy(s_file_path, wav_path.c_str());
    s_file_done = done;
    s_file_pct = 0;
    s_file_busy = true;
  }
  portEXIT_CRITICAL(&s_mux);
  return ok;
}

int oido_stt_file_progress() { return s_file_busy ? s_file_pct : -1; }

static void file_end(bool ok) {
  String text;
  if (ok) {
    const int64_t t0 = esp_timer_get_time();
    tasr_nemo_stream_finish(s_st, s_text, TEXT_MAX);
    s_file_busy_us += esp_timer_get_time() - t0;
    text = s_text;
    text.trim();
  }
  if (s_file) s_file.close();
  heap_caps_free(s_file_pcm);
  s_file_pcm = nullptr;
  if (s_st) tasr_nemo_stream_reset(s_st);
  void (*done)(bool, const String &);
  portENTER_CRITICAL(&s_mux);
  done = s_file_done;
  s_file_done = nullptr;
  s_file_busy = false;
  portEXIT_CRITICAL(&s_mux);
  const float secs = s_file_pos / (float)REC_SAMPLE_RATE;
  Serial.printf("[stt] recording %s: %.1f s of audio, %.1f s of compute (RTF %.2f): \"%s\"\n",
                ok ? "transcribed" : "stopped", secs, s_file_busy_us / 1e6, s_file_busy_us / 1e6 / std::max(secs, 0.1f),
                text.c_str());
  if (done) done(ok, text);
}

// One step of the recording file job; returns true while there is more to do.
static bool serve_file() {
  if (!s_file_busy) return false;
  if (!s_file) {  // first step: open the file and check it is this firmware's 16 kHz mono 16-bit WAV
    uint8_t h[44];
    s_file_pos = 0;
    s_file_busy_us = 0;
    tasr_nemo_stream_reset(s_st);
    s_file = sd_ready() ? SD_MMC.open(s_file_path, FILE_READ) : File();
    s_file_pcm = (int16_t *)heap_caps_malloc(FEED_BLOCK * 2, MALLOC_CAP_SPIRAM);
    if (!s_file || !s_file_pcm || !read_full(s_file, h, sizeof h) || memcmp(h, "RIFF", 4) || memcmp(h + 36, "data", 4) ||
        *(uint16_t *)(h + 22) != 1 || *(uint32_t *)(h + 24) != REC_SAMPLE_RATE || *(uint16_t *)(h + 34) != 16) {
      Serial.printf("[stt] cannot transcribe %s: missing, or not a 16 kHz mono WAV\n", s_file_path);
      file_end(false);
      return false;
    }
    s_file_total = (s_file.size() - sizeof h) / 2;  // the file size, not the header: a cut-off recording has a 0 length
    if (s_file_total > FILE_MAX_SAMPLES) {
      Serial.printf("[stt] cannot transcribe %s: longer than 30 s\n", s_file_path);
      file_end(false);
      return false;
    }
  }
  const size_t k = std::min<size_t>(FEED_BLOCK, s_file_total - s_file_pos);
  if (k && !read_full(s_file, (uint8_t *)s_file_pcm, k * 2)) { file_end(false); return false; }
  const int64_t t0 = esp_timer_get_time();
  tasr_nemo_stream_feed(s_st, s_file_pcm, (int)k);
  s_file_busy_us += esp_timer_get_time() - t0;
  s_file_pos += k;
  s_file_pct = (int)(s_file_pos * 100 / std::max<size_t>(1, s_file_total));
  if (s_file_pos < s_file_total) return true;
  file_end(true);
  return false;
}

// ---- task ------------------------------------------------------------------------------------------------------

// Runs only while STT is enabled (its 13 KB stack is internal RAM: this IDF build cannot put task stacks in PSRAM).
// Measured peak ~10 KB: the 8 KB token array of tasr_nemo_stream_text, or the encoder's 5 KB mel and 4 KB GEMM frames
// (the LM beam search is ~1.5 KB with TASR_LM_MAXB/MAXK = 4; 15.5 KB at the engine's default 16 / 16).
// Core 0 at priority 1: Core 1 is mostly busy drawing the UI, Core 0 is idle between Wi-Fi and audio bursts. Audio,
// SD, Muse and Wi-Fi tasks all preempt it, and it waits a tick every 80 ms of audio, so Core 0's idle task (watched
// by the task watchdog) keeps running.
static void stt_task(void *) {
  for (;;) {
    bool want;
    portENTER_CRITICAL(&s_mux);
    want = g_cfg.oido_stt_enabled && !s_failed;
    if (!want && !s_m && !s_map) s_running = false;
    portEXIT_CRITICAL(&s_mux);
    if (!want && !s_m && !s_map) {
      if (!s_failed) set_status("Off");
      vTaskDelete(nullptr);
    }
    if (s_check_paths) {
      s_check_paths = false;
      if (s_m && (g_cfg.oido_tnm_path != s_loaded_tnm || g_cfg.oido_tlm_path != s_loaded_tlm)) {
        Serial.println("[stt] model paths changed: reloading");
        unload();
        continue;
      }
    }
    if (!want) { unload(); continue; }
    // BLE pairing needs the internal RAM the engine and this task's stack hold (the BT controller's init aborts
    // without it): unload and exit; the pairing task calls oido_stt_apply() when it ends. An utterance in progress
    // finishes first. Deciding under s_mux pairs with apply(): the pairing task clears muse_pair_active() before
    // calling it, so either this task stays, or apply() sees s_running false and starts a new one.
    if (muse_pair_active() && !s_listening) {
      if (s_engine_up) unload();
      portENTER_CRITICAL(&s_mux);
      bool leave = muse_pair_active();
      if (leave) s_running = false;
      portEXIT_CRITICAL(&s_mux);
      if (leave) {
        set_status("Paused while Bluetooth pairing runs");
        vTaskDelete(nullptr);
      }
      continue;
    }
    if (!s_m) {
      if (!load()) {
        unload();
        s_failed = true;  // until the settings are saved again
      }
      continue;
    }
    bool more = serve() || serve_file();  // never both: each refuses to start while the other runs
    vTaskDelay(more ? 1 : pdMS_TO_TICKS(s_listening ? 10 : 100));  // never busy: even a 1-tick wait lets IDLE1 run
  }
}

void oido_stt_apply() {
  bool start = false;
  portENTER_CRITICAL(&s_mux);
  s_failed = false;
  s_check_paths = true;
  if (g_cfg.oido_stt_enabled && !s_running) s_running = start = true;
  portEXIT_CRITICAL(&s_mux);
  if (start) xTaskCreatePinnedToCore(stt_task, "stt", 13 * 1024, nullptr, 1, nullptr, CORE_NET);  // else it picks the change up
}

void oido_stt_begin() {
  s_mx = xSemaphoreCreateMutex();
  if (g_cfg.oido_stt_enabled) oido_stt_apply();
}
