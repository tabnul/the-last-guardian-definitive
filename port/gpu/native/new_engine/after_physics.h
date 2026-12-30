// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "AfterPhysics": a character's step after the physics (0x015a3130, ours in native_animation.cpp). See after_physics.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::AfterPhysics {

void Switch(bool wanted);
void SetBits(u32 bits);
void SetCheck(bool on);
/// The last part of the step: the character's skins get their bones (the list of callbacks at extension + 0x3a88). False: nothing was done, the game's way
[[nodiscard]] bool Skins(u64 list, u32 count);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::AfterPhysics
