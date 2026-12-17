#pragma once
#include <Arduino.h>
#include <lvgl.h>
#include "board_config.h"

extern SemaphoreHandle_t g_lvgl_mutex;
extern PanelRev g_panel_rev;

bool i2c_probe(uint8_t addr);
void i2c_lock();                         // recursive; wrap any direct Wire / PMU access
void i2c_unlock();
void i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val);
bool i2c_read_reg(uint8_t addr, uint8_t reg, uint8_t *buf, size_t len);

void tca_set(uint8_t pin, bool level);   // TCA9554 output helper
bool display_touch_begin();              // probes V1/V2, powers panel, inits LVGL
void display_set_brightness(uint8_t pct);  // 10..100 via MIPI DCS 0x51
void display_power(bool on);
void display_set_flip(bool flip);       // turn the picture (and touch) 180 degrees; redraws the screen
uint32_t display_last_touch_ms();
void lvgl_task(void *);                  // pinned to Core 1
