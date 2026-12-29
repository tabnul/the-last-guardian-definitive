// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: scene constants. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/shader_vector.h"

namespace Core::Binding {

/// the sun shadow cascades
struct CascadeConstants {
    Matrix cascade_matrices[4];
    Matrix camera_to_cascade[4];
    float splits[4];
    float lod_steps[3];
    u32 lod_word;
    float lod_row[4];
    float filter_size;
    float inverse_filter_size;
    u32 sun_word;
    u32 zero_after_sun_word;
    u32 cascade_count;
    u32 zeros[3];
    Matrix cascade_to_camera[4];
};
static_assert(offsetof(CascadeConstants, cascade_matrices) == 0x0);
static_assert(offsetof(CascadeConstants, camera_to_cascade) == 0x100);
static_assert(offsetof(CascadeConstants, splits) == 0x200);
static_assert(offsetof(CascadeConstants, lod_steps) == 0x210);
static_assert(offsetof(CascadeConstants, lod_word) == 0x21c);
static_assert(offsetof(CascadeConstants, lod_row) == 0x220);
static_assert(offsetof(CascadeConstants, filter_size) == 0x230);
static_assert(offsetof(CascadeConstants, inverse_filter_size) == 0x234);
static_assert(offsetof(CascadeConstants, sun_word) == 0x238);
static_assert(offsetof(CascadeConstants, zero_after_sun_word) == 0x23c);
static_assert(offsetof(CascadeConstants, cascade_count) == 0x240);
static_assert(offsetof(CascadeConstants, zeros) == 0x244);
static_assert(offsetof(CascadeConstants, cascade_to_camera) == 0x250);
static_assert(sizeof(CascadeConstants) == 0x350);

/// the sun, the sky and the counts of the scene's records
struct SceneConstants {
    u8 unused_000[0x10];
    float sun_direction[4];
    float sun_colour[4];
    float sun_shadow_weights[4]; ///< 1 in the entry of the sun's shadow slot
    u32 sun_shadow_slot;
    u8 unused_044[0x4];
    u64 zero_after_shadow_slot;
    u32 light_count;
    u32 probe_count;
    u32 tiles_x; ///< of the TileBuffers
    u32 tiles_y;
    u32 masked_light_count;
    u32 decal_light_count;
    u64 slot_68[3]; ///< taken over from the stack; the last one is the first half of SceneTarget.constant_row
    Float4 sky_rows[4]; ///< from the RenderView
};
static_assert(offsetof(SceneConstants, sun_direction) == 0x10);
static_assert(offsetof(SceneConstants, sun_colour) == 0x20);
static_assert(offsetof(SceneConstants, sun_shadow_weights) == 0x30);
static_assert(offsetof(SceneConstants, sun_shadow_slot) == 0x40);
static_assert(offsetof(SceneConstants, zero_after_shadow_slot) == 0x48);
static_assert(offsetof(SceneConstants, light_count) == 0x50);
static_assert(offsetof(SceneConstants, probe_count) == 0x54);
static_assert(offsetof(SceneConstants, tiles_x) == 0x58);
static_assert(offsetof(SceneConstants, tiles_y) == 0x5c);
static_assert(offsetof(SceneConstants, masked_light_count) == 0x60);
static_assert(offsetof(SceneConstants, decal_light_count) == 0x64);
static_assert(offsetof(SceneConstants, slot_68) == 0x68);
static_assert(offsetof(SceneConstants, sky_rows) == 0x80);
static_assert(sizeof(SceneConstants) == 0xc0);

/// one deferred decal; a copy of the DeferredDecal in another order
struct DecalConstants {
    Matrix matrices[4];
    Float4 rows[3];
};
static_assert(offsetof(DecalConstants, matrices) == 0x0);
static_assert(offsetof(DecalConstants, rows) == 0x100);
static_assert(sizeof(DecalConstants) == 0x130);

/// the sky pass
struct AtmosphereConstants {
    float colour[4];
    float height_falloff;
    float height_start;
    float height_limit;
    float rate; ///< SkySettings::rate with a small amount added
    float speeds[4];
    float sun_direction[4];
    float sun_colour[4];
    float second_sun_colour[4];
    float offsets[0xc];
    float layer_values[3];
    u32 zero_after_layers;
    float blend_values[3];
    float density; ///< never below 0
    float edge_value;
    float brightness; ///< SkySettings::brightness with the picture's scale
    float tail_values[2];
};
static_assert(offsetof(AtmosphereConstants, colour) == 0x0);
static_assert(offsetof(AtmosphereConstants, height_falloff) == 0x10);
static_assert(offsetof(AtmosphereConstants, height_start) == 0x14);
static_assert(offsetof(AtmosphereConstants, height_limit) == 0x18);
static_assert(offsetof(AtmosphereConstants, rate) == 0x1c);
static_assert(offsetof(AtmosphereConstants, speeds) == 0x20);
static_assert(offsetof(AtmosphereConstants, sun_direction) == 0x30);
static_assert(offsetof(AtmosphereConstants, sun_colour) == 0x40);
static_assert(offsetof(AtmosphereConstants, second_sun_colour) == 0x50);
static_assert(offsetof(AtmosphereConstants, offsets) == 0x60);
static_assert(offsetof(AtmosphereConstants, layer_values) == 0x90);
static_assert(offsetof(AtmosphereConstants, zero_after_layers) == 0x9c);
static_assert(offsetof(AtmosphereConstants, blend_values) == 0xa0);
static_assert(offsetof(AtmosphereConstants, density) == 0xac);
static_assert(offsetof(AtmosphereConstants, edge_value) == 0xb0);
static_assert(offsetof(AtmosphereConstants, brightness) == 0xb4);
static_assert(offsetof(AtmosphereConstants, tail_values) == 0xb8);
static_assert(sizeof(AtmosphereConstants) == 0xc0);

} // namespace Core::Binding
