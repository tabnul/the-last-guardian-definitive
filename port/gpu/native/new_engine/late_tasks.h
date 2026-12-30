// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Late": what runs after the physics and the culling (DelayAnimPostPhysicsTick, AnimPostPhysics and their like). See late_tasks.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Late {

/// On or off, between two steps (main thread)
void Switch(bool on);
/// Which of the pieces are ours, one bit each (/new_engine?late=bits, live; all by default)
void SetBits(u32 bits);
/// Every result of ours compared with the game's own (/new_engine?late_check=1)
void SetCheck(bool on);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Late
