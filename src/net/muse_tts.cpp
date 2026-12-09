#include "muse_tts.h"
#include <HTTPClient.h>
#include <MP3DecoderHelix.h>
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

static void on_pcm(MP3FrameInfo &info, short *pcm, size_t len, void *) {
  audio_play_pcm(pcm, len, info.nChans, info.samprate);
}

bool tts_speak(const String &raw) {
  if (!g_cfg.tts_enabled || g_cfg.tts_url.isEmpty()) return false;
  String text = tts_clean_text(raw);
  if (text.isEmpty() || !wifi_wait_ready(3000)) return false;

  JsonDocument req;
  req["model"] = g_cfg.tts_model;
  req["input"] = text;
  req["voice"] = g_cfg.tts_voice;
  req["response_format"] = "mp3";
  String body;
  serializeJson(req, body);

  WiFiClientSecure tls;
  HTTPClient http;
  bool began = g_cfg.tts_url.startsWith("https") ? (tls_prepare(tls), http.begin(tls, g_cfg.tts_url))
                                                 : http.begin(g_cfg.tts_url);
  if (!began) return false;
  http.setTimeout(30000);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  if (code != 200) { Serial.printf("TTS HTTP %d\n", code); http.end(); return false; }

  const size_t CH = 4096;
  uint8_t *buf = (uint8_t *)heap_caps_malloc(CH, MALLOC_CAP_SPIRAM);
  // Helix keeps big decode state; allocate on the heap rather than the task stack.
  auto *dec = new libhelix::MP3DecoderHelix();
  if (!buf || !dec) { delete dec; free(buf); http.end(); return false; }
  dec->setDataCallback(on_pcm);
  dec->begin();

  WiFiClient *s = http.getStreamPtr();
  int remaining = http.getSize();  // -1 when chunked
  uint32_t lastData = millis();
  while (http.connected() && (remaining > 0 || remaining == -1)) {
    size_t avail = s->available();
    if (avail) {
      int n = s->readBytes(buf, min(avail, CH));
      if (n <= 0) break;
      if (remaining > 0) remaining -= n;
      dec->write(buf, n);
      lastData = millis();
    } else {
      if (millis() - lastData > 8000) break;
      vTaskDelay(pdMS_TO_TICKS(5));
    }
  }
  dec->end();
  delete dec;
  heap_caps_free(buf);
  http.end();
  audio_pa_enable(false);
  return true;
}
