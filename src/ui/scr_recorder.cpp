#include "scr_recorder.h"
#include "ui_theme.h"
#include "ui_manager.h"
#include "hw/audio_codec.h"
#include "hw/power_imu.h"
#include "net/meetings_sync.h"
#include "settings.h"

static lv_obj_t *s_bars[16], *s_time, *s_rec_btn, *s_pause_btn, *s_pulse, *s_rec_lbl, *s_sync_sw;

static void tick(lv_timer_t *) {
  float b[16];
  audio_spectrum(b);
  for (int i = 0; i < 16; i++) {
    int h = 4 + (int)(b[i] * 80);
    lv_obj_set_height(s_bars[i], h);
    lv_obj_set_style_bg_color(s_bars[i], rec_active() && !rec_paused() ? COL_REC : COL_MUSE, 0);
  }
  uint32_t s = rec_elapsed_s();
  lv_label_set_text_fmt(s_time, "%02u:%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
  lv_obj_set_style_text_color(s_time, rec_active() ? COL_REC : COL_TEXT, 0);

  // Pulse ring around the record button while recording
  if (rec_active() && !rec_paused()) {
    float p = (lv_tick_get() % 1200) / 1200.0f;
    int d = 84 + (int)(p * 36);
    lv_obj_set_size(s_pulse, d, d);
    lv_obj_center(s_pulse);
    lv_obj_set_style_border_opa(s_pulse, (lv_opa_t)(200 * (1 - p)), 0);
    lv_obj_remove_flag(s_pulse, LV_OBJ_FLAG_HIDDEN);
  } else lv_obj_add_flag(s_pulse, LV_OBJ_FLAG_HIDDEN);
  lv_label_set_text(s_rec_lbl, rec_active() && !rec_paused() ? LV_SYMBOL_STOP : LV_SYMBOL_AUDIO);
  lv_label_set_text(lv_obj_get_child(s_pause_btn, 0), rec_paused() ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
}

static lv_obj_t *round_btn(lv_obj_t *p, int d, lv_color_t col, const char *sym) {
  lv_obj_t *b = lv_button_create(p);
  lv_obj_set_size(b, d, d);
  lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(b, col, 0);
  lv_obj_t *l = lv_label_create(b);
  lv_label_set_text(l, sym);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
  lv_obj_center(l);
  return b;
}

void scr_recorder_build(lv_obj_t *page) {
  lv_obj_t *vis = lv_obj_create(page);
  lv_obj_remove_style_all(vis);
  lv_obj_set_size(vis, 304, 90);
  lv_obj_align(vis, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 12);
  lv_obj_remove_flag(vis, LV_OBJ_FLAG_SCROLLABLE);
  for (int i = 0; i < 16; i++) {
    s_bars[i] = lv_obj_create(vis);
    lv_obj_remove_style_all(s_bars[i]);
    lv_obj_set_size(s_bars[i], 14, 4);
    lv_obj_set_style_bg_opa(s_bars[i], LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_bars[i], 4, 0);
    lv_obj_align(s_bars[i], LV_ALIGN_BOTTOM_LEFT, i * 19, 0);
  }

  s_time = lv_label_create(page);
  lv_obj_set_style_text_font(s_time, &lv_font_montserrat_28, 0);
  lv_obj_align(s_time, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 118);

  // Record / Pause / Stop row
  lv_obj_t *row = lv_obj_create(page);
  lv_obj_remove_style_all(row);
  lv_obj_set_size(row, 300, 130);
  lv_obj_align(row, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 160);
  lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

  s_pulse = lv_obj_create(row);
  lv_obj_remove_style_all(s_pulse);
  lv_obj_set_style_radius(s_pulse, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_border_width(s_pulse, 3, 0);
  lv_obj_set_style_border_color(s_pulse, COL_REC, 0);
  lv_obj_add_flag(s_pulse, LV_OBJ_FLAG_HIDDEN);
  lv_obj_remove_flag(s_pulse, LV_OBJ_FLAG_CLICKABLE);

  s_rec_btn = round_btn(row, 84, COL_REC, LV_SYMBOL_AUDIO);
  lv_obj_center(s_rec_btn);
  s_rec_lbl = lv_obj_get_child(s_rec_btn, 0);
  lv_obj_add_event_cb(s_rec_btn, [](lv_event_t *) {
    if (!rec_active()) { if (!rec_start()) ui_toast("Cannot start: check SD card"); }
    else if (rec_paused()) rec_pause(false);
    else if (rec_stop()) ui_toast(g_cfg.auto_sync ? "Saved - queued for sync" : "Recording saved");
  }, LV_EVENT_CLICKED, nullptr);

  s_pause_btn = round_btn(row, 56, COL_CARD, LV_SYMBOL_PAUSE);
  lv_obj_align(s_pause_btn, LV_ALIGN_LEFT_MID, 10, 0);
  lv_obj_add_event_cb(s_pause_btn, [](lv_event_t *) { if (rec_active()) rec_pause(!rec_paused()); }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *stop = round_btn(row, 56, COL_CARD, LV_SYMBOL_STOP);
  lv_obj_align(stop, LV_ALIGN_RIGHT_MID, -10, 0);
  lv_obj_add_event_cb(stop, [](lv_event_t *) {
    if (rec_stop()) ui_toast(g_cfg.auto_sync ? "Saved - queued for sync" : "Recording saved");
  }, LV_EVENT_CLICKED, nullptr);

  lv_obj_t *flag = lv_button_create(page);
  lv_obj_set_size(flag, 250, 48);
  lv_obj_align(flag, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 300);
  lv_obj_set_style_bg_color(flag, COL_CARD, 0);
  lv_obj_set_style_radius(flag, 24, 0);
  lv_obj_t *fl = lv_label_create(flag);
  lv_label_set_text(fl, LV_SYMBOL_BELL "  Flag Key Moment");
  lv_obj_set_style_text_color(fl, COL_WARN, 0);
  lv_obj_center(fl);
  lv_obj_add_event_cb(flag, [](lv_event_t *) {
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

  lv_obj_t *sync_row = lv_obj_create(page);
  lv_obj_remove_style_all(sync_row);
  lv_obj_set_size(sync_row, 280, 40);
  lv_obj_align(sync_row, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 358);
  lv_obj_t *sl = lv_label_create(sync_row);
  lv_label_set_text(sl, "Auto-Sync to meetings");
  lv_obj_set_style_text_font(sl, &lv_font_montserrat_14, 0);
  lv_obj_align(sl, LV_ALIGN_LEFT_MID, 0, 0);
  s_sync_sw = lv_switch_create(sync_row);
  lv_obj_align(s_sync_sw, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_bg_color(s_sync_sw, COL_OK, LV_PART_INDICATOR | LV_STATE_CHECKED);
  if (g_cfg.auto_sync) lv_obj_add_state(s_sync_sw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(s_sync_sw, [](lv_event_t *e) {
    g_cfg.auto_sync = lv_obj_has_state(lv_event_get_target_obj(e), LV_STATE_CHECKED);
    settings_save();
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  lv_timer_create(tick, 33, nullptr);
}
