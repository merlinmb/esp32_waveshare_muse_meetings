#include "muse_tts.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <MP3DecoderHelix.h>
#include <freertos/stream_buffer.h>
#include "board_config.h"
#include "http_util.h"
#include "wifi_manager.h"
#include "hw/audio_codec.h"
#include "settings.h"

String tts_clean_text(const String &in) {
  String out;
  out.reserve(in.length());
  bool inCode = false;
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = in[i];
    if (c == '`') { inCode = !inCode; continue; }
    if (c == '*' || c == '#' || c == '_' || c == '>' || c == '~') continue;
    if (c >= 0xF0) { i += 3; continue; }  // 4-byte UTF-8 (emoji)
    if (c == '\n') { out += ' '; continue; }
    if (in.startsWith("http", i)) { while (i < in.length() && in[i] != ' ') i++; continue; }
    out += (char)c;
  }
  out.replace("  ", " ");
  out.trim();
  return out;
}

static uint32_t s_frames, s_rate;

static void on_pcm(MP3FrameInfo &info, short *pcm, size_t len, void *) {
  s_frames++;
  s_rate = info.samprate;
  audio_play_pcm(pcm, len, info.nChans, info.samprate);
}

// Download and playback are decoupled: the HTTP side only fills a PSRAM buffer with MP3 bytes, and a
// player task decodes and plays from it after a short prebuffer. Done in one task, any network pause
// longer than the I2S DMA queue (~128 ms) was heard as a gap, so the speech sounded choppy.
static const size_t TTS_BUF_BYTES = 256 * 1024;
static const size_t TTS_PREBUFFER = 16 * 1024;  // ~1-2 s of speech before playback starts
static StreamBufferHandle_t s_sb;
static volatile bool s_dl_done;
static uint32_t s_underruns;

static void tts_player_task(void *arg) {
  TaskHandle_t caller = (TaskHandle_t)arg;
  // Helix keeps big decode state; allocate on the heap rather than the task stack.
  auto *dec = new libhelix::MP3DecoderHelix();
  dec->setDataCallback(on_pcm);
  dec->begin();
  while (!s_dl_done && xStreamBufferBytesAvailable(s_sb) < TTS_PREBUFFER) vTaskDelay(pdMS_TO_TICKS(20));
  static uint8_t buf[2048];
  bool starved = false;
  for (;;) {
    size_t n = xStreamBufferReceive(s_sb, buf, sizeof buf, pdMS_TO_TICKS(50));
    if (n) { starved = false; dec->write(buf, n); continue; }
    if (s_dl_done && xStreamBufferIsEmpty(s_sb)) break;
    if (!starved) { starved = true; s_underruns++; }
  }
  dec->end();
  delete dec;
  xTaskNotifyGive(caller);
  vTaskDelete(nullptr);
}

// Queues the response body for the player task.
class BufferSink : public Stream {  // write-only: writeToStream() takes a Stream
 public:
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t *p, size_t n) override {
    bytes += n;
    for (size_t off = 0; off < n;) off += xStreamBufferSend(s_sb, p + off, n - off, portMAX_DELAY);
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  size_t bytes = 0;
};

// Reads the response body into the sink, undoing chunked transfer encoding (Kokoro streams its MP3
// chunked through Cloudflare). Replaces HTTPClient::writeToStream(), which gave up mid-reply with
// "read Timeout" on a chunk header it could not read and never said which; this one waits for data
// (30 s without any ends it), skips stray blank lines and logs where a stream broke.
static const uint32_t BODY_IDLE_MS = 30000;

