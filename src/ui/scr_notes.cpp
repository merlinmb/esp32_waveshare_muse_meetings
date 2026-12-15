#include "scr_notes.h"
#include "ui_theme.h"
#include "ui_manager.h"
#include "hw/sd_storage.h"
#include "hw/audio_codec.h"
#include "net/meetings_sync.h"
#include "net/muse_unchained.h"
#include "stt/oido_stt.h"
#include "settings.h"

#define ROW_H 76
#define MUSE_MAX_S 30  // longest recording sent to Muse: Oido transcribes it as one utterance
#define MUSE_PROMPT "Review, and action any items in the attached file"

static lv_obj_t *s_list, *s_count, *s_modal, *s_modal_title, *s_modal_text, *s_muse_btn;
static String s_sel;
static uint32_t s_sel_dur;  // seconds
static String s_muse_base;  // the recording being sent to Muse (UI thread only)
static uint32_t s_last_refresh = 0;
static size_t s_last_count = (size_t)-1;
static bool s_last_sd = false;
static volatile bool s_sum_busy = false;

static const char *badge(SyncState s, lv_color_t &c) {
  switch (s) {
    case SyncState::Synced: c = COL_OK; return "Synced";
    case SyncState::Queued: c = COL_WARN; return "Queued";
    case SyncState::Error: c = COL_REC; return "Error";
    default: c = COL_DIM; return "Local";
  }
}

// YYYYMMDD_HHMMSS -> "YYYY-MM-DD  HH:MM"; unsynced_NNNNN -> "Time not set #N"
static String pretty_name(const String &n) {
  if (n.startsWith("unsynced_")) return "Time not set  #" + String(n.substring(9).toInt());
  if (n.length() < 15) return n;
  return n.substring(0, 4) + "-" + n.substring(4, 6) + "-" + n.substring(6, 8) + "  " +
         n.substring(9, 11) + ":" + n.substring(11, 13);
}

struct Row { String name; uint32_t duration_s; };
static void open_modal(const Row &r);

static void empty_state(const char *msg, bool retry) {
  lv_obj_t *l = lv_label_create(s_list);
  lv_label_set_text(l, msg);
  lv_obj_set_width(l, lv_pct(100));
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
  lv_obj_set_style_text_color(l, COL_DIM, 0);
  lv_obj_set_style_pad_top(l, 40, 0);
  if (retry) {
    lv_obj_t *b = ui_btn(s_list, lv_pct(100), UI_BTN_H, COL_MUSE, LV_SYMBOL_REFRESH "  Retry SD card", COL_BG, &lv_font_montserrat_20);
    // This list is rebuilt every few seconds, so the button gets its busy state at creation, not via a timer.
    ui_btn_busy(b, sd_mount_pending());
    lv_obj_add_event_cb(b, [](lv_event_t *e) {
      sd_request_mount();
      ui_btn_busy(lv_event_get_target_obj(e), true);
      ui_toast("Checking SD card...");
    }, LV_EVENT_CLICKED, nullptr);
  }
}

static void refresh() {
  int32_t keep_y = lv_obj_get_scroll_y(s_list);
  lv_obj_clean(s_list);
  s_last_sd = sd_ready();
  auto recs = sd_list_recordings();
  s_last_count = recs.size();
  lv_label_set_text_fmt(s_count, "%u", (unsigned)recs.size());
  if (!s_last_sd) { empty_state("No SD card", true); return; }
  if (recs.empty()) { empty_state("No recordings yet", false); return; }
  for (auto &r : recs) {
    lv_obj_t *it = lv_obj_create(s_list);
    ui_style_card(it);
    lv_obj_set_size(it, lv_pct(100), ROW_H);
    lv_obj_set_scrollable(it, false);
    lv_obj_set_style_bg_opa(it, LV_OPA_70, LV_STATE_PRESSED);
    lv_obj_set_style_pad_hor(it, 16, 0);
    lv_obj_t *t = lv_label_create(it);
    lv_label_set_text(t, pretty_name(r.name).c_str());
    lv_obj_set_style_text_font(t, &lv_font_montserrat_16, 0);
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 0, 4);
    lv_obj_t *m = lv_label_create(it);
    lv_label_set_text_fmt(m, "%u:%02u   %.1f MB", (unsigned)(r.duration_s / 60), (unsigned)(r.duration_s % 60), r.size / 1048576.0);
    lv_obj_set_style_text_font(m, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(m, COL_DIM, 0);
    lv_obj_align(m, LV_ALIGN_BOTTOM_LEFT, 0, -2);
    lv_color_t bc;
    const char *bt = badge(r.sync, bc);
    lv_obj_t *b = lv_label_create(it);
    lv_label_set_text(b, bt);
    lv_obj_set_style_text_color(b, bc, 0);
    lv_obj_set_style_text_font(b, &lv_font_montserrat_14, 0);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, 0, 0);
    Row *row = new Row{r.name, r.duration_s};
    lv_obj_add_event_cb(it, [](lv_event_t *e) { open_modal(*(Row *)lv_event_get_user_data(e)); }, LV_EVENT_CLICKED, row);
    lv_obj_add_event_cb(it, [](lv_event_t *e) { delete (Row *)lv_event_get_user_data(e); }, LV_EVENT_DELETE, row);
  }
  lv_obj_update_layout(s_list);
  lv_obj_scroll_to_y(s_list, keep_y, LV_ANIM_OFF);
}

