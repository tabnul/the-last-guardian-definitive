// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "arico/device/device_interface.h"
#include "arico/vk/vk_common.h"

/// The game's sampler states as Vulkan samplers. One is made at the first use of each combination and lives until the program ends: the game makes all of its samplers while
/// it loads, about forty.
namespace Core::NativeDesc {
struct SamplerDesc;
}

namespace Core::Device::Samplers {

/// What the user's settings and the shader add to the game's sampler
struct Use {
    bool compare{};     ///< the shader reads depth through it with a comparison
    s32 bias_quarters{}; ///< added to the mip choice, in quarters of a mip
    u32 anisotropy{};   ///< the anisotropic filtering setting; 0 or 1: the game's own
};
[[nodiscard]] vk::Sampler For(const SamplerDescription& sampler, const Use& use);
/// A sampler the shader itself holds, by its description (which lives for the whole run)
[[nodiscard]] vk::Sampler ForConstant(const NativeDesc::SamplerDesc& sampler, const Use& use);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Device::Samplers
