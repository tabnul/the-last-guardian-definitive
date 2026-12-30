// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's deciding part of a character's animation (27 December 2026): see decide.cpp.
#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Decide {

/// Handlers of the hooks in data/CUSA03627.hooks.json that belong here ("new_engine_decide_...")
[[nodiscard]] u64 FindHandler(const char* name);
/// In the game: the answers to groups of questions, the states that could come next and the values given to nodes are made by the game's code as well and compared (/new_engine?decide_check=1; slow)
void SetCheck(bool on);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Decide
