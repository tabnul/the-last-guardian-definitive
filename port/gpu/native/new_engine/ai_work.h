// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Ai": the AI task (Ai2Tick), the names and the scripts' clean-up, our own versions of its busy functions. See ai_work.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::AiWork {

/// On or off, between two steps (main thread)
void Switch(bool on);
/// Every result of ours compared with the game's own (/new_engine?ai_check=1)
void SetCheck(bool on);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::AiWork
