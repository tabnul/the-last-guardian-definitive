// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Modules": Trico's movement modules (0x0212b450) and what they wait for. See trico_modules.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Modules {

/// On or off, between two steps (main thread)
void Switch(bool on);
/// Which of the pieces are ours, one bit each (/new_engine?modules=bits, live; all by default)
void SetBits(u32 bits);
/// Every result of ours compared with the game's own (/new_engine?modules_check=1)
void SetCheck(bool on);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Modules
