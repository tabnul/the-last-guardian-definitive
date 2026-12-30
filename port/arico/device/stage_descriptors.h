// SPDX-License-Identifier: GPL-2.0-or-later

// How the descriptors a program uses (stage_resources.h) are read out of its flat user data, and what the
// shader tool and the renderer both conclude from them. Only the device folder and the shader tool
// include this: everything else gets the finished answers of stage_settings.h.

#pragma once

#include <array>
#include <cstring>
#include <utility>

#include "arico/device/stage_resources.h"
#include "arico/formats/descriptors.h"

namespace Core::Program {

/// The 1D images can be made as 2D ones of one row (TLG_BLOCK1D), for the block coded formats a
/// card may refuse in one dimension.
[[nodiscard]] bool IsBlock1D(const Ps4Layout::Image& image);
/// The view type the renderer makes for the image: `GetViewType`, with the rule above.
[[nodiscard]] Ps4Layout::ImageType HostViewType(const Ps4Layout::Image& image, bool is_array);

template <typename Info>
Ps4Layout::Buffer BufferResource::GetSharp(const Info& info) const noexcept {
    Ps4Layout::Buffer found;
    return sharp_fetch.Fetch(info.FlatUserData().data(), &found) ? PostOp(found, info)
                                                                 : Ps4Layout::Buffer::Null();
}

template <typename Info>
Ps4Layout::Buffer BufferResource::PostOp(Ps4Layout::Buffer buffer, const Info& info) const noexcept {
    switch (post_op) {
    case SharpFetchPostOp::BitwiseOrDw1WithImm:
        reinterpret_cast<u32*>(&buffer)[1] |= post_op_dw1_mask;
        break;
    case SharpFetchPostOp::OffsetByProgramBase:
        buffer.base_address += info.ProgramBase();
        break;
    case SharpFetchPostOp::ClearStrideAndBitshiftDw2WithImm:
        buffer.stride = 0;
        buffer.num_records <<= post_op_dw2_shift;
        break;
    default:
        break;
    }
    return buffer.Valid() ? buffer : Ps4Layout::Buffer::Null();
}

template <typename Info>
Ps4Layout::Image ImageResource::GetSharp(const Info& info) const noexcept {
    Ps4Layout::Image found{};
    return Fetch(info.FlatUserData().data(), &found) ? Finish(found)
                                                     : Ps4Layout::Image::Null(is_depth);
}

inline bool ImageResource::Fetch(const u32* flat, Ps4Layout::Image* out) const {
    if (!is_r128) {
        return sharp_fetch.Fetch(flat, out);
    }
    if (!sharp_fetch.Fetch<4>(flat, out)) {
        return false;
    }
    out->pitch = out->width;
    return true;
}

inline Ps4Layout::Image ImageResource::Finish(Ps4Layout::Image image) const noexcept {
    if (post_op == SharpFetchPostOp::ConvertCubeTo2DArray) {
        image.type = u64(Ps4Layout::ImageType::Color2DArray);
        image.depth = (image.depth + 1) * 6 - 1;
    }
    if (!image.Valid()) {
        return Ps4Layout::Image::Null(is_depth);
    }
    const auto format = image.GetDataFmt();
    if (is_depth && format != Ps4Layout::DataFormat::Format16 &&
        format != Ps4Layout::DataFormat::Format32) {
        return Ps4Layout::Image::Null(true);
    }
    return image;
}

template <typename Info>
u32 ImageResource::NumBindings(const Info& info) const {
    if (mip_fallback_mode != MipStorageFallbackMode::DynamicIndex) {
        return 1;
    }
    const Ps4Layout::Image image = GetSharp(info);
    return image.last_level - image.base_level + 1;
}

template <typename Info>
Ps4Layout::Sampler SamplerResource::GetSharp(const Info& info) const noexcept {
    Ps4Layout::Sampler found{};
    const auto flat = info.FlatUserData();
    sharp_fetch.Fetch(flat.data(), &found);
    return PostOp(found, post_op == SharpFetchPostOp::DisableAnisoIfSingleLod
                             ? flat[post_op_tsharp_dw3_off]
                             : 0);
}

inline Ps4Layout::Sampler SamplerResource::PostOp(Ps4Layout::Sampler sampler, u32 image_word3) const noexcept {
    using Ps4Layout::AnisoRatio;
    using Ps4Layout::ClampMode;
    switch (post_op) {
    case SharpFetchPostOp::DisableAnisoIfSingleLod:
        if (((image_word3 >> 12) & 0xff) == 0) { // first and last level are both 0
            sampler.max_aniso = AnisoRatio::One;
        }
        break;
    case SharpFetchPostOp::ForceRepeatXyzClamp:
        sampler.clamp_x = sampler.clamp_y = sampler.clamp_z = ClampMode::Wrap;
        break;
    case SharpFetchPostOp::ForceLastTexelXyClamp:
        sampler.clamp_x = sampler.clamp_y = ClampMode::ClampLastTexel;
        sampler.clamp_z = ClampMode::Wrap;
        break;
    case SharpFetchPostOp::ClearAnisoRatioAndThreshold:
        sampler.max_aniso = AnisoRatio::One;
        sampler.aniso_threshold = 0;
        break;
    default:
        break;
    }
    return sampler;
}

template <typename Info>
Ps4Layout::Image FMaskResource::GetSharp(const Info& info) const noexcept {
    return info.template ReadUdSharp<Ps4Layout::Image>(sharp_idx);
}

namespace Indexed {
/// The array for an image that is only sampled: what the program declares for it.
[[nodiscard]] inline u32 ImageKey(const Ps4Layout::Image& sharp, bool is_array) noexcept {
    const auto numbers = Ps4Layout::GetNumberClass(sharp.GetNumberFmt());
    const u32 number = numbers == Ps4Layout::NumberClass::Sint   ? 1
                       : numbers == Ps4Layout::NumberClass::Uint ? 2
                                                                 : 0;
    switch (HostViewType(sharp, is_array)) {
    case Ps4Layout::ImageType::Color1DArray:
    case Ps4Layout::ImageType::Color2DArray:
    case Ps4Layout::ImageType::Cube:
        return number * 4 + 1;
    case Ps4Layout::ImageType::Color2DMsaa:
        return number * 4 + 2;
    case Ps4Layout::ImageType::Color3D:
        return number * 4 + 3;
    default:
        return number * 4;
    }
}

/// The place of the image's format in the list of atomic formats, or NumAtomicFormats.
[[nodiscard]] inline u32 AtomicFormatIndex(const Ps4Layout::Image& sharp) noexcept {
    using D = Ps4Layout::DataFormat;
    using N = Ps4Layout::NumberFormat;
    static constexpr std::array<std::pair<D, N>, NumAtomicFormats> Formats{{
        {D::Format32, N::Uint},
        {D::Format32, N::Sint},
        {D::Format32, N::Float},
        {D::Format32_32, N::Float},
        {D::Format32_32, N::Uint},
        {D::Format32_32_32_32, N::Uint},
        {D::Format16, N::Float},
        {D::Format16, N::Uint},
        {D::Format16_16, N::Float},
        {D::Format16_16, N::Snorm},
        {D::Format8_8, N::Unorm},
        {D::Format16_16_16_16, N::Float},
        {D::Format16_16_16_16, N::Unorm},
        {D::Format8, N::Unorm},
        {D::Format8_8_8_8, N::Unorm},
        {D::Format8_8_8_8, N::Uint},
        {D::Format10_11_11, N::Float},
        {D::Format32_32_32_32, N::Float},
    }};
    const std::pair wanted{sharp.GetDataFmt(), sharp.GetNumberFmt()};
    u32 at = 0;
    while (at < NumAtomicFormats && Formats[at] != wanted) {
        ++at;
    }
    return at;
}

/// The array of an image with the descriptor its program was built for, or NoKey.
[[nodiscard]] inline u32 ArrayKey(const ImageResource& image, const Ps4Layout::Image& sharp) noexcept {
    const u32 key = ImageKey(sharp, image.is_array);
    if (!image.is_written) {
        return key;
    }
    if (!image.is_atomic) {
        return NumImageKeys + key;
    }
    const u32 format = AtomicFormatIndex(sharp);
    if (format == NumAtomicFormats ||
        image.mip_fallback_mode == MipStorageFallbackMode::DynamicIndex) {
        return NoKey;
    }
    return FirstAtomicKey + format * 4 + key % 4;
}
} // namespace Indexed

} // namespace Core::Program
