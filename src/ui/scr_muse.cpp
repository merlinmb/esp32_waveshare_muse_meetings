#include "scr_muse.h"
#include "ui_theme.h"
#include "ui_manager.h"
#include "muse_avatar.h"
#include "net/muse_unchained.h"
#include "hw/power_imu.h"
#include "hw/audio_codec.h"

static lv_obj_t *s_state_lbl, *s_reply, *s_ptt, *s_ptt_lbl;
static bool s_boot_prev = false;
static int s_rub_accum = 0;

static const char *state_name(MuseState s) {
  switch (s) {
    case MuseState::Listening: return "Listening...";
    case MuseState::Thinking: return "Thinking...";
    case MuseState::Speaking: return "Speaking";
    case MuseState::Sleeping: return "Zzz";
    default: return "Hold to talk";
  }
}

static void ptt_event(lv_event_t *e) {
  lv_event_code_t c = lv_event_get_code(e);
  if (c == LV_EVENT_PRESSED) muse_ptt_begin();
  else if (c == LV_EVENT_RELEASED || c == LV_EVENT_PRESS_LOST) muse_ptt_end();
}

static void avatar_event(lv_event_t *e) {
  lv_event_code_t c = lv_event_get_code(e);
  if (c == LV_EVENT_CLICKED) {
    if (muse_state() == MuseState::Speaking) muse_interrupt();
    s_rub_accum = 0;
  } else if (c == LV_EVENT_PRESSING) {
    lv_point_t v;
    lv_indev_get_vect(lv_indev_active(), &v);
    s_rub_accum += abs(v.x) + abs(v.y);
    if (s_rub_accum > 220) { muse_avatar_react(AvatarReaction::Happy); s_rub_accum = 0; }
  } else if (c == LV_EVENT_RELEASED) s_rub_accum = 0;
}

static void tick(lv_timer_t *) {
  MuseState st = muse_state();
  lv_label_set_text(s_state_lbl, state_name(st));
  lv_obj_set_style_text_color(s_state_lbl,
    st == MuseState::Speaking ? COL_SPEAK : st == MuseState::Listening ? COL_MUSE : COL_DIM, 0);
  lv_obj_set_style_bg_color(s_ptt, st == MuseState::Listening ? COL_REC : COL_MUSE, 0);

  static String last;
  String r = muse_last_reply();
  if (r != last) { last = r; lv_label_set_text(s_reply, r.c_str()); lv_obj_scroll_to_y(lv_obj_get_parent(s_reply), 0, LV_ANIM_OFF); }

  if (imu_take_shake()) muse_avatar_react(AvatarReaction::Dizzy);

  // BOOT button: push-to-talk here, quick-record toggle on the recorder page (see ui_boot_button)
  bool b = digitalRead(PIN_BOOT) == LOW;
  if (b != s_boot_prev) {
    s_boot_prev = b;
    if (ui_current_page() == 0) { if (b) muse_ptt_begin(); else muse_ptt_end(); }
    else if (ui_current_page() == 1 && b) { if (rec_active()) rec_stop(); else rec_start(); }
  }
}

void scr_muse_build(lv_obj_t *page) {
  lv_obj_t *av = muse_avatar_create(page, 220);
  lv_obj_align(av, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 4);
  lv_obj_add_event_cb(av, avatar_event, LV_EVENT_ALL, nullptr);

  s_state_lbl = lv_label_create(page);
  lv_obj_set_style_text_font(s_state_lbl, &lv_font_montserrat_16, 0);
  lv_obj_align(s_state_lbl, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 228);

  lv_obj_t *card = lv_obj_create(page);
  ui_style_card(card);
  lv_obj_set_size(card, LCD_W - 2 * UI_SAFE - 10, 78);
  lv_obj_align(card, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 254);
  lv_obj_set_style_bg_opa(card, LV_OPA_80, 0);
  lv_obj_set_scroll_dir(card, LV_DIR_VER);
  s_reply = lv_label_create(card);
  lv_obj_set_width(s_reply, lv_pct(100));
  lv_label_set_long_mode(s_reply, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(s_reply, &lv_font_montserrat_14, 0);
  lv_label_set_text(s_reply, "Hold the button and speak to Muse.");

  s_ptt = lv_button_create(page);
  lv_obj_set_size(s_ptt, 64, 64);
  lv_obj_set_style_radius(s_ptt, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(s_ptt, COL_MUSE, 0);
  lv_obj_align(s_ptt, LV_ALIGN_BOTTOM_MID, 0, -UI_SAFE + 6);
  lv_obj_add_event_cb(s_ptt, ptt_event, LV_EVENT_ALL, nullptr);
  s_ptt_lbl = lv_label_create(s_ptt);
  lv_label_set_text(s_ptt_lbl, LV_SYMBOL_AUDIO);
  lv_obj_set_style_text_color(s_ptt_lbl, COL_BG, 0);
  lv_obj_center(s_ptt_lbl);

  lv_timer_create(tick, 50, nullptr);
}
