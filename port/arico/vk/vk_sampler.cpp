// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include "base/check.h"
#include "base/log.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_sampler.h"

namespace Core::Vk {

namespace {

using NativeDesc::AddressMode;
using NativeDesc::Border;
using NativeDesc::Compare;
using NativeDesc::TexelFilter;

template <class Theirs, class Ours>
constexpr bool Same(Theirs theirs, Ours ours) {
    return static_cast<u32>(theirs) == static_cast<u32>(ours);
}
static_assert(Same(vk::Filter::eNearest, TexelFilter::Nearest) && Same(vk::Filter::eLinear, TexelFilter::Linear));
static_assert(Same(vk::SamplerMipmapMode::eNearest, TexelFilter::Nearest) && Same(vk::SamplerMipmapMode::eLinear, TexelFilter::Linear));
static_assert(Same(vk::SamplerAddressMode::eRepeat, AddressMode::Repeat) && Same(vk::SamplerAddressMode::eMirroredRepeat, AddressMode::Mirror) &&
              Same(vk::SamplerAddressMode::eClampToEdge, AddressMode::Edge) && Same(vk::SamplerAddressMode::eClampToBorder, AddressMode::Border) &&
              Same(vk::SamplerAddressMode::eMirrorClampToEdge, AddressMode::MirrorOnce));
static_assert(Same(vk::CompareOp::eNever, Compare::Never) && Same(vk::CompareOp::eLess, Compare::Less) && Same(vk::CompareOp::eEqual, Compare::Equal) &&
              Same(vk::CompareOp::eLessOrEqual, Compare::LessOrEqual) && Same(vk::CompareOp::eGreater, Compare::Greater) &&
              Same(vk::CompareOp::eNotEqual, Compare::NotEqual) && Same(vk::CompareOp::eGreaterOrEqual, Compare::GreaterOrEqual) &&
              Same(vk::CompareOp::eAlways, Compare::Always));

vk::BorderColor BorderColour(u32 border) {
    switch (static_cast<Border>(border)) {
    case Border::Black: return vk::BorderColor::eFloatOpaqueBlack;
    case Border::White: return vk::BorderColor::eFloatOpaqueWhite;
    case Border::Own:
        LOG_WARNING(Render_Vulkan, "A sampler asks for a border colour of its own, which the game never set up: black instead");
        return vk::BorderColor::eFloatOpaqueBlack;
    default: return vk::BorderColor::eFloatTransparentBlack;
    }
}

} // namespace

u32 ForcedAnisotropy(const Core::NativeDesc::SamplerDesc& d, const u32 setting, const bool is_depth) noexcept {
    return Core::NativeDesc::ForcedAnisotropy(setting, d.min_filter == static_cast<u32>(vk::Filter::eLinear), d.mipped != 0, d.max_lod, is_depth);
}

Sampler::Sampler(const Context& instance, const Core::NativeDesc::SamplerDesc& sampler,
                 const bool is_depth, float extra_lod_bias, u32 aniso_setting) {
    // issue 42 (part a): the anisotropic filtering setting, with the Classic Engine's rule (Core::NativeDesc::ForcedAnisotropy)
    const u32 forced_aniso = ForcedAnisotropy(sampler, aniso_setting, is_depth);
    const bool force = forced_aniso != 0;
    const bool anisotropy_enable = instance.IsAnisotropicFilteringSupported() && (force || sampler.aniso_filter != 0);
    const float max_anisotropy =
        anisotropy_enable ? std::clamp(force ? std::max(sampler.max_aniso, static_cast<float>(forced_aniso)) : sampler.max_aniso, 1.0f,
                                       instance.MaxSamplerAnisotropy())
                          : 1.0f;
    const vk::BorderColor border_color = BorderColour(sampler.border);

    const vk::SamplerCreateInfo sampler_ci = {
        .magFilter = static_cast<vk::Filter>(sampler.mag_filter),
        .minFilter = static_cast<vk::Filter>(sampler.min_filter),
        .mipmapMode = static_cast<vk::SamplerMipmapMode>(sampler.mip_mode),
        .addressModeU = static_cast<vk::SamplerAddressMode>(sampler.address_u),
        .addressModeV = static_cast<vk::SamplerAddressMode>(sampler.address_v),
        .addressModeW = static_cast<vk::SamplerAddressMode>(sampler.address_w),
        .mipLodBias = std::clamp(sampler.lod_bias + extra_lod_bias, -instance.MaxSamplerLodBias(),
                                 instance.MaxSamplerLodBias()),
        .anisotropyEnable = anisotropy_enable,
        .maxAnisotropy = max_anisotropy,
        // GCN compares per instruction; a plain read of a compare sampler is undefined in Vulkan.
        .compareEnable = is_depth,
        .compareOp = static_cast<vk::CompareOp>(sampler.compare_op),
        .minLod = sampler.min_lod,
        .maxLod = sampler.max_lod,
        .borderColor = border_color,
        .unnormalizedCoordinates = false, // Handled in shader due to Vulkan limitations.
    };
    auto [sampler_result, smplr] = instance.GetDevice().createSamplerUnique(sampler_ci);
    ASSERT_MSG(sampler_result == vk::Result::eSuccess, "Failed to create sampler: {}",
               vk::to_string(sampler_result));
    handle = std::move(smplr);
}

Sampler::~Sampler() = default;

} // namespace Core::Vk
