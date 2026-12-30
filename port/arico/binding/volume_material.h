// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: volume material. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// The material of a volume part (smoke, light shafts): what the volume pass copies into its constants.
struct VolumeMaterial {
    u8 unused_000[0xa4];
    float radius; ///< of the part's bounding sphere
    u8 unused_0a8[0x68];
    float colour[4];
    u8 unused_120[0xb8];
    u64 noise_holder; ///< its value goes along with the noise words; may be 0
    u8 unused_1e0[0x8];
    u64 textures; ///< one per part
    u8 unused_1f0[0x10];
    u64 third_textures; ///< one per part; only with two layers or more
    u8 unused_208[0x10];
    u64 other_textures; ///< one per part
    u8 unused_220[0x10];
    u64 first_views; ///< one per part
    u8 unused_238[0x10];
    u64 second_views; ///< one per part
    u8 unused_250[0x10];
    u32 scroll_words[2];
    float scaled_values[2]; ///< multiplied by the pass's scale
    u32 other_scroll_words[2];
    u32 fade_words[3];
    u32 colour_words;
    u64 noise_words;
    u32 step_word;
    u32 more_colour_words[3];
    u32 density_word;
    u32 end_words[2];
    u8 unused_2ac[0x8];
    u32 vertex_count;
    u32 layer_count;
    u8 unused_2bc[0x4];
    u32 other_vertex_count; ///< used when the choice below is set
    s32 other_count_used;
    u32 shape_word;
    s32 slice_count;
    float matrix[0x10];
    u8 layer_state[0x30]; ///< the game makes a FurState of it
    u8 unused_340[0x200];
    float light_row[4];
    u32 light_words[3];
    u32 second_light_words[3];
    u8 unused_568[0x8];
    float second_matrix[0x10];
    u8 unused_5b0[0xc];
    u32 shadow_word;
    u32 shadow_words[2];
};
static_assert(offsetof(VolumeMaterial, radius) == 0xa4);
static_assert(offsetof(VolumeMaterial, colour) == 0x110);
static_assert(offsetof(VolumeMaterial, noise_holder) == 0x1d8);
static_assert(offsetof(VolumeMaterial, textures) == 0x1e8);
static_assert(offsetof(VolumeMaterial, third_textures) == 0x200);
static_assert(offsetof(VolumeMaterial, other_textures) == 0x218);
static_assert(offsetof(VolumeMaterial, first_views) == 0x230);
static_assert(offsetof(VolumeMaterial, second_views) == 0x248);
static_assert(offsetof(VolumeMaterial, scroll_words) == 0x260);
static_assert(offsetof(VolumeMaterial, scaled_values) == 0x268);
static_assert(offsetof(VolumeMaterial, other_scroll_words) == 0x270);
static_assert(offsetof(VolumeMaterial, fade_words) == 0x278);
static_assert(offsetof(VolumeMaterial, colour_words) == 0x284);
static_assert(offsetof(VolumeMaterial, noise_words) == 0x288);
static_assert(offsetof(VolumeMaterial, step_word) == 0x290);
static_assert(offsetof(VolumeMaterial, more_colour_words) == 0x294);
static_assert(offsetof(VolumeMaterial, density_word) == 0x2a0);
static_assert(offsetof(VolumeMaterial, end_words) == 0x2a4);
static_assert(offsetof(VolumeMaterial, vertex_count) == 0x2b4);
static_assert(offsetof(VolumeMaterial, layer_count) == 0x2b8);
static_assert(offsetof(VolumeMaterial, other_vertex_count) == 0x2c0);
static_assert(offsetof(VolumeMaterial, other_count_used) == 0x2c4);
static_assert(offsetof(VolumeMaterial, shape_word) == 0x2c8);
static_assert(offsetof(VolumeMaterial, slice_count) == 0x2cc);
static_assert(offsetof(VolumeMaterial, matrix) == 0x2d0);
static_assert(offsetof(VolumeMaterial, layer_state) == 0x310);
static_assert(offsetof(VolumeMaterial, light_row) == 0x540);
static_assert(offsetof(VolumeMaterial, light_words) == 0x550);
static_assert(offsetof(VolumeMaterial, second_light_words) == 0x55c);
static_assert(offsetof(VolumeMaterial, second_matrix) == 0x570);
static_assert(offsetof(VolumeMaterial, shadow_word) == 0x5bc);
static_assert(offsetof(VolumeMaterial, shadow_words) == 0x5c0);
static_assert(sizeof(VolumeMaterial) == 0x5c8);

/// What a volume material's noise words go with.
struct VolumeNoiseHolder {
    u8 unused_000[0x24];
    s32 value;
};
static_assert(offsetof(VolumeNoiseHolder, value) == 0x24);
static_assert(sizeof(VolumeNoiseHolder) == 0x28);

} // namespace Core::Binding
