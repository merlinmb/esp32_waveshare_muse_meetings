#include "meetings_sync.h"
#include <HTTPClient.h>
#include <SD_MMC.h>
#include "http_util.h"
#include "wifi_manager.h"
#include "hw/sd_storage.h"
#include "hw/audio_codec.h"
#include "settings.h"
#include "board_config.h"
#include "stt/oido_stt.h"

static std::function<void(const String &)> s_toast;
static volatile bool s_busy = false;

void meetings_set_toast(std::function<void(const String &)> cb) { s_toast = cb; }
static void toast(const String &s) { if (s_toast) s_toast(s); }
size_t meetings_pending() { return sd_queue_size() + (s_busy ? 1 : 0); }
void meetings_enqueue(const String &base) { sd_queue_add(base); }

static bool http_begin(HTTPClient &http, WiFiClientSecure &tls, const String &url) {
  if (url.startsWith("https")) { tls_prepare(tls); return http.begin(tls, url); }
  return http.begin(url);
}

// Upload protocol of the meeting-buddy server (server/receive_and_transcribe.py): resumable chunks.
//   GET  /upload/status?name=<file>  -> "<bytes the server already has>"
//   POST /upload/chunk  X-File-Name, X-Chunk-Offset, X-Upload-Final: 0|1, raw bytes as the body
//        -> 200 "<bytes now held>[ COMPLETE <meeting id>]", or 409 "<bytes held>" when our offset is off
// Every request carries X-Upload-Token (the server's UPLOAD_TOKEN). Responses are plain text.
static const size_t UPLOAD_CHUNK_BYTES = 256 * 1024;  // as the reference device
static const int UPLOAD_MAX_RETRIES = 3;

static String server_base() {
  String u = g_cfg.meetings_url;
  while (u.endsWith("/")) u.remove(u.length() - 1);
  if (u.endsWith("/upload")) u.remove(u.length() - 7);  // a full upload URL works too
  return u;
}

static void auth_headers(HTTPClient &http) {
  http.addHeader("X-Upload-Token", g_cfg.meetings_key);
  http.addHeader("X-Device-ID", device_id());
}

// Bytes of this file the server already has, or -1 if it could not be asked.
static long remote_offset(WiFiClientSecure &tls, const String &file) {
  HTTPClient http;
  if (!http_begin(http, tls, server_base() + "/upload/status?name=" + file)) return -1;
  http.setTimeout(15000);
  auth_headers(http);
  int code = http.GET();
  long n = code == 200 ? http.getString().toInt() : -1;
  if (code != 200) Serial.printf("[sync] status query: %s\n", code < 0 ? HTTPClient::errorToString(code).c_str() : ("HTTP " + String(code)).c_str());
  http.end();
  return n;
}

static void send_moments(const String &base, long meeting_id);

