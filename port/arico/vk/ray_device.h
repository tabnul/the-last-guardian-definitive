// SPDX-License-Identifier: GPL-2.0-or-later
// What ray tracing needs of the graphics card: the extensions and features, asked for when the device is made, and the uses every buffer with triangles needs to have
// before rays can be traced against it. On a card without them nothing changes.
#pragma once

#include "arico/vk/device_extension_hook.h"

namespace Core::Vk::RayDevice {

/// Registered with the other device hooks (RegisterRenderFeatures, app/tlggpu.cpp)
[[nodiscard]] DeviceExtensionHook& Hook();

/// The device traces rays. Settled when the device is made, before the first buffer
[[nodiscard]] bool On();

/// Added to the uses of every buffer that can hold vertices, indices or a list of instances; none when the device traces no rays
[[nodiscard]] VkBufferUsageFlags BufferUse();

/// What the address of a build's work memory must be a multiple of
[[nodiscard]] u32 ScratchAlignment();

} // namespace Core::Vk::RayDevice
