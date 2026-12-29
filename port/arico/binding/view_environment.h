// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: view environment. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// two lists of textures for the lighting; only used with 7 and 3 entries
struct ExtraLighting {
    u8 unused_000[0x250];
    GameArray first_textures; ///< pointers to GameTexture
    GameArray second_textures; ///< pointers to GameTexture
};
static_assert(offsetof(ExtraLighting, first_textures) == 0x250);
static_assert(offsetof(ExtraLighting, second_textures) == 0x268);

/// the surroundings of a view: the settings resource of a level and the copies made of it for a frame
struct ViewEnvironment {
    u8 unused_000[0x238];
    u64 sky; ///< address
    u64 textures[2]; ///< GameTextures
    u8 unused_250[0x8];
    u64 sound_bank; ///< the SoundBankItem
    u8 unused_260[0x30];
    u32 lighting_kind; ///< 1 or 2 pick another lighting shader with extra lighting
    u8 unused_294[0x1c];
    u64 settings; ///< the EnvironmentSettings
    u64 sky_settings; ///< the SkySettings
    u64 camera;
    u64 scene_target; ///< address of the SceneTarget; the bone pinning reads it as PinnedBones
    u8 unused_2d0[0x30];
    u8 flags[4]; ///< bit 1: late steps left out, bit 2: a late step left out
    u32 debug_view; ///< 1..23: a debug picture
    u32 sort_by_distance;
};
static_assert(offsetof(ViewEnvironment, sky) == 0x238);
static_assert(offsetof(ViewEnvironment, textures) == 0x240);
static_assert(offsetof(ViewEnvironment, sound_bank) == 0x258);
static_assert(offsetof(ViewEnvironment, lighting_kind) == 0x290);
static_assert(offsetof(ViewEnvironment, settings) == 0x2b0);
static_assert(offsetof(ViewEnvironment, sky_settings) == 0x2b8);
static_assert(offsetof(ViewEnvironment, camera) == 0x2c0);
static_assert(offsetof(ViewEnvironment, scene_target) == 0x2c8);
static_assert(offsetof(ViewEnvironment, flags) == 0x300);
static_assert(offsetof(ViewEnvironment, debug_view) == 0x304);
static_assert(offsetof(ViewEnvironment, sort_by_distance) == 0x308);

struct SceneTarget {
    u8 unused_000[0x24];
    u32 lighting_kind; ///< 1 = lighting with compute shaders
    u32 width;
    u8 unused_02c[0x14];
    float constant_row[4]; ///< copied into the scene constants
};
static_assert(offsetof(SceneTarget, lighting_kind) == 0x24);
static_assert(offsetof(SceneTarget, width) == 0x28);
static_assert(offsetof(SceneTarget, constant_row) == 0x40);

/// the picture settings of an environment
struct EnvironmentSettings {
    u8 unused_000[0x30];
    float fade_color[4]; ///< fourth value: how much of the picture stays
    u8 unused_040[0x1c];
    u32 lighting_view_wanted; ///< not 0: RenderDevice::lighting_view is set
    u8 unused_060[0x30];
    float fog_rows[4];
    u32 fog_word;
    u8 unused_0a4[0xc];
    float fog_second_row[4];
    float fog_third_row[4];
    u32 fog_second_word;
    u8 fog_colour[4]; ///< blue, green, red, alpha
    u8 unused_0d8[0x8];
    float fog_direction[3];
    u32 fog_last_word;
    u32 occlusion_quality;
    u8 unused_0f4[0xc];
    u64 blend_textures[2];
    u8 unused_110[0x30];
    u64 other_textures[2]; ///< GameTextures
    u8 unused_150[0x8];
    float volume_list_parameter;
    u8 unused_15c[0x1c];
    u8 sky_tint[4]; ///< blue, green, red
    float sky_tint_scale;
    u8 unused_180[0xb0];
    u32 antialiasing_kind; ///< 3 = temporal
    s32 smoothing_quality;
    u8 unused_238[0x14];
    float brightness;
    u8 unused_250[0x18];
    float forced_resolve; ///< above 0: the temporal resolve always runs
    u8 unused_26c[0x10];
    u8 occlusion_flags; ///< bit 0: the ambient occlusion ran on the async queue
    u8 unused_27d[0x4f];
    float occlusion_noise_amplitude;
    float occlusion_noise_speed;
    u32 volume_noise_words[3];
    u32 exposure_source; ///< 1 = use the exposure texture
    u32 filter_flags; ///< bit 2: temporal antialiasing (its jitter is wanted)
    u32 change_flags; ///< bit 0: no picture filters and no jitter, bit 1: use the exposure texture of the other frame, bit 2: camera cut
    u8 unused_2ec[0x8];
    u32 extra_bloom_level;
};
static_assert(offsetof(EnvironmentSettings, fade_color) == 0x30);
static_assert(offsetof(EnvironmentSettings, lighting_view_wanted) == 0x5c);
static_assert(offsetof(EnvironmentSettings, fog_rows) == 0x90);
static_assert(offsetof(EnvironmentSettings, fog_word) == 0xa0);
static_assert(offsetof(EnvironmentSettings, fog_second_row) == 0xb0);
static_assert(offsetof(EnvironmentSettings, fog_third_row) == 0xc0);
static_assert(offsetof(EnvironmentSettings, fog_second_word) == 0xd0);
static_assert(offsetof(EnvironmentSettings, fog_colour) == 0xd4);
static_assert(offsetof(EnvironmentSettings, fog_direction) == 0xe0);
static_assert(offsetof(EnvironmentSettings, fog_last_word) == 0xec);
static_assert(offsetof(EnvironmentSettings, occlusion_quality) == 0xf0);
static_assert(offsetof(EnvironmentSettings, blend_textures) == 0x100);
static_assert(offsetof(EnvironmentSettings, other_textures) == 0x140);
static_assert(offsetof(EnvironmentSettings, volume_list_parameter) == 0x158);
static_assert(offsetof(EnvironmentSettings, sky_tint) == 0x178);
static_assert(offsetof(EnvironmentSettings, sky_tint_scale) == 0x17c);
static_assert(offsetof(EnvironmentSettings, antialiasing_kind) == 0x230);
static_assert(offsetof(EnvironmentSettings, smoothing_quality) == 0x234);
static_assert(offsetof(EnvironmentSettings, brightness) == 0x24c);
static_assert(offsetof(EnvironmentSettings, forced_resolve) == 0x268);
static_assert(offsetof(EnvironmentSettings, occlusion_flags) == 0x27c);
static_assert(offsetof(EnvironmentSettings, occlusion_noise_amplitude) == 0x2cc);
static_assert(offsetof(EnvironmentSettings, occlusion_noise_speed) == 0x2d0);
static_assert(offsetof(EnvironmentSettings, volume_noise_words) == 0x2d4);
static_assert(offsetof(EnvironmentSettings, exposure_source) == 0x2e0);
static_assert(offsetof(EnvironmentSettings, filter_flags) == 0x2e4);
static_assert(offsetof(EnvironmentSettings, change_flags) == 0x2e8);
static_assert(offsetof(EnvironmentSettings, extra_bloom_level) == 0x2f4);

