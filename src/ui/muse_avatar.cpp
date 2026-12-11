#include "muse_avatar.h"
#include "ui_theme.h"
#include "net/muse_unchained.h"
#include "hw/audio_codec.h"
#include <Arduino.h>
#include <Arduino_GFX_Library.h>
#include <esp_heap_caps.h>
#include <math.h>
// RoboEyes defines very short global macros (N, E, S, W, ON, OFF, DEFAULT...). Keep it the last
// include of this translation unit and do not use those names for identifiers below.
#ifdef DEFAULT
#undef DEFAULT
#endif
#include <FluxGarage_RoboEyes.h>

// Off-screen RGB565 canvas exposing the small Adafruit-style API RoboEyes expects.
// RoboEyes passes monochrome colours (0 = background, 1 = eye colour); map them to RGB565.
class EyeCanvas : public Arduino_Canvas {
 public:
  using Arduino_Canvas::fillRoundRect;
  using Arduino_Canvas::fillTriangle;

  EyeCanvas(int w, int h) : Arduino_Canvas(w, h, nullptr) {}

  bool alloc() {
    _framebuffer = (uint16_t *)heap_caps_aligned_alloc(16, (size_t)WIDTH * HEIGHT * 2, MALLOC_CAP_SPIRAM);
    if (_framebuffer) memset(_framebuffer, 0, (size_t)WIDTH * HEIGHT * 2);
    return _framebuffer != nullptr;
  }

  void clearDisplay() { fillScreen(bg); }
  void display() { if (on_frame) on_frame(); }
  void fillRoundRect(int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint8_t c) {
    if (w > 0 && h > 0) Arduino_Canvas::fillRoundRect(x, y, w, h, r, c ? fg : bg);
  }
  void fillTriangle(int16_t x0, int16_t y0, int16_t x1, int16_t y1, int16_t x2, int16_t y2, uint8_t c) {
    Arduino_Canvas::fillTriangle(x0, y0, x1, y1, x2, y2, c ? fg : bg);
  }

  uint16_t fg = 0xFFFF, bg = 0x0000;
  void (*on_frame)() = nullptr;
};

static EyeCanvas *s_cv;
static RoboEyes<EyeCanvas> *s_eyes;
static lv_obj_t *s_img;
static int s_w, s_h, s_eye_w, s_eye_h;
static AvatarReaction s_react = AvatarReaction::None;
static uint32_t s_react_until = 0;
static MuseState s_state = MuseState::Idle;
static AvatarReaction s_applied_react = AvatarReaction::None;
static bool s_applied = false;
static uint32_t s_applied_ms = 0;
static float s_mouth = 0;

void muse_avatar_react(AvatarReaction r) {
  s_react = r;
  s_react_until = lv_tick_get() + (r == AvatarReaction::Dizzy ? 1800 : 1200);
}

static uint16_t rgb565(lv_color_t c) { return lv_color_to_u16(c); }

// Drawn on top of the eyes once per frame (mouth while speaking, Zzz while asleep).
static void overlay() {
  if (!s_cv) return;
  float t = millis() / 1000.0f;
  if (s_state == MuseState::Speaking) {
    s_mouth += (audio_spk_level() - s_mouth) * 0.4f;
    int mw = s_w * 0.16f, mh = 6 + (int)(s_mouth * s_h * 0.13f);
    int y = s_h * 0.80f - 3;
    s_cv->Arduino_Canvas::fillRoundRect((s_w - mw) / 2, y, mw, mh, mh / 2, s_cv->fg);
  } else {
    s_mouth = 0;
  }
  if (s_state == MuseState::Sleeping) {
    for (int i = 0; i < 3; i++) {
      float p = fmodf(t * 0.4f + i / 3.0f, 1.0f);
      int x = (int)(s_w * 0.62f + p * 36 + i * 6);
      int y = (int)(s_h * 0.40f - p * 56);
      s_cv->setTextSize(2 + (int)(p * 3));
      s_cv->drawChar(x, y, 'Z', s_cv->fg, s_cv->fg);  // bg == fg draws without a background box
    }
  }
}

