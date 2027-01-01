// SPDX-License-Identifier: GPL-2.0-or-later
// Corrections for frame rates above 30 (see native_frame_rates.cpp).

#pragma once

#include "base/types.h"

namespace Core::NativeFrameRates {

/// Hook handler by name ("plant_anim_step" ...), 0 when the name is not one of them.
u64 FindHandler(const char* name);
/// For our own code that does the work of a game function: a share per 30 FPS frame, for this frame. `share` itself at 30 FPS and below and with the group's switch off.
/// How much of the way to the new gust level the old one goes (TLG_WIND_SMOOTH_STEP)
float GustShare(float share);
/// How much of the way to the force the bristling fur goes (TLG_FUR_RATE_STEP)
float FurBristleShare(float share);
/// How much of the way to wet or dry a surface goes (TLG_WET_FADE_STEP)
float WetFadeShare(float share);
/// Tells once in the log whether the game's data ever blends a property animation by a part (a per-frame blend; not corrected)
void LookAtPropertyWeight(float weight);
/// Wind on plants and grass, all wind groups at once (TLG_WIND_STEP, default on). Live: /test_delay?wind_step=.
void SetWindStep(bool on);
/// Publishes the counters to the debug server (/stats key "frame_rates").
void Report();

} // namespace Core::NativeFrameRates
