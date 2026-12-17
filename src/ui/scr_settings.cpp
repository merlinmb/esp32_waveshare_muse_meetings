#include "scr_settings.h"
#include "ui_theme.h"
#include "ui_manager.h"
#include "hw/display_touch.h"
#include "hw/audio_codec.h"
#include "hw/sd_storage.h"
#include "net/wifi_manager.h"
#include "net/muse_tts.h"
#include "net/muse_unchained.h"
#include "net/meetings_sync.h"
#include "muse/muse_ble.h"
#include "muse/muse_store.h"
#include "settings.h"
#include "hw/findmy_beacon.h"

static lv_obj_t *s_wifi_list, *s_kb_modal, *s_kb, *s_pw, *s_kb_title, *s_ip, *s_wifi_stat, *s_sd_stat, *s_muse_stat, *s_scan_btn_lbl;
static String s_pick_ssid;
static bool s_scanning = false;
static volatile bool s_tts_busy = false;
static lv_timer_t *s_scan_timer;

static lv_obj_t *section(lv_obj_t *p, const char *t) {
  lv_obj_t *l = lv_label_create(p);
  lv_label_set_text(l, t);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
  lv_obj_set_style_text_color(l, COL_MUSE, 0);
  lv_obj_set_style_pad_top(l, 10, 0);
  return l;
}

static lv_obj_t *info_card(lv_obj_t *p) {
  lv_obj_t *c = lv_obj_create(p);
  ui_style_card(c);
  lv_obj_set_size(c, lv_pct(100), LV_SIZE_CONTENT);
  lv_obj_set_scrollable(c, false);
  lv_obj_t *l = lv_label_create(c);
  lv_obj_set_width(l, lv_pct(100));
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
  return l;
}

struct SliderCtx { void (*cb)(int); lv_obj_t *val; const char *unit; };

static void slider_label(const SliderCtx *c, int v) { lv_label_set_text_fmt(c->val, "%d%s", v, c->unit); }

