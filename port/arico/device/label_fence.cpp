// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/label_fence.h"

#include "arico/device/device.h"

namespace Core::NativeDraw {

void VkbGraphicsFence(u64 address, u64 value, bool interrupt, Core::NativeSync::Source source) {
    Core::NativeSync::Fence fence;
    fence.address = address;
    fence.value = value;
    fence.source = source;
    fence.interrupt = interrupt;
    (void)Device::Route(
        Device::Call::Signal, [&] { return Device::Current().Signal(Device::GraphicsQueue, fence, 0); });
}
bool GraphicsLabelFence(u64 address) {
    VkbGraphicsFence(address, 0x10, false);
    return true;
}

} // namespace Core::NativeDraw
