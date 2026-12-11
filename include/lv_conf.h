#pragma once
#define LV_CONF_H
#define LV_COLOR_FORMAT_DEFAULT LV_COLOR_FORMAT_RGB565  /* 16-bit; replaces LV_COLOR_DEPTH 16 (deprecated in LVGL 9.5+) */
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_MEM_SIZE (192 * 1024)
#define LV_MEM_POOL_INCLUDE <esp_heap_caps.h>
#define LV_MEM_POOL_ALLOC(size) heap_caps_malloc(size, MALLOC_CAP_SPIRAM)
#define LV_MEM_ADR 0
#define LV_DEF_REFR_PERIOD 16
#define LV_DPI_DEF 160
#define LV_USE_OS LV_OS_NONE
#define LV_TICK_CUSTOM 0
#define LV_USE_LOG 0
#define LV_USE_ASSERT_NULL 1
#define LV_DRAW_SW_COMPLEX 1
#define LV_USE_FLOAT 0
#define LV_FONT_MONTSERRAT_12 1
#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_MONTSERRAT_16 1
#define LV_FONT_MONTSERRAT_20 1
#define LV_FONT_MONTSERRAT_24 1
#define LV_FONT_MONTSERRAT_28 1
#define LV_FONT_MONTSERRAT_48 1
#define LV_FONT_DEFAULT &lv_font_montserrat_16
#define LV_USE_KEYBOARD 1
#define LV_USE_TEXTAREA 1
#define LV_USE_LIST 1
#define LV_USE_SLIDER 1
#define LV_USE_SWITCH 1
#define LV_USE_ARC 1
#define LV_USE_BAR 1
#define LV_USE_LABEL 1
#define LV_USE_BUTTON 1
#define LV_USE_CANVAS 1
#define LV_USE_MSGBOX 1
#define LV_USE_TABVIEW 1
#define LV_USE_DROPDOWN 1
#define LV_USE_ROLLER 0
#define LV_USE_CHART 0
#define LV_USE_CALENDAR 0
#define LV_USE_SPAN 0
#define LV_USE_MENU 0
#define LV_USE_TILEVIEW 1
#define LV_USE_SPINNER 1
#define LV_USE_LED 1
