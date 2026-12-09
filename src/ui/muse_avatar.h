#pragma once
#include <lvgl.h>

enum class AvatarReaction : uint8_t { None, Happy, Dizzy };

// 60 FPS state-driven avatar built from LVGL primitives (no canvas copies).
// State comes from muse_state(); levels come from the audio module.
lv_obj_t *muse_avatar_create(lv_obj_t *parent, int box_size);
void muse_avatar_react(AvatarReaction r);   // call under the LVGL lock