// Card with name + live value on top and a thick, easy-to-grab slider underneath.
static void slider_row(lv_obj_t *p, const char *name, int mn, int mx, int val, const char *unit, void (*cb)(int)) {
  lv_obj_t *card = lv_obj_create(p);
  ui_style_card(card);
  lv_obj_set_size(card, lv_pct(100), 84);
  lv_obj_set_scrollable(card, false);
  lv_obj_set_style_pad_hor(card, 18, 0);

  lv_obj_t *l = lv_label_create(card);
  lv_label_set_text(l, name);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
  lv_obj_align(l, LV_ALIGN_TOP_LEFT, 0, -2);
  lv_obj_t *v = lv_label_create(card);
  lv_obj_set_style_text_font(v, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(v, COL_MUSE, 0);
  lv_obj_align(v, LV_ALIGN_TOP_RIGHT, 0, -2);

  lv_obj_t *s = lv_slider_create(card);
  lv_obj_set_size(s, lv_pct(100), 14);
  lv_obj_align(s, LV_ALIGN_BOTTOM_MID, 0, -6);
  lv_slider_set_range(s, mn, mx);
  lv_slider_set_value(s, val, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(s, COL_CARD2, LV_PART_MAIN);
  lv_obj_set_style_bg_color(s, COL_MUSE, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(s, COL_TEXT, LV_PART_KNOB);
  lv_obj_set_style_pad_all(s, 9, LV_PART_KNOB);   // bigger knob = bigger touch target
  lv_obj_set_ext_click_area(s, 14);

  SliderCtx *ctx = new SliderCtx{cb, v, unit};
  slider_label(ctx, val);
  lv_obj_add_event_cb(s, [](lv_event_t *e) {
    SliderCtx *c = (SliderCtx *)lv_event_get_user_data(e);
    int x = lv_slider_get_value(lv_event_get_target_obj(e));
    slider_label(c, x);
    c->cb(x);
  }, LV_EVENT_VALUE_CHANGED, ctx);
  lv_obj_add_event_cb(s, [](lv_event_t *) { settings_save(); }, LV_EVENT_RELEASED, nullptr);
}

// Card with a name and an on/off switch; cb gets the new state.
static void switch_row(lv_obj_t *p, const char *name, bool on, void (*cb)(bool)) {
  lv_obj_t *row = lv_obj_create(p);
  ui_style_card(row);
  lv_obj_set_size(row, lv_pct(100), UI_BTN_H);
  lv_obj_set_scrollable(row, false);
  lv_obj_set_style_pad_hor(row, 16, 0);
  lv_obj_t *l = lv_label_create(row);
  lv_label_set_text(l, name);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
  lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_t *sw = lv_switch_create(row);
  lv_obj_set_size(sw, 60, 32);
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(sw, COL_OK, LV_PART_INDICATOR | LV_STATE_CHECKED);
  lv_obj_set_ext_click_area(sw, 12);
  if (on) lv_obj_add_state(sw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(sw, [](lv_event_t *e) {
    ((void (*)(bool))lv_event_get_user_data(e))(lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED));
  }, LV_EVENT_VALUE_CHANGED, (void *)cb);
}

static void fill_wifi(const std::vector<ScanItem> &items) {
  lv_obj_clean(s_wifi_list);
  if (items.empty()) {
    lv_obj_t *l = lv_label_create(s_wifi_list);
    lv_label_set_text(l, "No networks found");
    lv_obj_set_style_text_color(l, COL_DIM, 0);
  }
  for (auto &it : items) {
    lv_obj_t *b = lv_button_create(s_wifi_list);
    lv_obj_set_size(b, lv_pct(100), UI_BTN_H);
    lv_obj_set_style_bg_color(b, COL_CARD, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, COL_CARD2, LV_STATE_PRESSED);
    lv_obj_set_style_radius(b, 18, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_hor(b, 16, 0);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, (it.ssid + (it.secure ? "" : "  (open)")).c_str());
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_set_width(l, UI_CONTENT_W - 32 - 50);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_16, 0);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *sig = lv_label_create(b);
    lv_label_set_text(sig, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(sig, it.rssi > -60 ? COL_OK : it.rssi > -75 ? COL_WARN : COL_REC, 0);
    lv_obj_align(sig, LV_ALIGN_RIGHT_MID, 0, 0);

    String *ssid = new String(it.ssid);
    lv_obj_set_user_data(b, (void *)(uintptr_t)it.secure);
    lv_obj_add_event_cb(b, [](lv_event_t *e) {
      String *s = (String *)lv_event_get_user_data(e);
      s_pick_ssid = *s;
      bool sec = (uintptr_t)lv_obj_get_user_data(lv_event_get_target_obj(e));
      if (!sec) { wifi_join(s_pick_ssid, ""); ui_toast("Connecting..."); return; }
      lv_textarea_set_text(s_pw, "");
      lv_label_set_text_fmt(s_kb_title, "Password for %s", s_pick_ssid.c_str());
      lv_obj_set_hidden(s_kb_modal, false);
    }, LV_EVENT_CLICKED, ssid);
    lv_obj_add_event_cb(b, [](lv_event_t *e) { delete (String *)lv_event_get_user_data(e); }, LV_EVENT_DELETE, ssid);
  }
}

static void scan_poll(lv_timer_t *t) {
  std::vector<ScanItem> items;
  if (wifi_scan_done(items)) {
    s_scanning = false;
    lv_timer_pause(t);
    fill_wifi(items);
    lv_label_set_text(s_scan_btn_lbl, LV_SYMBOL_REFRESH "  Scan Wi-Fi");
  }
}

static void kb_join() {
  wifi_join(s_pick_ssid, lv_textarea_get_text(s_pw));
  ui_toast("Saved - connecting");
  lv_obj_set_hidden(s_kb_modal, true);
}

static void status_refresh(lv_timer_t *t) {
  if (t && ui_current_page() != 3) return;
  if (wifi_connected())
    lv_label_set_text_fmt(s_wifi_stat, "Connected to %s\n%s   %d dBm", wifi_ssid().c_str(), wifi_ip().c_str(), wifi_rssi());
  else if (wifi_ap_mode())
    lv_label_set_text_fmt(s_wifi_stat, "Not connected.\nSetup hotspot \"%s\" is on.", wifi_ap_ssid().c_str());
  else
    lv_label_set_text(s_wifi_stat, "Connecting...");

  if (sd_ready()) {
    char buf[40];  // LVGL's printf has no float support (LV_USE_FLOAT 0)
    snprintf(buf, sizeof buf, "SD card ready\n%.1f GB free", sd_free_bytes() / 1073741824.0);
    lv_label_set_text(s_sd_stat, buf);
  } else lv_label_set_text(s_sd_stat, "No SD card detected");

  {
    String ms = muse_is_paired() ? "Paired as " + muse_identity().node_id() + "\n" + muse_status_text() : muse_status_text();
    lv_label_set_text(s_muse_stat, ms.c_str());
  }

  if (wifi_ap_mode() && !wifi_connected())
    lv_label_set_text_fmt(s_ip, "Join the hotspot, then open\nhttp://%s", wifi_ip().c_str());
  else
    lv_label_set_text_fmt(s_ip, "Web portal: http://%s\nPaste the Muse cookie, TTS URL and API key there.", wifi_ip().c_str());
}

void scr_settings_build(lv_obj_t *page) {
  lv_obj_t *c = lv_obj_create(page);
  lv_obj_remove_style_all(c);
  lv_obj_set_size(c, UI_CONTENT_W, UI_CONTENT_H);
  lv_obj_set_pos(c, UI_PAD, UI_CONTENT_Y);
  lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(c, 12, 0);
  lv_obj_set_style_pad_bottom(c, 16, 0);
  lv_obj_set_scroll_dir(c, LV_DIR_VER);

  ui_heading(c, "Settings");

  section(c, "Wi-Fi");
  s_wifi_stat = info_card(c);
  lv_obj_t *scan = ui_btn(c, lv_pct(100), UI_BTN_H, COL_MUSE, LV_SYMBOL_REFRESH "  Scan Wi-Fi", COL_BG, &lv_font_montserrat_20);
  s_scan_btn_lbl = lv_obj_get_child(scan, 0);
  lv_obj_add_event_cb(scan, [](lv_event_t *e) {
    if (s_scanning) return;
    s_scanning = true;
    ui_btn_busy_until(lv_event_get_target_obj(e), [] { return !s_scanning; });
    wifi_scan_start();
    lv_label_set_text(s_scan_btn_lbl, "Scanning...");
    lv_timer_resume(s_scan_timer);
  }, LV_EVENT_CLICKED, nullptr);
  s_scan_timer = lv_timer_create(scan_poll, 500, nullptr);
  lv_timer_pause(s_scan_timer);

  s_wifi_list = lv_obj_create(c);
  lv_obj_remove_style_all(s_wifi_list);
  lv_obj_set_size(s_wifi_list, lv_pct(100), LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(s_wifi_list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(s_wifi_list, 8, 0);

  section(c, "Muse");
  s_muse_stat = info_card(c);
  lv_obj_t *pairb = ui_btn(c, lv_pct(100), UI_BTN_H, COL_SPEAK, LV_SYMBOL_BLUETOOTH "  Pair with Muse app", COL_BG, &lv_font_montserrat_20);
  lv_obj_add_event_cb(pairb, [](lv_event_t *) {
    if (muse_is_paired()) muse_unpair();  // re-pairing replaces the old pairing
    muse_pair_start();
    ui_toast("Pairing open for 10 min - " + muse_pair_ble_name());
  }, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *unpair = ui_btn(c, lv_pct(100), UI_BTN_H, COL_CARD2, "Unpair from Muse", COL_TEXT, &lv_font_montserrat_20);
  lv_obj_add_event_cb(unpair, [](lv_event_t *) {
    muse_unpair();
    ui_toast("Unpaired from Muse");
  }, LV_EVENT_CLICKED, nullptr);

  section(c, "Find My");
  switch_row(c, "Find My beacon", g_cfg.findmy_enabled, [](bool on) {
    g_cfg.findmy_enabled = on;
    settings_save();
    findmy_apply();
    if (on) ui_toast("Keys: " + g_cfg.findmy_keys_path + " on the SD card");
  });

  section(c, "Display & Audio");
  slider_row(c, "Brightness", 10, 100, g_cfg.brightness, "%", [](int v) { g_cfg.brightness = v; display_set_brightness(v); });
  slider_row(c, "Speaker volume", 0, 100, g_cfg.speaker_vol, "%", [](int v) { g_cfg.speaker_vol = v; audio_set_volume(v); });
  slider_row(c, "Mic gain", 0, 10, g_cfg.mic_gain, "", [](int v) { g_cfg.mic_gain = v; audio_set_mic_gain(v); });
  slider_row(c, "Auto-nap (0 = never)", 0, 300, g_cfg.nap_timeout, " s", [](int v) { g_cfg.nap_timeout = v; });

  switch_row(c, "Flip screen", g_cfg.flip_screen, [](bool on) {
    g_cfg.flip_screen = on;
    settings_save();
    display_set_flip(on);
  });

  section(c, "Storage");
  s_sd_stat = info_card(c);
  lv_obj_t *sd = ui_btn(c, lv_pct(100), UI_BTN_H, COL_CARD2, LV_SYMBOL_SD_CARD "  Check SD card", COL_TEXT, &lv_font_montserrat_20);
  lv_obj_add_event_cb(sd, [](lv_event_t *e) {
    sd_request_mount();
    ui_btn_busy_until(lv_event_get_target_obj(e), [] { return !sd_mount_pending(); });
    ui_toast("Checking SD card...");
  }, LV_EVENT_CLICKED, nullptr);
  // Erases every recording: the first tap arms it, a second tap within 5 s formats.
  lv_obj_t *fmt = ui_btn(c, lv_pct(100), UI_BTN_H, COL_CARD2, LV_SYMBOL_TRASH "  Format SD card", COL_REC, &lv_font_montserrat_20);
  lv_obj_add_event_cb(fmt, [](lv_event_t *e) {
    static uint32_t armed_at = 0;
    static volatile bool busy = false;
    lv_obj_t *b = lv_event_get_target_obj(e);
    lv_obj_t *lbl = lv_obj_get_child(b, 0);
    if (busy) return;
    if (!sd_ready()) { ui_toast("No SD card"); return; }
    if (rec_active() || audio_is_busy()) { ui_toast("Stop recording / playback first"); return; }
    if (!armed_at || millis() - armed_at > 5000) {
      armed_at = millis();
      ui_set_text(lbl, "Tap again: ERASE all recordings");
      lv_obj_set_style_bg_color(b, COL_REC, 0);
      lv_obj_set_style_text_color(lbl, COL_BG, 0);
      lv_timer_t *t = lv_timer_create([](lv_timer_t *t) {
        lv_obj_t *b = (lv_obj_t *)lv_timer_get_user_data(t);
        if (!busy) {
          lv_obj_t *lbl = lv_obj_get_child(b, 0);
          ui_set_text(lbl, LV_SYMBOL_TRASH "  Format SD card");
          lv_obj_set_style_bg_color(b, COL_CARD2, 0);
          lv_obj_set_style_text_color(lbl, COL_REC, 0);
        }
        armed_at = 0;
      }, 5000, b);
      lv_timer_set_repeat_count(t, 1);
      return;
    }
    armed_at = 0;
    busy = true;
    ui_set_text(lbl, LV_SYMBOL_TRASH "  Format SD card");
    lv_obj_set_style_bg_color(b, COL_CARD2, 0);
    lv_obj_set_style_text_color(lbl, COL_REC, 0);
    ui_btn_busy_until(b, [] { return !busy; });
    ui_toast("Formatting SD card...", 10000);
    xTaskCreatePinnedToCore([](void *) {
      String err;
      bool ok = sd_format(err);
      ui_toast(ok ? String("SD card formatted") : "Format: " + err, 6000);
      busy = false;
      vTaskDelete(nullptr);
    }, "sd_fmt", 6144, nullptr, 3, nullptr, CORE_NET);
  }, LV_EVENT_CLICKED, nullptr);

  section(c, "Services");
  s_ip = info_card(c);
  lv_obj_t *tts = ui_btn(c, lv_pct(100), UI_BTN_H, COL_SPEAK, LV_SYMBOL_VOLUME_MAX "  Test TTS voice", COL_BG, &lv_font_montserrat_20);
  lv_obj_add_event_cb(tts, [](lv_event_t *e) {
    s_tts_busy = true;
    ui_btn_busy_until(lv_event_get_target_obj(e), [] { return !s_tts_busy; });
    xTaskCreatePinnedToCore([](void *) {
      bool ok = tts_speak("Hello! This is your Muse buddy, speaking through the local text to speech server.");
      if (!ok) ui_toast("TTS: " + tts_last_error(), 6000);
      s_tts_busy = false;
      vTaskDelete(nullptr);
    }, "tts_test", 16384, nullptr, 3, nullptr, CORE_NET);
  }, LV_EVENT_CLICKED, nullptr);

  // Auto-sync row
  lv_obj_t *sync_row = lv_obj_create(c);
  ui_style_card(sync_row);
  lv_obj_set_size(sync_row, lv_pct(100), UI_BTN_H);
  lv_obj_set_scrollable(sync_row, false);
  lv_obj_set_style_pad_hor(sync_row, 16, 0);
  lv_obj_t *sl = lv_label_create(sync_row);
  lv_label_set_text(sl, "Auto-sync to meetings");
  lv_obj_set_style_text_font(sl, &lv_font_montserrat_16, 0);
  lv_obj_align(sl, LV_ALIGN_LEFT_MID, 0, 0);
  lv_obj_t *sync_sw = lv_switch_create(sync_row);
  lv_obj_set_size(sync_sw, 60, 32);
  lv_obj_align(sync_sw, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(sync_sw, COL_OK, LV_PART_INDICATOR | LV_STATE_CHECKED);
  lv_obj_set_ext_click_area(sync_sw, 12);
  if (g_cfg.auto_sync) lv_obj_add_state(sync_sw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(sync_sw, [](lv_event_t *e) {
    g_cfg.auto_sync = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    settings_save();
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  lv_obj_t *up = ui_btn(c, lv_pct(100), UI_BTN_H, COL_MUSE, LV_SYMBOL_UPLOAD "  Upload recordings", COL_BG, &lv_font_montserrat_20);
  lv_obj_add_event_cb(up, [](lv_event_t *e) {
    if (!sd_ready()) { ui_toast("No SD card"); return; }
    meetings_push_all();
    ui_btn_busy_until(lv_event_get_target_obj(e), [] { return !meetings_push_active(); });
    ui_toast("Uploading recordings...");
  }, LV_EVENT_CLICKED, nullptr);

  lv_timer_create(status_refresh, 1500, nullptr);
  status_refresh(nullptr);

  // Password entry (full screen, above the tab bar)
  s_kb_modal = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(s_kb_modal);
  lv_obj_set_size(s_kb_modal, LCD_W, LCD_H);
  lv_obj_set_style_bg_color(s_kb_modal, COL_BG, 0);
  lv_obj_set_style_bg_opa(s_kb_modal, LV_OPA_COVER, 0);
  lv_obj_set_hidden(s_kb_modal, true);

  lv_obj_t *cancel = ui_btn(s_kb_modal, 120, 50, COL_CARD2, "Cancel", COL_TEXT, &lv_font_montserrat_16);
  lv_obj_set_pos(cancel, 40, 22);
  lv_obj_add_event_cb(cancel, [](lv_event_t *) { lv_obj_set_hidden(s_kb_modal, true); }, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *join = ui_btn(s_kb_modal, 140, 50, COL_MUSE, "Connect", COL_BG, &lv_font_montserrat_16);
  lv_obj_set_pos(join, LCD_W - 40 - 140, 22);
  lv_obj_add_event_cb(join, [](lv_event_t *) { kb_join(); }, LV_EVENT_CLICKED, nullptr);

  s_kb_title = lv_label_create(s_kb_modal);
  lv_obj_set_width(s_kb_title, UI_CONTENT_W);
  lv_label_set_long_mode(s_kb_title, LV_LABEL_LONG_DOT);
  lv_obj_set_style_text_font(s_kb_title, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(s_kb_title, COL_DIM, 0);
  lv_obj_set_pos(s_kb_title, UI_PAD, 88);

  s_pw = lv_textarea_create(s_kb_modal);
  lv_textarea_set_one_line(s_pw, true);
  lv_textarea_set_password_mode(s_pw, false);
  lv_textarea_set_placeholder_text(s_pw, "Wi-Fi password");
  lv_obj_set_style_text_font(s_pw, &lv_font_montserrat_20, 0);
  lv_obj_set_size(s_pw, UI_CONTENT_W, 56);
  lv_obj_set_pos(s_pw, UI_PAD, 116);

  s_kb = lv_keyboard_create(s_kb_modal);
  lv_obj_set_size(s_kb, UI_CONTENT_W, 252);
  lv_obj_set_pos(s_kb, UI_PAD, LCD_H - 252 - 22);
  lv_keyboard_set_textarea(s_kb, s_pw);
  lv_obj_set_style_text_font(s_kb, &lv_font_montserrat_20, LV_PART_ITEMS);
  lv_obj_add_event_cb(s_kb, [](lv_event_t *e) {
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY) kb_join();
    else if (c == LV_EVENT_CANCEL) lv_obj_set_hidden(s_kb_modal, true);
  }, LV_EVENT_ALL, nullptr);
}
