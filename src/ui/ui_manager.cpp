#include "ui_manager.h"
#include "ui_theme.h"
#include "scr_muse.h"
#include "scr_recorder.h"
#include "scr_notes.h"
#include "scr_settings.h"
#include "hw/display_touch.h"
#include "hw/power_imu.h"
#include "hw/sd_storage.h"
#include "net/wifi_manager.h"
#include "net/muse_unchained.h"
#include "net/meetings_sync.h"

static lv_obj_t *s_tv, *s_pages[4], *s_bar, *s_wifi, *s_dot, *s_sd, *s_bat, *s_toast, *s_toast_lbl;
static lv_timer_t *s_toast_timer;

bool ui_lock(uint32_t t) { return xSemaphoreTakeRecursive(g_lvgl_mutex, pdMS_TO_TICKS(t)) == pdTRUE; }
void ui_unlock() { xSemaphoreGiveRecursive(g_lvgl_mutex); }
lv_obj_t *ui_page(int i) { return s_pages[i]; }
int ui_current_page() {
  lv_obj_t *t = lv_tileview_get_tile_active(s_tv);
  for (int i = 0; i < 4; i++) if (s_pages[i] == t) return i;
  return 0;
}
void ui_goto(int p) { if (ui_lock()) { lv_tileview_set_tile_by_index(s_tv, p, 0, LV_ANIM_ON); ui_unlock(); } }

void ui_toast(const String &msg, uint32_t ms) {
  if (!ui_lock(500)) return;
  lv_label_set_text(s_toast_lbl, msg.c_str());
  lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
  lv_timer_reset(s_toast_timer);
  lv_timer_set_period(s_toast_timer, ms);
  lv_timer_resume(s_toast_timer);
  ui_unlock();
}

static void status_update(lv_timer_t *) {
  // Wi-Fi: RSSI bars as text glyph
  int r = wifi_rssi();
  lv_label_set_text(s_wifi, r == -127 ? LV_SYMBOL_CLOSE : LV_SYMBOL_WIFI);
  lv_obj_set_style_text_color(s_wifi, r > -70 ? COL_OK : r > -85 ? COL_WARN : COL_REC, 0);

  MuseAuth a = muse_auth();
  lv_color_t c = a == MuseAuth::Ok ? COL_OK : a == MuseAuth::CookieExpired ? COL_WARN : a == MuseAuth::Offline ? COL_REC : COL_DIM;
  lv_obj_set_style_bg_color(s_dot, c, 0);

  if (sd_ready()) lv_label_set_text_fmt(s_sd, LV_SYMBOL_SD_CARD " %.1fG", sd_free_bytes() / 1073741824.0);
  else lv_label_set_text(s_sd, LV_SYMBOL_SD_CARD " --");

  int b = power_battery_pct();
  if (b < 0) lv_label_set_text(s_bat, LV_SYMBOL_BATTERY_EMPTY " --");
  else lv_label_set_text_fmt(s_bat, "%s%d%%", power_charging() ? LV_SYMBOL_CHARGE : "", b);
  lv_obj_set_style_text_color(s_bat, b >= 0 && b < 15 ? COL_REC : COL_TEXT, 0);
}

static void build_status_bar() {
  s_bar = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(s_bar);
  lv_obj_set_size(s_bar, LCD_W, UI_STATUS_H);
  lv_obj_set_style_bg_color(s_bar, COL_BG, 0);
  lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_text_font(s_bar, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(s_bar, COL_TEXT, 0);

  // Items sit inside the 55 px corner radius (UI_SAFE+ margin on each side)
  s_wifi = lv_label_create(s_bar);
  lv_obj_align(s_wifi, LV_ALIGN_LEFT_MID, 40, 0);
  s_dot = lv_obj_create(s_bar);
  lv_obj_remove_style_all(s_dot);
  lv_obj_set_size(s_dot, 10, 10);
  lv_obj_set_style_radius(s_dot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, 0);
  lv_obj_align(s_dot, LV_ALIGN_LEFT_MID, 70, 0);
  s_sd = lv_label_create(s_bar);
  lv_obj_align(s_sd, LV_ALIGN_CENTER, 20, 0);
  s_bat = lv_label_create(s_bar);
  lv_obj_align(s_bat, LV_ALIGN_RIGHT_MID, -40, 0);
  lv_timer_create(status_update, 1000, nullptr);
  status_update(nullptr);
}

static void build_toast() {
  s_toast = lv_obj_create(lv_layer_top());
  ui_style_card(s_toast);
  lv_obj_set_style_bg_color(s_toast, lv_color_hex(0x1E2430), 0);
  lv_obj_set_size(s_toast, LCD_W - 80, LV_SIZE_CONTENT);
  lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -UI_SAFE - 8);
  lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
  lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_CLICKABLE);
  s_toast_lbl = lv_label_create(s_toast);
  lv_obj_set_width(s_toast_lbl, LCD_W - 110);
  lv_label_set_long_mode(s_toast_lbl, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(s_toast_lbl, LV_TEXT_ALIGN_CENTER, 0);
  s_toast_timer = lv_timer_create([](lv_timer_t *t) {
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(t);
  }, 2500, nullptr);
  lv_timer_pause(s_toast_timer);
}

void ui_begin() {
  lv_obj_t *scr = lv_screen_active();
  ui_style_screen(scr);
  s_tv = lv_tileview_create(scr);
  ui_style_screen(s_tv);
  lv_obj_set_size(s_tv, LCD_W, LCD_H);
  lv_obj_set_scrollbar_mode(s_tv, LV_SCROLLBAR_MODE_OFF);
  for (int i = 0; i < 4; i++) {
    s_pages[i] = lv_tileview_add_tile(s_tv, i, 0, i == 0 ? LV_DIR_RIGHT : i == 3 ? LV_DIR_LEFT : LV_DIR_HOR);
    ui_style_screen(s_pages[i]);
  }
  scr_muse_build(s_pages[0]);
  scr_recorder_build(s_pages[1]);
  scr_notes_build(s_pages[2]);
  scr_settings_build(s_pages[3]);
  build_status_bar();
  build_toast();

  muse_set_error_cb([](const char *m) { ui_toast(m, 4000); });
  meetings_set_toast([](const String &s) { ui_toast(s); });
}
