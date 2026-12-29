// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include "base/channels.h"
#include "base/types.h"

/// The targets the game has bound for a draw, described in the terms the shaders' output conversion needs. Read from the game's own view objects (format number and sample count).
namespace Core::Device {

/// (the numbers are part of the kept pipeline list: do not change them)
enum class DepthBits : u32 { Invalid = 0, Z16 = 1, Z32Float = 3 };
enum class StencilBits : u32 { Invalid = 0, Stencil8 = 1 };

struct ColorTargetFormat {
    u32 data{};   ///< the console's number for the format
    u32 number{}; ///< the console's number for the kind of number
    Base::NumberConversion conversion{};
    Base::CompMapping swizzle{};
    bool blend_bypass{};
    u32 samples{1};
};

struct DepthTargetFormat {
    DepthBits z{DepthBits::Invalid};
    StencilBits stencil{StencilBits::Invalid};
    u32 samples{1};
};

struct BoundTargets {
    std::array<u64, 8> color{}; ///< the views' objects, zero for an empty slot
    u64 depth{};
};

[[nodiscard]] BoundTargets ReadBoundTargets(u64 context);
/// False: nothing usable is bound (no view, or a view whose format says nothing)
[[nodiscard]] bool ReadColorTarget(u64 view, ColorTargetFormat& out);
[[nodiscard]] DepthTargetFormat ReadDepthTarget(u64 view);

/// What of a bound target can change the pipeline: two numbers, the same for two views of the same format and sample count. False: no target.
[[nodiscard]] bool TargetKey(u64 view, bool depth, u64& a, u64& b);

/// How many descriptions came from the format number, and how many formats were not in the table (those are read from the words the game keeps in the view)
[[nodiscard]] std::array<u64, 2> TargetFormatCounts() noexcept;

} // namespace Core::Device
