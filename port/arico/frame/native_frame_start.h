// SPDX-License-Identifier: GPL-2.0-or-later
// The render device's start-of-frame rotation (render device virtual slot
// 0x10) done by our code. Call hook "frame_rotate".

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativeFrameStart {

/// Call hook handler: returns 1 when our code did the frame's rotation (the engine's function is skipped), 0 when the engine's function runs (the rare frames with queued
/// device commands or changed settings, or the legacy switch).
u64 PS4_SYSV_ABI FrameRotate(u64 render_device, u64, u64, u64, u64, u64, u64 return_address);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeFrameStart
