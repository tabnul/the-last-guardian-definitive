// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include "base/types.h"

/// The small block of values every translated shader gets beside its bindings. The translator lays it out; native_vkb_compute.cpp checks that both agree.
namespace Core::Device {

struct ShaderInputs {
    static constexpr u32 MostBuffers = 56;

    float x_offset{}, y_offset{}; ///< a draw: where the viewport's middle is; a dispatch: strength and radius of the leaves' ambient occlusion
    float x_scale{}, y_scale{}; ///< a dispatch of a program corrected for frame rates above 30: x is the frame's share of a 30 FPS frame
    std::array<u8, MostBuffers> buffer_offsets{}; ///< bytes between the start of a bound buffer and the data: a bound offset must be a multiple of the card's own step
    u32 motion{};                                 ///< which entry of the object motion table; zero: none
    u32 scene_size{};                             ///< width and height << 16 of a scene drawn smaller than the screen; zero: full size
    u32 row{};                                    ///< the draw's first entry in the table of per-draw data
};
static_assert(sizeof(ShaderInputs) <= 128); // what every Vulkan card has room for

} // namespace Core::Device
