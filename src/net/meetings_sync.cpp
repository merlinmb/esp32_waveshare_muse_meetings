#include "meetings_sync.h"
#include <HTTPClient.h>
#include <SD_MMC.h>
#include "http_util.h"
#include "wifi_manager.h"
#include "hw/sd_storage.h"
#include "hw/audio_codec.h"
#include "settings.h"
#include "board_config.h"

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

static bool upload_one(const String &base) {
  String path = sd_wav_path(base);
  File f = SD_MMC.open(path, FILE_READ);
  if (!f) return false;
  WiFiClientSecure tls;
  HTTPClient http;
  if (!http_begin(http, tls, g_cfg.meetings_url + "/api/upload")) { f.close(); return false; }
  http.setTimeout(60000);
  http.addHeader("Authorization", "Bearer " + g_cfg.meetings_key);
  http.addHeader("X-Device-ID", device_id());
  http.addHeader("X-Filename", base + ".wav");
  http.addHeader("Content-Type", "audio/wav");
  int code = http.sendRequest("POST", &f, f.size());
  f.close();
  bool ok = code >= 200 && code < 300;
  if (ok) {
    JsonDocument resp(psram_alloc());
    if (!deserializeJson(resp, http.getString())) {
      sd_sidecar_update(base, [&](JsonDocument &d) {
        d["upload_status"] = "synced";
        d["meeting_id"] = resp["meeting_id"];
        d["transcript"] = resp["transcript"];
        d["action_items"] = resp["action_items"];
        d["summary"] = resp["summary"];
      });
    } else {
      sd_sidecar_update(base, [](JsonDocument &d) { d["upload_status"] = "synced"; });
    }
  } else {
    Serial.printf("upload %s failed: %d\n", base.c_str(), code);
    sd_sidecar_update(base, [&](JsonDocument &d) { d["upload_status"] = "error"; d["error_code"] = code; });
  }
  http.end();
  return ok;
}

static void sync_task(void *) {
  uint32_t backoff = 5000;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(backoff));
    backoff = 5000;
    if (!sd_ready() || g_cfg.meetings_key.isEmpty() || rec_active()) continue;
    if (sd_queue_size() == 0) continue;
    if (!wifi_wait_ready(3000)) continue;
    String base;
    if (!sd_queue_pop(base)) continue;
    s_busy = true;
    bool ok = upload_one(base);
    s_busy = false;
    if (ok) toast("Synced " + base);
    else { toast("Upload failed"); sd_queue_add(base); backoff = 60000; }
  }
}

void meetings_begin() { xTaskCreatePinnedToCore(sync_task, "sync", 12288, nullptr, 2, nullptr, CORE_NET); }

String mcp_call_tool(const char *tool, const String &args_json) {
  if (g_cfg.mcp_url.isEmpty() || !wifi_wait_ready(5000)) return "";
  JsonDocument req(psram_alloc());
  req["jsonrpc"] = "2.0";
  req["id"] = (uint32_t)millis();
  req["method"] = "tools/call";
  req["params"]["name"] = tool;
  JsonDocument args(psram_alloc());
  if (args_json.length()) deserializeJson(args, args_json);
  req["params"]["arguments"] = args;
  String body;
  serializeJson(req, body);

  WiFiClientSecure tls;
  HTTPClient http;
  if (!http_begin(http, tls, g_cfg.mcp_url)) return "";
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
  http.addHeader("Authorization", "Bearer " + g_cfg.meetings_key);
  http.addHeader("X-Device-ID", device_id());
  int code = http.POST(body);
  String out;
  if (code == 200) {
    JsonDocument resp(psram_alloc());
    if (!deserializeJson(resp, http.getString()) && !resp["error"].is<JsonObject>()) {
      JsonVariant r = resp["result"];
      if (r["content"].is<JsonArray>()) {
        for (JsonObject c : r["content"].as<JsonArray>()) out += c["text"] | "";
      } else {
        serializeJson(r, out);
      }
    }
  }
  http.end();
  return out;
}

String meetings_list_recent(int n) { return mcp_call_tool("meetings.list_recent", "{\"limit\":" + String(n) + "}"); }

String meetings_search_notes(const String &q) {
  JsonDocument a; a["query"] = q;
  String s; serializeJson(a, s);
  return mcp_call_tool("meetings.search_notes", s);
}

bool meetings_push_bookmark(const String &base, uint32_t offset_s, const String &label) {
  JsonDocument d;
  sd_sidecar_load(base, d);
  JsonDocument a;
  a["meeting_id"] = d["meeting_id"] | base;
  a["offset_s"] = offset_s;
  a["label"] = label;
  String s; serializeJson(a, s);
  return mcp_call_tool("meetings.push_bookmark", s).length() > 0;
}

String meetings_summary(const String &base) {
  JsonDocument d(psram_alloc());
  if (sd_sidecar_load(base, d) && !String(d["summary"] | "").isEmpty()) {
    String out = d["summary"].as<String>();
    if (d["action_items"].is<JsonArray>()) {
      out += "\n\nAction items:";
      for (JsonVariant v : d["action_items"].as<JsonArray>()) out += "\n- " + v.as<String>();
    }
    return out;
  }
  String id = d["meeting_id"] | "";
  if (id.isEmpty()) return "Not synced yet.";
  JsonDocument a; a["meeting_id"] = id;
  String s; serializeJson(a, s);
  String r = mcp_call_tool("meetings.search_notes", s);
  return r.isEmpty() ? "No summary available." : r;
}
