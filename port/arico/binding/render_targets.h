// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: render targets. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/volume_list.h"

namespace Core::Binding {

/// the light lists of the screen tiles
struct TileBuffers {
    u32 tiles_x;
    u32 tiles_y;
    u32 grid_width;
    u32 grid_cells;
    u64 light_index_buffer;
    u64 light_index_view;
    u64 light_index_write_view;
    u64 list_buffers[2];
    u64 list_views[2];
    u64 list_write_views[2];
    u32 dispatch_groups; ///< tiles_x / 64, rounded up
    u8 unused_05c[0x4];
    u64 tile_word_buffer; ///< one word per tile
    u64 tile_word_view;
    u64 tile_word_write_view;
    u64 counter_buffer; ///< the sizes of the lighting's dispatches
    u64 counter_write_view;
    u64 grid_buffer;
    u64 grid_view;
    u64 grid_write_view;
    float projection[0x10]; ///< the constants of the culling start here
    Float4 other_projection_columns[3];
    float near_plane;
    u8 unused_114[0x4];
    u32 depth_words[2];
    u32 tiles[2];
    u32 grid[2];
    u64 screen_size_words[2];
    u32 view_words[2];
    u32 zeros[2]; ///< always written as 0
    u64 constant_buffer;
    u8 unused_158[0x8];
};
/// each entry of TileBuffers::counter_buffer is the three group counts of one dispatch
inline constexpr u64 DispatchGroupsSize = 3 * sizeof(u32);
static_assert(offsetof(TileBuffers, tiles_x) == 0x0);
static_assert(offsetof(TileBuffers, tiles_y) == 0x4);
static_assert(offsetof(TileBuffers, grid_width) == 0x8);
static_assert(offsetof(TileBuffers, grid_cells) == 0xc);
static_assert(offsetof(TileBuffers, light_index_buffer) == 0x10);
static_assert(offsetof(TileBuffers, light_index_view) == 0x18);
static_assert(offsetof(TileBuffers, light_index_write_view) == 0x20);
static_assert(offsetof(TileBuffers, list_buffers) == 0x28);
static_assert(offsetof(TileBuffers, list_views) == 0x38);
static_assert(offsetof(TileBuffers, list_write_views) == 0x48);
static_assert(offsetof(TileBuffers, dispatch_groups) == 0x58);
static_assert(offsetof(TileBuffers, tile_word_buffer) == 0x60);
static_assert(offsetof(TileBuffers, tile_word_view) == 0x68);
static_assert(offsetof(TileBuffers, tile_word_write_view) == 0x70);
static_assert(offsetof(TileBuffers, counter_buffer) == 0x78);
static_assert(offsetof(TileBuffers, counter_write_view) == 0x80);
static_assert(offsetof(TileBuffers, grid_buffer) == 0x88);
static_assert(offsetof(TileBuffers, grid_view) == 0x90);
static_assert(offsetof(TileBuffers, grid_write_view) == 0x98);
static_assert(offsetof(TileBuffers, projection) == 0xa0);
static_assert(offsetof(TileBuffers, other_projection_columns) == 0xe0);
static_assert(offsetof(TileBuffers, near_plane) == 0x110);
static_assert(offsetof(TileBuffers, depth_words) == 0x118);
static_assert(offsetof(TileBuffers, tiles) == 0x120);
static_assert(offsetof(TileBuffers, grid) == 0x128);
static_assert(offsetof(TileBuffers, screen_size_words) == 0x130);
static_assert(offsetof(TileBuffers, view_words) == 0x140);
static_assert(offsetof(TileBuffers, zeros) == 0x148);
static_assert(offsetof(TileBuffers, constant_buffer) == 0x150);
static_assert(sizeof(TileBuffers) == 0x160);

/// the ambient occlusion and its history
struct OcclusionHistory {
    u32 width;
    u32 height;
    u32 depth;
    u32 is_clean; ///< 0: the targets still have to be cleared
    u32 noise_frame;
    u32 history_index;
    u64 history[2]; ///< RenderTextures
    u64 targets; ///< the TargetSet with the two results
    float noise[2]; ///< sent to constant_buffer
    u8 unused_038[0x8];
    u64 constant_buffer;
    u8 unused_048[0x8];
};
static_assert(offsetof(OcclusionHistory, width) == 0x0);
static_assert(offsetof(OcclusionHistory, height) == 0x4);
static_assert(offsetof(OcclusionHistory, depth) == 0x8);
static_assert(offsetof(OcclusionHistory, is_clean) == 0xc);
static_assert(offsetof(OcclusionHistory, noise_frame) == 0x10);
static_assert(offsetof(OcclusionHistory, history_index) == 0x14);
static_assert(offsetof(OcclusionHistory, history) == 0x18);
static_assert(offsetof(OcclusionHistory, targets) == 0x28);
static_assert(offsetof(OcclusionHistory, noise) == 0x30);
static_assert(offsetof(OcclusionHistory, constant_buffer) == 0x40);
static_assert(sizeof(OcclusionHistory) == 0x50);

/// the drawn volumes of the light volume texture, the one at LightVolumeList
struct VolumeList {
    u8 unused_000[0x4];
    u32 dispatch_height;
    u8 unused_008[0x8];
    VolumeConstants constants;
    u64 constant_buffer;
    u8 unused_088[0x8];
    u64 texture; ///< the RenderTexture
    u64 new_objects; ///< first VolumeObject of a list
    u64 removed_objects; ///< first VolumeObject of a list
    u64 active_objects; ///< first VolumeObject of a list
    GameArray active; ///< VolumeObject addresses
    u32 active_count; ///< copy of active.count
    u32 new_objects_lock;
    float last_parameter;
};
static_assert(offsetof(VolumeList, dispatch_height) == 0x4);
static_assert(offsetof(VolumeList, constants) == 0x10);
static_assert(offsetof(VolumeList, constant_buffer) == 0x80);
static_assert(offsetof(VolumeList, texture) == 0x90);
static_assert(offsetof(VolumeList, new_objects) == 0x98);
static_assert(offsetof(VolumeList, removed_objects) == 0xa0);
static_assert(offsetof(VolumeList, active_objects) == 0xa8);
static_assert(offsetof(VolumeList, active) == 0xb0);
static_assert(offsetof(VolumeList, active_count) == 0xc8);
static_assert(offsetof(VolumeList, new_objects_lock) == 0xcc);
static_assert(offsetof(VolumeList, last_parameter) == 0xd0);

/// the empty contents a new occlusion history starts with: 0x80 x 0x48 x 0x80 points of four half floats
inline constexpr u64 OcclusionHistoryBytes = u64{0x80} * 0x48 * 0x80 * sizeof(u64);
static_assert(OcclusionHistoryBytes == 0x900000);

} // namespace Core::Binding