static lv_obj_t *modal_btn(lv_obj_t *p, int w, const char *txt, lv_color_t c, lv_color_t fg, lv_event_cb_t cb) {
  lv_obj_t *b = ui_btn(p, w, UI_BTN_H, c, txt, fg, &lv_font_montserrat_16);
  lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, nullptr);
  return b;
}

static void run_async(void (*fn)(String)) {
  struct J { void (*f)(String); String b; };
  J *j = new J{fn, s_sel};
  xTaskCreatePinnedToCore([](void *p) {
    J *j = (J *)p;
    j->f(j->b);
    delete j;
    vTaskDelete(nullptr);
  }, "notes_job", 12288, j, 2, nullptr, CORE_NET);
}

static void close_modal() { lv_obj_set_hidden(s_modal, true); }

// Off while Muse is not connected or the recording is too long; shows the progress while a recording is being transcribed for Muse.
// Off is drawn as the Talk to Muse button does it (grey fill, dim label): ui_btn_busy's fade would hide the black label.
static void muse_btn_update() {
  const int pct = oido_stt_file_progress();
  const bool on = pct < 0 && muse_auth() == MuseAuth::Ok && s_sel_dur < MUSE_MAX_S;
  lv_obj_t *l = lv_obj_get_child(s_muse_btn, 0);
  if (on) lv_obj_remove_state(s_muse_btn, LV_STATE_DISABLED);
  else lv_obj_add_state(s_muse_btn, LV_STATE_DISABLED);
  lv_obj_set_style_bg_color(s_muse_btn, on ? COL_WARN : COL_CARD2, 0);
  lv_obj_set_style_text_color(l, on ? COL_BG : COL_DIM, 0);
  char t[24];
  if (pct >= 0) snprintf(t, sizeof t, LV_SYMBOL_UP "  %d%%", pct);
  else snprintf(t, sizeof t, LV_SYMBOL_UP "  Muse");
  ui_set_text(l, t);
}

// Runs on the STT task once the recording is transcribed: the transcript goes to Muse as a text attachment with
// MUSE_PROMPT, and the reply is shown and spoken on the Muse screen as for Talk to Muse.
static void muse_transcribed(bool ok, const String &text) {
  if (!ok) { ui_toast("Transcription stopped"); return; }
  if (text.isEmpty()) { ui_toast("No speech found in the recording"); return; }
  for (int i = 0; i < 300; i++) {  // up to 60 s for a Talk to Muse turn to finish, rather than lose the transcript
    if (muse_ask_with_text_file(MUSE_PROMPT, text)) { ui_toast("Recording sent to Muse"); return; }
    vTaskDelay(pdMS_TO_TICKS(200));
  }
  ui_toast("Muse is busy - recording not sent");
}

static void open_modal(const Row &r) {
  s_sel = r.name;
  s_sel_dur = r.duration_s;
  lv_label_set_text(s_modal_title, pretty_name(r.name).c_str());
  lv_label_set_text(s_modal_text, r.duration_s >= MUSE_MAX_S ? "Muse takes recordings shorter than 30 s." : "");
  muse_btn_update();
  lv_obj_set_hidden(s_modal, false);
}

