// SPDX-License-Identifier: GPL-2.0-or-later
// What the upscalers and Reflex need of the Vulkan instance and device, as hooks for the making of both (arico/vk/device_extension_hook.h).
#pragma once

#include <array>

namespace Core::Vk {
struct DeviceExtensionHook;
}

namespace Core::Output {

/// In the order they are called: FSR 4, DLSS, Reflex, XeSS. RegisterRenderFeatures (app/tlggpu.cpp) registers them.
[[nodiscard]] std::array<Vk::DeviceExtensionHook*, 4> DeviceHooks();

} // namespace Core::Output