/// the sky, and its texture offsets that move every frame
struct SkySettings {
    u8 unused_000[0x28];
    u64 textures[8]; ///< GameTextures
    u8 base_colour[4]; ///< blue, green, red, alpha
    float base_colour_scale;
    float offsets[8];
    float more_offsets[4];
    u8 sun_colour[4];
    float sun_colour_scale;
    u8 second_sun_colour[4];
    float second_sun_colour_scale;
    float sun_rotation[4]; ///< a quaternion, used while the view has no sun
    u8 unused_0c0[0x10];
    u32 sky_flags; ///< not 0: the atmosphere is on; bit 1: the offsets are stopped
    float speeds[8];
    float more_speeds[4];
    float blend_start;
    float layer_height;
    float height_start;
    float blend_end;
    float layer_speeds[4];
    float layer_scales[2];
    float cloud_target_scale; ///< size of the cloud target against the output
    float base_rate;
    float rate;
    float height_limit;
    float height_falloff;
    float blend_strength;
    float edge_value;
    float brightness;
    float density;
    float tail_values[2];
};
static_assert(offsetof(SkySettings, textures) == 0x28);
static_assert(offsetof(SkySettings, base_colour) == 0x68);
static_assert(offsetof(SkySettings, base_colour_scale) == 0x6c);
static_assert(offsetof(SkySettings, offsets) == 0x70);
static_assert(offsetof(SkySettings, more_offsets) == 0x90);
static_assert(offsetof(SkySettings, sun_colour) == 0xa0);
static_assert(offsetof(SkySettings, sun_colour_scale) == 0xa4);
static_assert(offsetof(SkySettings, second_sun_colour) == 0xa8);
static_assert(offsetof(SkySettings, second_sun_colour_scale) == 0xac);
static_assert(offsetof(SkySettings, sun_rotation) == 0xb0);
static_assert(offsetof(SkySettings, sky_flags) == 0xd0);
static_assert(offsetof(SkySettings, speeds) == 0xd4);
static_assert(offsetof(SkySettings, more_speeds) == 0xf4);
static_assert(offsetof(SkySettings, blend_start) == 0x104);
static_assert(offsetof(SkySettings, layer_height) == 0x108);
static_assert(offsetof(SkySettings, height_start) == 0x10c);
static_assert(offsetof(SkySettings, blend_end) == 0x110);
static_assert(offsetof(SkySettings, layer_speeds) == 0x114);
static_assert(offsetof(SkySettings, layer_scales) == 0x124);
static_assert(offsetof(SkySettings, cloud_target_scale) == 0x12c);
static_assert(offsetof(SkySettings, base_rate) == 0x130);
static_assert(offsetof(SkySettings, rate) == 0x134);
static_assert(offsetof(SkySettings, height_limit) == 0x138);
static_assert(offsetof(SkySettings, height_falloff) == 0x13c);
static_assert(offsetof(SkySettings, blend_strength) == 0x140);
static_assert(offsetof(SkySettings, edge_value) == 0x144);
static_assert(offsetof(SkySettings, brightness) == 0x148);
static_assert(offsetof(SkySettings, density) == 0x14c);
static_assert(offsetof(SkySettings, tail_values) == 0x150);

/// bones of the creature whose place goes to the shaders
struct PinnedBones {
    u8 unused_000[0x50];
    u32 names[4];
    float values[4];
};
static_assert(offsetof(PinnedBones, names) == 0x50);
static_assert(offsetof(PinnedBones, values) == 0x60);

struct ShadowMapSettings {
    u8 unused_000[0x44];
    u32 size; ///< in texels
};
static_assert(offsetof(ShadowMapSettings, size) == 0x44);

} // namespace Core::Binding
