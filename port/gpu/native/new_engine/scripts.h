// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "scripts": the game's script machine (Havok Script, a Lua 5.1) reaches the game's objects the short way. See scripts.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Scripts {

/// On or off, between two steps (main thread)
void Switch(bool on);
/// Every answer of ours compared with the game's own (/new_engine?script_check=1)
void SetCheck(bool on);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Scripts
