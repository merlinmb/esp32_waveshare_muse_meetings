#include "audio_codec.h"
#include <Wire.h>
#include <SD_MMC.h>
#include <driver/i2s.h>
#include <vector>
#include <esp_heap_caps.h>
#include <ArduinoJson.h>
#include "board_config.h"
#include "display_touch.h"
#include "sd_storage.h"
#include "power_imu.h"
#include "settings.h"

#define I2S_PORT I2S_NUM_0
#define RING_SIZE (512 * 1024)
#define SD_BLOCK (16 * 1024)
#define PTT_MAX_SAMPLES (REC_SAMPLE_RATE * 30)
#define FFT_N 256

enum CaptureMode : uint8_t { CAP_OFF, CAP_REC, CAP_PTT };

static uint8_t *s_ring;
static volatile size_t s_head, s_tail;
static volatile CaptureMode s_mode = CAP_OFF;
static volatile bool s_paused = false, s_stop_play = false, s_playing = false;
static volatile float s_mic_lvl, s_spk_lvl;
static float s_bars[16];
static volatile uint32_t s_rec_samples = 0;
static String s_base;
static File s_wav;
static TaskHandle_t s_sd_task;
static int16_t *s_ptt;
static volatile size_t s_ptt_n;
static uint8_t s_vol = 70;
static SemaphoreHandle_t s_spk_mx;
static std::vector<uint32_t> s_flags;
static uint32_t s_rec_start_ms;

static void es_w(uint8_t r, uint8_t v) { i2c_write_reg(ADDR_ES8311, r, v); }

// Register sequence of Waveshare's working ES8311 example for this board (examples/arduino-v2/
// examples/15_ES8311/es8311.c: es8311_init, 4.096 MHz MCLK / 16 kHz coefficients, microphone_config).
static void es8311_init() {
  es_w(0x00, 0x1F); delay(20); es_w(0x00, 0x00); es_w(0x00, 0x80);  // reset, power on, slave mode
  es_w(0x01, 0x3F);                    // all clocks on, MCLK from the MCLK pin
  es_w(0x02, 0x00);                    // pre_div 1, pre_multi x1
  es_w(0x03, 0x10); es_w(0x04, 0x10);  // ADC / DAC OSR
  es_w(0x05, 0x00);                    // ADC / DAC clock dividers 1
  es_w(0x06, 0x03);                    // BCLK = MCLK / 4
  es_w(0x07, 0x00); es_w(0x08, 0xFF);  // LRCK = MCLK / 256
  es_w(0x09, 0x0C); es_w(0x0A, 0x0C);  // SDP in / out: I2S, 16-bit
  es_w(0x0D, 0x01);                    // power up analog circuitry
  es_w(0x0E, 0x02);                    // analog PGA and ADC modulator on
  es_w(0x12, 0x00);                    // DAC on
  es_w(0x13, 0x10);                    // output to the headphone / speaker driver
  es_w(0x1C, 0x6A);                    // ADC EQ bypass, DC offset cancel
  es_w(0x37, 0x08);                    // DAC EQ bypass
  es_w(0x17, 0xC8);                    // ADC volume
  audio_set_mic_gain(g_cfg.mic_gain);  // REG14: analog mic + PGA gain
  audio_set_volume(g_cfg.speaker_vol);
  uint8_t id[2] = {0, 0};
  i2c_read_reg(ADDR_ES8311, 0xFD, id, 1);
  i2c_read_reg(ADDR_ES8311, 0xFE, id + 1, 1);
  Serial.printf("[audio] ES8311 chip id %02X%02X (expect 8311), volume %u%%\n", id[0], id[1], g_cfg.speaker_vol);
}

void audio_set_mic_gain(uint8_t g) { es_w(0x14, 0x10 | constrain(g, 0, 10)); }
// REG32 is the DAC volume in 0.5 dB steps (0xBF = 0 dB). Mapped as Espressif's es8311_voice_volume_set:
// the old linear 0..0xBF put 70% at about -29 dB, near silent on this speaker.
void audio_set_volume(uint8_t pct) {
  s_vol = constrain(pct, 0, 100);
  es_w(0x32, s_vol == 0 ? 0 : (uint8_t)(s_vol * 256 / 100 - 1));
}
void audio_pa_enable(bool on) { digitalWrite(PIN_PA_EN, on ? HIGH : LOW); }

