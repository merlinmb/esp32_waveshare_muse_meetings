#include "muse_unchained.h"
#include <ArduinoJson.h>
#include "http_util.h"
#include "muse_tts.h"
#include "meetings_sync.h"
#include "wifi_manager.h"
#include "hw/audio_codec.h"
#include "hw/power_imu.h"
#include "settings.h"
#include "board_config.h"
#include "muse/muse_api.h"
#include "muse/muse_ble.h"
#include "muse/muse_link.h"
#include "muse/muse_store.h"
#include "stt/oido_stt.h"

// Muse gadget session, ported from the facebookincubator/muse-gadget-sdk:
//   pair with the Muse app over BLE (muse_ble.cpp)  ->  device token  ->  GET /fetch_vms  ->
//   Noise-encrypted WSS tunnel to the VM (muse_link.cpp)  ->  link.register, chat over /chat/stream.

static volatile MuseState s_state = MuseState::Idle;
static volatile MuseAuth s_auth = MuseAuth::Unknown;
static String s_reply, s_transcript, s_status = "Starting...";
static void (*s_err_cb)(const char *) = nullptr;
static QueueHandle_t s_q;
static volatile bool s_wake = false, s_drop = false;
static SemaphoreHandle_t s_status_mx;   // guards s_status, s_reply and s_transcript (read by the UI task)
static portMUX_TYPE s_mx_init = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t status_mx() {
  if (!s_status_mx) {
    SemaphoreHandle_t m = xSemaphoreCreateMutex();
    portENTER_CRITICAL(&s_mx_init);
    if (!s_status_mx) { s_status_mx = m; m = nullptr; }
    portEXIT_CRITICAL(&s_mx_init);
    if (m) vSemaphoreDelete(m);
  }
  return s_status_mx;
}

struct Job { int16_t *pcm; size_t n; String *text; String *file = nullptr; };  // file: a text attachment

MuseState muse_state() { return power_is_napping() ? MuseState::Sleeping : s_state; }
MuseAuth muse_auth() { return s_auth; }
static String get_locked(const String &s) {
  xSemaphoreTake(status_mx(), portMAX_DELAY);
  String c = s;
  xSemaphoreGive(s_status_mx);
  return c;
}
static void set_locked(String &dst, const String &v) {
  xSemaphoreTake(status_mx(), portMAX_DELAY);
  dst = v;
  xSemaphoreGive(s_status_mx);
}
String muse_last_reply() { return get_locked(s_reply); }
String muse_last_transcript() { return get_locked(s_transcript); }
void muse_set_error_cb(void (*cb)(const char *)) { s_err_cb = cb; }
static void err(const char *m) { if (s_err_cb) s_err_cb(m); }

static void set_status(const String &s) { set_locked(s_status, s); }
String muse_status_text() { return get_locked(s_status); }

void muse_notify_pairing_changed() { s_wake = true; }
void muse_unpair() {
  muse_pairing_clear();
  s_drop = true;
  s_wake = true;
}

// On-chip speech-to-text (Oido, when enabled and loaded): the words appear on the reply card while you speak, and
// Muse gets the transcript as a text turn instead of the recording. Without it the recording is sent as before.
static volatile bool s_stt_live = false;  // this push-to-talk is being transcribed on the device

static void stt_partial(const String &t) { set_locked(s_reply, "You: " + t + "..."); }

static void stt_done(const String &t) {  // runs on the STT task
  if (t.isEmpty()) {
    set_locked(s_reply, "Sorry, I didn't catch that.");
    s_state = MuseState::Idle;
    err("No speech recognised - try again");
    return;
  }
  set_locked(s_transcript, t);
  set_locked(s_reply, "You: " + t);
  Job j{nullptr, 0, new String(t)};
  if (xQueueSend(s_q, &j, 0) != pdTRUE) { delete j.text; s_state = MuseState::Idle; err("Muse is busy - try again"); }
}

void muse_ptt_begin() {
  if (s_state != MuseState::Idle && s_state != MuseState::Speaking) return;
  if (oido_stt_loading()) { err("The speech model is still loading"); return; }
  muse_interrupt();
  ptt_start();
  s_stt_live = oido_stt_listen_start(stt_partial);
  s_state = MuseState::Listening;
  power_note_activity();
}

void muse_ptt_end() {
  if (s_state != MuseState::Listening) return;
  size_t n;
  int16_t *pcm = ptt_stop(n);
  bool stt = s_stt_live;
  s_stt_live = false;
  if (n < REC_SAMPLE_RATE / 4) {  // ignore taps < 250 ms
    if (stt) oido_stt_listen_cancel();
    s_state = MuseState::Idle;
    return;
  }
  s_state = MuseState::Thinking;
  if (stt && oido_stt_listen_finish(n, stt_done)) return;  // stt_done queues the text turn
  Job j{pcm, n, nullptr};
  xQueueSend(s_q, &j, 0);
}

