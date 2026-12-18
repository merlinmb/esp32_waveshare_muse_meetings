#include "web_portal.h"
#include <WebServer.h>
#include <WiFi.h>
#include <SD_MMC.h>
#include <ArduinoJson.h>
#include <lwip/sockets.h>
#include "settings.h"
#include "wifi_manager.h"
#include "hw/sd_storage.h"
#include "hw/display_touch.h"
#include "hw/findmy_beacon.h"
#include "net/muse_unchained.h"
#include "muse/muse_store.h"
#include "stt/oido_stt.h"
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


static const char SCAN_JS[] PROGMEM = R"HTML(<button type=button onclick=scan()>Scan networks</button><ul id=nets></ul>
<script>
function scan(){document.getElementById('nets').textContent='Scanning...';poll()}
function poll(){fetch('/scan').then(function(r){return r.json()}).then(function(d){
if(d.scanning){setTimeout(poll,1500);return}
var u=document.getElementById('nets');u.textContent=d.nets.length?'':'No networks found';
d.nets.forEach(function(n){var li=document.createElement('li'),a=document.createElement('a');
a.href='#';a.textContent=n.ssid+(n.secure?'':' (open)')+'  '+n.rssi+' dBm';
a.onclick=function(){document.querySelector('[name=ssid]').value=n.ssid;document.querySelector('[name=pass]').focus();return false};
li.appendChild(a);u.appendChild(li)})}).catch(function(){setTimeout(poll,3000)})}
scan();
</script>)HTML";

// Live on-chip STT status and the last transcript, refreshed every 2 s while the page is open.
static const char STT_JS[] PROGMEM = R"HTML(<script>
(function poll(){fetch('/stt').then(function(r){return r.json()}).then(function(d){
document.getElementById('stt').textContent=d.status;
document.getElementById('stt_last').textContent=d.last?'Last heard: "'+d.last+'"':''}).catch(function(){})
.then(function(){setTimeout(poll,2000)})})();
</script>)HTML";

static void handle_stt() {
  JsonDocument doc;
  doc["enabled"] = g_cfg.oido_stt_enabled;
  doc["ready"] = oido_stt_ready();
  doc["status"] = oido_stt_status();
  doc["last"] = oido_stt_last();
  String out;
  serializeJson(doc, out);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", out);
}

static bool s_scan_pending = false;
static uint32_t s_scan_t0 = 0;

// Async scan for the portal page: the first call starts a scan, later calls poll until it finishes.
static void handle_scan() {
  JsonDocument doc;
  std::vector<ScanItem> items;
  if (!s_scan_pending) {
    wifi_scan_start();
    s_scan_pending = true;
    s_scan_t0 = millis();
    doc["scanning"] = true;
  } else if (wifi_scan_done(items) || millis() - s_scan_t0 > 15000) {
    s_scan_pending = false;
    doc["scanning"] = false;
    JsonArray nets = doc["nets"].to<JsonArray>();
    for (auto &it : items) {
      JsonObject o = nets.add<JsonObject>();
      o["ssid"] = it.ssid;
      o["rssi"] = it.rssi;
      o["secure"] = it.secure;
    }
  } else {
    doc["scanning"] = true;
  }
  String out;
  serializeJson(doc, out);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", out);
}