static void fft_spectrum(const int16_t *x) {
  static float re[FFT_N], im[FFT_N];
  for (int i = 0; i < FFT_N; i++) {
    re[i] = x[i] * (0.5f - 0.5f * cosf(2 * PI * i / (FFT_N - 1)));
    im[i] = 0;
  }
  for (int i = 1, j = 0; i < FFT_N; i++) {
    int bit = FFT_N >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) { std::swap(re[i], re[j]); }
  }
  for (int len = 2; len <= FFT_N; len <<= 1) {
    float ang = -2 * PI / len, wr = cosf(ang), wi = sinf(ang);
    for (int i = 0; i < FFT_N; i += len) {
      float cr = 1, ci = 0;
      for (int k = 0; k < len / 2; k++) {
        int a = i + k, b = i + k + len / 2;
        float tr = re[b] * cr - im[b] * ci, ti = re[b] * ci + im[b] * cr;
        re[b] = re[a] - tr; im[b] = im[a] - ti;
        re[a] += tr; im[a] += ti;
        float nr = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = nr;
      }
    }
  }
  // 16 bars, log-ish grouping over bins 1..127 (speech band weighted)
  static const uint8_t edges[17] = {1, 2, 3, 4, 6, 8, 10, 13, 17, 22, 28, 36, 46, 60, 82, 105, 128};
  for (int b = 0; b < 16; b++) {
    float s = 0;
    for (int k = edges[b]; k < edges[b + 1]; k++) s += sqrtf(re[k] * re[k] + im[k] * im[k]);
    s /= (edges[b + 1] - edges[b]);
    float v = constrain(log10f(s + 1) / 4.2f, 0.f, 1.f);
    s_bars[b] = max(v, s_bars[b] * 0.85f);  // fast attack, slow decay
  }
}

static void capture_task(void *) {
  static int32_t raw[512];     // 256 frames stereo 16-bit packed as 32-bit
  static int16_t mono[FFT_N];
  for (;;) {
    size_t got = 0;
    i2s_read(I2S_PORT, raw, sizeof(raw), &got, portMAX_DELAY);
    int frames = got / 4;
    int16_t *st = (int16_t *)raw;
    float sum = 0;
    for (int i = 0; i < frames && i < FFT_N; i++) { mono[i] = st[i * 2]; sum += (float)mono[i] * mono[i]; }
    if (frames >= FFT_N) {
      s_mic_lvl = constrain(sqrtf(sum / FFT_N) / 6000.0f, 0.f, 1.f);
      fft_spectrum(mono);
    }
    CaptureMode m = s_mode;
    if (m == CAP_REC && !s_paused) {
      for (int i = 0; i < frames; i++) {
        size_t next = (s_head + 2) % RING_SIZE;
        if (next == s_tail) break;  // overrun (SD stalled)
        *(int16_t *)(s_ring + s_head) = st[i * 2];
        s_head = next;
      }
      s_rec_samples += frames;
    } else if (m == CAP_PTT && s_ptt) {
      for (int i = 0; i < frames && s_ptt_n < PTT_MAX_SAMPLES; i++) s_ptt[s_ptt_n++] = st[i * 2];
    } else {
      for (int i = 0; i < 16; i++) s_bars[i] *= 0.9f;
    }
  }
}

static void wav_header(uint8_t *h, uint32_t data_bytes) {
  memcpy(h, "RIFF", 4); *(uint32_t *)(h + 4) = 36 + data_bytes;
  memcpy(h + 8, "WAVEfmt ", 8); *(uint32_t *)(h + 16) = 16;
  *(uint16_t *)(h + 20) = 1; *(uint16_t *)(h + 22) = 1;
  *(uint32_t *)(h + 24) = REC_SAMPLE_RATE; *(uint32_t *)(h + 28) = REC_SAMPLE_RATE * 2;
  *(uint16_t *)(h + 32) = 2; *(uint16_t *)(h + 34) = 16;
  memcpy(h + 36, "data", 4); *(uint32_t *)(h + 40) = data_bytes;
}

static size_t ring_avail() { return (s_head + RING_SIZE - s_tail) % RING_SIZE; }

