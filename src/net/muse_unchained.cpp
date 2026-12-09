#include "muse_unchained.h"
#include <HTTPClient.h>
#include "http_util.h"
#include "muse_tts.h"
#include "meetings_sync.h"
#include "wifi_manager.h"
#include "hw/audio_codec.h"
#include "hw/power_imu.h"
#include "settings.h"
#include "board_config.h"

static volatile MuseState s_state = MuseState::Idle;
static volatile MuseAuth s_auth = MuseAuth::Unknown;
static String s_reply, s_transcript;
static void (*s_err_cb)(const char *) = nullptr;
static QueueHandle_t s_q;

struct Job { int16_t *pcm; size_t n; String *text; };

MuseState muse_state() { return power_is_napping() ? MuseState::Sleeping : s_state; }
MuseAuth muse_auth() { return s_auth; }
String muse_last_reply() { return s_reply; }
String muse_last_transcript() { return s_transcript; }
void muse_set_error_cb(void (*cb)(const char *)) { s_err_cb = cb; }
static void err(const char *m) { if (s_err_cb) s_err_cb(m); }

void muse_ptt_begin() {
  if (s_state != MuseState::Idle && s_state != MuseState::Speaking) return;
  muse_interrupt();
  ptt_start();
  s_state = MuseState::Listening;
  power_note_activity();
}

void muse_ptt_end() {
  if (s_state != MuseState::Listening) return;
  size_t n;
  int16_t *pcm = ptt_stop(n);
  if (n < REC_SAMPLE_RATE / 4) { s_state = MuseState::Idle; return; }  // ignore taps < 250 ms
  s_state = MuseState::Thinking;
  Job j{pcm, n, nullptr};
  xQueueSend(s_q, &j, 0);
}

void muse_ask_text(const String &t) {
  s_state = MuseState::Thinking;
  Job j{nullptr, 0, new String(t)};
  xQueueSend(s_q, &j, 0);
}

void muse_interrupt() { audio_stop_playback(); }

// Local tool bridge: voice commands that control the recorder / meetings service.
static bool handle_local_intent(const String &spoken, String &reply) {
  String t = spoken; t.toLowerCase();
  if (t.indexOf("start recording") >= 0 || t.indexOf("record a meeting") >= 0 || t.indexOf("record this meeting") >= 0) {
    reply = rec_start() ? "Okay, recording has started." : "I could not start recording.";
    return true;
  }
  if (t.indexOf("stop recording") >= 0 || t.indexOf("end the meeting") >= 0) {
    reply = rec_stop() ? "Recording saved." : "Nothing is recording.";
    return true;
  }
  if (t.indexOf("bookmark") >= 0 || t.indexOf("flag this") >= 0 || t.indexOf("mark this moment") >= 0) {
    if (!rec_active()) { reply = "There is no active recording to bookmark."; return true; }
    rec_flag_moment();
    meetings_push_bookmark(rec_current_base(), rec_elapsed_s(), "Voice bookmark");
    reply = "Bookmarked.";
    return true;
  }
  if (t.indexOf("summarize my last meeting") >= 0 || t.indexOf("summarise my last meeting") >= 0) {
    String r = meetings_list_recent(1);
    reply = r.isEmpty() ? "I could not reach your meetings service." : r;
    return true;
  }
  return false;
}

static void deliver(String reply) {
  s_reply = reply;
  s_state = MuseState::Speaking;
  tts_speak(reply);  // silent fallback: the reply card already shows the text
  s_state = MuseState::Idle;
}

static bool check_auth(int code) {
  if (code == 401 || code == 403) {
    s_auth = MuseAuth::CookieExpired;
    err("Muse cookie expired - refresh via web portal");
    return false;
  }
  if (code >= 200 && code < 300) { s_auth = MuseAuth::Ok; return true; }
  if (code < 0) s_auth = MuseAuth::Offline;
  return false;
}

