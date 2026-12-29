// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "arico/device/native_primitive.h"
#include "base/types.h"

/// The fixed-function state of the next draw as the game's own objects describe it: blend, rasterizer and depth-stencil object, topology and viewport.
/// Plain values, in the game's own numbering (the one of Direct3D 11); the `vk` folder turns them into Vulkan's (vk_state_objects.cpp).
namespace Core::NativeDraw {

/// What the state depends on: two draws with the same key have the same state.
using DrawStateKey = std::array<u64, 24>;

struct DrawState {
    struct Target {
        bool blended{};
        u32 source{}, destination{}, operation{};                   ///< how the colour is mixed (factors 0 .. 18, operations 0 .. 4)
        u32 source_alpha{}, destination_alpha{}, operation_alpha{}; ///< the same for alpha
        u8 write_mask{};                                            ///< bits R, G, B, A
        bool alpha_exported{};                                      ///< the pixel shader writes alpha for this target
    };
    struct Face {
        u32 fail{}, depth_fail{}, pass{}; ///< stencil operations 0 .. 7
        u32 function{};                   ///< comparison 1 (never) .. 8 (always), 0 when it was never filled in
    };
    std::array<Target, 8> targets{};
    std::array<float, 4> blend_factors{};

    bool wireframe{};
    bool cull_front{}, cull_back{};
    bool front_counter_clockwise{};
    bool depth_clip{};
    NativePrimitive::Kind primitive{};

    bool depth_test{}, depth_write{};
    u32 depth_function{}; ///< as Face::function
    bool stencil_test{};
    Face front{}, back{};
    u32 stencil_reference{}, stencil_read_mask{}, stencil_write_mask{};
    bool depth_target{}, stencil_target{}; ///< the bound depth view has this part

    std::array<float, 6> viewport{}; ///< x, y, width, height, nearest and farthest depth
};

/// The key of the state `ctx` is about to draw with; false when one of the objects is missing.
[[nodiscard]] bool DrawStateKeyOf(u64 ctx, DrawStateKey& key);
/// Reads that state; false when an object holds a value we do not know.
[[nodiscard]] bool ReadDrawState(u64 ctx, DrawState& state);

/// The pixel shader that writes the finished HDR picture, 0 before the game has made it. The game makes it once at its start, so the object tells the pass.
[[nodiscard]] u64 HdrOutputShader();

} // namespace Core::NativeDraw
