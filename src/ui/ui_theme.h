#pragma once
#include <lvgl.h>
#include "board_config.h"

#define COL_BG      lv_color_hex(0x000000)
#define COL_CARD    lv_color_hex(0x161A24)
#define COL_CARD2   lv_color_hex(0x262D3D)
#define COL_MUSE    lv_color_hex(0x00E5FF)
#define COL_REC     lv_color_hex(0xFF2A5F)
#define COL_SPEAK   lv_color_hex(0xB388FF)
#define COL_OK      lv_color_hex(0x00E676)
#define COL_WARN    lv_color_hex(0xFFB300)
#define COL_TEXT    lv_color_hex(0xE8EAF0)
#define COL_DIM     lv_color_hex(0x8A92A3)

// Layout: status bar on top, floating tab bar at the bottom, content in between.
#define UI_PAD            16
#define UI_NAV_H          60
#define UI_NAV_MARGIN     8
#define UI_NAV_Y          (LCD_H - UI_NAV_H - UI_NAV_MARGIN)
#define UI_CONTENT_Y      UI_STATUS_H
#define UI_CONTENT_BOTTOM (UI_NAV_Y - 6)
#define UI_CONTENT_H      (UI_CONTENT_BOTTOM - UI_CONTENT_Y)
#define UI_CONTENT_W      (LCD_W - 2 * UI_PAD)
#define UI_BTN_H          56   // minimum comfortable touch target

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
  lv_obj_set_style_radius(o, 18, 0);
  lv_obj_set_style_border_width(o, 0, 0);
  lv_obj_set_style_shadow_width(o, 0, 0);
  lv_obj_set_style_outline_width(o, 0, 0);
  lv_obj_set_style_pad_all(o, 12, 0);
  lv_obj_set_style_text_color(o, COL_TEXT, 0);
}

// Flat pill button with a centred label (child 0). Pressed state fades the fill.
static inline lv_obj_t *ui_btn(lv_obj_t *parent, int w, int h, lv_color_t bg, const char *text,
                               lv_color_t fg, const lv_font_t *font) {
  lv_obj_t *b = lv_button_create(parent);
  lv_obj_set_size(b, w, h);
  lv_obj_set_style_radius(b, h / 2, 0);
  lv_obj_set_style_bg_color(b, bg, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_opa(b, LV_OPA_70, LV_STATE_PRESSED);
  lv_obj_set_style_shadow_width(b, 0, 0);
  lv_obj_set_style_outline_width(b, 0, 0);
  lv_obj_set_style_border_width(b, 0, 0);
  lv_obj_t *l = lv_label_create(b);
  lv_label_set_text(l, text);
  lv_obj_set_style_text_color(l, fg, 0);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_center(l);
  return b;
}

// Plain non-interactive shape, used to draw icons that the symbol font lacks.
static inline lv_obj_t *ui_shape(lv_obj_t *parent, int w, int h, int radius, lv_color_t c) {
  lv_obj_t *s = lv_obj_create(parent);
  lv_obj_remove_style_all(s);
  lv_obj_set_size(s, w, h);
  lv_obj_set_style_radius(s, radius, 0);
  lv_obj_set_style_bg_color(s, c, 0);
  lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
  lv_obj_remove_flag(s, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(s, LV_OBJ_FLAG_SCROLLABLE);
  return s;
}

static inline lv_obj_t *ui_heading(lv_obj_t *parent, const char *text) {
  lv_obj_t *l = lv_label_create(parent);
  lv_label_set_text(l, text);
  lv_obj_set_style_text_font(l, &lv_font_montserrat_24, 0);
  lv_obj_set_style_text_color(l, COL_TEXT, 0);
  return l;
}

// LVGL labels always re-render on set_text; skip no-op updates to avoid constant redraws.
static inline void ui_set_text(lv_obj_t *l, const char *t) {
  if (strcmp(lv_label_get_text(l), t) != 0) lv_label_set_text(l, t);
}
