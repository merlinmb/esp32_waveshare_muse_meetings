#include "web_portal.h"
#include <WebServer.h>
#include <SD_MMC.h>
#include <ArduinoJson.h>
#include "settings.h"
#include "wifi_manager.h"
#include "hw/sd_storage.h"
#include "board_config.h"

static WebServer server(80);

static const char PAGE_HEAD[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>MuseBuddy</title><style>
body{background:#000;color:#e8eaf0;font:16px system-ui;margin:0;padding:16px;max-width:640px;margin:auto}
h1{color:#00e5ff;font-size:22px}h2{color:#b388ff;font-size:16px;margin-top:24px}
label{display:block;margin:12px 0 4px;color:#9aa0ad;font-size:13px}
input,textarea{width:100%;box-sizing:border-box;background:#12151c;color:#fff;border:1px solid #2a2f3a;border-radius:8px;padding:10px;font:14px monospace}
button{margin-top:16px;background:#00e5ff;color:#000;border:0;border-radius:8px;padding:12px 20px;font-weight:600}
a{color:#00e5ff}li{margin:6px 0}.card{background:#12151c;border-radius:12px;padding:12px}</style></head><body>
<h1>MuseBuddy Setup</h1>)HTML";

static String esc(const String &s) {
  String o = s;
  o.replace("&", "&amp;"); o.replace("\"", "&quot;"); o.replace("<", "&lt;");
  return o;
}

static String field(const char *name, const char *label, const String &val, bool area = false) {
  String h = "<label>" + String(label) + "</label>";
  if (area) h += "<textarea rows=4 name=" + String(name) + ">" + esc(val) + "</textarea>";
  else h += "<input name=" + String(name) + " value=\"" + esc(val) + "\">";
  return h;
}


static void handle_root() {
  String h = FPSTR(PAGE_HEAD);
  h += "<p class=card>IP: " + wifi_ip() + (wifi_ap_mode() ? " (setup AP)" : "") + "</p><form method=post action=/save>";
  h += "<h2>Wi-Fi</h2>" + field("ssid", "SSID", "") + field("pass", "Password", "");
  h += "<h2>Muse</h2>" + field("cookie", "Session cookie (blank = keep current)", "", true);
  h += "<h2>Text-to-speech</h2>" + field("tts_url", "TTS URL (/v1/audio/speech)", g_cfg.tts_url) +
       field("tts_model", "Model", g_cfg.tts_model) + field("tts_voice", "Voice", g_cfg.tts_voice) +
       "<label><input type=checkbox style=width:auto name=tts_enabled" + (g_cfg.tts_enabled ? " checked" : "") + "> Enabled</label>";
  h += "<h2>Meetings</h2>" + field("meetings_url", "Server URL", g_cfg.meetings_url) +
       field("mcp_url", "MCP URL", g_cfg.mcp_url) + field("meetings_key", "API key (blank = keep current)", "");
  h += "<button>Save</button></form><h2>Recordings</h2><ul>";
  for (auto &r : sd_list_recordings())
    h += "<li><a href=\"/dl?f=" + r.name + "\">" + r.name + ".wav</a> (" + String(r.size / 1024) + " KB)</li>";
  h += "</ul></body></html>";
  server.send(200, "text/html", h);
}

static void handle_save() {
  auto has = [&](const char *n) { return server.hasArg(n) && server.arg(n).length() > 0; };
  if (has("cookie")) g_cfg.muse_cookie = server.arg("cookie");
  if (has("meetings_key")) g_cfg.meetings_key = server.arg("meetings_key");
  if (server.hasArg("tts_url")) g_cfg.tts_url = server.arg("tts_url");
  if (has("tts_model")) g_cfg.tts_model = server.arg("tts_model");
  if (has("tts_voice")) g_cfg.tts_voice = server.arg("tts_voice");
  g_cfg.tts_enabled = server.hasArg("tts_enabled");
  if (has("meetings_url")) g_cfg.meetings_url = server.arg("meetings_url");
  if (has("mcp_url")) g_cfg.mcp_url = server.arg("mcp_url");
  settings_save();
  if (has("ssid")) wifi_join(server.arg("ssid"), server.arg("pass"));
  server.sendHeader("Location", "/");
  server.send(303);
}

static void handle_download() {
  String base = server.arg("f");
  if (base.indexOf('/') >= 0 || base.indexOf("..") >= 0) { server.send(400, "text/plain", "bad name"); return; }
  File f = SD_MMC.open(sd_wav_path(base), FILE_READ);
  if (!f) { server.send(404, "text/plain", "not found"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=" + base + ".wav");
  server.streamFile(f, "audio/wav");
  f.close();
}

static void web_task(void *) {
  server.on("/", HTTP_GET, handle_root);
  server.on("/save", HTTP_POST, handle_save);
  server.on("/dl", HTTP_GET, handle_download);
  server.begin();
  for (;;) { server.handleClient(); vTaskDelay(pdMS_TO_TICKS(5)); }
}

void web_portal_begin() { xTaskCreatePinnedToCore(web_task, "web", 8192, nullptr, 1, nullptr, CORE_NET); }
