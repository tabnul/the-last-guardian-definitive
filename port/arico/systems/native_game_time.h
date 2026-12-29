// SPDX-License-Identifier: GPL-2.0-or-later
// 120 fps game timing: the game's constant 1/30 s steps scaled by the real frame time (see native_game_time.cpp).

#pragma once

#include "base/types.h"

namespace Core::NativeGameTime {

/// Hook handler by name ("env_phase_dt", "particle_dt_a", "particle_dt_b", "particle_dt_c"), 0 when the name is not one of them.
u64 FindHandler(const char* name);
/// This frame's time * 30 (1 at 30 FPS, 0.5 at 60), for native bodies that replace a function with one of the hooks above: the hook inside it then never runs.
float FrameFactor();
/// The part of a 30 FPS frame this frame lasts: raw frame time * 30, at most 1 (0.5 at 60 FPS, 0.25 at 120). For simulations that the game steps once per
/// frame with values made for 30 FPS (frame_rate_math.h has the sums). 1 = leave the game's own value alone: at 30 FPS and below, at a fixed 30 FPS
/// target, and when the frame time cannot be read.
float RateFactor();
/// Publishes the counters to the debug server (/stats key "game_time").
void Report();
/// Frame pacing study: records the engine clock's raw frame time, the step the game uses, its carried error and smoothed time as a timeline event (GameClock)
void NoteClock();

} // namespace Core::NativeGameTime