static String build_multipart(const String &boundary, const String &prompt, const int16_t *pcm, size_t n,
                              uint8_t **out, size_t *outLen) {
  String head = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"instruction\"\r\n\r\n" + prompt +
                "\r\n--" + boundary + "\r\nContent-Disposition: form-data; name=\"audio\"; filename=\"note.wav\"\r\n"
                "Content-Type: audio/wav\r\n\r\n";
  String tail = "\r\n--" + boundary + "--\r\n";
  size_t dataBytes = n * 2;
  *outLen = head.length() + 44 + dataBytes + tail.length();
  *out = (uint8_t *)heap_caps_malloc(*outLen, MALLOC_CAP_SPIRAM);
  if (!*out) return "";
  uint8_t *p = *out;
  memcpy(p, head.c_str(), head.length()); p += head.length();
  uint32_t v;
  memcpy(p, "RIFF", 4); v = 36 + dataBytes; memcpy(p + 4, &v, 4);
  memcpy(p + 8, "WAVEfmt ", 8); v = 16; memcpy(p + 16, &v, 4);
  uint16_t s16 = 1; memcpy(p + 20, &s16, 2); memcpy(p + 22, &s16, 2);
  v = REC_SAMPLE_RATE; memcpy(p + 24, &v, 4); v *= 2; memcpy(p + 28, &v, 4);
  s16 = 2; memcpy(p + 32, &s16, 2); s16 = 16; memcpy(p + 34, &s16, 2);
  memcpy(p + 36, "data", 4); v = dataBytes; memcpy(p + 40, &v, 4);
  p += 44;
  memcpy(p, pcm, dataBytes); p += dataBytes;
  memcpy(p, tail.c_str(), tail.length());
  return "ok";
}

static String extract_reply(HTTPClient &http, String &transcript) {
  JsonDocument d(psram_alloc());
  if (deserializeJson(d, http.getString())) return "";
  transcript = d["transcript"] | d["input"] | "";
  String r = d["reply"] | d["response"] | d["text"] | d["message"] | "";
  return r;
}

static void process(Job &j) {
  if (g_cfg.muse_cookie.isEmpty()) { s_state = MuseState::Idle; err("No Muse cookie set - use web portal"); return; }
  if (!wifi_wait_ready(5000)) { s_auth = MuseAuth::Offline; s_state = MuseState::Idle; err("Offline"); return; }

  WiFiClientSecure tls;
  tls_prepare(tls);
  HTTPClient http;
  http.setTimeout(30000);
  bool voice = j.pcm != nullptr;
  http.begin(tls, String(MUSE_BASE_URL) + (voice ? MUSE_VOICE_PATH : MUSE_TEXT_PATH));
  http.addHeader("Cookie", g_cfg.muse_cookie);
  http.addHeader("User-Agent", "MuseBuddy-ESP32S3/1.0");
  const String prompt = MUSE_VOICE_NOTE_INSTRUCTION;
  int code;
  uint8_t *body = nullptr;
  if (voice) {
    size_t len;
    String boundary = "----musebuddy" + String(millis());
    build_multipart(boundary, prompt, j.pcm, j.n, &body, &len);
    if (!body) { s_state = MuseState::Idle; return; }
    http.addHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
    code = http.POST(body, len);
  } else {
    JsonDocument r;
    r["message"] = *j.text + "\n\n" + prompt;
    String s; serializeJson(r, s);
    http.addHeader("Content-Type", "application/json");
    code = http.POST(s);
    delete j.text;
  }
  heap_caps_free(body);

  if (!check_auth(code)) {
    http.end();
    if (code != 401 && code != 403) { s_reply = "Sorry, I could not reach Muse."; }
    s_state = MuseState::Idle;
    return;
  }
  String transcript;
  String reply = extract_reply(http, transcript);
  http.end();
  s_transcript = transcript;

  String local;
  if (!transcript.isEmpty() && handle_local_intent(transcript, local)) reply = local;
  if (reply.isEmpty()) reply = "I did not get a reply.";
  deliver(reply);
}

static void muse_task(void *) {
  Job j;
  for (;;)
    if (xQueueReceive(s_q, &j, portMAX_DELAY)) process(j);
}

void muse_begin() {
  s_q = xQueueCreate(4, sizeof(Job));
  xTaskCreatePinnedToCore(muse_task, "muse", 16384, nullptr, 3, nullptr, CORE_NET);
}
