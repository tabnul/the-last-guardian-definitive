// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: post targets. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/render_texture.h"

namespace Core::Binding {

/// the constants of the fog passes, made from a view
struct FogBlockData {
    float inverse_matrix[0x10];
    float plain_matrix[0x10];
    float fog_row[4]; ///< the settings' rows and words as the fog shaders read them
    float fog_second_row[3]; ///< the place of its fourth value is the sample count's
    float frame_sample_count; ///< in the frame's own block; the copy gets a word of the settings here
    u8 unused_0a0[0x4];
    s32 sample_count;
    u32 probe_count;
    u32 fog_second_word;
    float fog_third_row[4];
    u32 slot_shadow_masks[4]; ///< not 0 where the shadow slot is in use
    float colour[4];
    float direction[3];
    u32 fog_last_word;
    u32 slot_lights[4]; ///< index of the view's light in each shadow slot, -1 = none
    float second_inverse_matrix[0x10];
    u8 unused_140[0x1000];
};
static_assert(offsetof(FogBlockData, inverse_matrix) == 0x0);
static_assert(offsetof(FogBlockData, plain_matrix) == 0x40);
static_assert(offsetof(FogBlockData, fog_row) == 0x80);
static_assert(offsetof(FogBlockData, fog_second_row) == 0x90);
static_assert(offsetof(FogBlockData, frame_sample_count) == 0x9c);
static_assert(offsetof(FogBlockData, sample_count) == 0xa4);
static_assert(offsetof(FogBlockData, probe_count) == 0xa8);
static_assert(offsetof(FogBlockData, fog_second_word) == 0xac);
static_assert(offsetof(FogBlockData, fog_third_row) == 0xb0);
static_assert(offsetof(FogBlockData, slot_shadow_masks) == 0xc0);
static_assert(offsetof(FogBlockData, colour) == 0xd0);
static_assert(offsetof(FogBlockData, direction) == 0xe0);
static_assert(offsetof(FogBlockData, fog_last_word) == 0xec);
static_assert(offsetof(FogBlockData, slot_lights) == 0xf0);
static_assert(offsetof(FogBlockData, second_inverse_matrix) == 0x100);
static_assert(sizeof(FogBlockData) == 0x1140);

/// a small texture the exposure is measured in, with a copy the processor reads
struct ExposureSet {
    u64 texture;
    u64 shader_view;
    u64 write_view;
    u64 staging_copy;
    float exposure;
    u8 unused_024[0xc];
};
static_assert(offsetof(ExposureSet, texture) == 0x0);
static_assert(offsetof(ExposureSet, shader_view) == 0x8);
static_assert(offsetof(ExposureSet, write_view) == 0x10);
static_assert(offsetof(ExposureSet, staging_copy) == 0x18);
static_assert(offsetof(ExposureSet, exposure) == 0x20);
static_assert(sizeof(ExposureSet) == 0x30);

/// one half-size texture with five levels
struct BloomChain {
    u64 texture;
    u64 shader_view;
    u8 unused_010[0x28];
    u64 level_write_views[5];
    u32 width;
    u32 height;
};
static_assert(offsetof(BloomChain, texture) == 0x0);
static_assert(offsetof(BloomChain, shader_view) == 0x8);
static_assert(offsetof(BloomChain, level_write_views) == 0x38);
static_assert(offsetof(BloomChain, width) == 0x60);
static_assert(offsetof(BloomChain, height) == 0x64);
static_assert(sizeof(BloomChain) == 0x68);

/// the textures and constants of the fog, the edge smoothing, the exposure and the history
struct PostTargets {
    ExposureSet exposure;
    u32 cleared_words[4]; ///< we only ever clear them
    u64 constant_buffer;
    u8 unused_048[0x8];
    ExposureSet other_exposure;
    u64 area_lookup_view;
    u64 search_lookup_view;
    u64 edge_targets[2]; ///< RenderTextures, one a frame in turn
    s32 edge_target_index;
    u8 unused_0a4[0xc];
    float edge_constants[4];
    float inverse_width;
    float inverse_height;
    float edge_target_width;
    float edge_target_height;
    u64 edge_constant_buffer;
    u8 unused_0d8[0x8];
    u64 edge_blend_state;
    u64 depth_stencil_states[3];
    u32 edge_width;
    u32 edge_height;
    u64 last_frame; ///< the frame the history is from, 0 = none
    BloomChain bloom_chains[4];
    u32 width;
    u32 height;
    u8 unused_2b8[0x8];
    u32 bloom_level_width; ///< the constants of a bloom level start here
    u32 bloom_level_height;
    u32 bloom_level;
    u32 bloom_levels_left;
    u64 bloom_level_buffer;
    u8 unused_2d8[0x8];
    u8 bloom_constants[0x10];
    u64 bloom_constant_buffer;
    u8 unused_2f8[0x8];
    u32 occlusion_width; ///< the block of the ambient occlusion starts here
    u32 occlusion_height;
    u8 unused_308[0x8];
    FogBlockData fog_constants;
    u64 fog_constant_buffer;
    u8 unused_1458[0x8];
    u64 fog_textures[2]; ///< half resolution, blurred back and forth
    u64 fog; ///< the RenderTexture
    u64 fog_tiles; ///< the RenderTexture
    u64 fog_tile_buffer;
    u64 fog_tile_input_view;
    u64 fog_tile_write_view;
    u64 lookup_views[2]; ///< one-dimensional lookup textures
    u8 unused_14a8[0x8];
    PostTarget post_targets[5]; ///< the third = the final target
    u32 full_width;
    u32 full_height;
    u32 history_index;
    u8 unused_1584[0xc];
};
static_assert(offsetof(PostTargets, exposure) == 0x0);
static_assert(offsetof(PostTargets, cleared_words) == 0x30);
static_assert(offsetof(PostTargets, constant_buffer) == 0x40);
static_assert(offsetof(PostTargets, other_exposure) == 0x50);
static_assert(offsetof(PostTargets, area_lookup_view) == 0x80);
static_assert(offsetof(PostTargets, search_lookup_view) == 0x88);
static_assert(offsetof(PostTargets, edge_targets) == 0x90);
static_assert(offsetof(PostTargets, edge_target_index) == 0xa0);
static_assert(offsetof(PostTargets, edge_constants) == 0xb0);
static_assert(offsetof(PostTargets, inverse_width) == 0xc0);
static_assert(offsetof(PostTargets, inverse_height) == 0xc4);
static_assert(offsetof(PostTargets, edge_target_width) == 0xc8);
static_assert(offsetof(PostTargets, edge_target_height) == 0xcc);
static_assert(offsetof(PostTargets, edge_constant_buffer) == 0xd0);
static_assert(offsetof(PostTargets, edge_blend_state) == 0xe0);
static_assert(offsetof(PostTargets, depth_stencil_states) == 0xe8);
static_assert(offsetof(PostTargets, edge_width) == 0x100);
static_assert(offsetof(PostTargets, edge_height) == 0x104);
static_assert(offsetof(PostTargets, last_frame) == 0x108);
static_assert(offsetof(PostTargets, bloom_chains) == 0x110);
static_assert(offsetof(PostTargets, width) == 0x2b0);
static_assert(offsetof(PostTargets, height) == 0x2b4);
static_assert(offsetof(PostTargets, bloom_level_width) == 0x2c0);
static_assert(offsetof(PostTargets, bloom_level_height) == 0x2c4);
static_assert(offsetof(PostTargets, bloom_level) == 0x2c8);
static_assert(offsetof(PostTargets, bloom_levels_left) == 0x2cc);
static_assert(offsetof(PostTargets, bloom_level_buffer) == 0x2d0);
static_assert(offsetof(PostTargets, bloom_constants) == 0x2e0);
static_assert(offsetof(PostTargets, bloom_constant_buffer) == 0x2f0);
static_assert(offsetof(PostTargets, occlusion_width) == 0x300);
static_assert(offsetof(PostTargets, occlusion_height) == 0x304);
static_assert(offsetof(PostTargets, fog_constants) == 0x310);
static_assert(offsetof(PostTargets, fog_constant_buffer) == 0x1450);
static_assert(offsetof(PostTargets, fog_textures) == 0x1460);
static_assert(offsetof(PostTargets, fog) == 0x1470);
static_assert(offsetof(PostTargets, fog_tiles) == 0x1478);
static_assert(offsetof(PostTargets, fog_tile_buffer) == 0x1480);
static_assert(offsetof(PostTargets, fog_tile_input_view) == 0x1488);
static_assert(offsetof(PostTargets, fog_tile_write_view) == 0x1490);
static_assert(offsetof(PostTargets, lookup_views) == 0x1498);
static_assert(offsetof(PostTargets, post_targets) == 0x14b0);
static_assert(offsetof(PostTargets, full_width) == 0x1578);
static_assert(offsetof(PostTargets, full_height) == 0x157c);
static_assert(offsetof(PostTargets, history_index) == 0x1580);
static_assert(sizeof(PostTargets) == 0x1590);

/// "fences of the three parts of the last filter"
struct PostFilterFences {
    u64 blur;
    u64 lens;
    u64 last;
};
static_assert(offsetof(PostFilterFences, blur) == 0x0);
static_assert(offsetof(PostFilterFences, lens) == 0x8);
static_assert(offsetof(PostFilterFences, last) == 0x10);

} // namespace Core::Binding
