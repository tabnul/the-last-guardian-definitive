// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Waits" (16384): the game's tries for a taken spin lock come again sooner than after the 100 us it sleeps (platform/core/libraries/kernel/lock_retry.h).
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "base/types.h"

namespace Core::NewEngine::Waits {

void Switch(bool wanted);
/// The first sleep of a row, in ns
void SetFirst(u32 ns);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Waits