static bool ask(String *text, String *file) {
  if (s_state != MuseState::Idle && s_state != MuseState::Speaking) {  // a turn is already under way
    delete text;
    delete file;
    return false;
  }
  muse_interrupt();
  s_state = MuseState::Thinking;  // before queueing: the session task sets Idle once the turn is done
  Job j{nullptr, 0, text, file};
  if (xQueueSend(s_q, &j, 0) == pdTRUE) return true;
  delete text;
  delete file;
  s_state = MuseState::Idle;
  return false;
}

bool muse_ask_text(const String &t) { return ask(new String(t), nullptr); }
bool muse_ask_with_text_file(const String &prompt, const String &content) {
  return ask(new String(prompt), new String(content));
}

void muse_interrupt() { audio_stop_playback(); }

// ---- device commands (link.invoke) -----------------------------------------------------------------

struct Invoke { String id, command, params; };
static std::vector<Invoke> s_invokes;

static void add_command(JsonObject cmds, const char *name, const char *desc, const char *opt_name, const char *opt_desc,
                        const char *opt_type, uint32_t timeout_ms) {
  JsonObject c = cmds[name].to<JsonObject>();
  c["description"] = desc;
  c["required"].to<JsonObject>();
  JsonObject o = c["optional"].to<JsonObject>();
  if (opt_name) {
    JsonObject p = o[opt_name].to<JsonObject>();
    p["type"] = opt_type;
    p["description"] = opt_desc;
  }
  c["timeout_ms"] = timeout_ms;
}

// device.guide (SDK protocols/DEVICE.md): what the device is and how to use it. At most 4096 bytes of
// Markdown; no setup steps and nothing from anyone's own setup.
static const char DEVICE_GUIDE[] =
    "# MuseBuddy\n\n"
    "A pocket meeting recorder with a 1.8 inch touch screen, a microphone and a speaker, connected to Muse "
    "over Wi-Fi.\n\n"
    "## What it can do\n\n"
    "- Records meetings to its SD card (`recorder.start`, `recorder.stop`). Recording needs an SD card.\n"
    "- Flags key moments in the active recording (`recorder.bookmark`).\n"
    "- Finished recordings are queued and uploaded to the owner's meetings service when Wi-Fi is up; "
    "`meetings.list_recent` lists them with their summaries.\n"
    "- The owner can also talk to Muse from the device: replies are shown and spoken.\n\n"
    "## Controls\n\n"
    "Swipe between screens: the home face, the recorder (large record button and level meter) and settings. "
    "The owner can start and stop recordings on the device, so check before assuming one is running.\n\n"
    "## Limits\n\n"
    "Battery powered. Uploads wait until the device is on Wi-Fi and not recording.\n";

static String build_register(String &reg_id) {
  const MuseIdentity &id = muse_identity();
  reg_id = uuid_v4();
  JsonDocument d;
  d["type"] = "req";
  d["id"] = reg_id;
  d["method"] = "link.register";
  JsonObject p = d["params"].to<JsonObject>();
  MusePairing pr;
  muse_pairing_load(pr);
  p["node_id"] = pr.node_id.length() ? pr.node_id : id.node_id();
  p["display_name"] = "MuseBuddy";
  p["platform"] = "esp32";
  p["version"] = MUSE_FW_VERSION;
  p["device_family"] = "gadget";
  p["model_id"] = MUSE_MODEL_ID;
  p["metadata"]["model_name"] = MUSE_MODEL_NAME;
  p["is_wakeup_supported"] = false;
  JsonObject cmds = p["commands_v2"].to<JsonObject>();
  add_command(cmds, "device.guide", "This device's usage guide (Markdown): what it is, its controls and limits.",
              nullptr, nullptr, nullptr, 5000);
  add_command(cmds, "recorder.start", "Start recording a meeting to the device's SD card.", nullptr, nullptr, nullptr, 15000);
  add_command(cmds, "recorder.stop", "Stop the current recording and save it. It is queued for upload to the meetings service.",
              nullptr, nullptr, nullptr, 15000);
  add_command(cmds, "recorder.bookmark", "Flag the current moment of the active recording as a key moment.", "note",
              "Short label for the bookmark.", "string", 20000);
  add_command(cmds, "meetings.list_recent", "List the most recent recorded meetings with their summaries.", "count",
              "How many meetings to list (default 5).", "integer", 30000);
  String s;
  serializeJson(d, s);
  return s;
}