static bool upload_one(const String &base) {
  String path = sd_wav_path(base), file = base + ".wav";
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) { Serial.printf("[sync] %s: cannot open %s\n", base.c_str(), path.c_str()); return false; }
  size_t size = f.size();
  WiFiClientSecure tls;
  long start = remote_offset(tls, file);
  size_t off = start > 0 ? (size_t)start : 0;  // unknown: start at 0, a 409 corrects it
  Serial.printf("[sync] uploading %s (%u bytes, server has %ld) to %s\n", file.c_str(), (unsigned)size, start,
                server_base().c_str());
  uint32_t t0 = millis();
  long meeting_id = -1;
  bool done = start >= 0 && off >= size;  // finished by an earlier attempt whose last reply we never saw
  int fails = 0;
  while (!done) {
    while (oido_stt_busy()) vTaskDelay(pdMS_TO_TICKS(200));  // leave the CPU and Wi-Fi to on-chip STT until its text is sent
    size_t n = min(UPLOAD_CHUNK_BYTES, size - off);
    bool last = off + n >= size;
    HTTPClient http;
    if (!http_begin(http, tls, server_base() + "/upload/chunk")) break;
    http.setTimeout(30000);
    auth_headers(http);
    http.addHeader("X-File-Name", file);
    http.addHeader("X-Chunk-Offset", String((unsigned)off));
    http.addHeader("X-Upload-Final", last ? "1" : "0");
    http.addHeader("Content-Type", "application/octet-stream");
    f.seek(off);
    int code = http.sendRequest("POST", &f, n);
    String body = code > 0 ? http.getString() : "";
    http.end();
    long held = body.length() ? body.toInt() : -1;
    if (code == 200 && held == (long)(off + n)) {
      off += n;
      fails = 0;
      int c = body.indexOf("COMPLETE");
      if (c >= 0) { meeting_id = body.substring(c + 8).toInt(); if (meeting_id <= 0) meeting_id = -1; done = true; }
      else if (last) done = true;
      continue;
    }
    if (code == 409 && held >= 0) {  // the server's byte count wins: resync and carry on
      Serial.printf("[sync] server has %ld bytes, not %u: resuming there\n", held, (unsigned)off);
      off = (size_t)held;
      if (off >= size) done = true;
      continue;
    }
    Serial.printf("[sync] chunk at %u failed: %s %s\n", (unsigned)off,
                  code < 0 ? HTTPClient::errorToString(code).c_str() : ("HTTP " + String(code)).c_str(),
                  body.substring(0, 120).c_str());
    if (code == 401 || ++fails > UPLOAD_MAX_RETRIES) break;
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
  f.close();
  Serial.printf("[sync] %s: %s, %u of %u bytes, %lu ms\n", file.c_str(), done ? "uploaded" : "stopped",
                (unsigned)off, (unsigned)size, (unsigned long)(millis() - t0));
  if (done && meeting_id > 0) send_moments(base, meeting_id);
  if (done) {
    sd_sidecar_update(base, [&](JsonDocument &d) {
      d["upload_status"] = "synced";
      if (meeting_id > 0) d["meeting_id"] = meeting_id;
    });
  } else {
    sd_sidecar_update(base, [](JsonDocument &d) { d["upload_status"] = "error"; });
  }
  return done;
}

// "Upload recordings" (Settings): queue every recording not yet on the server, upload now, and
// report once when the queue is done or blocked.
static TaskHandle_t s_task;
static volatile bool s_push_req = false, s_push_active = false;

void meetings_push_all() {
  if (s_push_active) return;
  s_push_active = s_push_req = true;
  if (s_task) xTaskNotifyGive(s_task);
}
bool meetings_push_active() { return s_push_active; }

static void push_finish(const String &msg) {
  if (!s_push_active) return;
  Serial.printf("[sync] upload all: %s\n", msg.c_str());
  toast(msg);
  s_push_active = false;
}

// Logs why queued recordings are waiting, once per change of reason.
static void waiting(const char *why) {
  static const char *last = nullptr;
  if (why != last && why) Serial.printf("[sync] %u queued, waiting: %s\n", (unsigned)sd_queue_size(), why);
  last = why;
  if (why) push_finish(String("Upload waiting: ") + why);
}

static void sync_task(void *) {
  uint32_t backoff = 5000;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(backoff));  // a push request wakes it early
    backoff = 5000;
    if (s_push_req && sd_ready()) {
      s_push_req = false;
      int n = 0;
      for (const RecInfo &r : sd_list_recordings())
        if (r.sync != SyncState::Synced) { sd_queue_add(r.name); n++; }
      Serial.printf("[sync] upload all: %d recordings to upload\n", n);
      if (n == 0 && sd_queue_size() == 0) { push_finish("All recordings are already uploaded"); continue; }
    }
    s_push_req = false;
    if (!sd_ready()) { waiting("no SD card"); continue; }
    if (sd_queue_size() == 0) { waiting(nullptr); push_finish("All recordings uploaded"); continue; }
    if (g_cfg.meetings_url.isEmpty()) { waiting("no meetings server URL set"); continue; }
    if (g_cfg.meetings_key.isEmpty()) { waiting("no upload token set (the server's UPLOAD_TOKEN)"); continue; }
    if (rec_active()) { waiting("recording in progress"); continue; }
    if (oido_stt_busy()) { waiting("Talk to Muse in progress"); continue; }
    if (!wifi_wait_ready(3000)) { waiting("no Wi-Fi"); continue; }
    waiting(nullptr);
    String base;
    if (!sd_queue_pop(base)) continue;
    if (!SD_MMC.exists(sd_wav_path(base))) {  // deleted since it was queued: retrying can never succeed
      Serial.printf("[sync] dropped %s from the queue: no recording on the SD card\n", base.c_str());
      continue;
    }
    s_busy = true;
    bool ok = upload_one(base);
    s_busy = false;
    if (ok) toast("Synced " + base);
    else {
      toast("Upload failed");
      push_finish("Upload failed: " + base + " (retrying in 1 min)");
      sd_queue_add(base);
      backoff = 60000;
    }
  }
}

