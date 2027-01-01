// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: light volume. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/shader_vector.h"

namespace Core::Binding {

struct SunRecord {
    u32 name_id;
    u32 on;
    u32 casts_shadow;
    u32 shadow_index;
    float colour[4]; ///< the fourth is the intensity
    float direction[4]; ///< to the sun
    float lod_value; ///< also scales the near cascade distances
    u32 shader_word;
    u8 unused_038[0x8];
};
static_assert(offsetof(SunRecord, name_id) == 0x0);
static_assert(offsetof(SunRecord, on) == 0x4);
static_assert(offsetof(SunRecord, casts_shadow) == 0x8);
static_assert(offsetof(SunRecord, shadow_index) == 0xc);
static_assert(offsetof(SunRecord, colour) == 0x10);
static_assert(offsetof(SunRecord, direction) == 0x20);
static_assert(offsetof(SunRecord, lod_value) == 0x30);
static_assert(offsetof(SunRecord, shader_word) == 0x34);
static_assert(sizeof(SunRecord) == 0x40);

/// one light, or one decal, of a view
struct LightVolume {
    u32 light_flags; ///< 2: has a shadow, 0x20: has a mask texture
    u32 lod_value;
    u32 shader_word;
    float shadow_shrink; ///< the shadow picture fills only 1 / this of its slot
    float cone_angle; ///< degrees; from a limit on it has no cone: a point light
    float shape_values[3];
    float colour[4]; ///< the fourth is the intensity
    float faded_colour[4]; ///< colour with the fade over distance
    float direction[4]; ///< against the way the light shines
    float cone_cosine; ///< of half the cone
    float cone_edge_scale; ///< 1 / (cosine where the fade starts - cone_cosine)
    float far_distance;
    float falloff; ///< the power of (1 - distance / radius)
    float nearest; ///< metres: closer by the light fades out
    float radius;
    u32 view_distance_word;
    float far_distance_again;
    float light_row[4];
    float shadow_colour[4];
    float light_matrix[0x10];
    float projection[0x10];
    float inverse_view_projection[0x10]; ///< the drawing also uses it as the projection of the light's own matrix
    float camera_view_projection[0x10]; ///< of the shadow camera; for a decal: its own matrix
    float camera_inverse_view_projection[0x10];
    u64 mask_texture; ///< address, counted; used with light_flags 0x20
    u64 light; ///< the light object it was made from
    u64 projector_object; ///< address, counted; fills in the last constants of the volume
    u8 unused_1e8[0x8];
};
static_assert(offsetof(LightVolume, light_flags) == 0x0);
static_assert(offsetof(LightVolume, lod_value) == 0x4);
static_assert(offsetof(LightVolume, shader_word) == 0x8);
static_assert(offsetof(LightVolume, shadow_shrink) == 0xc);
static_assert(offsetof(LightVolume, cone_angle) == 0x10);
static_assert(offsetof(LightVolume, shape_values) == 0x14);
static_assert(offsetof(LightVolume, colour) == 0x20);
static_assert(offsetof(LightVolume, faded_colour) == 0x30);
static_assert(offsetof(LightVolume, direction) == 0x40);
static_assert(offsetof(LightVolume, cone_cosine) == 0x50);
static_assert(offsetof(LightVolume, cone_edge_scale) == 0x54);
static_assert(offsetof(LightVolume, far_distance) == 0x58);
static_assert(offsetof(LightVolume, falloff) == 0x5c);
static_assert(offsetof(LightVolume, nearest) == 0x60);
static_assert(offsetof(LightVolume, radius) == 0x64);
static_assert(offsetof(LightVolume, view_distance_word) == 0x68);
static_assert(offsetof(LightVolume, far_distance_again) == 0x6c);
static_assert(offsetof(LightVolume, light_row) == 0x70);
static_assert(offsetof(LightVolume, shadow_colour) == 0x80);
static_assert(offsetof(LightVolume, light_matrix) == 0x90);
static_assert(offsetof(LightVolume, projection) == 0xd0);
static_assert(offsetof(LightVolume, inverse_view_projection) == 0x110);
static_assert(offsetof(LightVolume, camera_view_projection) == 0x150);
static_assert(offsetof(LightVolume, camera_inverse_view_projection) == 0x190);
static_assert(offsetof(LightVolume, mask_texture) == 0x1d0);
static_assert(offsetof(LightVolume, light) == 0x1d8);
static_assert(offsetof(LightVolume, projector_object) == 0x1e0);
static_assert(sizeof(LightVolume) == 0x1f0);

/// a light as the shaders get it
struct LightRecord {
    Matrix inverse_projection;
    float bounding_sphere[4]; ///< in view space
    float view_position[4]; ///< the last one is the range
    Float4 far_corners[4]; ///< in view space
    float zero_rows[8];
    float position[3];
    float range;
    Float4 vectors[3];
    float shape_values[3];
    u32 zero_after_shape;
    float shadow_weights[4]; ///< 1 in the entry of its shadow slot
    u32 has_shadow;
    u32 zero_after_has_shadow;
    u32 shadow_slot;
    u32 projector; ///< number of its projector texture
    float light_rows[0x10];
};
static_assert(offsetof(LightRecord, inverse_projection) == 0x0);
static_assert(offsetof(LightRecord, bounding_sphere) == 0x40);
static_assert(offsetof(LightRecord, view_position) == 0x50);
static_assert(offsetof(LightRecord, far_corners) == 0x60);
static_assert(offsetof(LightRecord, zero_rows) == 0xa0);
static_assert(offsetof(LightRecord, position) == 0xc0);
static_assert(offsetof(LightRecord, range) == 0xcc);
static_assert(offsetof(LightRecord, vectors) == 0xd0);
static_assert(offsetof(LightRecord, shape_values) == 0x100);
static_assert(offsetof(LightRecord, zero_after_shape) == 0x10c);
static_assert(offsetof(LightRecord, shadow_weights) == 0x110);
static_assert(offsetof(LightRecord, has_shadow) == 0x120);
static_assert(offsetof(LightRecord, zero_after_has_shadow) == 0x124);
static_assert(offsetof(LightRecord, shadow_slot) == 0x128);
static_assert(offsetof(LightRecord, projector) == 0x12c);
static_assert(offsetof(LightRecord, light_rows) == 0x130);
static_assert(sizeof(LightRecord) == 0x170);

/// the box of one decal in the decal vertex buffer
struct DecalVertices {
    Float4 vertices[0x24];
};
static_assert(offsetof(DecalVertices, vertices) == 0x0);
static_assert(sizeof(DecalVertices) == 0x240);

/// a point light, or a light probe, of a view
struct PointLightRecord {
    float colour[3];
    float nearest; ///< metres: closer by it gets no brighter
    float position[3];
    float radius;
    float through; ///< how much of it shines through thin surfaces
    float shine;   ///< how much of it is mirrored
    float falloff; ///< the power of (1 - distance / radius)
    u32 unused_02c;
    float shapes[8]; ///< two planes that cut its light off: a direction times radius / length, and how wide the edge is
    float cut_floor; ///< what is left of the light behind the planes
    float cut_both; ///< 0: lit where one of the planes lets it through; otherwise both have to, times this
    u64 spare_words;
};
static_assert(offsetof(PointLightRecord, colour) == 0x0);
static_assert(offsetof(PointLightRecord, nearest) == 0xc);
static_assert(offsetof(PointLightRecord, position) == 0x10);
static_assert(offsetof(PointLightRecord, radius) == 0x1c);
static_assert(offsetof(PointLightRecord, through) == 0x20);
static_assert(offsetof(PointLightRecord, shine) == 0x24);
static_assert(offsetof(PointLightRecord, falloff) == 0x28);
static_assert(offsetof(PointLightRecord, unused_02c) == 0x2c);
static_assert(offsetof(PointLightRecord, shapes) == 0x30);
static_assert(offsetof(PointLightRecord, cut_floor) == 0x50);
static_assert(offsetof(PointLightRecord, cut_both) == 0x54);
static_assert(offsetof(PointLightRecord, spare_words) == 0x58);
static_assert(sizeof(PointLightRecord) == 0x60);

/// a probe as the shaders get it; the first two rows change places
struct ProbeRecord {
    Float4 rows[6];
    u8 unused[0x20];
};
static_assert(offsetof(ProbeRecord, rows) == 0x0);
static_assert(offsetof(ProbeRecord, unused) == 0x60);
static_assert(sizeof(ProbeRecord) == 0x80);

/// an item of a view's list with a matrix
struct SceneItem {
    u8 unused_000[0xb0];
    Matrix matrix;
    u8 unused_0f0[0x30];
    float first_row[3];
    u8 unused_12c[0x114];
    float second_row[3];
    u8 unused_24c[0x4];
    float size;
    u8 unused_254[0x1c];
    float colour[4];
    u64 object; ///< the ItemObject
    u8 unused_288[0xc];
    float shader_number;
    u8 unused_298[0x8];
    u32 item_flags;
    u8 unused_2a4[0xc];
    float third_row[3];
    u8 unused_2bc[0x4];
    float fourth_row[4];
    s32 list_slot; ///< -1 = left out
    u32 buffer_index; ///< its place in the uploaded buffer
};
static_assert(offsetof(SceneItem, matrix) == 0xb0);
static_assert(offsetof(SceneItem, first_row) == 0x120);
static_assert(offsetof(SceneItem, second_row) == 0x240);
static_assert(offsetof(SceneItem, size) == 0x250);
static_assert(offsetof(SceneItem, colour) == 0x270);
static_assert(offsetof(SceneItem, object) == 0x280);
static_assert(offsetof(SceneItem, shader_number) == 0x294);
static_assert(offsetof(SceneItem, item_flags) == 0x2a0);
static_assert(offsetof(SceneItem, third_row) == 0x2b0);
static_assert(offsetof(SceneItem, fourth_row) == 0x2c0);
static_assert(offsetof(SceneItem, list_slot) == 0x2d0);
static_assert(offsetof(SceneItem, buffer_index) == 0x2d4);

struct ItemObject {
    u8 unused_000[0x68];
    u64 kind_record; ///< the ItemKind, 0 = kind counts
    u8 unused_070[0x14];
    u32 kind;
};
static_assert(offsetof(ItemObject, kind_record) == 0x68);
static_assert(offsetof(ItemObject, kind) == 0x84);

struct ItemKind {
    u8 unused_000[0x10];
    u32 kind;
};
static_assert(offsetof(ItemKind, kind) == 0x10);

/// an item as the shaders get it
struct ItemRecord {
    Matrix matrix;
    float first_row[3];
    float size;
    float second_row[3];
    float safe_size; ///< the size, never below a small floor
    float third_row[3];
    float size_again;
    float fourth_row[4];
    float colour[4];
    s32 list_slot;
    s32 packed_number; ///< SceneItem::shader_number as a whole number, with bit 16 set
    u32 is_marked; ///< bit 4 of SceneItem::item_flags
    u32 zero_at_end;
    u8 unused_0a0[0x60];
};
static_assert(offsetof(ItemRecord, matrix) == 0x0);
static_assert(offsetof(ItemRecord, first_row) == 0x40);
static_assert(offsetof(ItemRecord, size) == 0x4c);
static_assert(offsetof(ItemRecord, second_row) == 0x50);
static_assert(offsetof(ItemRecord, safe_size) == 0x5c);
static_assert(offsetof(ItemRecord, third_row) == 0x60);
static_assert(offsetof(ItemRecord, size_again) == 0x6c);
static_assert(offsetof(ItemRecord, fourth_row) == 0x70);
static_assert(offsetof(ItemRecord, colour) == 0x80);
static_assert(offsetof(ItemRecord, list_slot) == 0x90);
static_assert(offsetof(ItemRecord, packed_number) == 0x94);
static_assert(offsetof(ItemRecord, is_marked) == 0x98);
static_assert(offsetof(ItemRecord, zero_at_end) == 0x9c);
static_assert(sizeof(ItemRecord) == 0x100);

} // namespace Core::Binding
