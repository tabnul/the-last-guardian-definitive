// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Machine", second bit: the memory of the scripts' small objects is used again at once. See script_memory.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::ScriptMemory {

void Switch(bool wanted);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::ScriptMemory
