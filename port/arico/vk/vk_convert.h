// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/device/native_primitive.h"
#include "arico/device/bound_targets.h"
#include "arico/device/stage_settings.h"
#include "arico/device/surface_format.h"
#include <array>
#include <span>
#include "arico/vk/vk_common.h"

/// The renderer's plain formats, blend values, primitives and sample counts as Vulkan's
namespace Core::Vk::Convert {

bool IsPrimitiveCulled(Core::NativePrimitive::Kind type);

vk::PrimitiveTopology PrimitiveType(Core::NativePrimitive::Kind type);

/// The factors and operations of blending, in the order of the game's own numbers (device/draw_state.h)
inline constexpr std::array<vk::BlendFactor, 19> BlendFactors{
    vk::BlendFactor::eZero,
    vk::BlendFactor::eOne,
    vk::BlendFactor::eSrcColor,
    vk::BlendFactor::eOneMinusSrcColor,
    vk::BlendFactor::eSrcAlpha,
    vk::BlendFactor::eOneMinusSrcAlpha,
    vk::BlendFactor::eDstAlpha,
    vk::BlendFactor::eOneMinusDstAlpha,
    vk::BlendFactor::eDstColor,
    vk::BlendFactor::eOneMinusDstColor,
    vk::BlendFactor::eSrcAlphaSaturate,
    vk::BlendFactor::eConstantColor,
    vk::BlendFactor::eOneMinusConstantColor,
    vk::BlendFactor::eConstantAlpha,
    vk::BlendFactor::eOneMinusConstantAlpha,
    vk::BlendFactor::eSrc1Color,
    vk::BlendFactor::eOneMinusSrc1Color,
    vk::BlendFactor::eSrc1Alpha,
    vk::BlendFactor::eOneMinusSrc1Alpha,
};
inline constexpr std::array<vk::BlendOp, 5> BlendOps{vk::BlendOp::eAdd, vk::BlendOp::eSubtract, vk::BlendOp::eReverseSubtract,
                                              vk::BlendOp::eMin, vk::BlendOp::eMax};

/// A smallest or largest of two values that the format keeps between 0 and 1 anyway is an addition when one side is taken away (`stays_below_one`: device/surface_format.h).
void NormalizeMinMaxBlend(vk::BlendOp& op, vk::BlendFactor& src, vk::BlendFactor& dst,
                          bool stays_below_one);

vk::Format VulkanFormat(Core::Device::PixelFormat format);

/// What the card must be able to do with a format for the uses the console has for it (Core::Device::FormatUse)
vk::FormatFeatureFlags2 FeaturesOf(u8 uses);

/// The format of the game's two format numbers
vk::Format SurfaceFormat(u32 data, u32 number);

/// The kind of view a shader declares for a picture
vk::ImageViewType ViewType(Core::Device::DeclaredView view);

struct DepthFormatInfo {
    Core::Device::DepthBits z_format;
    Core::Device::StencilBits stencil_format;
    vk::Format vk_format;
    vk::FormatFeatureFlags2 flags;
};
std::span<const DepthFormatInfo> DepthFormats();

vk::Format DepthFormat(Core::Device::DepthBits z_format,
                       Core::Device::StencilBits stencil_format);

vk::SampleCountFlagBits NumSamples(u32 num_samples, vk::SampleCountFlags supported_flags);

} // namespace Core::Vk::Convert
