#include "ui_manager.h"
#include "ui_theme.h"
#include "scr_muse.h"
#include "scr_recorder.h"
#include "scr_notes.h"
#include "scr_settings.h"
#include "hw/display_touch.h"
#include "hw/power_imu.h"
#include "hw/sd_storage.h"
#include "hw/audio_codec.h"
#include "net/wifi_manager.h"
#include "net/muse_unchained.h"
#include "net/meetings_sync.h"
#include "muse/muse_ble.h"

#define NTABS 4

static lv_obj_t *s_tv, *s_pages[NTABS], *s_bar, *s_wifi, *s_dot, *s_sd, *s_bat, *s_toast, *s_toast_lbl;
static lv_obj_t *s_tab[NTABS], *s_tab_icon[NTABS], *s_tab_lbl[NTABS];
static lv_timer_t *s_toast_timer;

bool ui_lock(uint32_t t) { return xSemaphoreTakeRecursive(g_lvgl_mutex, pdMS_TO_TICKS(t)) == pdTRUE; }
void ui_unlock() { xSemaphoreGiveRecursive(g_lvgl_mutex); }
lv_obj_t *ui_page(int i) { return s_pages[i]; }
int ui_current_page() {
  lv_obj_t *t = lv_tileview_get_tile_active(s_tv);
  for (int i = 0; i < NTABS; i++) if (s_pages[i] == t) return i;
  return 0;
}
void ui_goto(int p) { if (ui_lock()) { lv_tileview_set_tile_by_index(s_tv, p, 0, LV_ANIM_ON); ui_unlock(); } }

void ui_toast(const String &msg, uint32_t ms) {
  Serial.printf("[ui] toast: %s\n", msg.c_str());
  if (!ui_lock(500)) return;
  lv_label_set_text(s_toast_lbl, msg.c_str());
  lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
  lv_timer_reset(s_toast_timer);
  lv_timer_set_period(s_toast_timer, ms);
  lv_timer_resume(s_toast_timer);
  ui_unlock();
}

static void status_update(lv_timer_t *) {
  int r = wifi_rssi();
  ui_set_text(s_wifi, r == -127 ? (wifi_ap_mode() ? LV_SYMBOL_WIFI " AP" : LV_SYMBOL_CLOSE) : LV_SYMBOL_WIFI);
  lv_obj_set_style_text_color(s_wifi, r == -127 ? (wifi_ap_mode() ? COL_WARN : COL_REC) : r > -70 ? COL_OK : r > -85 ? COL_WARN : COL_REC, 0);

  MuseAuth a = muse_auth();
  lv_color_t c = a == MuseAuth::Ok ? COL_OK : a == MuseAuth::Rejected ? COL_WARN : a == MuseAuth::Offline ? COL_REC :
                 a == MuseAuth::NotPaired ? COL_SPEAK : COL_DIM;
  lv_obj_set_style_bg_color(s_dot, c, 0);

  char buf[24];
  if (sd_ready()) snprintf(buf, sizeof buf, LV_SYMBOL_SD_CARD " %.1fG", sd_free_bytes() / 1073741824.0);
  else snprintf(buf, sizeof buf, LV_SYMBOL_SD_CARD " none");
  ui_set_text(s_sd, buf);
  lv_obj_set_style_text_color(s_sd, sd_ready() ? COL_TEXT : COL_WARN, 0);

  int b = power_battery_pct();
  if (b < 0) snprintf(buf, sizeof buf, LV_SYMBOL_BATTERY_EMPTY " --");
  else snprintf(buf, sizeof buf, "%s%d%%", power_charging() ? LV_SYMBOL_CHARGE " " : "", b);
  ui_set_text(s_bat, buf);
  lv_obj_set_style_text_color(s_bat, b >= 0 && b < 15 ? COL_REC : COL_TEXT, 0);
}

