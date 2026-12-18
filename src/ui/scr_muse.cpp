#include "scr_muse.h"
#include "ui_theme.h"
#include "ui_manager.h"
#include "muse_avatar.h"
#include "net/muse_unchained.h"
#include "hw/power_imu.h"
#include "hw/audio_codec.h"
#include "stt/oido_stt.h"

static lv_obj_t *s_reply, *s_ptt, *s_ptt_lbl;
static bool s_boot_prev = false;
static int s_rub_accum = 0;
static bool s_tap_talk = false;  // listening was started by a tap on the button (not by holding BOOT)
static uint32_t s_tap_ms;
static const uint32_t TAP_TALK_MAX_MS = 30000;  // the capture buffer holds 30 s

// The Talk to Muse button doubles as the status bar: its label shows what Muse is doing
static const char *ptt_text(MuseState s, bool stt_loading) {
  if (stt_loading && s != MuseState::Listening) return "Loading speech model...";
  switch (s) {
    case MuseState::Listening: return s_tap_talk ? "Tap to send" : "Release to send";
    case MuseState::Thinking: return "Thinking...";
    case MuseState::Speaking: return "Speaking";
    case MuseState::Sleeping: return "Zzz";
    default: return "Talk to Muse";
  }
}

// On-screen button: tap to start talking, tap again to send
static void ptt_event(lv_event_t *) {
  if (muse_state() == MuseState::Listening) { muse_ptt_end(); return; }
  muse_ptt_begin();
  s_tap_talk = muse_state() == MuseState::Listening;
  s_tap_ms = millis();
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
  static MuseState last_st = (MuseState)255;
  static int last_on = -1, last_stt = -1;
  MuseState st = muse_state();
  if (s_tap_talk && st == MuseState::Listening) {
    power_note_activity();  // nothing is being held, so keep the device from napping mid-sentence
    if (millis() - s_tap_ms >= TAP_TALK_MAX_MS) { muse_ptt_end(); st = muse_state(); }
  } else if (st != MuseState::Sleeping) s_tap_talk = false;
  bool on = muse_auth() == MuseAuth::Ok;
  bool stt_loading = oido_stt_loading();  // on-chip STT is still being installed / loaded
  if (st != last_st || (int)on != last_on || (int)stt_loading != last_stt) {
    last_st = st;
    last_on = on;
    last_stt = stt_loading;
    // Not connected, or the speech model still loading: grey the button out and stop it taking presses (unless a
    // capture is already running)
    bool enabled = (on && !stt_loading) || st == MuseState::Listening;
    if (enabled) lv_obj_remove_state(s_ptt, LV_STATE_DISABLED);
    else lv_obj_add_state(s_ptt, LV_STATE_DISABLED);
    lv_obj_set_style_bg_color(s_ptt, !enabled ? COL_CARD2 : st == MuseState::Listening ? COL_REC
                                     : st == MuseState::Speaking ? COL_SPEAK : COL_MUSE, 0);
    lv_obj_set_style_text_color(s_ptt_lbl, enabled ? COL_BG : COL_DIM, 0);
    ui_set_text(s_ptt_lbl, ptt_text(st, stt_loading));
  }

  static String last;
  String r = muse_last_reply();
  if (r != last) { last = r; lv_label_set_text(s_reply, r.c_str()); lv_obj_scroll_to_y(lv_obj_get_parent(s_reply), 0, LV_ANIM_OFF); }

  if (imu_take_shake()) muse_avatar_react(AvatarReaction::Dizzy);

  // BOOT button: push-to-talk here, quick-record toggle on the recorder page
  bool b = digitalRead(PIN_BOOT) == LOW;
  if (b != s_boot_prev) {
    s_boot_prev = b;
    if (ui_current_page() == 0) { if (b) muse_ptt_begin(); else muse_ptt_end(); }
    else if (ui_current_page() == 1 && b) { if (rec_active()) rec_stop(); else rec_start(); }
  }
}

void scr_muse_build(lv_obj_t *page) {
  const int av_h = 128;
  lv_obj_t *av = muse_avatar_create(page, LCD_W, av_h);
  lv_obj_set_pos(av, 0, UI_CONTENT_Y);
  lv_obj_add_event_cb(av, avatar_event, LV_EVENT_ALL, nullptr);

  const int card_y = UI_CONTENT_Y + av_h + 4;
  const int ptt_h = 58;
  lv_obj_t *card = lv_obj_create(page);
  ui_style_card(card);
  lv_obj_set_style_bg_color(card, COL_BG, 0);
  lv_obj_set_size(card, UI_CONTENT_W, UI_CONTENT_BOTTOM - ptt_h - 8 - card_y);
  lv_obj_set_pos(card, UI_PAD, card_y);
  lv_obj_set_style_pad_all(card, 10, 0);
  lv_obj_set_scroll_dir(card, LV_DIR_VER);
  s_reply = lv_label_create(card);
  lv_obj_set_width(s_reply, lv_pct(100));
  lv_label_set_long_mode(s_reply, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(s_reply, &lv_font_montserrat_16, 0);
  lv_label_set_text(s_reply, "");

  s_ptt = ui_btn(page, UI_CONTENT_W, ptt_h, COL_MUSE, "Talk to Muse", COL_BG, &lv_font_montserrat_20);
  s_ptt_lbl = lv_obj_get_child(s_ptt, 0);
  lv_obj_set_pos(s_ptt, UI_PAD, UI_CONTENT_BOTTOM - ptt_h);
  lv_obj_add_event_cb(s_ptt, ptt_event, LV_EVENT_CLICKED, nullptr);

  lv_timer_create(tick, 50, nullptr);
}
