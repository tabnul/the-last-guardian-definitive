// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/vk/vk_current.h"

namespace Core::Vk {
class Context;
}

/// The presenter's side of the backend's device (arico/vk/vk_current.h holds the device itself and the shader profile): what is set up once, when the device exists.
namespace Core::Vkb::Device {

/// Called once by the backend's presenter when its device exists
void Init(const Core::Vk::Context& instance);

} // namespace Core::Vkb::Device
