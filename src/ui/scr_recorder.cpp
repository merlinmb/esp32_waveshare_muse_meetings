#include "scr_recorder.h"
#include "ui_theme.h"
#include "ui_manager.h"
#include "hw/audio_codec.h"
#include "hw/power_imu.h"
#include "hw/sd_storage.h"
#include "net/meetings_sync.h"
#include "settings.h"

#define VU_BARS 16
#define VU_H 80
#define REC_D 96
#define SIDE_D 68
#define ROW_Y 206
#define ROW_CY (ROW_Y + REC_D / 2)

static lv_obj_t *s_bars[VU_BARS], *s_time, *s_status, *s_pulse, *s_rec_btn, *s_ic_dot, *s_ic_sq;
static lv_obj_t *s_pause_btn, *s_pause_a, *s_pause_b, *s_play_lbl, *s_flag_btn, *s_sync_sw;
static int s_mode = -1;        // 0 idle, 1 recording, 2 paused
static bool s_sd_prev = false;
static bool s_vu_flat = false;
static int s_bar_h[VU_BARS];

static void set_vu_flat() {
  for (int i = 0; i < VU_BARS; i++) {
    s_bar_h[i] = 4;
    lv_obj_set_height(s_bars[i], 4);
    lv_obj_set_style_bg_color(s_bars[i], COL_CARD2, 0);
  }
  s_vu_flat = true;
}

// Applies everything that depends only on the recorder mode / SD state.
static void apply_mode(int mode, bool sd) {
  bool act = mode != 0;
  lv_obj_set_flag(s_ic_dot, LV_OBJ_FLAG_HIDDEN, act);
  lv_obj_set_flag(s_ic_sq, LV_OBJ_FLAG_HIDDEN, !act);
  lv_obj_set_flag(s_pause_a, LV_OBJ_FLAG_HIDDEN, mode == 2);
  lv_obj_set_flag(s_pause_b, LV_OBJ_FLAG_HIDDEN, mode == 2);
  lv_obj_set_flag(s_play_lbl, LV_OBJ_FLAG_HIDDEN, mode != 2);
  lv_obj_set_style_opa(s_pause_btn, act ? LV_OPA_COVER : LV_OPA_40, 0);
  lv_obj_set_style_opa(s_flag_btn, act ? LV_OPA_COVER : LV_OPA_40, 0);
  lv_obj_set_style_opa(s_rec_btn, sd || act ? LV_OPA_COVER : LV_OPA_50, 0);
  lv_obj_set_style_text_color(s_time, mode == 1 ? COL_REC : mode == 2 ? COL_WARN : COL_TEXT, 0);
  if (mode == 1) { ui_set_text(s_status, "Recording"); lv_obj_set_style_text_color(s_status, COL_REC, 0); }
  else if (mode == 2) { ui_set_text(s_status, "Paused"); lv_obj_set_style_text_color(s_status, COL_WARN, 0); }
  else if (!sd) { ui_set_text(s_status, "No SD card - insert one"); lv_obj_set_style_text_color(s_status, COL_WARN, 0); }
  else { ui_set_text(s_status, "Tap to start recording"); lv_obj_set_style_text_color(s_status, COL_DIM, 0); }
  if (mode != 1) lv_obj_add_flag(s_pulse, LV_OBJ_FLAG_HIDDEN);
}

