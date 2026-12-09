#include "scr_settings.h"
#include "ui_theme.h"
#include "ui_manager.h"
#include "hw/display_touch.h"
#include "hw/audio_codec.h"
#include "net/wifi_manager.h"
#include "net/muse_tts.h"
#include "settings.h"

static lv_obj_t *s_wifi_list, *s_kb_modal, *s_kb, *s_pw, *s_ip, *s_scan_btn_lbl;
static String s_pick_ssid;
static bool s_scanning = false;

static lv_obj_t *section(lv_obj_t *p, const char *t) {
  lv_obj_t *l = lv_label_create(p);
  lv_label_set_text(l, t);
  lv_obj_set_style_text_color(l, COL_MUSE, 0);
  return l;
}

static lv_obj_t *slider_row(lv_obj_t *p, const char *name, int mn, int mx, int val, void (*cb)(int)) {
  lv_obj_t *l = lv_label_create(p);
  lv_label_set_text(l, name);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
  lv_obj_t *s = lv_slider_create(p);
  lv_obj_set_width(s, lv_pct(92));
  lv_slider_set_range(s, mn, mx);
  lv_slider_set_value(s, val, LV_ANIM_OFF);
  lv_obj_set_style_bg_color(s, COL_MUSE, LV_PART_INDICATOR);
  lv_obj_set_style_bg_color(s, COL_MUSE, LV_PART_KNOB);
  lv_obj_set_ext_click_area(s, 12);
  lv_obj_add_event_cb(s, [](lv_event_t *e) {
    auto f = (void (*)(int))lv_event_get_user_data(e);
    f(lv_slider_get_value(lv_event_get_target_obj(e)));
  }, LV_EVENT_VALUE_CHANGED, (void *)cb);
  lv_obj_add_event_cb(s, [](lv_event_t *) { settings_save(); }, LV_EVENT_RELEASED, nullptr);
  return s;
}