static void build_status_bar() {
  s_bar = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(s_bar);
  lv_obj_set_size(s_bar, LCD_W, UI_STATUS_H);
  lv_obj_set_style_bg_color(s_bar, COL_BG, 0);
  lv_obj_set_style_bg_opa(s_bar, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s_bar, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_text_font(s_bar, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(s_bar, COL_TEXT, 0);

  // Items sit inside the rounded corners (~55 px radius)
  s_wifi = lv_label_create(s_bar);
  lv_obj_align(s_wifi, LV_ALIGN_LEFT_MID, 38, 0);
  s_dot = lv_obj_create(s_bar);
  lv_obj_remove_style_all(s_dot);
  lv_obj_set_size(s_dot, 12, 12);
  lv_obj_set_style_radius(s_dot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, 0);
  lv_obj_align(s_dot, LV_ALIGN_LEFT_MID, 90, 0);
  s_sd = lv_label_create(s_bar);
  lv_obj_align(s_sd, LV_ALIGN_CENTER, 22, 0);
  s_bat = lv_label_create(s_bar);
  lv_obj_align(s_bat, LV_ALIGN_RIGHT_MID, -38, 0);
  lv_timer_create(status_update, 1000, nullptr);
  status_update(nullptr);
}

static void tabs_highlight(int active) {
  for (int i = 0; i < NTABS; i++) {
    bool sel = i == active;
    lv_obj_set_style_bg_opa(s_tab[i], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_color_t c = sel ? COL_MUSE : COL_DIM;
    lv_obj_set_style_text_color(s_tab_lbl[i], c, 0);
    if (i == 1) lv_obj_set_style_bg_opa(s_tab_icon[i], sel ? LV_OPA_COVER : LV_OPA_60, 0);
    else lv_obj_set_style_text_color(s_tab_icon[i], c, 0);
  }
}

// Floating pill with four large tabs (icon + label). Record tab uses a drawn red dot as its icon.
static void build_nav() {
  static const char *labels[NTABS] = {"Muse", "Record", "Library", "Settings"};
  static const char *icons[NTABS] = {LV_SYMBOL_EYE_OPEN, nullptr, LV_SYMBOL_LIST, LV_SYMBOL_SETTINGS};

  lv_obj_t *nav = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(nav);
  lv_obj_set_size(nav, LCD_W - 2 * UI_PAD, UI_NAV_H);
  lv_obj_set_pos(nav, UI_PAD, UI_NAV_Y);
  lv_obj_set_style_bg_color(nav, COL_CARD, 0);
  lv_obj_set_style_bg_opa(nav, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(nav, UI_NAV_H / 2, 0);
  lv_obj_set_style_pad_all(nav, 4, 0);
  lv_obj_remove_flag(nav, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_flex_flow(nav, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(nav, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

  for (int i = 0; i < NTABS; i++) {
    lv_obj_t *t = lv_obj_create(nav);
    lv_obj_remove_style_all(t);
    lv_obj_set_size(t, 78, UI_NAV_H - 8);
    lv_obj_set_style_radius(t, (UI_NAV_H - 8) / 2, 0);
    lv_obj_set_style_bg_color(t, lv_color_hex(0x0B2A33), 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(t, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(t, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(t, 2, 0);
    lv_obj_remove_flag(t, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
    if (icons[i]) {
      s_tab_icon[i] = lv_label_create(t);
      lv_label_set_text(s_tab_icon[i], icons[i]);
      lv_obj_set_style_text_font(s_tab_icon[i], &lv_font_montserrat_20, 0);
    } else {
      s_tab_icon[i] = ui_shape(t, 18, 18, LV_RADIUS_CIRCLE, COL_REC);
    }
    s_tab_lbl[i] = lv_label_create(t);
    lv_label_set_text(s_tab_lbl[i], labels[i]);
    lv_obj_set_style_text_font(s_tab_lbl[i], &lv_font_montserrat_12, 0);
    lv_obj_add_event_cb(t, [](lv_event_t *e) { ui_goto((int)(intptr_t)lv_event_get_user_data(e)); },
                        LV_EVENT_CLICKED, (void *)(intptr_t)i);
    s_tab[i] = t;
  }
  tabs_highlight(0);

  lv_timer_create([](lv_timer_t *) {
    static int last = -1;
    int p = ui_current_page();
    if (p != last) { last = p; tabs_highlight(p); }
  }, 100, nullptr);
}

static void build_toast() {
  s_toast = lv_obj_create(lv_layer_top());
  ui_style_card(s_toast);
  lv_obj_set_style_bg_color(s_toast, lv_color_hex(0x2A3144), 0);
  lv_obj_set_style_radius(s_toast, 24, 0);
  lv_obj_set_size(s_toast, LCD_W - 56, LV_SIZE_CONTENT);
  lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -(UI_NAV_H + UI_NAV_MARGIN + 10));
  lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
  lv_obj_remove_flag(s_toast, LV_OBJ_FLAG_CLICKABLE);
  s_toast_lbl = lv_label_create(s_toast);
  lv_obj_set_width(s_toast_lbl, LCD_W - 56 - 24);
  lv_label_set_long_mode(s_toast_lbl, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(s_toast_lbl, LV_TEXT_ALIGN_CENTER, 0);
  s_toast_timer = lv_timer_create([](lv_timer_t *t) {
    lv_obj_add_flag(s_toast, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(t);
  }, 2500, nullptr);
  lv_timer_pause(s_toast_timer);
}

// Shown when the Muse app asks for an on-device confirmation (pairing_policy confirm_press).
static lv_obj_t *s_pair_modal;
static void build_pair_prompt() {
  s_pair_modal = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(s_pair_modal);
  lv_obj_set_size(s_pair_modal, LCD_W, LCD_H);
  lv_obj_set_style_bg_color(s_pair_modal, COL_BG, 0);
  lv_obj_set_style_bg_opa(s_pair_modal, LV_OPA_COVER, 0);
  lv_obj_add_flag(s_pair_modal, LV_OBJ_FLAG_HIDDEN);

  lv_obj_t *t = lv_label_create(s_pair_modal);
  lv_label_set_text(t, "Pair with Muse?");
  lv_obj_set_style_text_font(t, &lv_font_montserrat_28, 0);
  lv_obj_set_style_text_color(t, COL_TEXT, 0);
  lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 90);

  lv_obj_t *d = lv_label_create(s_pair_modal);
  lv_label_set_text(d, "The Muse app is asking to set up this device. Only confirm if you started it.");
  lv_obj_set_width(d, LCD_W - 72);
  lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_align(d, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_font(d, &lv_font_montserrat_16, 0);
  lv_obj_set_style_text_color(d, COL_DIM, 0);
  lv_obj_align(d, LV_ALIGN_TOP_MID, 0, 150);

  lv_obj_t *ok = ui_btn(s_pair_modal, LCD_W - 80, 72, COL_SPEAK, "Pair", COL_BG, &lv_font_montserrat_28);
  lv_obj_align(ok, LV_ALIGN_TOP_MID, 0, 250);
  lv_obj_add_event_cb(ok, [](lv_event_t *) { muse_pair_confirm(true); lv_obj_add_flag(s_pair_modal, LV_OBJ_FLAG_HIDDEN); },
                      LV_EVENT_CLICKED, nullptr);
  lv_obj_t *no = ui_btn(s_pair_modal, LCD_W - 80, 60, COL_CARD2, "Not now", COL_TEXT, &lv_font_montserrat_20);
  lv_obj_align(no, LV_ALIGN_TOP_MID, 0, 336);
  lv_obj_add_event_cb(no, [](lv_event_t *) { muse_pair_confirm(false); lv_obj_add_flag(s_pair_modal, LV_OBJ_FLAG_HIDDEN); },
                      LV_EVENT_CLICKED, nullptr);

  lv_timer_create([](lv_timer_t *) {
    bool want = muse_pair_confirm_pending();
    if (want == !lv_obj_has_flag(s_pair_modal, LV_OBJ_FLAG_HIDDEN)) return;
    if (want) { lv_obj_remove_flag(s_pair_modal, LV_OBJ_FLAG_HIDDEN); ui_goto(0); }
    else lv_obj_add_flag(s_pair_modal, LV_OBJ_FLAG_HIDDEN);
  }, 250, nullptr);
}

void ui_begin() {
  lv_obj_t *scr = lv_screen_active();
  ui_style_screen(scr);
  s_tv = lv_tileview_create(scr);
  ui_style_screen(s_tv);
  lv_obj_set_size(s_tv, LCD_W, LCD_H);
  lv_obj_set_scrollbar_mode(s_tv, LV_SCROLLBAR_MODE_OFF);
  for (int i = 0; i < NTABS; i++) {
    s_pages[i] = lv_tileview_add_tile(s_tv, i, 0, i == 0 ? LV_DIR_RIGHT : i == NTABS - 1 ? LV_DIR_LEFT : LV_DIR_HOR);
    ui_style_screen(s_pages[i]);
  }
  lv_obj_add_event_cb(s_tv, [](lv_event_t *) {
    static const char *names[] = {"Muse", "Recorder", "Notes", "Settings"};
    int p = ui_current_page();
    Serial.printf("[ui] screen %d: %s\n", p + 1, p < 4 ? names[p] : "?");
  }, LV_EVENT_VALUE_CHANGED, nullptr);
  // A deliberate horizontal drag flips the page. LVGL alone only does so past half the screen or on a
  // strong predicted throw, which slow full-screen redraws (few touch samples per swipe) rarely give.
  lv_obj_add_event_cb(s_tv, [](lv_event_t *e) {
    lv_indev_t *in = lv_indev_active();
    if (!in || lv_indev_get_scroll_dir(in) != LV_DIR_HOR) return;
    int cur = ui_current_page();
    int32_t moved = lv_obj_get_scroll_x(s_tv) - lv_obj_get_x(s_pages[cur]);
    int next = moved > 40 ? cur + 1 : moved < -40 ? cur - 1 : cur;
    if (next == cur || next < 0 || next >= NTABS) return;  // short drag: let LVGL snap back
    lv_indev_reset(in, s_tv);                               // cancel LVGL's own throw/snap
    lv_tileview_set_tile_by_index(s_tv, next, 0, LV_ANIM_ON);
  }, LV_EVENT_SCROLL_THROW_BEGIN, nullptr);
  // Layer-top order matters: bar + tabs first, then screen modals (cover them), toast last (on top of all).
  build_status_bar();
  build_nav();
  scr_muse_build(s_pages[0]);
  scr_recorder_build(s_pages[1]);
  scr_notes_build(s_pages[2]);
  scr_settings_build(s_pages[3]);
  build_pair_prompt();
  build_toast();

  muse_set_error_cb([](const char *m) { ui_toast(m, 4000); });
  meetings_set_toast([](const String &s) { ui_toast(s); });
}
