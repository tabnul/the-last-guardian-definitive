// SPDX-License-Identifier: GPL-2.0-or-later
// What the renderer asks about the running game: its serial and its memory. The answers come from the program that holds the game (app/tlggpu.cpp).
#pragma once

#include <string>

#include "base/types.h"

namespace Base {

/// Names the built-in tables and the cache files of this game ("CUSA03627"). Set once at the start.
inline std::string game_serial;

/// The game's own name, for the overlay and pictures.
inline std::string game_title;
/// The game's description file says it can show HDR.
inline bool game_supports_hdr = false;

/// The clock the game reads, its ticks in a second, and the time since the game started.
[[nodiscard]] u64 GameClock();
[[nodiscard]] u64 GameClockRate();
[[nodiscard]] u64 MicrosecondsRunning();

/// The whole range is one mapped piece of the game's memory (false for our own memory and the game's image).
[[nodiscard]] bool IsGameMemory(VAddr address, u64 bytes);
/// Copies game memory through the view that is never protected; pieces that are not mapped become zero.
void ReadGameMemory(VAddr address, void* out, u64 bytes);

} // namespace Base