static void run_invoke(MuseLink &link, const Invoke &inv) {
  JsonDocument params;
  deserializeJson(params, inv.params);
  JsonDocument r;
  r["method"] = "link.result";
  r["id"] = inv.id;
  const String &c = inv.command;
  bool ok = false;
  String error;
  JsonObject payload = r["payload"].to<JsonObject>();
  if (c == "device.guide") {
    ok = true;
    payload["format"] = "markdown";
    payload["guide"] = DEVICE_GUIDE;
  } else if (c == "recorder.start") {
    ok = rec_start();
    if (ok) payload["recording"] = true; else error = "could not start recording (is an SD card inserted?)";
  } else if (c == "recorder.stop") {
    ok = rec_stop();
    if (ok) payload["saved"] = true; else error = "nothing is recording";
  } else if (c == "recorder.bookmark") {
    if (!rec_active()) error = "there is no active recording";
    else {
      rec_flag_moment();  // sent to the meetings server with the recording
      ok = true;
      payload["flagged"] = true;
    }
  } else if (c == "meetings.list_recent") {
    String t = meetings_list_recent(constrain((int)(params["count"] | 5), 1, 20));
    ok = t.length() > 0;
    if (ok) payload["text"] = t; else error = "the meetings service is unreachable";
  } else {
    error = "unknown command";
  }
  r["ok"] = ok;
  if (!ok) { r.remove("payload"); r["error"] = error; }
  String s;
  serializeJson(r, s);
  link.sendControl(s);
  Serial.printf("[muse] invoke %s -> %s\n", c.c_str(), ok ? "ok" : "failed");
}

// ---- chat turn ---------------------------------------------------------------------------------

struct Reply {
  String id, text;
  bool done = false;
  explicit Reply(const String &i) : id(i) {}
};

static bool has(const std::vector<String> &v, const String &s) {
  for (auto &x : v) if (x == s) return true;
  return false;
}

static String first_string(JsonObjectConst o, std::initializer_list<const char *> keys) {
  for (const char *k : keys)
    if (o[k].is<const char *>()) return String(o[k].as<const char *>());
  return "";
}

// Assistant text out of a structured transcript {"messages":[{"role":"assistant","id":..,"content":[{"type":"text","text":..}]}]}
static String transcript_text(JsonVariantConst t, const String &mid) {
  if (t.is<const char *>()) return t.as<const char *>();
  String out;
  for (JsonObjectConst m : t["messages"].as<JsonArrayConst>()) {
    if (strcmp(m["role"] | "", "assistant") != 0) continue;
    if (mid.length() && strcmp(m["id"] | "", mid.c_str()) != 0) continue;
    out = "";
    for (JsonObjectConst it : m["content"].as<JsonArrayConst>())
      if (strcmp(it["type"] | "", "text") == 0 && it["text"].is<const char *>()) {
        if (out.length()) out += "\n";
        out += it["text"].as<const char *>();
      }
  }
  return out;
}

// Picks the answer to one request out of the chat's event stream (simplified muse_turn.py MuseTurn).
struct Turn {
  String line;
  std::vector<String> user_ids, held;
  std::vector<Reply> replies;
  bool acked = false, after_note = false, task_finished = false, busy = false;
  int64_t last_seq = 0, last_row_seq = 0;
  uint32_t last_activity = millis();
  String transcript;

  Reply *find(const String &id) {
    for (auto &r : replies) if (r.id == id) return &r;
    return nullptr;
  }

