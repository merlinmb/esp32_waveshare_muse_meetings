#include "display_touch.h"
#include <Wire.h>
#include <algorithm>
#include <Arduino_GFX_Library.h>
#include "settings.h"
#include "audio_codec.h"

SemaphoreHandle_t g_lvgl_mutex;
PanelRev g_panel_rev = PanelRev::V1_SH8601_FT3168;

static Arduino_DataBus *s_bus;
static Arduino_OLED *s_gfx;
static uint8_t s_tca_out = 0xFF;
static uint32_t s_last_touch = 0;
static bool s_touch_v2 = false;
static volatile bool s_flip = false;  // 180 degrees: LVGL draws as usual, flush and touch mirror both axes

static SemaphoreHandle_t s_i2c_mx;

// One I2C bus shared by touch, IMU, PMU, RTC, codec and the IO expander across several tasks.
void i2c_lock() { if (s_i2c_mx) xSemaphoreTakeRecursive(s_i2c_mx, portMAX_DELAY); }
void i2c_unlock() { if (s_i2c_mx) xSemaphoreGiveRecursive(s_i2c_mx); }

bool i2c_probe(uint8_t addr) {
  i2c_lock();
  Wire.beginTransmission(addr);
  bool ok = Wire.endTransmission() == 0;
  i2c_unlock();
  return ok;
}
void i2c_write_reg(uint8_t addr, uint8_t reg, uint8_t val) {
  i2c_lock();
  Wire.beginTransmission(addr);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
  i2c_unlock();
}
bool i2c_read_reg(uint8_t addr, uint8_t reg, uint8_t *buf, size_t len) {
  i2c_lock();
  bool ok = false;
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) == 0 && Wire.requestFrom((int)addr, (int)len) == (int)len) {
    for (size_t i = 0; i < len; i++) buf[i] = Wire.read();
    ok = true;
  }
  i2c_unlock();
  return ok;
}

void tca_set(uint8_t pin, bool level) {
  i2c_lock();
  if (level) s_tca_out |= (1 << pin); else s_tca_out &= ~(1 << pin);
  i2c_write_reg(ADDR_TCA9554, 0x01, s_tca_out);
  i2c_unlock();
}

static void tca_init() {
  // Only the pins this firmware drives are outputs; the rest stay high-impedance inputs.
  const uint8_t out_mask = (1 << EXIO_LCD_RST) | (1 << EXIO_TOUCH_RST) | (1 << EXIO_LCD_PWR) |
                           (1 << EXIO_SD_CS);
  s_tca_out = (1 << EXIO_SD_CS);  // SD card DAT3/CS must idle high for SD-bus mode
  i2c_write_reg(ADDR_TCA9554, 0x01, s_tca_out);
  i2c_write_reg(ADDR_TCA9554, 0x03, (uint8_t)~out_mask);
}

struct TouchSample { int16_t x, y, raw_x, raw_y; bool down; };

static bool touch_read(TouchSample &s) {
  uint8_t b[6];
  if (s_touch_v2) {
    if (!i2c_read_reg(ADDR_CST820, 0x01, b, 6)) return false;
    // b[0]=gesture, b[1]=finger count, b[2..5]=x/y
    if ((b[1] & 0x0F) == 0) return false;
    s.raw_x = ((b[2] & 0x0F) << 8) | b[3];
    s.raw_y = ((b[4] & 0x0F) << 8) | b[5];
    s.x = s.raw_x - V2_X_OFFSET;
  } else {
    if (!i2c_read_reg(ADDR_FT3168, 0x02, b, 5)) return false;
    if ((b[0] & 0x0F) == 0) return false;
    s.raw_x = ((b[1] & 0x0F) << 8) | b[2];
    s.raw_y = ((b[3] & 0x0F) << 8) | b[4];
    s.x = s.raw_x;
  }
  s.y = s.raw_y;
  s.x = constrain(s.x, 0, LCD_W - 1);
  s.y = constrain(s.y, 0, LCD_H - 1);
  if (s_flip) { s.x = LCD_W - 1 - s.x; s.y = LCD_H - 1 - s.y; }
  return true;
}

