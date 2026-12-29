// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Anim": the characters' animation (AnimationTick, DelayAnimPostPhysicsTick), our own versions of its busy functions. See anim_work.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::AnimWork {

/// On or off, between two steps (main thread)
void Switch(bool on);
/// Which of the functions are ours, one bit each (/new_engine?anim_work=bits, live; all by default)
void SetBits(u32 bits);
/// Every result of ours compared with the game's own (/new_engine?anim_check=1)
void SetCheck(bool on);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::AnimWork
