// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: scene materials. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// an object that skins with one or more palettes
struct SkinOwner {
    u8 unused_000[0x28];
    u64 source; ///< the SkinSource, 0 = none
    u8 unused_030[0x4];
    u32 bone_count;
    u8 unused_038[0x10];
    GameArray palettes; ///< of SkinPalette
};
static_assert(offsetof(SkinOwner, source) == 0x28);
static_assert(offsetof(SkinOwner, bone_count) == 0x34);
static_assert(offsetof(SkinOwner, palettes) == 0x48);

struct SkinSource {
    u8 unused_000[0x24];
    u8 flags; ///< bit 0 = active
};
static_assert(offsetof(SkinSource, flags) == 0x24);

struct SkinPalette {
    u8 unused_000[0x28];
    GameArray bone_indices; ///< 32 bits each
    u8 unused_040[0x15c];
    u32 bone_count;
};
static_assert(offsetof(SkinPalette, bone_indices) == 0x28);
static_assert(offsetof(SkinPalette, bone_count) == 0x19c);

/// a material of the "animated" pass
struct AnimatedMaterial {
    u8 unused_000[0x38];
    float uv_offset[2];
    float scroll_speeds[2];
    u8 unused_048[0x18];
    u32 flags; ///< bit 3 = scrolls in real time
};
static_assert(offsetof(AnimatedMaterial, uv_offset) == 0x38);
static_assert(offsetof(AnimatedMaterial, scroll_speeds) == 0x40);
static_assert(offsetof(AnimatedMaterial, flags) == 0x60);

/// a material of the "update" pass
struct ScrollingMaterial {
    u8 unused_000[0x38];
    u64 light_buffer; ///< its RenderObject (material.h), 0 = none yet
    u8 unused_040[0x94];
    u32 flags; ///< bit 12 = scrolls in real time
    u8 unused_0d8[0x18];
    float first_uv[4]; ///< the last two are its offset
    float second_uv[4]; ///< the last two are its offset
    float shader_first_uv[4]; ///< first_uv as the shader gets it, snapped to grid_sizes
    float shader_second_uv[4];
    float scroll_speeds[4]; ///< two for each UV set
    float grid_sizes[4]; ///< two for each UV set
    u8 unused_150[0x90];
    u32 light_buffer_lock;
    u32 has_light_buffer;
};
static_assert(offsetof(ScrollingMaterial, light_buffer) == 0x38);
static_assert(offsetof(ScrollingMaterial, flags) == 0xd4);
static_assert(offsetof(ScrollingMaterial, first_uv) == 0xf0);
static_assert(offsetof(ScrollingMaterial, second_uv) == 0x100);
static_assert(offsetof(ScrollingMaterial, shader_first_uv) == 0x110);
static_assert(offsetof(ScrollingMaterial, shader_second_uv) == 0x120);
static_assert(offsetof(ScrollingMaterial, scroll_speeds) == 0x130);
static_assert(offsetof(ScrollingMaterial, grid_sizes) == 0x140);
static_assert(offsetof(ScrollingMaterial, light_buffer_lock) == 0x1e0);
static_assert(offsetof(ScrollingMaterial, has_light_buffer) == 0x1e4);

} // namespace Core::Binding
