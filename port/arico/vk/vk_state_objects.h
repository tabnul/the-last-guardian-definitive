// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "base/types.h"

namespace VkbVulkan {
struct FixedState;
}

namespace Core::Vk {

/// The fixed-function state of the draw the device context `ctx` is about to make (device/draw_state.h), in Vulkan's terms. Kept per state and never freed; null when one of the game's
/// objects is missing or holds a value Vulkan has nothing for.
[[nodiscard]] const VkbVulkan::FixedState* FixedStateOf(u64 ctx);

} // namespace Core::Vk