static void handle_root() {
  String h = FPSTR(PAGE_HEAD);
  h += "<p class=card>IP: " + wifi_ip() + (wifi_ap_mode() ? " (setup AP)" : "") + "</p><form method=post action=/save>";
  h += "<h2>Wi-Fi</h2>" + String(FPSTR(SCAN_JS)) + field("ssid", "SSID", "") + field("pass", "Password", "");
  h += "<h2>Muse</h2><p class=card>" + esc(muse_is_paired() ? "Paired as " + muse_identity().node_id() + ". " + muse_status_text()
                                         : muse_status_text()) +
       "</p>" + field("sdk_token", "Muse Gadgets SDK token (mgst_..., blank = keep current; pair again after changing)", "");
  h += "<h2>Text-to-speech</h2>" + field("tts_url", "TTS server URL (/v1/audio/speech is added if missing)", g_cfg.tts_url) +
       field("tts_key", "API key, sent as Bearer (blank = keep current)", "") +
       field("tts_model", "Model", g_cfg.tts_model) + field("tts_voice", "Voice", g_cfg.tts_voice) +
       "<label><input type=checkbox style=width:auto name=tts_enabled" + (g_cfg.tts_enabled ? " checked" : "") + "> Enabled</label>";
  h += "<h2>Device</h2><label><input type=checkbox style=width:auto name=touch_sound" +
       String(g_cfg.touch_sound ? " checked" : "") + "> Click sound on touch</label>" +
       "<label><input type=checkbox style=width:auto name=flip_screen" + String(g_cfg.flip_screen ? " checked" : "") +
       "> Flip screen (turn the picture upside down)</label>";
  h += "<h2>On-chip speech-to-text</h2><p class=card><span id=stt>" + esc(oido_stt_status()) +
       "</span><br><span id=stt_last></span></p><label><input type=checkbox style=width:auto name=oido_stt_enabled" +
       String(g_cfg.oido_stt_enabled ? " checked" : "") +
       "> On-Chip Speech-to-Text (O&iacute;do): Talk to Muse sends the words recognised on the device instead of the recording</label>" +
       field("oido_tnm_path", "Acoustic model on the SD card (.tnm; copied into flash once)", g_cfg.oido_tnm_path) +
       field("oido_tlm_path", "Language model on the SD card (.tlm; blank = none, slightly less accurate)", g_cfg.oido_tlm_path) +
       FPSTR(STT_JS);
  h += "<h2>Find My beacon</h2><p class=card>" + esc(findmy_status()) +
       "</p><label><input type=checkbox style=width:auto name=findmy_enabled" + String(g_cfg.findmy_enabled ? " checked" : "") +
       "> Let Apple's Find My network locate this device (Macless-Haystack keys)</label>" +
       field("findmy_keys_path", "Key file on the SD card (PREFIX_keyfile from generate_keys.py)", g_cfg.findmy_keys_path);
  h += "<h2>Meetings</h2>" + field("meetings_url", "Server URL", g_cfg.meetings_url) +
       field("meetings_key", "Upload token (blank = keep current)", "");
  h += "<button>Save</button></form><h2>Recordings</h2><ul>";
  for (auto &r : sd_list_recordings())
    h += "<li><a href=\"/dl?f=" + r.name + "\">" + r.name + ".wav</a> (" + String(r.size / 1024) + " KB)</li>";
  h += "</ul></body></html>";
  server.send(200, "text/html", h);
}

static void handle_save() {
  auto has = [&](const char *n) { return server.hasArg(n) && server.arg(n).length() > 0; };
  if (has("sdk_token") && muse_sdk_token_valid(server.arg("sdk_token"))) g_cfg.muse_sdk_token = server.arg("sdk_token");
  if (has("meetings_key")) g_cfg.meetings_key = server.arg("meetings_key");
  if (has("tts_key")) g_cfg.tts_key = server.arg("tts_key");
  if (server.hasArg("tts_url")) g_cfg.tts_url = server.arg("tts_url");
  if (has("tts_model")) g_cfg.tts_model = server.arg("tts_model");
  if (has("tts_voice")) g_cfg.tts_voice = server.arg("tts_voice");
  g_cfg.tts_enabled = server.hasArg("tts_enabled");
  g_cfg.touch_sound = server.hasArg("touch_sound");
  g_cfg.flip_screen = server.hasArg("flip_screen");
  if (has("meetings_url")) g_cfg.meetings_url = server.arg("meetings_url");
  bool stt_en = server.hasArg("oido_stt_enabled");
  String tnm = has("oido_tnm_path") ? server.arg("oido_tnm_path") : g_cfg.oido_tnm_path;  // blank keeps the current
  String tlm = server.hasArg("oido_tlm_path") ? server.arg("oido_tlm_path") : g_cfg.oido_tlm_path;
  tnm.trim();
  tlm.trim();
  bool stt_changed = stt_en != g_cfg.oido_stt_enabled || tnm != g_cfg.oido_tnm_path || tlm != g_cfg.oido_tlm_path;
  g_cfg.oido_stt_enabled = stt_en;
  g_cfg.oido_tnm_path = tnm;
  g_cfg.oido_tlm_path = tlm;
  bool fm_en = server.hasArg("findmy_enabled");
  String fm_path = has("findmy_keys_path") ? server.arg("findmy_keys_path") : g_cfg.findmy_keys_path;
  fm_path.trim();
  bool fm_changed = fm_en != g_cfg.findmy_enabled || fm_path != g_cfg.findmy_keys_path;
  g_cfg.findmy_enabled = fm_en;
  g_cfg.findmy_keys_path = fm_path;
  settings_save();
  if (stt_changed) oido_stt_apply();
  if (fm_changed) findmy_apply();
  display_set_flip(g_cfg.flip_screen);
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

// Captive portal: while the setup AP is up, answer every DNS lookup with our IP and redirect unknown
// URLs to the setup page so phones open it automatically after joining.
static void handle_not_found() {
  if (wifi_ap_mode()) {
    server.sendHeader("Location", "http://" + wifi_ip() + "/");
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "not found");
  }
}

// Captive-portal DNS: every name resolves to the device, so phones open the setup page by themselves. Served
// from the web task because the Arduino DNSServer's AsyncUDP task (5 KB internal RAM) is never freed.
static int dns_open() {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  sockaddr_in a = {};
  a.sin_family = AF_INET;
  a.sin_port = htons(53);
  if (bind(fd, (sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
  return fd;
}

static void dns_poll(int fd, uint32_t ip) {
  uint8_t b[512 + 16];  // a query, plus room for the answer
  sockaddr_in from;
  socklen_t from_len = sizeof from;
  int n = recvfrom(fd, b, 512, MSG_DONTWAIT, (sockaddr *)&from, &from_len);
  if (n < 17 || (b[2] & 0xF8) || b[4] || b[5] != 1) return;  // only standard queries with one question
  int q = 12;
  while (q < n && b[q]) q += b[q] + 1;  // skip the name's labels
  q += 5;                               // its final zero, type, class
  if (q > n) return;
  bool is_a = !b[q - 4] && (b[q - 3] == 1 || b[q - 3] == 255);  // A or ANY; others get an empty answer
  b[2] |= 0x80;                                                 // response
  b[3] = 0;
  memset(&b[6], 0, 6);                                          // drops any EDNS record of the query
  if (is_a) {
    b[7] = 1;
    static const uint8_t rr[12] = {0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4};  // same name, A, IN, 60 s, 4 bytes
    memcpy(&b[q], rr, sizeof rr);
    memcpy(&b[q + 12], &ip, 4);
    q += 16;
  }
  sendto(fd, b, q, 0, (sockaddr *)&from, from_len);
}

static void web_task(void *) {
  int dns = -1;
  server.on("/", HTTP_GET, handle_root);
  server.on("/scan", HTTP_GET, handle_scan);
  server.on("/save", HTTP_POST, handle_save);
  server.on("/dl", HTTP_GET, handle_download);
  server.on("/stt", HTTP_GET, handle_stt);
  server.onNotFound(handle_not_found);
  server.begin();
  for (;;) {
    bool ap = wifi_ap_mode();
    if (ap && dns < 0) dns = dns_open();
    else if (!ap && dns >= 0) { close(dns); dns = -1; }
    if (dns >= 0) dns_poll(dns, (uint32_t)WiFi.softAPIP());
    server.handleClient();
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// PSRAM stack (internal RAM is scarce): settings and Wi-Fi credentials reach NVS through flash_safe().
void web_portal_begin() {
  xTaskCreatePinnedToCoreWithCaps(web_task, "web", 10240, nullptr, 1, nullptr, CORE_NET, MALLOC_CAP_SPIRAM);
}