// Re-applies mood / behaviour whenever the Muse state or a reaction changes.
static void apply(MuseState st, AvatarReaction react) {
  auto &e = *s_eyes;
  int eh = s_eye_h, ew = s_eye_w;
  lv_color_t col = COL_MUSE;
  bool idle = false, blink = true, asleep = false;
  int mood = 0;

  switch (st) {
    case MuseState::Listening: eh = s_eye_h * 1.2f; ew = s_eye_w * 1.05f; break;
    case MuseState::Thinking: mood = TIRED; col = COL_WARN; break;  // still eyes: on-chip STT needs the CPU and memory bus
    case MuseState::Speaking: mood = HAPPY; col = COL_SPEAK; break;
    case MuseState::Sleeping: asleep = true; blink = false; mood = TIRED; col = lv_color_hex(0x1E5560); break;
    default: idle = true; break;
  }
  if (react == AvatarReaction::Happy) { mood = HAPPY; col = COL_OK; idle = false; asleep = false; blink = true; }
  if (react == AvatarReaction::Dizzy) { mood = TIRED; col = COL_WARN; idle = false; asleep = false; }

  s_cv->fg = rgb565(col);
  e.setWidth(ew, ew);
  e.setHeight(eh, eh);
  e.setMood(mood);
  e.setAutoblinker(blink && st != MuseState::Thinking, 2, 4);
  e.setCuriosity(st == MuseState::Idle);
  if (idle) e.setIdleMode(true, 2, 3);
  else { e.setIdleMode(false); e.setPosition(0); }
  if (asleep) e.close(); else e.open();
  if (react == AvatarReaction::Happy) e.anim_laugh();

  s_state = st;
  s_applied_react = react;
  s_applied = true;
  s_applied_ms = lv_tick_get();
}

static void tick(lv_timer_t *) {
  uint32_t now = lv_tick_get();
  MuseState st = muse_state();
  bool reacting = s_react != AvatarReaction::None && now < s_react_until;
  if (!reacting) s_react = AvatarReaction::None;

  if (!s_applied || st != s_state || s_react != s_applied_react) apply(st, s_react);
  if (s_react == AvatarReaction::Dizzy && !s_eyes->confused) s_eyes->anim_confused();
  if (st == MuseState::Listening && s_react == AvatarReaction::None) {
    int h = s_eye_h * 1.1f + (int)(audio_mic_level() * s_eye_h * 0.3f);
    s_eyes->setHeight(h, h);
  }

  // Thinking: let the eyes settle for half a second, then stop drawing so on-chip STT gets the CPU and memory bus
  if (st == MuseState::Thinking && s_react == AvatarReaction::None && now - s_applied_ms > 500) return;

  unsigned long before = s_eyes->fpsTimer;
  s_eyes->update();
  if (s_eyes->fpsTimer != before) lv_obj_invalidate(s_img);
}

lv_obj_t *muse_avatar_create(lv_obj_t *parent, int w, int h) {
  s_w = w;
  s_h = h;
  s_img = lv_canvas_create(parent);
  s_cv = new EyeCanvas(w, h);
  if (!s_cv->alloc()) {
    Serial.println("Avatar canvas allocation failed");
    lv_obj_set_size(s_img, w, h);
    return s_img;
  }
  lv_canvas_set_buffer(s_img, s_cv->getFramebuffer(), w, h, LV_COLOR_FORMAT_RGB565);

  s_eyes = new RoboEyes<EyeCanvas>(*s_cv);
  s_eyes->begin(w, h, 30);
  s_cv->on_frame = overlay;

  s_eye_w = w * 0.16f;
  s_eye_h = h * 0.38f;
  int space = w * 0.08f, radius = s_eye_w * 0.3f;
  auto &e = *s_eyes;
  e.setWidth(s_eye_w, s_eye_w);
  e.setHeight(s_eye_h, s_eye_h);
  e.setBorderradius(radius, radius);
  e.setSpacebetween(space);
  // Start from the exact resting layout so the eyes simply open instead of sliding in.
  int x0 = (w - (2 * s_eye_w + space)) / 2, y0 = (h - s_eye_h) / 2;
  e.eyeLwidthCurrent = e.eyeRwidthCurrent = s_eye_w;
  e.spaceBetweenCurrent = space;
  e.eyeLx = e.eyeLxNext = x0;
  e.eyeRx = e.eyeRxNext = x0 + s_eye_w + space;
  e.eyeLy = e.eyeLyNext = e.eyeRy = e.eyeRyNext = y0;

  lv_obj_add_flag(s_img, LV_OBJ_FLAG_CLICKABLE);
  lv_timer_create(tick, 10, nullptr);
  return s_img;
}
