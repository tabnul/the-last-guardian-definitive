// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine, part "materials" (30 December 2026): the walk over all materials in PrepareMaterial (native_scene_prep.cpp).
//
// The game writes the constants of every live material into new memory each step, changed or not: with the frame ring that is a block of 1.2 KB, a lock and a buffer rename for each of
// several hundred materials, 0.66 ms a step in the heaviest scene and most of the time in the longest row. Here the constants are worked out (by the game's own function) into memory of
// ours and compared with what was written last; the same means nothing is written. The walk itself fetches the next objects ahead.
// Off unless asked for: TLG_NE_PARTS bit 1024. Check: /new_engine?material_check=1 (what is left alone is compared with the bytes the card reads).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Materials {

/// As the game's Registry_ForEach (0x01d89d30): `call` for every published object of the registry, its lock held, with a reference on the object. Unlike it, the objects are listed first
/// and their memory is fetched some objects ahead
void Each(u64 registry, void (*call)(u64 object, const float* step), const float* step);
/// The start of a pass over the materials: where the frame ring stands
void Begin();
/// The constants of the material are the ones its buffer holds, and that buffer's memory is not old: nothing has to be written
[[nodiscard]] bool Unchanged(u64 material);
/// The game's way has just written them (after an Unchanged that said no)
void Written(u64 material);

void SetCheck(bool on);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Materials
