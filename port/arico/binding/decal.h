// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: decal. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// the object behind a DeferredDecal
struct DecalMaterial {
    u8 unused_000[0x38];
    u64 textures; ///< 0 = not drawn
    u8 unused_040[0x58];
    u8 colour_blue;
    u8 colour_green;
    u8 colour_red;
    u8 colour_alpha;
    float colour_strength;
    u32 looks[5];
    u8 unused_0b4[0x20];
    u32 shader_flags; ///< bit 0 picks the pixel shader
    u8 unused_0d8[0x80];
    u32 blend_mode;
    u8 unused_15c[0x10];
    u32 material_id;
};
static_assert(offsetof(DecalMaterial, textures) == 0x38);
static_assert(offsetof(DecalMaterial, colour_blue) == 0x98);
static_assert(offsetof(DecalMaterial, colour_green) == 0x99);
static_assert(offsetof(DecalMaterial, colour_red) == 0x9a);
static_assert(offsetof(DecalMaterial, colour_alpha) == 0x9b);
static_assert(offsetof(DecalMaterial, colour_strength) == 0x9c);
static_assert(offsetof(DecalMaterial, looks) == 0xa0);
static_assert(offsetof(DecalMaterial, shader_flags) == 0xd4);
static_assert(offsetof(DecalMaterial, blend_mode) == 0x158);
static_assert(offsetof(DecalMaterial, material_id) == 0x16c);

/// starts with the fields of SceneNode
struct DecalGroup {
    u8 unused_000[0x238];
    GameArray decals; ///< addresses of Decal
};
static_assert(offsetof(DecalGroup, decals) == 0x238);

struct Decal {
    u8 unused_000[0x28];
    u64 material; ///< address of its DecalMaterial
    u32 own_values; ///< which values are its own; the others come from the material
    float position[3];
    float rotation[3];
    float scale[3];
    float fade_angle; ///< degrees
    u8 unused_05c[0x4];
    u32 looks[5];
    u8 unused_074[0xc];
    float colour[4];
};
static_assert(offsetof(Decal, material) == 0x28);
static_assert(offsetof(Decal, own_values) == 0x30);
static_assert(offsetof(Decal, position) == 0x34);
static_assert(offsetof(Decal, rotation) == 0x40);
static_assert(offsetof(Decal, scale) == 0x4c);
static_assert(offsetof(Decal, fade_angle) == 0x58);
static_assert(offsetof(Decal, looks) == 0x60);
static_assert(offsetof(Decal, colour) == 0x80);

/// what the shaders read of one decal
struct DecalValues {
    u32 material_id;
    u8 unused_004[0xc];
    float fade_cosine;
    u32 looks[5];
    u64 spare_words;
    float colour[4];
    float world_matrix[0x10];
    float inverse_world_view_projection[0x10];
    float world_view_projection[0x10];
    float side_axis[4];
    float projection_axis[4]; ///< minus the third row of the world matrix
    float up_axis[4];
    float zero_row[4];
};
static_assert(offsetof(DecalValues, material_id) == 0x0);
static_assert(offsetof(DecalValues, fade_cosine) == 0x10);
static_assert(offsetof(DecalValues, looks) == 0x14);
static_assert(offsetof(DecalValues, spare_words) == 0x28);
static_assert(offsetof(DecalValues, colour) == 0x30);
static_assert(offsetof(DecalValues, world_matrix) == 0x40);
static_assert(offsetof(DecalValues, inverse_world_view_projection) == 0x80);
static_assert(offsetof(DecalValues, world_view_projection) == 0xc0);
static_assert(offsetof(DecalValues, side_axis) == 0x100);
static_assert(offsetof(DecalValues, projection_axis) == 0x110);
static_assert(offsetof(DecalValues, up_axis) == 0x120);
static_assert(offsetof(DecalValues, zero_row) == 0x130);
static_assert(sizeof(DecalValues) == 0x140);

} // namespace Core::Binding
