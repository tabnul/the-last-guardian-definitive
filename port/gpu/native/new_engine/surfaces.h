// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine, part "Modules", bit 8: the triangles of the world around a place (0x01a1c9b0 with 0x01f8a770 below it, 0x01a1d090, 0x02335c20). See surfaces.cpp.
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "common/types.h"

namespace Core::NewEngine::Surfaces {

void Switch(bool on, bool check);
/// For the job that waits for the errand (0x02335c20): one piece of it done here. False: none left to take
[[nodiscard]] bool Help();
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Surfaces
