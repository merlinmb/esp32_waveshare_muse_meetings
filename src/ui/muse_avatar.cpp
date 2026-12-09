#include "muse_avatar.h"
#include "ui_theme.h"
#include "net/muse_unchained.h"
#include "hw/audio_codec.h"
#include <math.h>

#define NPART 6

struct Avatar {
  lv_obj_t *box, *glow, *body, *eye_l, *eye_r, *mouth, *ring, *part[NPART], *zzz[3];
  int size;
  AvatarReaction react = AvatarReaction::None;
  uint32_t react_until = 0, next_blink = 0, blink_until = 0;
  float ring_lvl = 0, mouth_lvl = 0;
};
static Avatar A;

static lv_obj_t *circle(lv_obj_t *p, int d, lv_color_t c, lv_opa_t o = LV_OPA_COVER) {
  lv_obj_t *x = lv_obj_create(p);
  lv_obj_remove_style_all(x);
  lv_obj_set_size(x, d, d);
  lv_obj_set_style_radius(x, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_color(x, c, 0);
  lv_obj_set_style_bg_opa(x, o, 0);
  lv_obj_remove_flag(x, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
  return x;
}

void muse_avatar_react(AvatarReaction r) {
  A.react = r;
  A.react_until = lv_tick_get() + (r == AvatarReaction::Dizzy ? 1800 : 1200);
}

static void place(lv_obj_t *o, float cx, float cy) {
  lv_obj_set_pos(o, (int)(cx - lv_obj_get_width(o) / 2.0f), (int)(cy - lv_obj_get_height(o) / 2.0f));
}

static void tick(lv_timer_t *) {
  uint32_t now = lv_tick_get();
  float t = now / 1000.0f;
  MuseState st = muse_state();
  float c = A.size / 2.0f;
  float bodyR = A.size * 0.30f;

  bool reacting = A.react != AvatarReaction::None && now < A.react_until;
  if (!reacting) A.react = AvatarReaction::None;

  // Body motion
  float dx = 0, dy = sinf(t * 2.0f) * 4;                   // breathing float
  if (st == MuseState::Sleeping) dy = sinf(t * 1.0f) * 6 + 8;
  if (reacting && A.react == AvatarReaction::Happy) dy = -fabsf(sinf(t * 10)) * 14;
  if (reacting && A.react == AvatarReaction::Dizzy) dx = sinf(t * 22) * 8;
  float bx = c + dx, by = c + dy;
  int bsz = (int)(bodyR * 2 * (1.0f + 0.02f * sinf(t * 2.0f)));
  lv_obj_set_size(A.body, bsz, bsz);
  place(A.body, bx, by);

  lv_color_t accent = st == MuseState::Speaking ? COL_SPEAK : st == MuseState::Listening ? COL_MUSE :
                      st == MuseState::Sleeping ? lv_color_hex(0x1E3A40) : COL_MUSE;
  lv_obj_set_style_bg_color(A.body, st == MuseState::Sleeping ? lv_color_hex(0x10181C) : lv_color_hex(0x0B2A33), 0);
  lv_obj_set_style_border_color(A.body, accent, 0);
  lv_obj_set_style_shadow_color(A.glow, accent, 0);
  place(A.glow, bx, by);
  lv_obj_set_style_shadow_width(A.glow, 30 + (int)(10 * sinf(t * 2)), 0);
  lv_obj_set_style_shadow_opa(A.glow, st == MuseState::Sleeping ? LV_OPA_20 : LV_OPA_60, 0);

  // Eyes
  float ew = bodyR * 0.22f, eh = bodyR * 0.34f;
  if (st == MuseState::Listening) eh *= 1.35f, ew *= 1.2f;
  if (st == MuseState::Sleeping) eh = 3;
  if (now > A.next_blink) { A.blink_until = now + 120; A.next_blink = now + 2500 + (now * 7919) % 2500; }
  if (now < A.blink_until) eh = 3;
  if (reacting && A.react == AvatarReaction::Happy) eh = 5;
  if (reacting && A.react == AvatarReaction::Dizzy) eh = 4 + fabsf(sinf(t * 18)) * 12;
  lv_obj_set_size(A.eye_l, (int)ew, (int)eh);
  lv_obj_set_size(A.eye_r, (int)ew, (int)eh);
  place(A.eye_l, bx - bodyR * 0.42f, by - bodyR * 0.15f);
  place(A.eye_r, bx + bodyR * 0.42f, by - bodyR * 0.15f);

  // Mouth: lip-sync from speaker RMS when speaking
  float target = st == MuseState::Speaking ? audio_spk_level() : 0;
  A.mouth_lvl += (target - A.mouth_lvl) * 0.4f;
  int mw = (int)(bodyR * 0.55f), mh = 5 + (int)(A.mouth_lvl * bodyR * 0.6f);
  if (st == MuseState::Thinking) mw = (int)(bodyR * 0.2f), mh = (int)(bodyR * 0.2f);
  if (reacting && A.react == AvatarReaction::Happy) mw = (int)(bodyR * 0.8f), mh = 12;
  lv_obj_set_size(A.mouth, mw, mh);
  lv_obj_set_style_radius(A.mouth, mh / 2 + 1, 0);
  place(A.mouth, bx, by + bodyR * 0.45f);

  // Listening ring follows mic RMS
  if (st == MuseState::Listening) {
    A.ring_lvl += (audio_mic_level() - A.ring_lvl) * 0.35f;
    int d = (int)(bodyR * 2.3f + A.ring_lvl * bodyR * 0.9f);
    lv_obj_set_size(A.ring, d, d);
    place(A.ring, c, c);
    lv_obj_remove_flag(A.ring, LV_OBJ_FLAG_HIDDEN);
  } else lv_obj_add_flag(A.ring, LV_OBJ_FLAG_HIDDEN);

  // Orbiting particles while thinking
  for (int i = 0; i < NPART; i++) {
    if (st == MuseState::Thinking) {
      float a = t * 3.2f + i * 6.2832f / NPART;
      place(A.part[i], c + cosf(a) * bodyR * 1.45f, c + sinf(a) * bodyR * 1.45f * 0.55f);
      lv_obj_remove_flag(A.part[i], LV_OBJ_FLAG_HIDDEN);
    } else lv_obj_add_flag(A.part[i], LV_OBJ_FLAG_HIDDEN);
  }

  // Floating Zzz
  for (int i = 0; i < 3; i++) {
    if (st == MuseState::Sleeping) {
      float p = fmodf(t * 0.5f + i / 3.0f, 1.0f);
      lv_obj_set_pos(A.zzz[i], (int)(c + bodyR * 0.6f + p * 30), (int)(c - bodyR * 0.8f - p * 50));
      lv_obj_set_style_text_opa(A.zzz[i], (lv_opa_t)(255 * (1 - p)), 0);
      lv_obj_remove_flag(A.zzz[i], LV_OBJ_FLAG_HIDDEN);
    } else lv_obj_add_flag(A.zzz[i], LV_OBJ_FLAG_HIDDEN);
  }
}

lv_obj_t *muse_avatar_create(lv_obj_t *parent, int sz) {
  A.size = sz;
  A.box = lv_obj_create(parent);
  lv_obj_remove_style_all(A.box);
  lv_obj_set_size(A.box, sz, sz);
  lv_obj_remove_flag(A.box, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_flag(A.box, LV_OBJ_FLAG_CLICKABLE);

  A.ring = circle(A.box, sz / 2, COL_BG, LV_OPA_TRANSP);
  lv_obj_set_style_border_width(A.ring, 3, 0);
  lv_obj_set_style_border_color(A.ring, COL_MUSE, 0);
  A.glow = circle(A.box, sz / 2, lv_color_hex(0x0B2A33), LV_OPA_TRANSP);
  lv_obj_set_style_shadow_spread(A.glow, 4, 0);
  A.body = circle(A.box, sz / 2, lv_color_hex(0x0B2A33));
  lv_obj_set_style_border_width(A.body, 3, 0);
  A.eye_l = circle(A.box, 12, COL_TEXT);
  A.eye_r = circle(A.box, 12, COL_TEXT);
  lv_obj_set_style_radius(A.eye_l, 8, 0);
  lv_obj_set_style_radius(A.eye_r, 8, 0);
  A.mouth = circle(A.box, 12, COL_TEXT);
  for (int i = 0; i < NPART; i++) A.part[i] = circle(A.box, 8, COL_MUSE);
  for (int i = 0; i < 3; i++) {
    A.zzz[i] = lv_label_create(A.box);
    lv_label_set_text(A.zzz[i], "Zzz");
    lv_obj_set_style_text_color(A.zzz[i], COL_MUSE, 0);
    lv_obj_set_style_text_font(A.zzz[i], &lv_font_montserrat_20, 0);
  }
  lv_timer_create(tick, 16, nullptr);
  return A.box;
}