// PSRAM stack (internal RAM is scarce): this task never touches flash.
void meetings_begin() {
  xTaskCreatePinnedToCoreWithCaps(sync_task, "sync", 12288, nullptr, 2, &s_task, CORE_NET, MALLOC_CAP_SPIRAM);
}

// ---- Reading back from the meetings server ----
// The REST endpoints the server's own mcp-server wraps, called directly with the upload token
// (UPLOAD_TOKEN has read and write access): no MCP session handshake or second token needed.

// GET or POST (when body is given) a JSON endpoint; returns the HTTP code, body in out.
static int api_call(const String &path, const String *body, String &out) {
  if (g_cfg.meetings_url.isEmpty() || g_cfg.meetings_key.isEmpty() || !wifi_wait_ready(5000)) return -1;
  WiFiClientSecure tls;
  HTTPClient http;
  if (!http_begin(http, tls, server_base() + path)) return -1;
  http.setTimeout(body ? 60000 : 15000);  // /api/ask runs an LLM on the server
  auth_headers(http);
  int code;
  if (body) { http.addHeader("Content-Type", "application/json"); code = http.POST(*body); }
  else code = http.GET();
  out = code > 0 ? http.getString() : "";
  if (code != 200) Serial.printf("[meetings] %s: %s\n", path.c_str(), code < 0 ? HTTPClient::errorToString(code).c_str() : ("HTTP " + String(code)).c_str());
  http.end();
  return code;
}

String meetings_list_recent(int n) {
  String body;
  if (api_call("/api/notes", nullptr, body) != 200) return "";
  JsonDocument filter;
  filter["notes"][0]["title"] = true;
  filter["notes"][0]["recorded_at"] = true;
  filter["notes"][0]["duration_seconds"] = true;
  JsonDocument d(psram_alloc());
  if (deserializeJson(d, body, DeserializationOption::Filter(filter))) return "";
  String out;
  int i = 0;
  for (JsonObject m : d["notes"].as<JsonArray>()) {
    if (i++ >= n) break;
    String when = m["recorded_at"] | "";
    out += "- " + String(m["title"] | "Untitled") + " (" + when.substring(0, 16) + ", " +
           String((int)((m["duration_seconds"] | 0.0) / 60 + 0.5)) + " min)\n";
  }
  return out.length() ? out : "No processed meetings yet.";
}

String meetings_search_notes(const String &q) {
  JsonDocument a;
  a["question"] = q;
  String req, body;
  serializeJson(a, req);
  if (api_call("/api/ask", &req, body) != 200) return "";
  JsonDocument d(psram_alloc());
  if (deserializeJson(d, body)) return "";
  return d["answer"] | "";
}

// Flagged moments go up after the upload: the server has no meeting to attach them to before then.
static void send_moments(const String &base, long meeting_id) {
  JsonDocument d;
  if (!sd_sidecar_load(base, d) || !d["highlights"].is<JsonArray>() || d["highlights"].size() == 0) return;
  JsonDocument a;
  JsonArray offs = a["offsets_ms"].to<JsonArray>();
  for (JsonObject h : d["highlights"].as<JsonArray>()) offs.add((uint32_t)(h["offset_s"] | 0) * 1000);
  String req, body;
  serializeJson(a, req);
  int code = api_call("/api/meetings/" + String(meeting_id) + "/moments", &req, body);
  Serial.printf("[sync] %u flagged moments: %s\n", (unsigned)offs.size(), code == 200 ? "sent" : "not sent");
}

String meetings_summary(const String &base) {
  JsonDocument d(psram_alloc());
  sd_sidecar_load(base, d);
  long id = d["meeting_id"] | 0L;
  if (id <= 0) return "Not uploaded yet.";
  String body;
  int code = api_call("/api/notes/" + String(id), nullptr, body);  // the processed note, as markdown
  if (code == 404) return "Still being transcribed on the server - try again in a few minutes.";
  if (code != 200) return "Could not reach the meetings server.";
  if (body.length() > 6000) body = body.substring(0, 6000) + "\n...";
  return body;
}
