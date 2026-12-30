// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's walk over all bodies at the end of the physics step (see engine.h, Part::Places).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Bodies {

/// How often the physics world is collided and solved in a step (TLG_PHYSICS_ROUNDS, /new_engine?rounds=): 2 as the game, 1 once while a step is not longer than 1/60 s
/// Part "step list": every walk the game's way as well, and compare what was found
void SetWalkCheck(bool on);
void SetRounds(u32 n);
/// (test) Where every object of the physics is right now
[[nodiscard]] nlohmann::json Places();
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Bodies
