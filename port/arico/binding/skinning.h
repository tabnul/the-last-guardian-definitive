// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: skinning. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// what the skinning shader gets of one mesh
struct SkinConstants {
    u32 first_vertex;
    u32 matrix_count;
    u32 first_matrix;
    u32 time_moves;
    float camera_position[4];
    u32 camera_flags[2];
    u32 zero[2];
    float inverse_texture_scale; ///< 1 / SkinTextureSettings.scale; the texture fields are left alone without settings
    u32 texture_word;
    u32 texture_zero;
    u32 other_texture_word;
    float last_row[4]; ///< SkinnedItem.last_row
    float matrix[0x10];
    float inverse_matrix[0x10];
    float texture_row[4];
    u32 texture_words[4];
    float other_texture_row[4];
    u32 texture_pairs[4]; ///< the two paired words of the settings, taken in turn
    u32 extra_word;
    u32 zero_at_end[3];
    float view_row[4]; ///< a row of the camera or of the view; not part of what is sent to the graphics processor
    float camera_row[4]; ///< SkinCamera.shader_row
    float projection[0x10];
};
static_assert(offsetof(SkinConstants, first_vertex) == 0x0);
static_assert(offsetof(SkinConstants, matrix_count) == 0x4);
static_assert(offsetof(SkinConstants, first_matrix) == 0x8);
static_assert(offsetof(SkinConstants, time_moves) == 0xc);
static_assert(offsetof(SkinConstants, camera_position) == 0x10);
static_assert(offsetof(SkinConstants, camera_flags) == 0x20);
static_assert(offsetof(SkinConstants, zero) == 0x28);
static_assert(offsetof(SkinConstants, inverse_texture_scale) == 0x30);
static_assert(offsetof(SkinConstants, texture_word) == 0x34);
static_assert(offsetof(SkinConstants, texture_zero) == 0x38);
static_assert(offsetof(SkinConstants, other_texture_word) == 0x3c);
static_assert(offsetof(SkinConstants, last_row) == 0x40);
static_assert(offsetof(SkinConstants, matrix) == 0x50);
static_assert(offsetof(SkinConstants, inverse_matrix) == 0x90);
static_assert(offsetof(SkinConstants, texture_row) == 0xd0);
static_assert(offsetof(SkinConstants, texture_words) == 0xe0);
static_assert(offsetof(SkinConstants, other_texture_row) == 0xf0);
static_assert(offsetof(SkinConstants, texture_pairs) == 0x100);
static_assert(offsetof(SkinConstants, extra_word) == 0x110);
static_assert(offsetof(SkinConstants, zero_at_end) == 0x114);
static_assert(offsetof(SkinConstants, view_row) == 0x120);
static_assert(offsetof(SkinConstants, camera_row) == 0x130);
static_assert(offsetof(SkinConstants, projection) == 0x140);
static_assert(sizeof(SkinConstants) == 0x180);

/// the first part of SkinConstants, which the constant buffer is filled from
inline constexpr u32 SkinConstantsSent = offsetof(SkinConstants, view_row);

/// vertices of skinned meshes, made by compute shaders
struct SkinSystem {
    u64 ring_buffers[4];
    u64 ring_views[4];
    s32 ring_index;
    u8 unused_044[0xc];
    SkinConstants constants;
    u64 constant_buffer;
    u8 unused_1d8[0x58];
    u64 matrix_constant_buffer;
    u8 unused_238[0x8];
    u8 extra_constants[0x100];
    u64 extra_constant_buffer;
    u8 unused_348[0x8];
    u32 index_start; ///< constants of the pass that makes the normals
    u32 index_start_high;
    u8 unused_358[0x8];
    u64 normal_constant_buffer;
    u8 unused_368[0x10];
    u64 normal_input_view;
    u64 normal_write_view;
};
static_assert(offsetof(SkinSystem, ring_buffers) == 0x0);
static_assert(offsetof(SkinSystem, ring_views) == 0x20);
static_assert(offsetof(SkinSystem, ring_index) == 0x40);
static_assert(offsetof(SkinSystem, constants) == 0x50);
static_assert(offsetof(SkinSystem, constant_buffer) == 0x1d0);
static_assert(offsetof(SkinSystem, matrix_constant_buffer) == 0x230);
static_assert(offsetof(SkinSystem, extra_constants) == 0x240);
static_assert(offsetof(SkinSystem, extra_constant_buffer) == 0x340);
static_assert(offsetof(SkinSystem, index_start) == 0x350);
static_assert(offsetof(SkinSystem, index_start_high) == 0x354);
static_assert(offsetof(SkinSystem, normal_constant_buffer) == 0x360);
static_assert(offsetof(SkinSystem, normal_input_view) == 0x378);
static_assert(offsetof(SkinSystem, normal_write_view) == 0x380);

