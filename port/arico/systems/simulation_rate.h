// SPDX-License-Identifier: GPL-2.0-or-later
// Corrections for frame rates above 30, the feather and grass programs: the factor a dispatch of a corrected program gets
// (what the programs do with it: arico/device/stage_rate_rules.h).

#pragma once

#include "base/types.h"

namespace Core::SimulationRate {

/// The constant slot all five programs read their block from
constexpr u32 ConstantsSlot = 1;

/// This frame's share of a 30 FPS frame for one dispatch; 1 (the game's own numbers) while feathers settle after a reset.
/// `number`: the feather program, 1 to 4. `constants`: address of the block the game bound for the dispatch, `bytes` its size.
/// Prints one line at each program's first dispatch; with the program's switch set to `log`, also the step and the factor once a second.
[[nodiscard]] float ForFeathers(u32 number, u64 constants, u64 bytes);
[[nodiscard]] float ForGrass(u64 constants, u64 bytes);

} // namespace Core::SimulationRate
