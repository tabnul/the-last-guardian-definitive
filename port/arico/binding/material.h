// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: material. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// what a part is drawn with
struct Material {
    u8 unused_000[0x18];
    u64 kind;
    u32 changed; ///< not 0: the game's refresh has work to do on it
    u32 key_words[2]; ///< only read to see whether the material changed, like the two of VariantKeyObject
    u8 unused_02c[0xc];
    u64 render_object; ///< address of its RenderObject; 0 until first use
    u64 second_part; ///< address of a MaterialSecondPart, or 0
    u64 variant_key_object; ///< the search for a shader variant reads it too
    u8 unused_050[0x48];
    u32 colour; ///< four bytes
    float colour_scale;
    u8 unused_0a0[0x30];
    u32 key_word_0d0; ///< only read to see whether the material changed
    /// as one 32-bit number: 0x200 not drawn, 0x800 not drawn in shadow views; byte 0 chooses the raster state, byte 1 bit 0:
    /// drawn in the early copy
    u8 material_flags[4];
    u8 unused_0d8[0x80];
    s32 blend_kind;
    u32 material_kind; ///< 1 to 4
    u32 sort_key;
    u32 key_word_164; ///< only read to see whether the material changed
    u32 refreshed; ///< 0 until the game's first refresh of it
    u32 list_index; ///< place in the game's list of materials, ~0 = not in it yet
    u32 texture_stages; ///< bit 0: pixel shader, bit 1: vertex shader
    u8 unused_174[0x4];
    u64 matrix_rows; ///< address of rows of 0x10 bytes
    u32 matrix_row_count;
    u8 unused_184[0xc];
    u64 stage_textures; ///< address of the list
    u32 stage_texture_count;
    u8 unused_19c[0x8];
    s32 stage_texture_lock;
    u8 unused_1a8[0x14];
    u32 shader_handle;
    u8 unused_1c0[0x20];
    u32 reader_lock;
    u32 render_object_made;
};
static_assert(offsetof(Material, kind) == 0x18);
static_assert(offsetof(Material, key_words) == 0x24);
static_assert(offsetof(Material, changed) == 0x20);
static_assert(offsetof(Material, refreshed) == 0x168);
static_assert(offsetof(Material, list_index) == 0x16c);
static_assert(offsetof(Material, render_object) == 0x38);
static_assert(offsetof(Material, variant_key_object) == 0x48);
static_assert(offsetof(Material, colour) == 0x98);
static_assert(offsetof(Material, colour_scale) == 0x9c);
static_assert(offsetof(Material, key_word_0d0) == 0xd0);
static_assert(offsetof(Material, material_flags) == 0xd4);
static_assert(offsetof(Material, blend_kind) == 0x158);
static_assert(offsetof(Material, material_kind) == 0x15c);
static_assert(offsetof(Material, sort_key) == 0x160);
static_assert(offsetof(Material, key_word_164) == 0x164);
static_assert(offsetof(Material, texture_stages) == 0x170);
static_assert(offsetof(Material, matrix_rows) == 0x178);
static_assert(offsetof(Material, matrix_row_count) == 0x180);
static_assert(offsetof(Material, stage_textures) == 0x190);
static_assert(offsetof(Material, stage_texture_count) == 0x198);
static_assert(offsetof(Material, stage_texture_lock) == 0x1a4);
static_assert(offsetof(Material, shader_handle) == 0x1bc);
static_assert(offsetof(Material, reader_lock) == 0x1e0);
static_assert(offsetof(Material, render_object_made) == 0x1e4);

struct ConstantSlot {
    u8 unused_000[0xb0];
};
static_assert(sizeof(ConstantSlot) == 0xb0);

