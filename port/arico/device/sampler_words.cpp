// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/sampler_words.h"

#include "arico/formats/descriptors.h"

#include "base/check.h"
#include "base/log.h"

namespace Core::Device {

namespace {

using NativeDesc::AddressMode;
using NativeDesc::Border;
using NativeDesc::TexelFilter;

TexelFilter FilterOf(Ps4Layout::Filter filter) {
    switch (filter) {
    case Ps4Layout::Filter::Point:
    case Ps4Layout::Filter::AnisoPoint: return TexelFilter::Nearest;
    case Ps4Layout::Filter::Bilinear:
    case Ps4Layout::Filter::AnisoLinear: return TexelFilter::Linear;
    }
    UNREACHABLE();
}

AddressMode AddressOf(Ps4Layout::ClampMode mode) {
    switch (mode) {
    case Ps4Layout::ClampMode::Wrap: return AddressMode::Repeat;
    case Ps4Layout::ClampMode::Mirror: return AddressMode::Mirror;
    case Ps4Layout::ClampMode::ClampLastTexel: return AddressMode::Edge;
    case Ps4Layout::ClampMode::MirrorOnceLastTexel: return AddressMode::MirrorOnce;
    case Ps4Layout::ClampMode::ClampBorder: return AddressMode::Border;
    case Ps4Layout::ClampMode::MirrorOnceHalfBorder:
    case Ps4Layout::ClampMode::MirrorOnceBorder:
        LOG_WARNING(Render_Vulkan, "Unimplemented clamp mode {}, using closest equivalent.", static_cast<u32>(mode));
        return AddressMode::MirrorOnce;
    case Ps4Layout::ClampMode::ClampHalfBorder:
        LOG_WARNING(Render_Vulkan, "Unimplemented clamp mode {}, using closest equivalent.", static_cast<u32>(mode));
        return AddressMode::Border;
    }
    UNREACHABLE();
}

Border BorderOf(Ps4Layout::BorderColor color) {
    switch (color) {
    case Ps4Layout::BorderColor::TransparentBlack: return Border::Clear;
    case Ps4Layout::BorderColor::OpaqueBlack: return Border::Black;
    case Ps4Layout::BorderColor::White: return Border::White;
    case Ps4Layout::BorderColor::Custom: return Border::Own;
    }
    UNREACHABLE();
}

} // namespace

NativeDesc::SamplerDesc DescribeSampler(const Ps4Layout::Sampler& sampler) noexcept {
    NativeDesc::SamplerDesc d;
    d.valid = sampler.Valid();
    d.mag_filter = static_cast<u32>(FilterOf(sampler.xy_mag_filter));
    d.min_filter = static_cast<u32>(FilterOf(sampler.xy_min_filter));
    d.mip_mode = static_cast<u32>(sampler.mip_filter == Ps4Layout::MipFilter::Linear ? TexelFilter::Linear : TexelFilter::Nearest);
    d.address_u = static_cast<u32>(AddressOf(sampler.clamp_x));
    d.address_v = static_cast<u32>(AddressOf(sampler.clamp_y));
    d.address_w = static_cast<u32>(AddressOf(sampler.clamp_z));
    static_assert(static_cast<u32>(Ps4Layout::DepthCompare::Never) == static_cast<u32>(NativeDesc::Compare::Never) &&
                  static_cast<u32>(Ps4Layout::DepthCompare::LessEqual) == static_cast<u32>(NativeDesc::Compare::LessOrEqual) &&
                  static_cast<u32>(Ps4Layout::DepthCompare::NotEqual) == static_cast<u32>(NativeDesc::Compare::NotEqual) &&
                  static_cast<u32>(Ps4Layout::DepthCompare::Always) == static_cast<u32>(NativeDesc::Compare::Always));
    d.compare_op = static_cast<u32>(sampler.depth_compare_func);
    d.border = static_cast<u32>(BorderOf(sampler.border_color_type));
    d.border_index = static_cast<u32>(sampler.border_color_ptr);
    d.aniso_filter = (Ps4Layout::IsAnisoFilter(sampler.xy_mag_filter) || Ps4Layout::IsAnisoFilter(sampler.xy_min_filter)) ? 1 : 0;
    d.max_aniso = d.valid ? sampler.MaxAniso() : 1.0f;
    d.lod_bias = sampler.LodBias();
    d.min_lod = sampler.MinLod();
    d.max_lod = sampler.MaxLod();
    d.mipped = sampler.mip_filter != Ps4Layout::MipFilter::None ? 1 : 0; // issue 42
    return d;
}

} // namespace Core::Device