void scr_notes_build(lv_obj_t *page) {
  lv_obj_t *title = ui_heading(page, "Recordings");
  lv_obj_align(title, LV_ALIGN_TOP_LEFT, UI_PAD + 6, UI_CONTENT_Y + 4);
  s_count = lv_label_create(page);
  lv_label_set_text(s_count, "");
  lv_obj_set_style_text_font(s_count, &lv_font_montserrat_20, 0);
  lv_obj_set_style_text_color(s_count, COL_MUSE, 0);
  lv_obj_align(s_count, LV_ALIGN_TOP_RIGHT, -(UI_PAD + 20), UI_CONTENT_Y + 8);

  const int list_y = UI_CONTENT_Y + 46;
  s_list = lv_obj_create(page);
  lv_obj_remove_style_all(s_list);
  lv_obj_set_size(s_list, UI_CONTENT_W, UI_CONTENT_BOTTOM - list_y);
  lv_obj_set_pos(s_list, UI_PAD, list_y);
  lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(s_list, 10, 0);
  lv_obj_set_scroll_dir(s_list, LV_DIR_VER);

  // Detail modal on the top layer (covers the tab bar until closed)
  s_modal = lv_obj_create(lv_layer_top());
  ui_style_card(s_modal);
  lv_obj_set_size(s_modal, LCD_W - 24, LCD_H - 64);
  lv_obj_set_pos(s_modal, 12, 30);
  lv_obj_set_style_radius(s_modal, 28, 0);
  lv_obj_set_style_bg_color(s_modal, lv_color_hex(0x10131B), 0);
  lv_obj_set_style_border_width(s_modal, 1, 0);
  lv_obj_set_style_border_color(s_modal, COL_MUSE, 0);
  lv_obj_set_style_pad_all(s_modal, 14, 0);
  lv_obj_set_flex_flow(s_modal, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(s_modal, 10, 0);
  lv_obj_set_scrollable(s_modal, false);
  lv_obj_set_hidden(s_modal, true);
  s_modal_title = lv_label_create(s_modal);
  lv_obj_set_style_text_font(s_modal_title, &lv_font_montserrat_20, 0);
  lv_obj_set_style_text_color(s_modal_title, COL_MUSE, 0);

  lv_obj_t *scroll = lv_obj_create(s_modal);
  lv_obj_remove_style_all(scroll);
  lv_obj_set_width(scroll, lv_pct(100));
  lv_obj_set_flex_grow(scroll, 1);
  lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
  s_modal_text = lv_label_create(scroll);
  lv_obj_set_width(s_modal_text, lv_pct(100));
  lv_label_set_long_mode(s_modal_text, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(s_modal_text, &lv_font_montserrat_14, 0);

  const int inner_w = LCD_W - 24 - 2 * 14 - 2 * 1;  // modal width - padding - border: two halves must fit in one row
  const int half = (inner_w - 10) / 2;
  lv_obj_t *grid = lv_obj_create(s_modal);
  lv_obj_remove_style_all(grid);
  lv_obj_set_size(grid, lv_pct(100), LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
  lv_obj_set_style_pad_row(grid, 10, 0);
  lv_obj_set_style_pad_column(grid, 10, 0);
  lv_obj_set_scrollable(grid, false);

  modal_btn(grid, half, LV_SYMBOL_PLAY "  Play", COL_SPEAK, COL_BG, [](lv_event_t *) {
    if (audio_is_playing()) audio_stop_playback();
    else audio_play_wav_file(sd_wav_path(s_sel));
  });
  modal_btn(grid, half, LV_SYMBOL_UPLOAD "  Upload", COL_MUSE, COL_BG, [](lv_event_t *) {
    meetings_enqueue(s_sel);
    ui_toast("Queued for upload");
    close_modal();
    s_last_count = (size_t)-1;
  });
  s_muse_btn = modal_btn(grid, half, LV_SYMBOL_UP "  Muse", COL_WARN, COL_BG, [](lv_event_t *) {
    if (rec_active() && s_sel == rec_current_base()) { ui_toast("Still recording"); return; }
    if (s_sel_dur >= MUSE_MAX_S) { ui_toast("Muse takes recordings shorter than 30 s"); return; }
    if (oido_stt_file_progress() >= 0) { ui_toast("Already sending a recording to Muse"); return; }
    if (!oido_stt_ready()) {
      ui_toast(!g_cfg.oido_stt_enabled ? "Turn on speech-to-text in the web portal"
               : oido_stt_loading()    ? "The speech model is still loading"
                                       : "Speech-to-text is not available");
      return;
    }
    s_muse_base = s_sel;
    if (!oido_stt_file_start(sd_wav_path(s_sel), muse_transcribed)) { ui_toast("Speech-to-text is busy - try again"); return; }
    ui_toast("Transcribing - Muse gets it when done");
    muse_btn_update();
  });
  modal_btn(grid, half, "AI Summary", COL_OK, COL_BG, [](lv_event_t *e) {
    lv_label_set_text(s_modal_text, "Fetching...");
    s_sum_busy = true;
    ui_btn_busy_until(lv_event_get_target_obj(e), [] { return !s_sum_busy; });
    run_async([](String b) {
      String s = meetings_summary(b);
      if (ui_lock(1000)) { lv_label_set_text(s_modal_text, s.c_str()); ui_unlock(); }
      s_sum_busy = false;
    });
  });
  modal_btn(grid, half, LV_SYMBOL_TRASH "  Delete", COL_REC, COL_TEXT, [](lv_event_t *) {
    if (oido_stt_file_progress() >= 0 && s_sel == s_muse_base) { ui_toast("Being sent to Muse - try again later"); return; }
    sd_delete_recording(s_sel);
    close_modal();
    refresh();
  });
  modal_btn(grid, half, LV_SYMBOL_LEFT "  Back", COL_CARD2, COL_TEXT, [](lv_event_t *) { close_modal(); });

  // Refresh while the page is visible
  lv_timer_create([](lv_timer_t *) {
    if (!lv_obj_is_hidden(s_modal)) muse_btn_update();
    if (ui_current_page() != 2 || !lv_obj_is_hidden(s_modal)) return;
    lv_indev_t *in = lv_indev_get_next(nullptr);
    if (in && lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED) return;  // don't rebuild under a finger
    if (sd_ready() != s_last_sd || millis() - s_last_refresh > 3000 || s_last_count == (size_t)-1) {
      s_last_refresh = millis();
      refresh();
    }
  }, 500, nullptr);
}