static void fill_wifi(const std::vector<ScanItem> &items) {
  lv_obj_clean(s_wifi_list);
  for (auto &it : items) {
    lv_obj_t *b = lv_button_create(s_wifi_list);
    lv_obj_set_size(b, lv_pct(100), 40);
    lv_obj_set_style_bg_color(b, COL_CARD, 0);
    lv_obj_t *l = lv_label_create(b);
    const char *bars = it.rssi > -60 ? "|||" : it.rssi > -75 ? "||." : "|..";
    lv_label_set_text_fmt(l, "%s %s  %s", it.secure ? LV_SYMBOL_EYE_CLOSE : " ", it.ssid.c_str(), bars);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    String *ssid = new String(it.ssid);
    bool secure = it.secure;
    lv_obj_set_user_data(b, (void *)(uintptr_t)secure);
    lv_obj_add_event_cb(b, [](lv_event_t *e) {
      String *s = (String *)lv_event_get_user_data(e);
      s_pick_ssid = *s;
      bool sec = (uintptr_t)lv_obj_get_user_data(lv_event_get_target_obj(e));
      if (!sec) { wifi_join(s_pick_ssid, ""); ui_toast("Connecting..."); return; }
      lv_textarea_set_text(s_pw, "");
      lv_obj_remove_flag(s_kb_modal, LV_OBJ_FLAG_HIDDEN);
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

static lv_timer_t *s_scan_timer;

void scr_settings_build(lv_obj_t *page) {
  lv_obj_t *c = lv_obj_create(page);
  lv_obj_remove_style_all(c);
  lv_obj_set_size(c, LCD_W - 2 * UI_SAFE, LCD_H - UI_STATUS_H - UI_SAFE);
  lv_obj_align(c, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 4);
  lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(c, 10, 0);
  lv_obj_set_style_pad_bottom(c, 40, 0);
  lv_obj_set_scroll_dir(c, LV_DIR_VER);

  section(c, "Wi-Fi");
  lv_obj_t *scan = lv_button_create(c);
  lv_obj_set_size(scan, lv_pct(100), 40);
  lv_obj_set_style_bg_color(scan, COL_MUSE, 0);
  s_scan_btn_lbl = lv_label_create(scan);
  lv_label_set_text(s_scan_btn_lbl, LV_SYMBOL_REFRESH "  Scan Wi-Fi");
  lv_obj_set_style_text_color(s_scan_btn_lbl, COL_BG, 0);
  lv_obj_center(s_scan_btn_lbl);
  lv_obj_add_event_cb(scan, [](lv_event_t *) {
    if (s_scanning) return;
    s_scanning = true;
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
  lv_obj_set_style_pad_row(s_wifi_list, 6, 0);

  section(c, "Hardware & Audio");
  slider_row(c, "Brightness", 10, 100, g_cfg.brightness, [](int v) { g_cfg.brightness = v; display_set_brightness(v); });
  slider_row(c, "Speaker volume", 0, 100, g_cfg.speaker_vol, [](int v) { g_cfg.speaker_vol = v; audio_set_volume(v); });
  slider_row(c, "Mic gain", 0, 10, g_cfg.mic_gain, [](int v) { g_cfg.mic_gain = v; audio_set_mic_gain(v); });
  slider_row(c, "Auto-nap (s, 0 = never)", 0, 300, g_cfg.nap_timeout, [](int v) { g_cfg.nap_timeout = v; });

  section(c, "Services");
  s_ip = lv_label_create(c);
  lv_obj_set_width(s_ip, lv_pct(100));
  lv_label_set_long_mode(s_ip, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(s_ip, &lv_font_montserrat_14, 0);
  lv_timer_create([](lv_timer_t *) {
    lv_label_set_text_fmt(s_ip, "Web portal: http://%s\nPaste Muse cookie, TTS URL and API key there.", wifi_ip().c_str());
  }, 2000, nullptr);

  lv_obj_t *tts = lv_button_create(c);
  lv_obj_set_size(tts, lv_pct(100), 40);
  lv_obj_set_style_bg_color(tts, COL_SPEAK, 0);
  lv_obj_t *tl = lv_label_create(tts);
  lv_label_set_text(tl, LV_SYMBOL_VOLUME_MAX "  Test TTS Voice");
  lv_obj_set_style_text_color(tl, COL_BG, 0);
  lv_obj_center(tl);
  lv_obj_add_event_cb(tts, [](lv_event_t *) {
    xTaskCreatePinnedToCore([](void *) {
      bool ok = tts_speak("Hello! This is your Muse buddy, speaking through the local text to speech server.");
      if (!ok) ui_toast("TTS unavailable - check URL");
      vTaskDelete(nullptr);
    }, "tts_test", 16384, nullptr, 3, nullptr, CORE_NET);
  }, LV_EVENT_CLICKED, nullptr);

  // Password keyboard modal (full screen)
  s_kb_modal = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(s_kb_modal);
  lv_obj_set_size(s_kb_modal, LCD_W, LCD_H);
  lv_obj_set_style_bg_color(s_kb_modal, COL_BG, 0);
  lv_obj_set_style_bg_opa(s_kb_modal, LV_OPA_COVER, 0);
  lv_obj_add_flag(s_kb_modal, LV_OBJ_FLAG_HIDDEN);
  s_pw = lv_textarea_create(s_kb_modal);
  lv_textarea_set_one_line(s_pw, true);
  lv_textarea_set_password_mode(s_pw, false);
  lv_textarea_set_placeholder_text(s_pw, "Wi-Fi password");
  lv_obj_set_size(s_pw, LCD_W - 2 * UI_SAFE - 20, 48);
  lv_obj_align(s_pw, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 30);
  s_kb = lv_keyboard_create(s_kb_modal);
  lv_obj_set_size(s_kb, LCD_W - 16, 240);
  lv_obj_align(s_kb, LV_ALIGN_BOTTOM_MID, 0, -UI_SAFE + 6);
  lv_keyboard_set_textarea(s_kb, s_pw);
  lv_obj_add_event_cb(s_kb, [](lv_event_t *e) {
    lv_event_code_t c = lv_event_get_code(e);
    if (c == LV_EVENT_READY) {
      wifi_join(s_pick_ssid, lv_textarea_get_text(s_pw));
      ui_toast("Saved - connecting");
      lv_obj_add_flag(s_kb_modal, LV_OBJ_FLAG_HIDDEN);
    } else if (c == LV_EVENT_CANCEL) lv_obj_add_flag(s_kb_modal, LV_OBJ_FLAG_HIDDEN);
  }, LV_EVENT_ALL, nullptr);
}