static void sd_writer_task(void *) {
  static uint8_t blk[SD_BLOCK];
  for (;;) {
    bool recording = s_mode == CAP_REC && s_wav;
    if (recording && ring_avail() >= SD_BLOCK) {
      for (size_t i = 0; i < SD_BLOCK; i++) { blk[i] = s_ring[s_tail]; s_tail = (s_tail + 1) % RING_SIZE; }
      s_wav.write(blk, SD_BLOCK);
    } else {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
}

bool rec_start() {
  if (s_mode != CAP_OFF || !sd_ready()) return false;
  s_base = rtc_stamp();
  s_wav = SD_MMC.open(sd_wav_path(s_base), FILE_WRITE);
  if (!s_wav) return false;
  uint8_t h[44] = {0};
  wav_header(h, 0);
  s_wav.write(h, 44);
  s_head = s_tail = 0; s_rec_samples = 0; s_paused = false; s_flags.clear();
  s_rec_start_ms = millis();
  String start = rtc_iso();
  sd_sidecar_update(s_base, [&](JsonDocument &d) {
    d["start"] = start; d["sample_rate"] = REC_SAMPLE_RATE; d["upload_status"] = "none";
    d["highlights"].to<JsonArray>();
  });
  power_set_recording(true);
  s_mode = CAP_REC;
  return true;
}

void rec_pause(bool p) { s_paused = p; }

bool rec_stop() {
  if (s_mode != CAP_REC) return false;
  s_mode = CAP_OFF;
  vTaskDelay(pdMS_TO_TICKS(50));
  // drain remaining ring data
  while (ring_avail() > 0) {
    uint8_t b[512];
    size_t n = min(ring_avail(), sizeof b);
    for (size_t i = 0; i < n; i++) { b[i] = s_ring[s_tail]; s_tail = (s_tail + 1) % RING_SIZE; }
    s_wav.write(b, n);
  }
  // position(), not size(): size() of a file still open for writing can be stale (0), which wrapped to
  // a 4 GB data length in the header.
  uint32_t pos = s_wav.position();
  uint32_t data = pos > 44 ? pos - 44 : 0;
  uint8_t h[44];
  wav_header(h, data);
  s_wav.seek(0);
  s_wav.write(h, 44);
  s_wav.close();
  uint32_t dur = data / (REC_SAMPLE_RATE * 2);
  Serial.printf("[rec] saved %s: %u bytes, %u s\n", sd_wav_path(s_base).c_str(), (unsigned)data, (unsigned)dur);
  String end = rtc_iso();
  sd_sidecar_update(s_base, [&](JsonDocument &d) { d["end"] = end; d["duration_s"] = dur; });
  power_set_recording(false);
  if (g_cfg.auto_sync) sd_queue_add(s_base);
  return true;
}

bool rec_active() { return s_mode == CAP_REC; }
bool rec_paused() { return s_paused; }
uint32_t rec_elapsed_s() { return s_rec_samples / REC_SAMPLE_RATE; }
String rec_current_base() { return s_base; }

void rec_flag_moment() {
  if (s_mode != CAP_REC) return;
  uint32_t t = rec_elapsed_s();
  String iso = rtc_iso();
  sd_sidecar_update(s_base, [&](JsonDocument &d) {
    JsonObject o = d["highlights"].as<JsonArray>().add<JsonObject>();
    o["offset_s"] = t; o["time"] = iso;
  });
}

bool ptt_reserve() {
  if (!s_ptt) s_ptt = (int16_t *)heap_caps_malloc(PTT_MAX_SAMPLES * 2, MALLOC_CAP_SPIRAM);
  return s_ptt != nullptr;
}
const int16_t *ptt_live(size_t &n) {
  n = s_ptt_n;
  return s_ptt;
}

void ptt_start() {
  if (!ptt_reserve() || s_mode != CAP_OFF) return;
  s_ptt_n = 0;
  s_mode = CAP_PTT;
}
int16_t *ptt_stop(size_t &n) {
  if (s_mode == CAP_PTT) s_mode = CAP_OFF;
  vTaskDelay(pdMS_TO_TICKS(30));
  n = s_ptt_n;
  return s_ptt;
}

void audio_play_pcm(const int16_t *pcm, size_t n, int ch, int src_rate) {
  if (!s_spk_mx) return;
  xSemaphoreTake(s_spk_mx, portMAX_DELAY);
  s_playing = true;
  audio_pa_enable(true);
  static int16_t out[512 * 2];
  const float step = (float)src_rate / REC_SAMPLE_RATE;
  size_t frames = n / ch;
  float pos = 0;
  while (pos < frames && !s_stop_play) {
    int o = 0;
    double sum = 0;
    while (o < 512 && pos < frames) {
      size_t i = (size_t)pos;
      float frac = pos - i;
      int16_t a = pcm[i * ch], b = (i + 1 < frames) ? pcm[(i + 1) * ch] : a;
      int16_t v = a + (int16_t)((b - a) * frac);
      out[o * 2] = out[o * 2 + 1] = v;
      sum += (double)v * v;
      o++; pos += step;
    }
    s_spk_lvl = constrain(sqrt(sum / max(o, 1)) / 8000.0, 0.0, 1.0);
    size_t w;
    i2s_write(I2S_PORT, out, o * 4, &w, portMAX_DELAY);
  }
  s_spk_lvl = 0;
  s_playing = false;
  xSemaphoreGive(s_spk_mx);
}

void audio_stop_playback() { s_stop_play = true; }
void audio_playback_reset() { s_stop_play = false; }
bool audio_is_playing() { return s_playing; }
bool audio_is_busy() { return s_playing || s_mode != CAP_OFF; }

static void wav_play_task(void *arg) {
  String *path = (String *)arg;
  File f = SD_MMC.open(*path, FILE_READ);
  Serial.printf("[audio] play %s: %s\n", path->c_str(), f ? (String(f.size()) + " bytes").c_str() : "cannot open");
  delete path;
  if (f) {
    f.seek(44);
    static int16_t buf[2048];
    s_stop_play = false;
    int n;
    while (!s_stop_play && (n = f.read((uint8_t *)buf, sizeof buf)) > 0)
      audio_play_pcm(buf, n / 2, 1, REC_SAMPLE_RATE);
    f.close();
  }
  s_stop_play = false;
  audio_pa_enable(false);
  vTaskDelete(nullptr);
}

// UI click: ~25 ms decaying 2.5 kHz tone, played by its own task so the LVGL task never blocks.
static TaskHandle_t s_click_task;

static void click_task(void *) {
  static int16_t tone[400 * 2], silence[256 * 2] = {};
  for (int i = 0; i < 400; i++)
    tone[i * 2] = tone[i * 2 + 1] = (int16_t)(9000.0f * expf(-i / 90.0f) * sinf(2 * PI * 2500 * i / REC_SAMPLE_RATE));
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (audio_is_busy() || !xSemaphoreTake(s_spk_mx, 0)) continue;  // never tick into a recording or over speech
    audio_pa_enable(true);
    size_t w;
    i2s_write(I2S_PORT, tone, sizeof tone, &w, portMAX_DELAY);
    for (int i = 0; i < 8; i++) i2s_write(I2S_PORT, silence, sizeof silence, &w, portMAX_DELAY);  // flush DMA before PA off
    audio_pa_enable(false);
    xSemaphoreGive(s_spk_mx);
  }
}

void audio_click() {
  if (s_click_task && g_cfg.touch_sound) xTaskNotifyGive(s_click_task);
}

void audio_play_wav_file(const String &path) {
  s_stop_play = false;
  xTaskCreatePinnedToCore(wav_play_task, "wavplay", 6144, new String(path), 3, nullptr, CORE_NET);
}

float audio_mic_level() { return s_mic_lvl; }
float audio_spk_level() { return s_spk_lvl; }
void audio_spectrum(float bars[16]) { memcpy(bars, s_bars, sizeof s_bars); }

bool audio_begin() {
  s_ring = (uint8_t *)heap_caps_malloc(RING_SIZE, MALLOC_CAP_SPIRAM);
  if (!s_ring) return false;
  s_spk_mx = xSemaphoreCreateMutex();
  pinMode(PIN_PA_EN, OUTPUT);
  audio_pa_enable(false);

  i2s_config_t cfg = {};
  cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX | I2S_MODE_RX);
  cfg.sample_rate = REC_SAMPLE_RATE;
  cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
  cfg.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  cfg.dma_buf_count = 8;
  cfg.dma_buf_len = 256;
  cfg.use_apll = false;
  cfg.tx_desc_auto_clear = true;
  cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  if (i2s_driver_install(I2S_PORT, &cfg, 0, nullptr) != ESP_OK) return false;
  i2s_pin_config_t pins = {};
  pins.mck_io_num = I2S_MCLK; pins.bck_io_num = I2S_BCLK; pins.ws_io_num = I2S_WS;
  pins.data_out_num = I2S_DOUT; pins.data_in_num = I2S_DIN;
  i2s_set_pin(I2S_PORT, &pins);

  if (!i2c_probe(ADDR_ES8311)) { Serial.println("ES8311 missing"); return false; }
  es8311_init();

  xTaskCreatePinnedToCore(capture_task, "i2s_cap", 6144, nullptr, 6, nullptr, CORE_NET);
  xTaskCreatePinnedToCore(sd_writer_task, "sd_wr", 4096, nullptr, 4, &s_sd_task, CORE_NET);
  xTaskCreatePinnedToCore(click_task, "click", 3072, nullptr, 3, &s_click_task, CORE_NET);
  return true;
}
