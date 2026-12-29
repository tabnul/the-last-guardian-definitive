// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Core::Vk {
class Context;
}

/// The one Vulkan device of the engine, for code that needs nothing of the shader translator (vk_current.h adds what the translator is told about it).
namespace Core::Vkb::Device {

[[nodiscard]] bool Ready() noexcept;
[[nodiscard]] const Core::Vk::Context& Instance();

} // namespace Core::Vkb::Device
