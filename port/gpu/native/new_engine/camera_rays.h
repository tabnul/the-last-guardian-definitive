// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "CameraRays" (524288): the game camera's eight target probe rays cast side by side. See camera_rays.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::CameraRays {

/// On or off, between two steps (main thread)
void Switch(bool on);
/// Every ray cast a second time one after the other, as the game does, and compared (/new_engine?camera_check=1)
void SetCheck(bool on);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::CameraRays
