#pragma once
#include <lvgl.h>
#include "board_config.h"

#define COL_BG      lv_color_hex(0x000000)
#define COL_CARD    lv_color_hex(0x12151C)
#define COL_MUSE    lv_color_hex(0x00E5FF)
#define COL_REC     lv_color_hex(0xFF2A5F)
#define COL_SPEAK   lv_color_hex(0xB388FF)
#define COL_OK      lv_color_hex(0x00E676)
#define COL_WARN    lv_color_hex(0xFFB300)
#define COL_TEXT    lv_color_hex(0xE8EAF0)
#define COL_DIM     lv_color_hex(0x7A8190)

// Usable content area inside the status bar and rounded corners
#define UI_CONTENT_Y   (UI_STATUS_H + 4)
#define UI_CONTENT_H   (LCD_H - UI_CONTENT_Y - UI_SAFE)
#define UI_CONTENT_W   (LCD_W - 2 * UI_SAFE / 2)

static inline void ui_style_screen(lv_obj_t *o) {
  lv_obj_set_style_bg_color(o, COL_BG, 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(o, 0, 0);
  lv_obj_set_style_pad_all(o, 0, 0);
  lv_obj_set_style_text_color(o, COL_TEXT, 0);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLL_ELASTIC);
}

static inline void ui_style_card(lv_obj_t *o) {
  lv_obj_set_style_bg_color(o, COL_CARD, 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_radius(o, 16, 0);
  lv_obj_set_style_border_width(o, 0, 0);
  lv_obj_set_style_text_color(o, COL_TEXT, 0);
}