static void tick(lv_timer_t *) {
  bool act = rec_active(), paused = rec_paused(), sd = sd_ready();
  int mode = !act ? 0 : paused ? 2 : 1;
  if (mode != s_mode || sd != s_sd_prev) {
    s_mode = mode;
    s_sd_prev = sd;
    apply_mode(mode, sd);
  }

  // VU meter only moves while audio is actually being recorded
  if (mode == 1) {
    float b[VU_BARS];
    audio_spectrum(b);
    for (int i = 0; i < VU_BARS; i++) {
      int h = constrain(4 + (int)(b[i] * (VU_H - 4)), 4, VU_H);
      if (h != s_bar_h[i]) { s_bar_h[i] = h; lv_obj_set_height(s_bars[i], h); }
      if (s_vu_flat) lv_obj_set_style_bg_color(s_bars[i], COL_REC, 0);
    }
    s_vu_flat = false;

    float p = (lv_tick_get() % 1200) / 1200.0f;
    int d = REC_D + 4 + (int)(p * 16);
    lv_obj_set_size(s_pulse, d, d);
    lv_obj_set_pos(s_pulse, LCD_W / 2 - d / 2, ROW_CY - d / 2);
    lv_obj_set_style_border_opa(s_pulse, (lv_opa_t)(200 * (1 - p)), 0);
    lv_obj_remove_flag(s_pulse, LV_OBJ_FLAG_HIDDEN);
  } else if (!s_vu_flat) {
    set_vu_flat();
  }

  static uint32_t last_s = (uint32_t)-1;
  uint32_t s = rec_elapsed_s();
  if (s != last_s) {
    last_s = s;
    char t[16];
    snprintf(t, sizeof t, "%02u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    lv_label_set_text(s_time, t);
  }
}

static lv_obj_t *round_btn(lv_obj_t *p, int d, lv_color_t col) {
  lv_obj_t *b = lv_button_create(p);
  lv_obj_set_size(b, d, d);
  lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(b, col, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_70, LV_STATE_PRESSED);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_outline_width(b, 0, 0);
  lv_obj_set_style_border_width(b, 0, 0);
  lv_obj_set_style_pad_all(b, 0, 0);
  return b;
}

static lv_obj_t *caption(lv_obj_t *p, const char *txt, int cx, int y) {
  lv_obj_t *l = lv_label_create(p);
  lv_label_set_text(l, txt);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(l, COL_DIM, 0);
  lv_obj_set_width(l, SIDE_D + 16);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_pos(l, cx - (SIDE_D + 16) / 2, y);
  return l;
}

static void saved_toast() { ui_toast(g_cfg.auto_sync ? "Saved - queued for sync" : "Recording saved"); }

void scr_recorder_build(lv_obj_t *page) {
  // VU meter
  lv_obj_t *vis = lv_obj_create(page);
  lv_obj_remove_style_all(vis);
  lv_obj_set_size(vis, UI_CONTENT_W, VU_H);
  lv_obj_set_pos(vis, UI_PAD, UI_CONTENT_Y + 6);
  lv_obj_remove_flag(vis, LV_OBJ_FLAG_SCROLLABLE);
  const int bw = 15, gap = (UI_CONTENT_W - VU_BARS * bw) / (VU_BARS - 1);
  for (int i = 0; i < VU_BARS; i++) {
    s_bars[i] = lv_obj_create(vis);
    lv_obj_remove_style_all(s_bars[i]);
    lv_obj_set_size(s_bars[i], bw, 4);
    lv_obj_set_style_bg_opa(s_bars[i], LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_bars[i], 6, 0);
    lv_obj_align(s_bars[i], LV_ALIGN_BOTTOM_LEFT, i * (bw + gap), 0);
  }
  set_vu_flat();

  s_time = lv_label_create(page);
  lv_obj_set_style_text_font(s_time, &lv_font_montserrat_48, 0);
  lv_label_set_text(s_time, "00:00:00");
  lv_obj_align(s_time, LV_ALIGN_TOP_MID, 0, UI_CONTENT_Y + 92);

  s_status = lv_label_create(page);
  lv_obj_set_style_text_font(s_status, &lv_font_montserrat_16, 0);
  lv_label_set_text(s_status, "");
  lv_obj_align(s_status, LV_ALIGN_TOP_MID, 0, UI_CONTENT_Y + 148);

  // Pulse ring sits under the record button
  s_pulse = lv_obj_create(page);
  lv_obj_remove_style_all(s_pulse);
  lv_obj_set_style_radius(s_pulse, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_border_width(s_pulse, 3, 0);
  lv_obj_set_style_border_color(s_pulse, COL_REC, 0);
  lv_obj_add_flag(s_pulse, LV_OBJ_FLAG_HIDDEN);
  lv_obj_remove_flag(s_pulse, LV_OBJ_FLAG_CLICKABLE);

  // Centre: start / stop. Icon is drawn from shapes: white dot = record, white square = stop.
  s_rec_btn = round_btn(page, REC_D, COL_REC);
  lv_obj_set_pos(s_rec_btn, LCD_W / 2 - REC_D / 2, ROW_Y);
  s_ic_dot = ui_shape(s_rec_btn, 38, 38, LV_RADIUS_CIRCLE, lv_color_white());
  lv_obj_center(s_ic_dot);
  s_ic_sq = ui_shape(s_rec_btn, 32, 32, 8, lv_color_white());
  lv_obj_center(s_ic_sq);
  lv_obj_add_flag(s_ic_sq, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_event_cb(s_rec_btn, [](lv_event_t *) {
    if (!rec_active()) {
      if (!rec_start()) ui_toast(sd_ready() ? "Cannot start recording" : "No SD card - insert one");
    } else if (rec_stop()) saved_toast();
  }, LV_EVENT_CLICKED, nullptr);

  // Left: pause / resume
  const int side_y = ROW_CY - SIDE_D / 2;
  const int left_cx = UI_PAD + 8 + SIDE_D / 2, right_cx = LCD_W - UI_PAD - 8 - SIDE_D / 2;
  s_pause_btn = round_btn(page, SIDE_D, COL_CARD2);
  lv_obj_set_pos(s_pause_btn, left_cx - SIDE_D / 2, side_y);
  lv_obj_set_flex_flow(s_pause_btn, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(s_pause_btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_set_style_pad_column(s_pause_btn, 7, 0);
  s_pause_a = ui_shape(s_pause_btn, 9, 28, 3, COL_TEXT);
  s_pause_b = ui_shape(s_pause_btn, 9, 28, 3, COL_TEXT);
  s_play_lbl = lv_label_create(s_pause_btn);
  lv_label_set_text(s_play_lbl, LV_SYMBOL_PLAY);
  lv_obj_set_style_text_font(s_play_lbl, &lv_font_montserrat_28, 0);
  lv_obj_set_style_text_color(s_play_lbl, COL_TEXT, 0);
  lv_obj_add_flag(s_play_lbl, LV_OBJ_FLAG_HIDDEN);
  lv_obj_add_event_cb(s_pause_btn, [](lv_event_t *) { if (rec_active()) rec_pause(!rec_paused()); }, LV_EVENT_CLICKED, nullptr);
  caption(page, "Pause", left_cx, side_y + SIDE_D + 4);

  // Right: flag key moment
  s_flag_btn = round_btn(page, SIDE_D, COL_CARD2);
  lv_obj_set_pos(s_flag_btn, right_cx - SIDE_D / 2, side_y);
  lv_obj_t *fl = lv_label_create(s_flag_btn);
  lv_label_set_text(fl, LV_SYMBOL_BELL);
  lv_obj_set_style_text_font(fl, &lv_font_montserrat_28, 0);
  lv_obj_set_style_text_color(fl, COL_WARN, 0);
  lv_obj_center(fl);
  caption(page, "Flag moment", right_cx, side_y + SIDE_D + 4);
  lv_obj_add_event_cb(s_flag_btn, [](lv_event_t *) {
    if (!rec_active()) { ui_toast("Not recording"); return; }
    rec_flag_moment();
    ui_toast("Moment flagged");
    String base = rec_current_base();
    uint32_t t = rec_elapsed_s();
    // push the live bookmark without blocking the UI
    struct A { String b; uint32_t t; };
    A *a = new A{base, t};
    xTaskCreatePinnedToCore([](void *p) {
      A *a = (A *)p;
      meetings_push_bookmark(a->b, a->t, "Key moment");
      delete a;
      vTaskDelete(nullptr);
    }, "bkmk", 12288, a, 2, nullptr, CORE_NET);
  }, LV_EVENT_CLICKED, nullptr);

  // Auto-sync row
  lv_obj_t *sync_row = lv_obj_create(page);
  ui_style_card(sync_row);
  lv_obj_set_size(sync_row, UI_CONTENT_W, UI_BTN_H);
  lv_obj_set_pos(sync_row, UI_PAD, UI_CONTENT_BOTTOM - UI_BTN_H);
  lv_obj_remove_flag(sync_row, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_pad_hor(sync_row, 16, 0);
  lv_obj_t *sl = lv_label_create(sync_row);
  lv_label_set_text(sl, "Auto-sync to meetings");
  lv_obj_set_style_text_font(sl, &lv_font_montserrat_16, 0);
  lv_obj_align(sl, LV_ALIGN_LEFT_MID, 0, 0);
  s_sync_sw = lv_switch_create(sync_row);
  lv_obj_set_size(s_sync_sw, 60, 32);
  lv_obj_align(s_sync_sw, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(s_sync_sw, COL_OK, LV_PART_INDICATOR | LV_STATE_CHECKED);
  lv_obj_set_ext_click_area(s_sync_sw, 12);
  if (g_cfg.auto_sync) lv_obj_add_state(s_sync_sw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(s_sync_sw, [](lv_event_t *e) {
    g_cfg.auto_sync = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    settings_save();
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  lv_timer_create(tick, 50, nullptr);
}
