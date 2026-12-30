// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>

#include "base/types.h"

/// How the game's sampler numbers read, without anything of the graphics card. The samplers themselves are made in vk/vk_samplers.cpp.
namespace Core::Tracker {

enum class Filter : u8 { Point, Linear, Anisotropic };
struct SamplerFilter {
    Filter magnify{}, minify{};
    bool mip_linear{}; ///< it blends two mips; every filter reads more than the first
    [[nodiscard]] bool MinLinear() const { return minify != Filter::Point; }
};
/// Nine filters, and the same nine again for a comparison
[[nodiscard]] constexpr SamplerFilter FilterOf(u32 number) {
    using enum Filter;
    constexpr SamplerFilter filters[9] = {
        {Point, Point, false},   {Point, Point, true},   {Linear, Point, false},  {Linear, Point, true},           {Point, Linear, false},
        {Point, Linear, true},   {Linear, Linear, false}, {Linear, Linear, true}, {Anisotropic, Anisotropic, true}};
    return filters[number % 9];
}

/// The console rounds the highest anisotropy up to a power of two
[[nodiscard]] constexpr u32 AnisotropyLevel(u32 wanted) {
    return wanted <= 1 ? 1 : wanted == 2 ? 2 : wanted <= 4 ? 4 : wanted <= 8 ? 8 : 16;
}

/// One number per sampler of ours: the game's id with what a use adds to it
[[nodiscard]] constexpr u64 SamplerKey(u64 id, bool compare, s32 bias_quarters, u32 anisotropy) {
    return ((id * 2 + (compare ? 1 : 0)) << 11) | (static_cast<u64>(std::clamp(bias_quarters, -32, 31) + 32) << 5) | std::min(anisotropy, 31u);
}

} // namespace Core::Tracker
