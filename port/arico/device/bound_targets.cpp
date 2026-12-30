// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/bound_targets.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <optional>

#include "arico/binding/game_image.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_view.h"
#include "arico/formats/pixel_format.h"
#include "base/guest_memory.h"

namespace Core::Device {

namespace {

using Binding::ColorTargetView;
using Binding::DepthTargetView;
using Binding::GraphicsContext;
using Binding::GraphicsTexture;
using Binding::GraphicsView;
using NativeDraw::Rd;

/// The order a colour target keeps its channels in (the console's numbers)
enum class SwapMode : u32 { Standard = 0, Alternate = 1, StandardReverse = 2, AlternateReverse = 3 };

std::atomic<u64> c_from_table{0}, c_from_words{0};

/// A DXGI render target format in colour buffer terms: format, number type, component swap (heaviest save; the other rows follow the same rules)
struct CbFormat {
    u32 format{}, number_type{};
    SwapMode swap{};
};
std::optional<CbFormat> CbFormatOf(u32 dxgi) {
    using Swap = SwapMode;
    constexpr u32 Unorm = 0, Snorm = 1, Uint = 4, Sint = 5, Srgb = 6, Float = 7;
    switch (dxgi) {
    case 2: return CbFormat{14, Float};                 // R32G32B32A32_FLOAT
    case 1: case 3: return CbFormat{14, Uint};          // R32G32B32A32_TYPELESS / _UINT
    case 4: return CbFormat{14, Sint};
    case 9: case 10: return CbFormat{12, Float};        // R16G16B16A16_TYPELESS / _FLOAT (seen)
    case 11: return CbFormat{12, Unorm};
    case 12: return CbFormat{12, Uint};
    case 13: return CbFormat{12, Snorm};
    case 14: return CbFormat{12, Sint};
    case 16: return CbFormat{11, Float};                // R32G32_FLOAT
    case 15: case 17: return CbFormat{11, Uint};
    case 18: return CbFormat{11, Sint};
    case 23: case 24: return CbFormat{9, Unorm};        // R10G10B10A2_TYPELESS / _UNORM (seen)
    case 25: return CbFormat{9, Uint};
    case 26: return CbFormat{6, Float};                 // R11G11B10_FLOAT (seen)
    case 27: case 28: return CbFormat{10, Unorm};       // R8G8B8A8_TYPELESS / _UNORM (seen)
    case 29: return CbFormat{10, Srgb};                 // R8G8B8A8_UNORM_SRGB (seen)
    case 30: return CbFormat{10, Uint};
    case 31: return CbFormat{10, Snorm};
    case 32: return CbFormat{10, Sint};
    case 33: case 34: return CbFormat{5, Float};        // R16G16_TYPELESS / _FLOAT (seen)
    case 35: return CbFormat{5, Unorm};
    case 36: return CbFormat{5, Uint};
    case 37: return CbFormat{5, Snorm};
    case 38: return CbFormat{5, Sint};
    case 41: return CbFormat{4, Float};                 // R32_FLOAT
    case 39: case 42: return CbFormat{4, Uint};
    case 43: return CbFormat{4, Sint};
    case 48: case 49: return CbFormat{3, Unorm};        // R8G8_TYPELESS / _UNORM
    case 50: return CbFormat{3, Uint};
    case 51: return CbFormat{3, Snorm};
    case 52: return CbFormat{3, Sint};
    case 53: case 54: return CbFormat{2, Float};        // R16_TYPELESS / _FLOAT
    case 56: return CbFormat{2, Unorm};
    case 57: return CbFormat{2, Uint};
    case 58: return CbFormat{2, Snorm};
    case 59: return CbFormat{2, Sint};
    case 60: case 61: return CbFormat{1, Unorm};        // R8_TYPELESS / _UNORM (seen)
    case 62: return CbFormat{1, Uint};
    case 63: return CbFormat{1, Snorm};
    case 64: return CbFormat{1, Sint};
    case 87: case 88: case 90: return CbFormat{10, Unorm, Swap::Alternate}; // B8G8R8A8 / B8G8R8X8 / _TYPELESS (seen)
    case 91: return CbFormat{10, Srgb, Swap::Alternate};
    // the engine's HDR display buffer (its swap chain textures with HDR on): the view's own register words give format 9 (10:10:10:2), unorm, alternate swap
    // (2026-12-04, garden with TLG_VKB_HDR_TEST=1): the console's A2R10G10B10 display layout (video out 0x88740000)
    case 101: return CbFormat{9, Unorm, Swap::Alternate};
    default: return std::nullopt;
    }
}

u32 SamplesOf(u64 view) {
    const u64 texture = Rd<u64>(view, offsetof(GraphicsView, texture));
    return std::max(texture != 0 && IsHeapPointer(texture) ? Rd<u32>(texture, offsetof(GraphicsTexture, more_description[3])) : 1u, 1u);
}

Ps4Layout::CompMapping SwizzleOf(Ps4Layout::DataFormat format, SwapMode swap) {
    using Ps4Layout::CompMapping;
    using Ps4Layout::CompSwizzle;
    // clang-format off
    static constexpr std::array<std::array<CompMapping, 4>, 4> mrt_swizzles{{
        // Standard
        std::array<CompMapping, 4>{{
            {.r = CompSwizzle::Red, .g = CompSwizzle::Zero, .b = CompSwizzle::Zero, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Red, .g = CompSwizzle::Green, .b = CompSwizzle::Zero, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Red, .g = CompSwizzle::Green, .b = CompSwizzle::Blue, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Red, .g = CompSwizzle::Green, .b = CompSwizzle::Blue, .a = CompSwizzle::Alpha},
        }},
        // Alternate
        std::array<CompMapping, 4>{{
            {.r = CompSwizzle::Green, .g = CompSwizzle::Zero, .b = CompSwizzle::Zero, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Red, .g = CompSwizzle::Alpha, .b = CompSwizzle::Zero, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Red, .g = CompSwizzle::Green, .b = CompSwizzle::Alpha, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Blue, .g = CompSwizzle::Green, .b = CompSwizzle::Red, .a = CompSwizzle::Alpha},
        }},
        // StandardReverse
        std::array<CompMapping, 4>{{
            {.r = CompSwizzle::Blue, .g = CompSwizzle::Zero, .b = CompSwizzle::Zero, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Green, .g = CompSwizzle::Red, .b = CompSwizzle::Zero, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Blue, .g = CompSwizzle::Green, .b = CompSwizzle::Red, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Alpha, .g = CompSwizzle::Blue, .b = CompSwizzle::Green, .a = CompSwizzle::Red},
        }},
        // AlternateReverse
        std::array<CompMapping, 4>{{
            {.r = CompSwizzle::Alpha, .g = CompSwizzle::Zero, .b = CompSwizzle::Zero, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Alpha, .g = CompSwizzle::Red, .b = CompSwizzle::Zero, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Alpha, .g = CompSwizzle::Green, .b = CompSwizzle::Red, .a = CompSwizzle::Zero},
            {.r = CompSwizzle::Alpha, .g = CompSwizzle::Red, .b = CompSwizzle::Green, .a = CompSwizzle::Blue},
        }},
    }};
    // clang-format on
    const auto swap_idx = static_cast<u32>(swap);
    const auto components_idx = Ps4Layout::NumComponents(format) - 1;
    const auto mrt_swizzle = mrt_swizzles[swap_idx][components_idx];
    return Ps4Layout::RemapSwizzle(format, mrt_swizzle);
}

ColorTargetFormat Describe(const CbFormat& f, bool blend_bypass, u32 samples) {
    const auto format = Ps4Layout::DataFormat(f.format);
    // there is a small difference between the number types of a shader's view and of a target
    auto number = Ps4Layout::NumberFormat(f.number_type);
    number = number == Ps4Layout::NumberFormat::SnormNz ? Ps4Layout::NumberFormat::Srgb : number;
    return {.data = u32(Ps4Layout::RemapDataFormat(format)),
            .number = u32(Ps4Layout::RemapNumberFormat(number, format)),
            .conversion = Ps4Layout::MapNumberConversion(number, format),
            .swizzle = SwizzleOf(format, f.swap),
            .blend_bypass = blend_bypass,
            .samples = samples};
}

} // namespace

BoundTargets ReadBoundTargets(u64 context) {
    BoundTargets targets;
    const u32 count = Rd<u32>(context, offsetof(GraphicsContext, target_count));
    for (u32 slot = 0; slot < 7; ++slot) {
        targets.color[slot] = slot < count ? Rd<u64>(context, offsetof(GraphicsContext, target_views) + slot * 8) : 0;
    }
    targets.color[7] = Rd<u64>(context, offsetof(GraphicsContext, last_target_view));
    targets.depth = Rd<u64>(context, offsetof(GraphicsContext, depth_view));
    return targets;
}

bool ReadColorTarget(u64 view, ColorTargetFormat& out) {
    out = {};
    if (view == 0) {
        return false;
    }
    if (const auto f = CbFormatOf(Rd<u32>(view, offsetof(GraphicsView, format)))) {
        out = Describe(*f, false, u32{1} << (std::bit_width(SamplesOf(view)) - 1));
        c_from_table.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    c_from_words.fetch_add(1, std::memory_order_relaxed);
    const u32 info = Rd<u32>(view, offsetof(ColorTargetView, register_block[4]));
    const u32 format = (info >> 2) & 31;
    if (Rd<u32>(view, offsetof(ColorTargetView, register_block[0])) == 0 || format == 0) {
        return false;
    }
    out = Describe({.format = format, .number_type = (info >> 8) & 7, .swap = static_cast<SwapMode>((info >> 11) & 3)}, ((info >> 16) & 1) != 0,
                   u32{1} << ((Rd<u32>(view, offsetof(ColorTargetView, register_block[5])) >> 15) & 3));
    return true;
}

DepthTargetFormat ReadDepthTarget(u64 view) {
    DepthTargetFormat d;
    if (view == 0) {
        return d;
    }
    switch (Rd<u32>(view, offsetof(GraphicsView, format))) {
    case 39: case 40: case 41: d.z = DepthBits::Z32Float; break; // D32_FLOAT (seen) and its typeless forms
    case 19: case 20: case 21: case 22: case 44: case 45: case 46: case 47:
        d.z = DepthBits::Z32Float, d.stencil = StencilBits::Stencil8; // D32S8 / D24S8 (seen; kept as 32 bit float)
        break;
    case 53: case 55: case 56: d.z = DepthBits::Z16; break; // D16_UNORM
    default: {
        c_from_words.fetch_add(1, std::memory_order_relaxed);
        const auto word = [view](u32 i) { return Rd<u32>(view, offsetof(DepthTargetView, register_block) + i * 4); };
        d.z = word(2) != 0 ? static_cast<DepthBits>(word(0) & 3) : DepthBits::Invalid;
        d.stencil = word(3) != 0 ? static_cast<StencilBits>(word(1) & 1) : StencilBits::Invalid;
        d.samples = 1u << ((word(0) >> 2) & 3);
        return d;
    }
    }
    d.samples = SamplesOf(view);
    c_from_table.fetch_add(1, std::memory_order_relaxed);
    return d;
}

bool TargetKey(u64 view, bool depth, u64& a, u64& b) {
    if (view == 0) {
        return false;
    }
    // remembered per thread by the view and its number (never used again)
    struct Entry {
        u64 view{}, id{~0ull}, a{}, b{};
        bool mapped{};
    };
    thread_local std::array<Entry, 256> memo{};
    const u64 id = Rd<u64>(view, offsetof(GraphicsView, id));
    Entry& e = memo[((view >> 4) ^ (view >> 12) ^ id) & 255];
    if (e.view != view || e.id != id) {
        const u32 format = Rd<u32>(view, offsetof(GraphicsView, format));
        e = {view, id, 0x100000000ull | format, SamplesOf(view), depth || CbFormatOf(format).has_value()};
    }
    if (e.mapped) {
        a = e.a, b = e.b;
        return true;
    }
    a = Rd<u32>(view, offsetof(ColorTargetView, register_block[4]));
    b = Rd<u32>(view, offsetof(ColorTargetView, register_block[5]));
    return Rd<u32>(view, offsetof(ColorTargetView, register_block[0])) != 0;
}

std::array<u64, 2> TargetFormatCounts() noexcept {
    return {c_from_table.load(std::memory_order_relaxed), c_from_words.load(std::memory_order_relaxed)};
}

} // namespace Core::Device
