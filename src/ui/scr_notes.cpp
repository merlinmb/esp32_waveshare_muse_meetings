#include "scr_notes.h"
#include "ui_theme.h"
#include "ui_manager.h"
#include "hw/sd_storage.h"
#include "hw/audio_codec.h"
#include "net/meetings_sync.h"

static lv_obj_t *s_list, *s_modal, *s_modal_title, *s_modal_text;
static String s_sel;
static uint32_t s_last_refresh = 0;
static size_t s_last_count = (size_t)-1;

static const char *badge(SyncState s, lv_color_t &c) {
  switch (s) {
    case SyncState::Synced: c = COL_OK; return "Synced";
    case SyncState::Queued: c = COL_WARN; return "Queued";
    case SyncState::Error: c = COL_REC; return "Error";
    default: c = COL_DIM; return "Local";
  }
}

static void open_modal(const String &base);

static void refresh() {
  lv_obj_clean(s_list);
  auto recs = sd_list_recordings();
  s_last_count = recs.size();
  if (recs.empty()) {
    lv_obj_t *l = lv_label_create(s_list);
    lv_label_set_text(l, sd_ready() ? "No recordings yet" : "No SD card");
    lv_obj_set_style_text_color(l, COL_DIM, 0);
    return;
  }
  for (auto &r : recs) {
    lv_obj_t *it = lv_obj_create(s_list);
    ui_style_card(it);
    lv_obj_set_size(it, lv_pct(100), 62);
    lv_obj_remove_flag(it, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *t = lv_label_create(it);
    // YYYYMMDD_HHMMSS -> readable
    String n = r.name;
    String pretty = n.length() >= 15 ? n.substring(0, 4) + "-" + n.substring(4, 6) + "-" + n.substring(6, 8) + " " +
                    n.substring(9, 11) + ":" + n.substring(11, 13) : n;
    lv_label_set_text(t, pretty.c_str());
    lv_obj_align(t, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_t *m = lv_label_create(it);
    lv_label_set_text_fmt(m, "%u:%02u  -  %.1f MB", (unsigned)(r.duration_s / 60), (unsigned)(r.duration_s % 60), r.size / 1048576.0);
    lv_obj_set_style_text_font(m, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(m, COL_DIM, 0);
    lv_obj_align(m, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_color_t bc;
    lv_obj_t *b = lv_label_create(it);
    lv_label_set_text(b, badge(r.sync, bc));
    lv_obj_set_style_text_color(b, bc, 0);
    lv_obj_set_style_text_font(b, &lv_font_montserrat_12, 0);
    lv_obj_align(b, LV_ALIGN_RIGHT_MID, 0, 0);
    String *base = new String(r.name);
    lv_obj_add_event_cb(it, [](lv_event_t *e) { open_modal(*(String *)lv_event_get_user_data(e)); }, LV_EVENT_CLICKED, base);
    lv_obj_add_event_cb(it, [](lv_event_t *e) { delete (String *)lv_event_get_user_data(e); }, LV_EVENT_DELETE, base);
  }
}

static lv_obj_t *modal_btn(lv_obj_t *p, const char *txt, lv_color_t c, lv_event_cb_t cb) {
  lv_obj_t *b = lv_button_create(p);
  lv_obj_set_size(b, lv_pct(100), 40);
  lv_obj_set_style_bg_color(b, c, 0);
  lv_obj_t *l = lv_label_create(b);
  lv_label_set_text(l, txt);
  lv_obj_set_style_text_color(l, c.red + c.green + c.blue > 300 ? COL_BG : COL_TEXT, 0);
  lv_obj_center(l);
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

static void close_modal() { lv_obj_add_flag(s_modal, LV_OBJ_FLAG_HIDDEN); }

static void open_modal(const String &base) {
  s_sel = base;
  lv_label_set_text(s_modal_title, base.c_str());
  lv_label_set_text(s_modal_text, "");
  lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_HIDDEN);
}

void scr_notes_build(lv_obj_t *page) {
  lv_obj_t *title = lv_label_create(page);
  lv_label_set_text(title, "Recordings");
  lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
  lv_obj_align(title, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 6);

  s_list = lv_obj_create(page);
  lv_obj_remove_style_all(s_list);
  lv_obj_set_size(s_list, LCD_W - 2 * UI_SAFE, LCD_H - UI_STATUS_H - 40 - UI_SAFE);
  lv_obj_align(s_list, LV_ALIGN_TOP_MID, 0, UI_STATUS_H + 40);
  lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(s_list, 8, 0);
  lv_obj_set_scroll_dir(s_list, LV_DIR_VER);

  // Detail modal on the top layer
  s_modal = lv_obj_create(lv_layer_top());
  ui_style_card(s_modal);
  lv_obj_set_size(s_modal, LCD_W - 48, LCD_H - 120);
  lv_obj_center(s_modal);
  lv_obj_set_style_bg_color(s_modal, lv_color_hex(0x161A24), 0);
  lv_obj_set_style_border_width(s_modal, 1, 0);
  lv_obj_set_style_border_color(s_modal, COL_MUSE, 0);
  lv_obj_set_flex_flow(s_modal, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(s_modal, 8, 0);
  lv_obj_add_flag(s_modal, LV_OBJ_FLAG_HIDDEN);
  s_modal_title = lv_label_create(s_modal);
  s_modal_text = lv_label_create(s_modal);
  lv_obj_set_width(s_modal_text, lv_pct(100));
  lv_label_set_long_mode(s_modal_text, LV_LABEL_LONG_WRAP);
  lv_obj_set_style_text_font(s_modal_text, &lv_font_montserrat_12, 0);

  modal_btn(s_modal, LV_SYMBOL_PLAY "  Play Audio", COL_SPEAK, [](lv_event_t *) {
    if (audio_is_playing()) audio_stop_playback();
    else audio_play_wav_file(sd_wav_path(s_sel));
  });
  modal_btn(s_modal, LV_SYMBOL_UPLOAD "  Push to meetings", COL_MUSE, [](lv_event_t *) {
    meetings_enqueue(s_sel);
    ui_toast("Queued for upload");
    close_modal();
    s_last_count = (size_t)-1;
  });
  modal_btn(s_modal, "AI Summary & Actions", COL_OK, [](lv_event_t *) {
    lv_label_set_text(s_modal_text, "Fetching...");
    run_async([](String b) {
      String s = meetings_summary(b);
      if (ui_lock(1000)) { lv_label_set_text(s_modal_text, s.c_str()); ui_unlock(); }
    });
  });
  modal_btn(s_modal, LV_SYMBOL_TRASH "  Delete", COL_REC, [](lv_event_t *) {
    sd_delete_recording(s_sel);
    close_modal();
    refresh();
  });
  modal_btn(s_modal, "Close", COL_CARD, [](lv_event_t *) { close_modal(); });

  // Refresh while the page is visible
  lv_timer_create([](lv_timer_t *) {
    if (ui_current_page() != 2 || !lv_obj_has_flag(s_modal, LV_OBJ_FLAG_HIDDEN)) return;
    if (millis() - s_last_refresh > 3000 || s_last_count == (size_t)-1) { s_last_refresh = millis(); refresh(); }
  }, 500, nullptr);
}
