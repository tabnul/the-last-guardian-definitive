// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/device/program_options.h"
#include "arico/vk/vk_card.h"

/// Arico's device: its own Vulkan instance and device (arico/vk/vk_context.h), made at start and told here once. All of Arico reaches the device here.
namespace Core::Vkb::Device {

/// Called once when the device exists; makes the shader profile from it
void Set(const Core::Vk::Context& context);
/// What the shader translator is told about the device
[[nodiscard]] const Core::Program::Options& Profile();

} // namespace Core::Vkb::Device
