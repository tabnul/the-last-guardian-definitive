// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/vk/vk_convert.h"

#include "base/check.h"
#include "base/log.h"

namespace Core::Vk::Convert {

bool IsPrimitiveCulled(Core::NativePrimitive::Kind type) {
    switch (type) {
    case Core::NativePrimitive::Kind::TriangleList:
    case Core::NativePrimitive::Kind::TriangleFan:
    case Core::NativePrimitive::Kind::TriangleStrip:
    case Core::NativePrimitive::Kind::PatchPrimitive:
    case Core::NativePrimitive::Kind::AdjTriangleList:
    case Core::NativePrimitive::Kind::AdjTriangleStrip:
    case Core::NativePrimitive::Kind::QuadList:
    case Core::NativePrimitive::Kind::QuadStrip:
    case Core::NativePrimitive::Kind::Polygon:
        return true;
    case Core::NativePrimitive::Kind::None:
    case Core::NativePrimitive::Kind::PointList:
    case Core::NativePrimitive::Kind::LineList:
    case Core::NativePrimitive::Kind::LineStrip:
    case Core::NativePrimitive::Kind::AdjLineList:
    case Core::NativePrimitive::Kind::AdjLineStrip:
    case Core::NativePrimitive::Kind::RectList: // Screen-aligned rectangles that are not culled
    case Core::NativePrimitive::Kind::LineLoop:
        return false;
    default:
        UNREACHABLE();
        return true;
    }
}

vk::PrimitiveTopology PrimitiveType(Core::NativePrimitive::Kind type) {
    switch (type) {
    case Core::NativePrimitive::Kind::PointList:
        return vk::PrimitiveTopology::ePointList;
    case Core::NativePrimitive::Kind::LineList:
        return vk::PrimitiveTopology::eLineList;
    case Core::NativePrimitive::Kind::LineStrip:
        return vk::PrimitiveTopology::eLineStrip;
    case Core::NativePrimitive::Kind::TriangleList:
        return vk::PrimitiveTopology::eTriangleList;
    case Core::NativePrimitive::Kind::TriangleFan:
    case Core::NativePrimitive::Kind::Polygon:
        return vk::PrimitiveTopology::eTriangleFan;
    case Core::NativePrimitive::Kind::TriangleStrip:
        return vk::PrimitiveTopology::eTriangleStrip;
    case Core::NativePrimitive::Kind::QuadStrip:
        LOG_WARNING(Render_Vulkan, "Unimplemented primitive type, using TriangleStrip.");
        return vk::PrimitiveTopology::eTriangleStrip;
    case Core::NativePrimitive::Kind::AdjLineList:
        return vk::PrimitiveTopology::eLineListWithAdjacency;
    case Core::NativePrimitive::Kind::AdjLineStrip:
        return vk::PrimitiveTopology::eLineStripWithAdjacency;
    case Core::NativePrimitive::Kind::AdjTriangleList:
        return vk::PrimitiveTopology::eTriangleListWithAdjacency;
    case Core::NativePrimitive::Kind::AdjTriangleStrip:
        return vk::PrimitiveTopology::eTriangleStripWithAdjacency;
    case Core::NativePrimitive::Kind::PatchPrimitive:
        return vk::PrimitiveTopology::ePatchList;
    case Core::NativePrimitive::Kind::QuadList:
    case Core::NativePrimitive::Kind::RectList:
        return vk::PrimitiveTopology::ePatchList;
    default:
        UNREACHABLE_MSG("Unimplemented primitive type: {}", static_cast<u32>(type));
        return vk::PrimitiveTopology::eTriangleList;
    }
}

void NormalizeMinMaxBlend(vk::BlendOp& op, vk::BlendFactor& src, vk::BlendFactor& dst,
                          bool stays_below_one) {
    if (!stays_below_one) {
        return;
    }
    if (op != vk::BlendOp::eMin && op != vk::BlendOp::eMax) {
        return;
    }
    if ((src != vk::BlendFactor::eZero && src != vk::BlendFactor::eOne) ||
        (dst != vk::BlendFactor::eZero && dst != vk::BlendFactor::eOne) ||
        (src != vk::BlendFactor::eZero && dst != vk::BlendFactor::eZero)) {
        return;
    }
    if (op == vk::BlendOp::eMin) {
        src = vk::BlendFactor::eZero;
        dst = vk::BlendFactor::eZero;
    }
    op = vk::BlendOp::eAdd;
}

vk::Format VulkanFormat(Core::Device::PixelFormat format) {
    switch (format) {
    case Core::Device::PixelFormat::None: return vk::Format::eUndefined;
#define ARICO_FORMAT_CASE(name) \
    case Core::Device::PixelFormat::name: return vk::Format::e##name;
        ARICO_PIXEL_FORMATS(ARICO_FORMAT_CASE)
#undef ARICO_FORMAT_CASE
    }
    UNREACHABLE_MSG("A format without a Vulkan format: {}", static_cast<u32>(format));
}

vk::FormatFeatureFlags2 FeaturesOf(u8 uses) {
    vk::FormatFeatureFlags2 out{};
    if (uses & Core::Device::ReadAsVertices) {
        out |= vk::FormatFeatureFlagBits2::eVertexBuffer; // (a buffer read by a shader needs nothing: the shader takes the format apart itself)
    }
    if (uses & Core::Device::ReadAsPicture) {
        out |= vk::FormatFeatureFlagBits2::eTransferSrc | vk::FormatFeatureFlagBits2::eTransferDst | vk::FormatFeatureFlagBits2::eSampledImage;
    }
    if (uses & Core::Device::WrittenAsPicture) {
        out |= vk::FormatFeatureFlagBits2::eStorageImage | vk::FormatFeatureFlagBits2::eStorageReadWithoutFormat | vk::FormatFeatureFlagBits2::eStorageWriteWithoutFormat;
    }
    if (uses & Core::Device::DrawnTo) {
        out |= vk::FormatFeatureFlagBits2::eColorAttachment;
    }
    return out;
}

vk::Format SurfaceFormat(u32 data, u32 number) {
    return VulkanFormat(Core::Device::FormatOf(data, number));
}

vk::ImageViewType ViewType(Core::Device::DeclaredView view) {
    switch (view) {
    case Core::Device::DeclaredView::Layers: return vk::ImageViewType::e2DArray;
    case Core::Device::DeclaredView::Volume: return vk::ImageViewType::e3D;
    default: return vk::ImageViewType::e2D;
    }
}

static constexpr DepthFormatInfo CreateDepthFormatInfo(
    const Core::Device::DepthBits z_format, const Core::Device::StencilBits stencil_format,
    const vk::Format vk_format) {
    return {
        .z_format = z_format,
        .stencil_format = stencil_format,
        .vk_format = vk_format,
        .flags = vk::FormatFeatureFlagBits2::eDepthStencilAttachment,
    };
}

std::span<const DepthFormatInfo> DepthFormats() {
    using ZFormat = Core::Device::DepthBits;
    using StencilFormat = Core::Device::StencilBits;
    static constexpr std::array formats{
        // Invalid
        CreateDepthFormatInfo(ZFormat::Invalid, StencilFormat::Invalid, vk::Format::eUndefined),
        CreateDepthFormatInfo(ZFormat::Invalid, StencilFormat::Stencil8,
                              vk::Format::eD32SfloatS8Uint),
        // 16
        CreateDepthFormatInfo(ZFormat::Z16, StencilFormat::Invalid, vk::Format::eD16Unorm),
        CreateDepthFormatInfo(ZFormat::Z16, StencilFormat::Stencil8, vk::Format::eD16UnormS8Uint),
        // 32_Float
        CreateDepthFormatInfo(ZFormat::Z32Float, StencilFormat::Invalid, vk::Format::eD32Sfloat),
        CreateDepthFormatInfo(ZFormat::Z32Float, StencilFormat::Stencil8,
                              vk::Format::eD32SfloatS8Uint),
    };
    return formats;
}

vk::Format DepthFormat(Core::Device::DepthBits z_format, Core::Device::StencilBits stencil_format) {
    const auto& formats = DepthFormats();
    const auto format =
        std::find_if(formats.begin(), formats.end(), [&](const DepthFormatInfo& format_info) {
            return format_info.z_format == z_format && format_info.stencil_format == stencil_format;
        });
    ASSERT_MSG(format != formats.end(), "Unknown z_format={} and stencil_format={}",
               static_cast<u32>(z_format), static_cast<u32>(stencil_format));
    return format->vk_format;
}

vk::SampleCountFlagBits RawNumSamples(u32 num_samples) {
    switch (num_samples) {
    case 1:
        return vk::SampleCountFlagBits::e1;
    case 2:
        return vk::SampleCountFlagBits::e2;
    case 4:
        return vk::SampleCountFlagBits::e4;
    case 8:
        return vk::SampleCountFlagBits::e8;
    case 16:
        return vk::SampleCountFlagBits::e16;
    default:
        UNREACHABLE();
    }
}

vk::SampleCountFlagBits NumSamples(u32 num_samples, vk::SampleCountFlags supported_flags) {
    vk::SampleCountFlagBits flags = RawNumSamples(num_samples);
    // Half sample counts until supported, with a minimum of 1.
    while (!(supported_flags & flags) && num_samples > 1) {
        num_samples /= 2;
        flags = RawNumSamples(num_samples);
    }
    return flags;
}

} // namespace Core::Vk::Convert
