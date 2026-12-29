// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's own form of the game's two walks over an object and all below it (see engine.h, Part::Places). The two walks of a step go through positions.h; these are for
// everybody else who calls them.

#pragma once

#include "common/types.h"

namespace Core::NewEngine::NodeWalks {

[[nodiscard]] u64 FindHandler(const char* name);

} // namespace Core::NewEngine::NodeWalks
