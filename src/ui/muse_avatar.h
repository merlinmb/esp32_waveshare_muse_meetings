#pragma once
#include <lvgl.h>

enum class AvatarReaction : uint8_t { None, Happy, Dizzy };

// Animated robot eyes (FluxGarage RoboEyes) rendered into an off-screen RGB565 canvas that LVGL
// blits as a single widget, so the face never produces partial-redraw artefacts.
// State comes from muse_state(); levels come from the audio module.
lv_obj_t *muse_avatar_create(lv_obj_t *parent, int width, int height);
void muse_avatar_react(AvatarReaction r);   // call under the LVGL lock
