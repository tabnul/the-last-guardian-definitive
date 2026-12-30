// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Machine": our own loop for the game's scripts (Havok Script, a Lua 5.1 with its own commands). See script_machine.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Machine {

void Switch(bool wanted);
/// 1 our loop, 2 the scripts' small objects from lists of our own (script_memory.cpp): /new_engine?machine=bits
void SetBits(u32 bits);
/// 0 off; 1 count the commands (/new_engine?machine_count=1), also those the copy of the game's loop had to do; 2 every command of ours twice: ours, then the game's on the same input
void SetCount(bool on);
void SetCheck(bool on);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Machine
