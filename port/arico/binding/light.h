// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: light. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/shader_vector.h"

namespace Core::Binding {

/// a direction in which a point light is cut off
struct LightShape {
    float direction[3];
    u8 unused_00c[0x4];
    float length; ///< the direction is divided by it; below 0: not used
    float limit;
    u8 unused_018[0x8];
    u32 extra_words[4]; ///< of the second shape: used by the light itself
};
static_assert(offsetof(LightShape, direction) == 0x0);
static_assert(offsetof(LightShape, length) == 0x10);
static_assert(offsetof(LightShape, limit) == 0x14);
static_assert(offsetof(LightShape, extra_words) == 0x20);
static_assert(sizeof(LightShape) == 0x30);

/// a light of the scene; starts with the fields of SceneNode
struct Light {
    u8 unused_000[0x21c];
    u32 has_drawable;
    u8 unused_220[0x18];
    u32 shadow_flags; ///< bit 1: casts shadows, bit 3: its shadow map is kept, bit 10: moving objects in a second view
    u32 light_kind; ///< 0 point, 1 spot, 2 ambient, 3 sun
    u32 light_flags; ///< bit 0: off, bit 5: has a mask object
    u8 unused_244[0x4];
    u8 colour_blue;
    u8 colour_green;
    u8 colour_red;
    u8 unused_24b[0x1];
    float intensity;
    u32 shape_word_third;
    u32 shape_word_second;
    float radius;
    u32 nearest; ///< float bits; metres: closer by a point light gets no brighter, and a light with a cone fades out
    float falloff; ///< the power of (1 - distance / radius)
    u32 lod_value;
    u32 shader_word;
    u8 unused_26c[0x4];
    float cone_angle; ///< degrees, the full cone
    float cone_edge; ///< part of the cone where the light fades to its edge
    s32 shape_count;
    s32 shape_count_asked;
    u8 unused_280[0x10];
    LightShape shapes[2]; ///< the first two, of a point light
    u32 shape_word_first;
    u8 shadow_blue;
    u8 shadow_green;
    u8 shadow_red;
    u8 unused_2f7[0x1];
    float shadow_strength;
    u8 unused_2fc[0x4];
    u64 mask_object; ///< address
    u8 unused_308[0x8];
    Float4 shader_rows[5]; ///< handed to the shader as they are
    u32 projector_name;
    u32 shader_words[3]; ///< handed to the shader as they are
    float fade_distance;
    float fade_length;
    u64 first_texture;
    u64 textures; ///< array of texture_count addresses
    u32 texture_count;
    u8 unused_38c[0xc];
    u64 shadow_source; ///< address of its SceneCamera or LightProjector, 0 = none
    u64 caster_list;
    u32 list_index; ///< place in the view's light list
    u32 shadow_index;
    float cone_aspect;
    float shadow_gain;
};
static_assert(offsetof(Light, has_drawable) == 0x21c);
static_assert(offsetof(Light, shadow_flags) == 0x238);
static_assert(offsetof(Light, light_kind) == 0x23c);
static_assert(offsetof(Light, light_flags) == 0x240);
static_assert(offsetof(Light, colour_blue) == 0x248);
static_assert(offsetof(Light, colour_green) == 0x249);
static_assert(offsetof(Light, colour_red) == 0x24a);
static_assert(offsetof(Light, intensity) == 0x24c);
static_assert(offsetof(Light, shape_word_third) == 0x250);
static_assert(offsetof(Light, shape_word_second) == 0x254);
static_assert(offsetof(Light, radius) == 0x258);
static_assert(offsetof(Light, nearest) == 0x25c);
static_assert(offsetof(Light, falloff) == 0x260);
static_assert(offsetof(Light, lod_value) == 0x264);
static_assert(offsetof(Light, shader_word) == 0x268);
static_assert(offsetof(Light, cone_angle) == 0x270);
static_assert(offsetof(Light, cone_edge) == 0x274);
static_assert(offsetof(Light, shape_count) == 0x278);
static_assert(offsetof(Light, shape_count_asked) == 0x27c);
static_assert(offsetof(Light, shapes) == 0x290);
static_assert(offsetof(Light, shape_word_first) == 0x2f0);
static_assert(offsetof(Light, shadow_blue) == 0x2f4);
static_assert(offsetof(Light, shadow_green) == 0x2f5);
static_assert(offsetof(Light, shadow_red) == 0x2f6);
static_assert(offsetof(Light, shadow_strength) == 0x2f8);
static_assert(offsetof(Light, mask_object) == 0x300);
static_assert(offsetof(Light, shader_rows) == 0x310);
static_assert(offsetof(Light, projector_name) == 0x360);
static_assert(offsetof(Light, shader_words) == 0x364);
static_assert(offsetof(Light, fade_distance) == 0x370);
static_assert(offsetof(Light, fade_length) == 0x374);
static_assert(offsetof(Light, first_texture) == 0x378);
static_assert(offsetof(Light, textures) == 0x380);
static_assert(offsetof(Light, texture_count) == 0x388);
static_assert(offsetof(Light, shadow_source) == 0x398);
static_assert(offsetof(Light, caster_list) == 0x3a0);
static_assert(offsetof(Light, list_index) == 0x3a8);
static_assert(offsetof(Light, shadow_index) == 0x3ac);
static_assert(offsetof(Light, cone_aspect) == 0x3b0);
static_assert(offsetof(Light, shadow_gain) == 0x3b4);

/// the picture a light throws
struct LightProjector {
    u8 unused_000[0x300];
    float matrix[0x10];
};
static_assert(offsetof(LightProjector, matrix) == 0x300);

/// the shadow side of a light, one per light with a shadow map
struct ShadowHolder {
    u8 unused_000[0x4];
    u32 mask_words[2];
    u8 unused_00c[0x84];
    float projection[0x10];
    float matrix[0x10];
    float shadow_matrix[0x10];
    u8 unused_150[0x88];
    u64 light; ///< the Light
};
static_assert(offsetof(ShadowHolder, mask_words) == 0x4);
static_assert(offsetof(ShadowHolder, projection) == 0x90);
static_assert(offsetof(ShadowHolder, matrix) == 0xd0);
static_assert(offsetof(ShadowHolder, shadow_matrix) == 0x110);
static_assert(offsetof(ShadowHolder, light) == 0x1d8);

} // namespace Core::Binding