/// the constants and textures of a material
struct RenderObject {
    u8 unused_000[0x20];
    u8 first_block[0xa0];
    ConstantSlot slots[3]; ///< indexed by slot_index
    ConstantSlot second_slots[2];
    u8 unused_430[0x10];
    u32 slot_index; ///< which of the slots is in use
    u32 has_second_slots;
    u32 not_ready;
    u8 unused_44c[0x4];
    u64 pixel_views[9];
    u64 second_pixel_views[9];
    u64 more_pixel_views; ///< address of the list
    u32 more_pixel_view_count;
    u8 unused_4ec[0x4];
    u64 vertex_views; ///< address of the list
    u32 vertex_view_count;
    u8 unused_4fc[0x4];
};
static_assert(offsetof(RenderObject, first_block) == 0x20);
static_assert(offsetof(RenderObject, slots) == 0xc0);
static_assert(offsetof(RenderObject, second_slots) == 0x2d0);
static_assert(offsetof(RenderObject, slot_index) == 0x440);
static_assert(offsetof(RenderObject, has_second_slots) == 0x444);
static_assert(offsetof(RenderObject, not_ready) == 0x448);
static_assert(offsetof(RenderObject, pixel_views) == 0x450);
static_assert(offsetof(RenderObject, second_pixel_views) == 0x498);
static_assert(offsetof(RenderObject, more_pixel_views) == 0x4e0);
static_assert(offsetof(RenderObject, more_pixel_view_count) == 0x4e8);
static_assert(offsetof(RenderObject, vertex_views) == 0x4f0);
static_assert(offsetof(RenderObject, vertex_view_count) == 0x4f8);
static_assert(sizeof(RenderObject) == 0x500);

/// where the fur layers are, worked out for each layer
struct FurState {
    u8 unused_000[0x8];
    float position_x;
    u8 unused_00c[0xc];
    float position_y;
    u8 unused_01c[0xc];
    float position_z;
    u8 unused_02c[0x54];
    float matrix[0x10];
    u8 unused_0c0[0x11c];
    u32 shape_word;
    u8 unused_1e0[0x4];
    u32 second_layer_word;
    u32 first_layer_word;
    float wave_length;
    float wave_scale;
    float strength; ///< 0: a fixed value is used
    u8 unused_1f8[0x8];
    float row[4];
};
static_assert(offsetof(FurState, position_x) == 0x8);
static_assert(offsetof(FurState, position_y) == 0x18);
static_assert(offsetof(FurState, position_z) == 0x28);
static_assert(offsetof(FurState, matrix) == 0x80);
static_assert(offsetof(FurState, shape_word) == 0x1dc);
static_assert(offsetof(FurState, second_layer_word) == 0x1e4);
static_assert(offsetof(FurState, first_layer_word) == 0x1e8);
static_assert(offsetof(FurState, wave_length) == 0x1ec);
static_assert(offsetof(FurState, wave_scale) == 0x1f0);
static_assert(offsetof(FurState, strength) == 0x1f4);
static_assert(offsetof(FurState, row) == 0x200);

/// one of the six blocks a new RenderObject starts with, from RenderObject::first_block on
struct RenderObjectBlock {
    u8 values[0xa0];
    u64 buffer;
    u8 unused_0a8[0x8];
};
static_assert(offsetof(RenderObjectBlock, values) == 0x0);
static_assert(offsetof(RenderObjectBlock, buffer) == 0xa0);
static_assert(sizeof(RenderObjectBlock) == 0xb0);

/// What a material with a second set of light constants has beside itself.
struct MaterialSecondPart {
    u8 unused_000[0x20];
    u32 changed; ///< like Material::changed, looked at with it
    u8 unused_024[0x34];
    u64 in_use; ///< not 0: the second constants are written too; it is the address of one more record with a `changed`
};
static_assert(offsetof(MaterialSecondPart, changed) == 0x20);
static_assert(offsetof(MaterialSecondPart, in_use) == 0x58);
static_assert(offsetof(Material, second_part) == 0x40);

/// The object behind a material that the search for a shader variant reads too.
struct VariantKeyObject {
    u8 unused_000[0x24];
    u32 first_key;
    u32 second_key;
};
static_assert(offsetof(VariantKeyObject, first_key) == 0x24);
static_assert(offsetof(VariantKeyObject, second_key) == 0x28);
static_assert(sizeof(VariantKeyObject) == 0x2c);

} // namespace Core::Binding