// Touch is polled here every 10 ms, independent of LVGL, which only reads input between frames and
// would miss most of a swipe while the avatar or level meter keeps it rendering. Every sample is
// queued so LVGL replays the whole trajectory.
static QueueHandle_t s_touch_q;

static void touch_task(void *) {
  bool pressed = false;
  uint8_t misses = 0;
  for (;;) {
    TouchSample s;
    s.down = touch_read(s);
    // One empty read mid-gesture (I2C hiccup, controller blip) would end a swipe: release only
    // after two empty reads in a row.
    if (s.down) misses = 0;
    if (s.down || (pressed && ++misses >= 2)) {
      if (!xQueueSend(s_touch_q, &s, 0)) {  // full: drop the oldest, keep the latest
        TouchSample old;
        xQueueReceive(s_touch_q, &old, 0);
        xQueueSend(s_touch_q, &s, 0);
      }
      pressed = s.down;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// The widget that reacts to a touch at x,y (has its own event handlers, or bubbles to a parent that
// does), or null for plain backgrounds, which stay silent.
static lv_obj_t *touch_control(int16_t x, int16_t y) {
  lv_point_t p = {x, y};
  lv_obj_t *o = lv_indev_search_obj(lv_layer_top(), &p);
  if (!o) o = lv_indev_search_obj(lv_screen_active(), &p);
  for (; o; o = lv_obj_get_parent(o)) {
    if (lv_obj_get_event_count(o) > 0) return o;
    if (!lv_obj_is_event_bubble(o)) return nullptr;
  }
  return nullptr;
}

// A control's visible text for the debug log: its own label text, or its first label child's
// (symbol glyphs dropped, so only the ASCII words remain).
static String control_name(lv_obj_t *o) {
  if (!o) return "background";
  lv_obj_t *lbl = lv_obj_check_type(o, &lv_label_class) ? o : nullptr;
  for (uint32_t i = 0; !lbl && i < lv_obj_get_child_count(o); i++) {
    lv_obj_t *c = lv_obj_get_child(o, i);
    if (lv_obj_check_type(c, &lv_label_class)) lbl = c;
  }
  String out;
  if (lbl)
    for (const char *t = lv_label_get_text(lbl); t && *t; t++)
      if ((uint8_t)*t >= 0x20 && (uint8_t)*t < 0x7F) out += *t;
  out.trim();
  return out.length() ? "'" + out + "'" : String("unlabelled control");
}

static void touch_cb(lv_indev_t *, lv_indev_data_t *d) {
  static bool was_pressed = false;
  static int16_t x0, y0, x1, y1;
  static uint32_t t0;
  static String target;
  static uint16_t samples;
  TouchSample s;
  if (!xQueueReceive(s_touch_q, &s, 0)) {  // nothing new: hold the current state
    d->point.x = x1; d->point.y = y1;
    d->state = was_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    return;
  }
  d->continue_reading = uxQueueMessagesWaiting(s_touch_q) > 0;
  if (s.down) {
    d->point.x = s.x; d->point.y = s.y;
    d->state = LV_INDEV_STATE_PRESSED;
    s_last_touch = millis();
    if (!was_pressed) {
      lv_obj_t *c = touch_control(s.x, s.y);
      if (c) audio_click();
      x0 = s.x; y0 = s.y; t0 = millis(); samples = 0;
      target = control_name(c);
      Serial.printf("[ui] touch down at %d,%d (raw %d,%d) on %s\n", s.x, s.y, s.raw_x, s.raw_y, target.c_str());
    }
    x1 = s.x; y1 = s.y; samples++;
    was_pressed = true;
  } else {
    d->point.x = x1; d->point.y = y1;
    d->state = LV_INDEV_STATE_RELEASED;
    if (was_pressed) {
      int dx = x1 - x0, dy = y1 - y0;
      bool swipe = abs(dx) > 30 || abs(dy) > 30;
      Serial.printf("[ui] touch up: %s %s after %lu ms (moved %d,%d, %u samples)\n", swipe ? "swipe from" : "tap on",
                    target.c_str(), (unsigned long)(millis() - t0), dx, dy, samples);
    }
    was_pressed = false;
  }
}

static void flush_cb(lv_display_t *disp, const lv_area_t *a, uint8_t *px) {
  uint32_t w = a->x2 - a->x1 + 1, h = a->y2 - a->y1 + 1;
  if (s_flip) {
    // A 180-degree turn of a row-major block is its pixels in reverse order, drawn at the mirrored area.
    // LCD_W and LCD_H are even, so the panel's even-start / odd-end alignment survives the mirroring.
    std::reverse((uint16_t *)px, (uint16_t *)px + w * h);
    s_gfx->draw16bitRGBBitmap(LCD_W - 1 - a->x2, LCD_H - 1 - a->y2, (uint16_t *)px, w, h);
  } else {
    s_gfx->draw16bitRGBBitmap(a->x1, a->y1, (uint16_t *)px, w, h);
  }
  lv_display_flush_ready(disp);
}

uint32_t display_last_touch_ms() { return s_last_touch; }

void display_set_brightness(uint8_t pct) {
  pct = constrain(pct, 10, 100);
  s_gfx->setBrightness(map(pct, 0, 100, 0, 255));  // MIPI DCS 0x51
}

void display_set_flip(bool flip) {
  if (flip == s_flip) return;
  xSemaphoreTakeRecursive(g_lvgl_mutex, portMAX_DELAY);
  s_flip = flip;
  lv_obj_invalidate(lv_screen_active());
  lv_obj_invalidate(lv_layer_top());
  xSemaphoreGiveRecursive(g_lvgl_mutex);
}

void display_power(bool on) {
  if (on) {
    s_gfx->displayOn();
    display_set_brightness(g_cfg.brightness);
  } else {
    s_gfx->setBrightness(0);
    s_gfx->displayOff();
  }
}

// A USB/esptool reset restarts only the ESP32; a slave caught mid-read keeps holding SDA low.
// Clock SCL until it lets go, then issue a STOP so the bus is idle before Wire takes it.
static void i2c_bus_recover() {
  pinMode(I2C_SDA, INPUT_PULLUP);
  if (digitalRead(I2C_SDA)) return;
  Serial.println("I2C bus stuck (SDA low); recovering");
  pinMode(I2C_SCL, OUTPUT_OPEN_DRAIN);
  for (int i = 0; i < 9 && !digitalRead(I2C_SDA); i++) {
    digitalWrite(I2C_SCL, LOW);  delayMicroseconds(5);
    digitalWrite(I2C_SCL, HIGH); delayMicroseconds(5);
  }
  // STOP: SDA low -> high while SCL is high
  pinMode(I2C_SDA, OUTPUT_OPEN_DRAIN);
  digitalWrite(I2C_SCL, LOW);  delayMicroseconds(5);
  digitalWrite(I2C_SDA, LOW);  delayMicroseconds(5);
  digitalWrite(I2C_SCL, HIGH); delayMicroseconds(5);
  digitalWrite(I2C_SDA, HIGH); delayMicroseconds(5);
  pinMode(I2C_SDA, INPUT_PULLUP);
  pinMode(I2C_SCL, INPUT_PULLUP);
}

bool display_touch_begin() {
  s_i2c_mx = xSemaphoreCreateRecursiveMutex();
  i2c_bus_recover();
  Wire.begin(I2C_SDA, I2C_SCL, I2C_FREQ);
  bool tca_ok = false;
  for (int i = 0; i < 3 && !(tca_ok = i2c_probe(ADDR_TCA9554)); i++) delay(10);
  if (!tca_ok) { Serial.println("TCA9554 missing"); return false; }
  tca_init();

  // Power + reset sequencing
  tca_set(EXIO_LCD_PWR, true);
  tca_set(EXIO_LCD_RST, false);
  tca_set(EXIO_TOUCH_RST, false);
  delay(20);
  tca_set(EXIO_LCD_RST, true);
  tca_set(EXIO_TOUCH_RST, true);
  delay(60);

  // Runtime revision detection
  if (i2c_probe(ADDR_CST820)) { g_panel_rev = PanelRev::V2_CO5300_CST820; s_touch_v2 = true; }
  else if (i2c_probe(ADDR_FT3168)) { g_panel_rev = PanelRev::V1_SH8601_FT3168; }
  Serial.printf("Panel revision: %s\n", s_touch_v2 ? "V2 (CO5300/CST820)" : "V1 (SH8601/FT3168)");

  s_bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCK, LCD_D0, LCD_D1, LCD_D2, LCD_D3);
  if (s_touch_v2)
    s_gfx = new Arduino_CO5300(s_bus, GFX_NOT_DEFINED, 0, LCD_W, LCD_H, V2_X_OFFSET, 0, 0, 0);
  else
    s_gfx = new Arduino_SH8601(s_bus, GFX_NOT_DEFINED, 0, LCD_W, LCD_H);
  if (!s_gfx->begin(40000000)) { Serial.println("gfx begin failed"); return false; }
  s_gfx->fillScreen(0x0000);
  s_flip = g_cfg.flip_screen;
  display_set_brightness(g_cfg.brightness);

  lv_init();
  lv_tick_set_cb([]() -> uint32_t { return millis(); });
  const uint32_t buf_px = LCD_W * 60;
  void *b1 = heap_caps_malloc(buf_px * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
  void *b2 = heap_caps_malloc(buf_px * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
  if (!b1 || !b2) {
    Serial.println("LVGL buffer allocation failed");
    heap_caps_free(b1);
    heap_caps_free(b2);
    return false;
  }
  lv_display_t *d = lv_display_create(LCD_W, LCD_H);
  if (!d) { Serial.println("LVGL display creation failed"); return false; }
  lv_display_set_flush_cb(d, flush_cb);
  // QSPI AMOLED controllers only accept even start / odd end coordinates; unaligned partial
  // updates leave stale pixels (the "remnants" seen next to animated widgets).
  lv_display_add_event_cb(d, [](lv_event_t *e) {
    lv_area_t *a = lv_event_get_invalidated_area(e);
    a->x1 &= ~1;
    a->y1 &= ~1;
    a->x2 |= 1;
    a->y2 |= 1;
  }, LV_EVENT_INVALIDATE_AREA, nullptr);
  lv_display_set_buffers(d, b1, b2, buf_px * sizeof(lv_color_t), LV_DISPLAY_RENDER_MODE_PARTIAL);
  lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);

  lv_indev_t *in = lv_indev_create();
  if (!in) { Serial.println("LVGL input device creation failed"); return false; }
  lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
  lv_indev_set_read_cb(in, touch_cb);
  s_touch_q = xQueueCreate(64, sizeof(TouchSample));
  if (!s_touch_q) { Serial.println("Touch queue creation failed"); return false; }
  // Above the LVGL task (5) so polling keeps its 10 ms pace while a frame renders.
  xTaskCreatePinnedToCore(touch_task, "touch", 3072, nullptr, 6, nullptr, CORE_UI);

  g_lvgl_mutex = xSemaphoreCreateRecursiveMutex();
  if (!g_lvgl_mutex) { Serial.println("LVGL mutex creation failed"); return false; }
  s_last_touch = millis();
  return true;
}

void lvgl_task(void *) {
  for (;;) {
    uint32_t wait = 5;
    if (xSemaphoreTakeRecursive(g_lvgl_mutex, portMAX_DELAY)) {
      wait = lv_timer_handler();
      xSemaphoreGiveRecursive(g_lvgl_mutex);
    }
    vTaskDelay(pdMS_TO_TICKS(constrain(wait, 4, 16)));
  }
}
