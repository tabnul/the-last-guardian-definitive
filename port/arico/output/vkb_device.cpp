// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/vkb_device.h"

#include "arico/vk/vk_context.h"

namespace Core::Vkb::Device {
void Init(const Core::Vk::Context& instance) {
    Set(instance);
}

} // namespace Core::Vkb::Device
