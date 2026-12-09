#pragma once
#include <Arduino.h>
#include <lvgl.h>

void ui_begin();                        // builds screens + status bar (call before lvgl_task starts)
void ui_toast(const String &msg, uint32_t ms = 2500);   // thread-safe
void ui_goto(int page);                 // 0 Muse, 1 Recorder, 2 Notes, 3 Settings
bool ui_lock(uint32_t timeout_ms = 200);
void ui_unlock();
lv_obj_t *ui_page(int idx);
int ui_current_page();