  void onData(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
      if (p[i] == '\n') { take(line); line = ""; }
      else if (line.length() < 262144) line += (char)p[i];
    }
  }

  void take(const String &raw) {
    if (raw.length() < 2) return;
    if (!acked) { if (held.size() < 64) held.push_back(raw); return; }
    JsonDocument d(psram_alloc());
    if (deserializeJson(d, raw) || !d.is<JsonObject>()) return;
    route(d.as<JsonObjectConst>());
  }

  void acknowledge(const std::vector<String> &ids, bool fresh) {
    user_ids = ids;
    after_note = fresh;  // a chat Muse creates for this message has nothing but its answer
    acked = true;
    last_activity = millis();
    std::vector<String> h;
    h.swap(held);
    for (auto &r : h) take(r);
  }

  void route(JsonObjectConst ev) {
    if (strcmp(ev["type"] | "", "event") != 0 || !ev["payload"].is<JsonObjectConst>()) return;
    JsonObjectConst pl = ev["payload"];
    String name = first_string(ev, {"event"});
    // Message rows (message.user / message.assistant) are numbered apart from live status and delta
    // events, so each kind keeps its own order; a repeated seq is a replay and is dropped.
    if (ev["seq"].is<int64_t>()) {
      int64_t seq = ev["seq"].as<int64_t>();
      bool row = name == "message.user" || name == "message.assistant";
      int64_t &last = row ? last_row_seq : last_seq;
      if (seq <= last) return;
      last = seq;
    }
    String mid = first_string(pl, {"message_id"});
    if (!mid.length()) mid = first_string(ev, {"message_id"});
    if (!mid.length()) mid = first_string(pl, {"id"});
    if (name == "message.user") {
      after_note = has(user_ids, mid);
      if (after_note) {
        String t = first_string(pl, {"display_text", "text", "content"});
        if (t.length()) { transcript = t; set_locked(s_transcript, t); }
      }
      return;
    }
    String parent = first_string(pl, {"reply_to_message_id", "parent_message_id"});
    if (!(after_note || has(user_ids, parent) || find(mid) || find(parent))) return;
    if (name == "agent.status" || name == "task.status") {
      // statuses naming a parent that is neither our message nor one of its replies belong to another request
      if (parent.length() && !has(user_ids, parent) && !find(parent)) return;
      status(name, pl);
    } else if (name == "delta.message_start" || name == "delta.text_append" || name == "delta.message_done" ||
               name == "message.assistant") {
      message(name, pl, mid, parent);
    }
  }

  static bool terminal(const String &s) {
    return s == "completed" || s == "failed" || s == "errored" || s == "cancelled" || s == "canceled";
  }

  void status(const String &name, JsonObjectConst pl) {
    String activity = first_string(pl, {"activity_code"}), st = first_string(pl, {"status"});
    bool term = terminal(st);
    if (name == "task.status" && st.length()) task_finished = term;
    if (activity.length()) busy = activity != "online" && activity != "idle" && !terminal(activity);
    else if (st.length()) busy = st != "idle" && !term;
    if (name == "task.status" && task_finished) busy = false;
    last_activity = millis();
  }

  void message(const String &name, JsonObjectConst pl, const String &mid, const String &parent) {
    if (strcmp(pl["role"] | "", "user") == 0 || !mid.length()) return;
    if (parent.length() && !has(user_ids, parent) && !find(parent) && !find(mid)) return;
    Reply *r = find(mid);
    if (!r) {
      if (replies.size() >= 32) return;
      replies.push_back(Reply(mid));
      r = &replies.back();
    }
    if (name == "delta.message_start") {
      // an announced reply is unfinished until its done event, so an earlier finished reply can't end the turn
    } else if (name == "delta.text_append") {
      if (!r->done && pl["text"].is<const char *>() && r->text.length() < 65536) r->text += pl["text"].as<const char *>();
    } else {
      String t = first_string(pl, {"display_text"});
      if (!t.length() && pl["transcript"]) t = transcript_text(pl["transcript"], mid);
      if (!t.length()) t = first_string(pl, {"content"});
      if (t.length()) r->text = t;
      if (name == "delta.message_done" || pl["display_text_ready"] != false) r->done = true;
    }
    last_activity = millis();
  }

  bool all_done() const {
    for (auto &r : replies) if (!r.done) return false;
    return true;
  }
  String text() const {
    String o;
    for (auto &r : replies) {
      String t = r.text;
      t.trim();
      if (!t.length()) continue;
      if (o.length()) o += "\n\n";
      o += t;
    }
    return o;
  }
  bool complete(uint32_t now) const {
    return acked && !busy && all_done() && (task_finished || now - last_activity >= 3000);
  }
  bool settled(uint32_t now) const {
    return acked && task_finished && !busy && all_done() && now - last_activity >= (replies.empty() ? 3000 : 1000);
  }
};

// The SDK (components/muse/muse_chat_session.cpp) names the gadget with a top-level node_id, the one it
// registered with, and sends no session: the turn goes to the user's chat and replies are matched by
// message id, not by session.
static String chat_node_id() {
  MusePairing pr;
  return muse_pairing_load(pr) && pr.node_id.length() ? pr.node_id : muse_identity().node_id();
}

// Opens the chat event subscription; status 404 means Muse does not know the side chat yet.
static int open_subscription(MuseLink &link, Turn &turn, int &status) {
  String body = "{}";
  HeaderList h = {{"Content-Type", "application/json"}, {"Accept", "application/x-ndjson"}};
  int slot = link.openStream("POST", "/chat/subscribe", (const uint8_t *)body.c_str(), body.length(), h,
                             [&turn](const uint8_t *p, size_t n) { turn.onData(p, n); });
  status = 0;
  if (slot < 0) return -1;
  link.waitUntil([&] { return link.streamStatus(slot) != 0 || link.streamEnded(slot); }, 10000);
  status = link.streamStatus(slot);
  return slot;
}

