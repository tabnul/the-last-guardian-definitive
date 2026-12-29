// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's walk over all bodies at the end of the physics step (see engine.h, Part::Places).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::Bodies {

[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Bodies
