// SPDX-License-Identifier: GPL-2.0-or-later
// 120 fps game timing: the game's constant 1/30 s steps scaled by the real frame time (see native_game_time.cpp).

#pragma once

#include "common/types.h"

namespace Core::NativeGameTime {

/// Hook handler by name ("env_phase_dt", "particle_dt_a", "particle_dt_b", "particle_dt_c"), 0 when the name is not one of them.
u64 FindHandler(const char* name);
/// This frame's time * 30 (1 at 30 FPS, 0.5 at 60), for native bodies that replace a function with one of the hooks above: the hook inside it then never runs.
/// 1 with TLG_GAME_TIME=0 or TLG_LEGACY_GAME_TIME=1.
float FrameFactor();
/// Wind on plants and grass at the 30 FPS pace (TLG_WIND_STEP, default on). Live: /test_delay?wind_step=.
void SetWindStep(bool on);
/// For our own wind field, which does the game's work: how much of the way to the new gust level the old one goes in this update. `share` itself at 30 FPS and below and with
/// the switch off.
float GustShare(float share);
/// Publishes the counters to the debug server (/stats key "game_time").
void Report();
/// Frame pacing study: records the engine clock's raw frame time, the step the game uses, its carried error and smoothed time as a timeline event (GameClock)
void NoteClock();

} // namespace Core::NativeGameTime