// retry_ok: the message never fully reached Muse (the link dropped mid-upload), so sending it again
// on a fresh link cannot post it twice.
// rejected: Muse answered the message with an error status (it saw the message and refused it).
static bool chat_turn(MuseLink &link, const uint8_t *body, size_t len, String &reply, String &err_text,
                      bool &retry_ok, bool *rejected = nullptr) {
  retry_ok = false;
  if (rejected) *rejected = false;
  Turn turn;
  int status = 0;
  int sub = open_subscription(link, turn, status);
  bool fresh = false;
  if (status == 404) { link.closeStream(sub); sub = -1; fresh = true; }
  else if (sub < 0 || status < 200 || status >= 300) {
    link.closeStream(sub);
    err_text = "Could not follow Muse's replies";
    return false;
  }

  MuseLink::Response resp;
  HeaderList h = {{"Content-Type", "application/json"}};
  bool sent = link.request("POST", "/chat/stream", body, len, h, SVC_DAEMON, 60000, resp);
  if (!sent || !resp.ok()) {
    link.closeStream(sub);
    err_text = sent ? "Muse rejected the message (HTTP " + String(resp.status) + ")" : "Muse did not acknowledge the message";
    retry_ok = !sent && !link.lastBodySent() && !link.connected();
    if (rejected) *rejected = sent;
    return false;
  }
  JsonDocument ack(psram_alloc());
  std::vector<String> ids;
  if (!deserializeJson(ack, resp.body)) {
    JsonObjectConst r = ack["result"].is<JsonObjectConst>() ? ack["result"].as<JsonObjectConst>() : ack.as<JsonObjectConst>();
    for (const char *k : {"message_id", "reply_to_message_id"})
      if (r[k].is<const char *>() && strlen(r[k]) > 0) ids.push_back(r[k].as<const char *>());
  }
  if (ids.empty()) { link.closeStream(sub); err_text = "Muse did not return a message id"; return false; }
  turn.acknowledge(ids, fresh);
  if (fresh) {
    sub = open_subscription(link, turn, status);
    if (sub < 0 || status < 200 || status >= 300) { link.closeStream(sub); err_text = "Could not follow Muse's replies"; return false; }
  }

  uint32_t deadline = millis() + 90000;
  for (;;) {
    link.pump();
    uint32_t now = millis();
    String t = turn.text();
    if (turn.settled(now) || (t.length() && turn.complete(now))) break;
    if (!link.connected() || link.streamEnded(sub) || (int32_t)(now - deadline) >= 0) break;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  link.closeStream(sub);
  reply = turn.text();
  if (!link.connected() && reply.isEmpty()) err_text = "Connection to Muse was lost";
  return true;
}

// ---- requests ------------------------------------------------------------------------------------

static void wav_header(uint8_t *h, uint32_t data_bytes) {
  memcpy(h, "RIFF", 4); *(uint32_t *)(h + 4) = 36 + data_bytes;
  memcpy(h + 8, "WAVEfmt ", 8); *(uint32_t *)(h + 16) = 16;
  *(uint16_t *)(h + 20) = 1; *(uint16_t *)(h + 22) = 1;
  *(uint32_t *)(h + 24) = REC_SAMPLE_RATE; *(uint32_t *)(h + 28) = REC_SAMPLE_RATE * 2;
  *(uint16_t *)(h + 32) = 2; *(uint16_t *)(h + 34) = 16;
  memcpy(h + 36, "data", 4); *(uint32_t *)(h + 40) = data_bytes;
}

// JSON body of a voice note: a text item with the instruction, then the WAV as base64.
static uint8_t *build_voice_body(const int16_t *pcm, size_t n, size_t &out_len) {
  size_t wav_len = 44 + n * 2;
  uint8_t *wav = (uint8_t *)heap_caps_malloc(wav_len, MALLOC_CAP_SPIRAM);
  if (!wav) return nullptr;
  wav_header(wav, n * 2);
  memcpy(wav + 44, pcm, n * 2);
  String prefix = String("{\"message\":\"") + MUSE_VOICE_NOTE_INSTRUCTION + "\",\"node_id\":\"" + chat_node_id() +
                  "\",\"device\":\"mcu-wearable\",\"output_modality\":\"text\"," +
                  "\"items\":[{\"type\":\"text\",\"text\":\"" + MUSE_VOICE_NOTE_INSTRUCTION +
                  "\"},{\"type\":\"file\",\"mime_type\":\"audio/wav\",\"filename\":\"voice_note.wav\",\"data_base64\":\"";
  const char *suffix = "\"}]}";
  size_t b64 = b64_len(wav_len);
  out_len = prefix.length() + b64 + strlen(suffix);
  uint8_t *body = (uint8_t *)heap_caps_malloc(out_len + 1, MALLOC_CAP_SPIRAM);
  if (!body) { heap_caps_free(wav); return nullptr; }
  memcpy(body, prefix.c_str(), prefix.length());
  b64_encode_to(wav, wav_len, body + prefix.length(), b64 + 1);
  memcpy(body + prefix.length() + b64, suffix, strlen(suffix));
  heap_caps_free(wav);
  return body;
}

static String build_text_body(const String &text) {
  JsonDocument d;
  d["message"] = text + "\n\n" + MUSE_VOICE_NOTE_INSTRUCTION;
  d["output_modality"] = "text";
  d["node_id"] = chat_node_id();
  d["device"] = "mcu-wearable";
  String s;
  serializeJson(d, s);
  return s;
}

// A prompt with a text attachment. The SDK documents file items only for audio/wav (and image items for pictures),
// so text/plain may be refused: process() then sends the text inline instead.
static String build_text_file_body(const String &prompt, const String &content) {
  const String msg = prompt + "\n\n" + MUSE_VOICE_NOTE_INSTRUCTION;
  std::vector<char> b64(b64_len(content.length()) + 1, 0);  // NUL-terminated
  b64_encode_to((const uint8_t *)content.c_str(), content.length(), (uint8_t *)b64.data(), b64.size());
  JsonDocument d;
  d["message"] = msg;
  d["output_modality"] = "text";
  d["node_id"] = chat_node_id();
  d["device"] = "mcu-wearable";
  JsonArray items = d["items"].to<JsonArray>();
  JsonObject t = items.add<JsonObject>();
  t["type"] = "text";
  t["text"] = msg;
  JsonObject f = items.add<JsonObject>();
  f["type"] = "file";
  f["mime_type"] = "text/plain";
  f["filename"] = "transcript.txt";
  f["data_base64"] = (const char *)b64.data();
  String s;
  serializeJson(d, s);
  return s;
}

static void deliver(const String &reply) {
  set_locked(s_reply, reply);
  s_state = MuseState::Speaking;
  tts_speak(reply);  // silent fallback: the reply card already shows the text
  if (s_state == MuseState::Speaking) s_state = MuseState::Idle;  // a new push-to-talk may already own the state
}

// Returns true when the turn should be sent again after reconnecting: the job is then kept (its text
// and the PTT audio stay valid: Talk to Muse is ignored while Muse is Thinking).
static bool process(MuseLink &link, bool ready, Job &j, bool is_retry = false) {
  bool voice = j.pcm != nullptr;
  if (!ready || !link.connected()) {
    if (!voice) { delete j.text; delete j.file; }
    s_state = MuseState::Idle;
    MuseAuth a = s_auth;
    Serial.printf("[muse] chat turn refused: not connected (ready=%d, link=%d, auth=%d)\n", ready, link.connected(), (int)a);
    err(a == MuseAuth::NotPaired ? "Not paired - pair in Settings, then the Muse app" :
        a == MuseAuth::Rejected ? "Muse refused this device - pair it again" : "Not connected to Muse yet");
    return false;
  }

  String reply, why;
  bool ok, retry_ok;
  if (voice) {
    size_t len;
    uint8_t *body = build_voice_body(j.pcm, j.n, len);
    if (!body) { s_state = MuseState::Idle; err("Out of memory"); return false; }
    ok = chat_turn(link, body, len, reply, why, retry_ok);
    heap_caps_free(body);
  } else if (j.file) {
    String body = build_text_file_body(*j.text, *j.file);
    bool rejected;
    ok = chat_turn(link, (const uint8_t *)body.c_str(), body.length(), reply, why, retry_ok, &rejected);
    if (!ok && rejected) {
      Serial.printf("[muse] text attachment refused (%s): sending the text inline\n", why.c_str());
      body = build_text_body(*j.text + "\n\n--- transcript.txt ---\n" + *j.file);
      ok = chat_turn(link, (const uint8_t *)body.c_str(), body.length(), reply, why, retry_ok);
    }
  } else {
    String body = build_text_body(*j.text);
    ok = chat_turn(link, (const uint8_t *)body.c_str(), body.length(), reply, why, retry_ok);
  }
  if (!ok && retry_ok && !is_retry) {
    Serial.printf("[muse] chat turn failed (%s): reconnecting to send it again\n", why.c_str());
    set_locked(s_reply, "Connection dropped - trying again...");
    return true;
  }
  if (!voice) { delete j.text; delete j.file; }
  if (!ok) {
    set_locked(s_reply, "Sorry, I could not reach Muse.");
    s_state = MuseState::Idle;
    Serial.printf("[muse] chat turn failed%s: %s\n", is_retry ? " again" : "", why.c_str());
    err(why.c_str());
    return false;
  }
  if (is_retry) Serial.println("[muse] chat turn sent on the second attempt");
  if (reply.isEmpty()) reply = "I did not get a reply.";
  deliver(reply);
  return false;
}

static void drain_jobs(MuseLink &link, bool ready) {
  Job j;
  while (xQueueReceive(s_q, &j, 0) == pdTRUE) process(link, ready, j);
}

// ---- session management ----------------------------------------------------------------------------

// Token refresh follows the SDK (esp32/main/app.c): refresh only when Muse refuses the access token,
// plus a slow uptime-based safety net. A timed refresh every few hours can mint tokens that every
// endpoint then rejects. The safety net never unpairs; only a refresh refused after a rejection does.
#define TOKEN_PERIODIC_REFRESH_MS (30UL * 24 * 3600 * 1000)  // 30 days of uptime
#define AUTH_RETRY_MIN_MS 60000UL                                // after a refused token: 1 min ...
#define AUTH_RETRY_MAX_MS (30UL * 60 * 1000)                     // ... doubling up to 30 min

static void muse_task(void *) {
  MuseLink link;
  String reg_id;
  bool registered = false, auto_pair_done = false, hint_warned = false;
  uint32_t retry_at = 0, backoff = 3000, next_refresh_try = 0, session_start = 0, last_periodic_refresh = 0;
  uint32_t auth_backoff = AUTH_RETRY_MIN_MS;
  // link.heartbeat (SDK main/noise_control.cpp control_tx_step): sent once Muse confirms the registration
  // with status "registered", then every 24 h. Without it Muse drops the session after a few seconds.
  bool hb_registered = false, hb_sent = false;
  uint32_t hb_last = 0;
  // A turn whose upload the link dropped: sent once more as soon as Muse is registered again.
  Job retry_job{};
  bool retry_pending = false;
  uint32_t retry_since = 0;
  const uint32_t RETRY_GIVE_UP_MS = 45000;
  MuseVm vm;
  bool close_req = false;  // set from socket callbacks; the socket is only closed outside them

  // Device commands run from pump(), so they are served while a chat turn is waiting for Muse too.
  link.setPumpHook([&] {
    while (registered && !s_invokes.empty()) {
      Invoke inv = s_invokes.front();
      s_invokes.erase(s_invokes.begin());
      run_invoke(link, inv);
    }
  });
  link.setControlHandler([&](JsonDocument &m) {
    if (strcmp(m["id"] | "", reg_id.c_str()) == 0 && !m["method"].is<const char *>()) {
      if (!m["error"].isNull() || m["ok"] == false) { Serial.println("[muse] link.register rejected"); close_req = true; }
      else {
        registered = true;
        const char *status = m["result"]["status"] | "";
        hb_registered = strcmp(m["type"] | "", "res") == 0 && strcmp(status, "registered") == 0;
        hb_sent = false;
        Serial.printf("[muse] registered with Muse (status '%s'%s)\n", status, hb_registered ? "" : ", no heartbeat");
      }
      return;
    }
    const char *ev = m["event"] | "";
    Serial.printf("[muse] control in: type '%s', method '%s', event '%s'\n", m["type"] | "", m["method"] | "", ev);
    if (!strcmp(ev, "link.unpaired") || !strcmp(ev, "node.unpaired")) {
      Serial.println("[muse] the Muse removed this device");
      muse_pairing_clear();
      s_drop = true;
      err("Muse removed this device - pair it again");
      return;
    }
    if (!strcmp(m["method"] | "", "link.invoke") && m["id"].is<const char *>() && s_invokes.size() < 8) {
      Invoke inv;
      inv.id = m["id"].as<const char *>();
      inv.command = String(m["command"] | "");
      serializeJson(m["params"], inv.params);
      s_invokes.push_back(inv);
    }
  });

  for (;;) {
    // 1. pairing
    MusePairing pr;
    bool paired = muse_pairing_load(pr);
    if (s_drop) { s_drop = false; link.close(); registered = false; s_invokes.clear(); paired = muse_pairing_load(pr); }
    if (retry_pending && (!paired || millis() - retry_since > RETRY_GIVE_UP_MS)) {  // could not reconnect in time
      retry_pending = false;
      process(link, false, retry_job, true);  // reports "not connected" and frees the job
    }
    if (!paired) {
      s_auth = MuseAuth::NotPaired;
      if (link.connected()) link.close();
      registered = false;
      if (!auto_pair_done) {
        auto_pair_done = true;
        if (!muse_sdk_token_valid(muse_sdk_token())) err("No valid MUSE_GADGET_TOKEN set (secrets.h / web portal)");
        muse_pair_start();
      }
      if (muse_pair_open())
        set_status("Open the Muse app > Settings > Devices > Add Device and pick " + muse_pair_ble_name());
      else
        set_status("Not paired. Use Settings > Muse to start pairing");
      drain_jobs(link, false);
      s_wake = false;
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }
    if (muse_pair_open() && muse_pair_phase() != MusePairPhase::Done) muse_pair_stop();
    if (!hint_warned && pr.sdk_token_hint.length() && pr.sdk_token_hint != muse_sdk_token_hint(muse_sdk_token())) {
      hint_warned = true;
      err("Paired with a different SDK token - unpair and pair again to use the new one");
    }

    // 2. connected: serve requests
    if (link.connected()) {
      link.pump();
      if (close_req) { close_req = false; link.close(); continue; }
      if (!registered && millis() - session_start > 15000) { Serial.println("[muse] registration timed out"); link.close(); continue; }
      if (registered && hb_registered && (!hb_sent || millis() - hb_last >= 24UL * 3600 * 1000)) {
        hb_sent = true;
        hb_last = millis();
        bool ok = link.sendControl("{\"method\":\"link.heartbeat\"}");
        Serial.printf("[muse] link.heartbeat %s\n", ok ? "sent" : "send failed");
      }
      if (registered) {
        if (s_auth != MuseAuth::Ok) { s_auth = MuseAuth::Ok; set_status("Connected to " + (vm.vm_name.length() ? vm.vm_name : vm.connect_id())); backoff = 3000; }
        if (retry_pending) {
          retry_pending = false;
          process(link, true, retry_job, true);
          continue;
        }
        Job j;
        if (xQueueReceive(s_q, &j, pdMS_TO_TICKS(5)) == pdTRUE && process(link, true, j)) {
          retry_job = j;
          retry_pending = true;
          retry_since = millis();
          s_wake = true;  // reconnect now, skipping the backoff
        }
      } else {
        vTaskDelay(pdMS_TO_TICKS(5));
      }
      continue;
    }
    close_req = false;

    // 3. (re)connect
    if (registered) {
      Serial.printf("[muse] connection lost after %lu s (wifi=%d)\n", (unsigned long)((millis() - session_start) / 1000), wifi_connected());
      registered = false; s_auth = MuseAuth::Offline; set_status("Connection lost, reconnecting");
    }
    drain_jobs(link, false);
    if ((int32_t)(millis() - retry_at) < 0 && !s_wake) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
    s_wake = false;
    if (!wifi_connected()) { s_auth = MuseAuth::Offline; set_status("Waiting for Wi-Fi"); vTaskDelay(pdMS_TO_TICKS(500)); continue; }
    if (!time_is_set()) { set_status("Waiting for the clock (NTP)"); vTaskDelay(pdMS_TO_TICKS(500)); continue; }

    // rejected: Muse just refused the access token. Only then does a refused refresh mean revoked.
    auto refresh = [&](bool rejected) -> int {
      set_status("Refreshing Muse token");
      String a, r;
      int code = muse_refresh_token(pr.refresh_token, pr.node_id, muse_api_root(pr.api_url_v2), muse_sdk_token(), a, r);
      if (code == 200) {
        // the user may have unpaired (or paired again) while this request was in flight
        MusePairing now;
        if (muse_pairing_load(now) && now.refresh_token == pr.refresh_token) {
          pr.access_token = a; pr.refresh_token = r; pr.saved_at = (uint32_t)time(nullptr);
          muse_pairing_save(pr);
        } else {
          Serial.println("[muse] pairing changed while its token rotated; not saving");
        }
      }
      else if (code == 401 && !rejected) {
        Serial.println("[muse] periodic token refresh refused; keeping the current token");
      }
      else if (code == 401) {
        MusePairing now;
        if (muse_pairing_load(now) && now.refresh_token == pr.refresh_token) muse_pairing_clear();
        Serial.println("[muse] pairing revoked");
        s_auth = MuseAuth::Rejected;
        err("Muse pairing was revoked - pair this device again");
      }
      return code;
    };
    if (millis() - last_periodic_refresh >= TOKEN_PERIODIC_REFRESH_MS) {
      last_periodic_refresh = millis();  // stamp the attempt, not the success
      refresh(false);
    }

    set_status("Looking up your Muse");
    std::vector<MuseVm> vms;
    int code = muse_fetch_vms(pr.access_token, muse_api_root(pr.api_url_v2), vms);
    if (code == 401) {
      // Refresh at most once per backoff window: a 401 straight after a refresh means the new token
      // doesn't work either, which is not a revocation, so wait instead of refreshing in a loop.
      if ((int32_t)(millis() - next_refresh_try) >= 0) {
        next_refresh_try = millis() + auth_backoff;
        auth_backoff = min<uint32_t>(auth_backoff * 2, AUTH_RETRY_MAX_MS);
        int rc = refresh(true);
        if (rc == 200) continue;  // retry at once with the new token
        if (rc == 401) continue;  // revoked: the pairing was cleared
      }
      s_auth = MuseAuth::Rejected;
      set_status("Muse rejected the device token");
      retry_at = next_refresh_try;
      continue;
    }
    if (code == 200) auth_backoff = AUTH_RETRY_MIN_MS;
    const MuseVm *pick = vms.empty() ? nullptr : muse_select_vm(vms, pr.preferred_vm_id);
    if (!pick) {
      s_auth = MuseAuth::Offline;
      set_status(code == 200 ? "No Muse found on this account" : "Muse is unreachable");
      retry_at = millis() + backoff;
      backoff = min<uint32_t>(backoff * 2, 60000);
      continue;
    }
    vm = *pick;

    set_status("Connecting to " + (vm.vm_name.length() ? vm.vm_name : vm.connect_id()));
    String host = pr.noise_host.length() && muse_noise_host_allowed(pr.noise_host) ? pr.noise_host : String(MUSE_NOISE_HOST);
    if (link.connect(host, vm.connect_id(), vm.vm_token) != MuseLink::Result::Ok) {
      s_auth = MuseAuth::Offline;
      set_status("Could not reach Muse, retrying");
      retry_at = millis() + backoff;
      backoff = min<uint32_t>(backoff * 2, 60000);
      continue;
    }
    registered = false;
    session_start = millis();
    if (!link.openControl(build_register(reg_id))) link.close();
  }
}

void muse_begin() {
  status_mx();
  s_q = xQueueCreate(4, sizeof(Job));
  // PSRAM stack: 32 KB of contiguous internal RAM is often not there, and the create then fails. NVS goes
  // through flash_safe() (muse_store).
  xTaskCreatePinnedToCoreWithCaps(muse_task, "muse", 32768, nullptr, 3, nullptr, CORE_NET, MALLOC_CAP_SPIRAM);
}