/// one mesh to skin, in the list of the frame
struct SkinnedItem {
    u64 next;
    u64 source_mesh; ///< the MeshBuffer the vertices come from
    u64 target_mesh; ///< the MeshBuffer the skinned vertices go to
    u64 other_source_mesh;
    u64 other_target_mesh; ///< gets the normals
    u64 other_target_buffer; ///< a GpuBufferObject
    s32 first_vertex;
    s32 vertex_count;
    u32 first_index;
    u8 unused_03c[0x4];
    u64 source_buffer; ///< a GpuBufferObject
    u64 matrices;
    s32 matrix_count;
    u32 object_flags;
    u8 unused_058[0x18];
    float texture_row[4];
    u64 texture_words[2];
    float other_texture_row[4];
    u64 texture_settings; ///< 0 = none
    u8 unused_0a8[0x8];
    float matrix[0x10];
    float last_row[4];
    u32 extra_word;
    u8 unused_104[0x4];
    u64 extra_constants;
    u32 extra_constant_count; ///< of four bytes
    u8 unused_114[0x4];
    u64 other_source_buffer; ///< a GpuBufferObject
};
static_assert(offsetof(SkinnedItem, next) == 0x0);
static_assert(offsetof(SkinnedItem, source_mesh) == 0x8);
static_assert(offsetof(SkinnedItem, target_mesh) == 0x10);
static_assert(offsetof(SkinnedItem, other_source_mesh) == 0x18);
static_assert(offsetof(SkinnedItem, other_target_mesh) == 0x20);
static_assert(offsetof(SkinnedItem, other_target_buffer) == 0x28);
static_assert(offsetof(SkinnedItem, first_vertex) == 0x30);
static_assert(offsetof(SkinnedItem, vertex_count) == 0x34);
static_assert(offsetof(SkinnedItem, first_index) == 0x38);
static_assert(offsetof(SkinnedItem, source_buffer) == 0x40);
static_assert(offsetof(SkinnedItem, matrices) == 0x48);
static_assert(offsetof(SkinnedItem, matrix_count) == 0x50);
static_assert(offsetof(SkinnedItem, object_flags) == 0x54);
static_assert(offsetof(SkinnedItem, texture_row) == 0x70);
static_assert(offsetof(SkinnedItem, texture_words) == 0x80);
static_assert(offsetof(SkinnedItem, other_texture_row) == 0x90);
static_assert(offsetof(SkinnedItem, texture_settings) == 0xa0);
static_assert(offsetof(SkinnedItem, matrix) == 0xb0);
static_assert(offsetof(SkinnedItem, last_row) == 0xf0);
static_assert(offsetof(SkinnedItem, extra_word) == 0x100);
static_assert(offsetof(SkinnedItem, extra_constants) == 0x108);
static_assert(offsetof(SkinnedItem, extra_constant_count) == 0x110);
static_assert(offsetof(SkinnedItem, other_source_buffer) == 0x118);

struct SkinTextureSettings {
    u8 unused_000[0x30];
    float scale; ///< the shader gets one divided by it
    u32 words[2];
    u8 unused_03c[0x4];
    u64 paired_words;
    u32 last_word;
    u8 unused_04c[0x4];
    u64 texture;
    u64 other_paired_words;
};
static_assert(offsetof(SkinTextureSettings, scale) == 0x30);
static_assert(offsetof(SkinTextureSettings, words) == 0x34);
static_assert(offsetof(SkinTextureSettings, paired_words) == 0x40);
static_assert(offsetof(SkinTextureSettings, last_word) == 0x48);
static_assert(offsetof(SkinTextureSettings, texture) == 0x50);
static_assert(offsetof(SkinTextureSettings, other_paired_words) == 0x58);

/// The camera settings the skinning reads.
struct SkinCamera {
    u8 unused_000[0x24];
    u32 normals_wanted;
    u8 unused_028[0x8];
    float shader_row[4];
    u64 camera_flags;
};
static_assert(offsetof(SkinCamera, normals_wanted) == 0x24);
static_assert(offsetof(SkinCamera, shader_row) == 0x30);
static_assert(offsetof(SkinCamera, camera_flags) == 0x40);
static_assert(sizeof(SkinCamera) == 0x48);

} // namespace Core::Binding