// Waits for at least one byte; false if the connection closed or went quiet.
static bool wait_data(WiFiClient *c) {
  uint32_t t = millis();
  while (c->available() <= 0) {
    if (!c->connected() || millis() - t > BODY_IDLE_MS) return false;
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  return true;
}

static bool read_line(WiFiClient *c, String &line) {
  line = "";
  for (;;) {
    if (!wait_data(c)) return false;
    int ch = c->read();
    if (ch < 0) continue;
    if (ch == '\n') { line.trim(); return true; }
    if (line.length() < 100) line += (char)ch;
  }
}

static bool read_exact(WiFiClient *c, size_t n, BufferSink &sink) {
  static uint8_t buf[2048];
  while (n) {
    if (!wait_data(c)) return false;
    int got = c->read(buf, min(n, sizeof buf));
    if (got <= 0) continue;
    sink.write(buf, got);
    n -= got;
  }
  return true;
}

static bool read_body(WiFiClient *c, bool chunked, int content_len, BufferSink &sink, String &err) {
  if (!chunked) {
    if (content_len >= 0) {
      if (read_exact(c, content_len, sink)) return true;
      err = "connection ended after " + String((unsigned)sink.bytes) + " of " + String(content_len) + " bytes";
      return false;
    }
    while (wait_data(c)) read_exact(c, c->available(), sink);  // no length: read until the server closes
    return true;
  }
  unsigned chunks = 0;
  String line;
  for (;;) {
    int blanks = 0;
    do {
      if (!read_line(c, line)) {
        err = String(c->connected() ? "no data for 30 s" : "server closed the connection") + " before chunk " +
              String(chunks + 1) + " (" + String((unsigned)sink.bytes) + " bytes so far)";
        return false;
      }
    } while (line.isEmpty() && ++blanks < 4);  // tolerate a stray CRLF between chunks
    char *end = nullptr;
    unsigned long len = strtoul(line.c_str(), &end, 16);
    if (end == line.c_str()) {
      err = "bad chunk header '" + line + "' after " + String((unsigned)sink.bytes) + " bytes";
      return false;
    }
    if (len == 0) {  // last chunk: skip any trailer lines
      while (read_line(c, line) && line.length()) {}
      return true;
    }
    if (!read_exact(c, len, sink)) {
      err = "chunk " + String(chunks + 1) + " cut short after " + String((unsigned)sink.bytes) + " bytes";
      return false;
    }
    chunks++;
  }
}

// The OpenAI-compatible speech endpoint: a bare server URL gets /v1/audio/speech appended.
static String tts_endpoint() {
  String u = g_cfg.tts_url;
  while (u.endsWith("/")) u.remove(u.length() - 1);
  if (!u.endsWith("/audio/speech")) u += "/v1/audio/speech";
  return u;
}

static String s_err;
String tts_last_error() { return s_err; }
static bool fail(const String &why) {
  s_err = why;
  Serial.printf("[tts] %s\n", why.c_str());
  return false;
}

bool tts_speak(const String &raw) {
  s_err = "";
  if (!g_cfg.tts_enabled) return fail("TTS is disabled");
  if (g_cfg.tts_url.isEmpty()) return fail("no TTS server URL set");
  String text = tts_clean_text(raw);
  if (text.isEmpty()) return fail("nothing to say");
  if (!wifi_wait_ready(3000)) return fail("no Wi-Fi");

  JsonDocument req;
  req["model"] = g_cfg.tts_model;
  req["input"] = text;
  req["voice"] = g_cfg.tts_voice;
  req["response_format"] = "mp3";
  String body;
  serializeJson(req, body);

  WiFiClientSecure tls;
  HTTPClient http;
  String url = tts_endpoint();
  bool began = url.startsWith("https") ? (tls_prepare(tls), http.begin(tls, url)) : http.begin(url);
  if (!began) return fail("bad URL " + url);
  http.setTimeout(30000);
  http.addHeader("Content-Type", "application/json");
  if (g_cfg.tts_key.length()) http.addHeader("Authorization", "Bearer " + g_cfg.tts_key);
  const char *keep[] = {"Content-Type", "Transfer-Encoding"};
  http.collectHeaders(keep, 2);
  int code = http.POST(body);
  if (code != 200) {
    String why = code < 0 ? HTTPClient::errorToString(code) : "HTTP " + String(code) + (code == 401 ? " (check the API key)" : "");
    if (code < 0) {
      char eb[100] = "";
      if (url.startsWith("https") && tls.lastError(eb, sizeof eb) && eb[0]) why += String(" / TLS: ") + eb;
    }
    http.end();
    return fail(why + " - " + url);
  }

  if (!s_sb) {
    static StaticStreamBuffer_t sb_ctl;
    uint8_t *mem = (uint8_t *)heap_caps_malloc(TTS_BUF_BYTES + 1, MALLOC_CAP_SPIRAM);
    if (!mem) { http.end(); return fail("out of memory"); }
    s_sb = xStreamBufferCreateStatic(TTS_BUF_BYTES, 1, mem, &sb_ctl);
  }
  xStreamBufferReset(s_sb);
  audio_playback_reset();  // a press of Talk to Muse stops playback; that must not silence this reply
  s_dl_done = false;
  s_frames = 0;
  s_rate = 0;
  s_underruns = 0;
  ulTaskNotifyTake(pdTRUE, 0);
  // Decoding runs on the UI core, so it doesn't compete with the Wi-Fi stack on the network core.
  xTaskCreatePinnedToCore(tts_player_task, "tts_play", 8192, xTaskGetCurrentTaskHandle(), 6, nullptr, CORE_UI);
  BufferSink sink;
  uint32_t t0 = millis();
  String err;
  bool chunked = http.header("Transfer-Encoding").equalsIgnoreCase("chunked");
  bool got = read_body(http.getStreamPtr(), chunked, http.getSize(), sink, err);
  uint32_t t_dl = millis() - t0;
  s_dl_done = true;
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);  // wait for the player to finish the queued audio
  Serial.printf("[tts] %u bytes of MP3 (%s) in %lu ms, %lu frames decoded at %lu Hz, %lu underruns, %lu ms total\n",
                (unsigned)sink.bytes, http.header("Content-Type").c_str(), (unsigned long)t_dl,
                (unsigned long)s_frames, (unsigned long)s_rate, (unsigned long)s_underruns,
                (unsigned long)(millis() - t0));
  http.end();
  if (!got) { audio_pa_enable(false); return fail("download failed: " + err); }
  if (s_frames == 0) { audio_pa_enable(false); return fail("no audio decoded from " + String(sink.bytes) + " bytes"); }
  audio_pa_enable(false);
  return true;
}
