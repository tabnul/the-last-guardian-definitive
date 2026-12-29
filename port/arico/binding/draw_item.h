// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: draw item. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// one draw object; the instanced groups have the same layout
struct DrawItem {
    u8 unused_000[0xc];
    u32 name_id;
    u8 unused_010[0x8];
    u64 class_record; ///< address
    u8 unused_020[0x8];
    u64 node; ///< address of its SceneNode
    u32 live; ///< not 0: takes part; culling reads it with draw_kind as one 64-bit word
    u32 draw_kind; ///< 1: skinned
    u32 draw_flags; ///< 0x40: no extra vertex buffer, 0x40000: always skinned, 0x101: hidden
    u8 unused_03c[0x4];
    u8 pass_kind; ///< kinds 2, 3, 6 and 7 give the batch flag 4
    u8 unused_041[0x7];
    u32 category; ///< which draw list it goes to
    u8 unused_04c[0x4];
    u32 first_vertex; ///< added to every index of its parts
    u32 first_index;
    u8 unused_058[0x4];
    u32 index_count;
    u8 unused_060[0x4];
    u32 constant_word;
    GameArray parts; ///< addresses of MeshPart
    u64 model; ///< address of its MeshBuffer
    u64 preferred_model; ///< used instead of model when set
    u64 carried_to_batch;
    u64 instance_source; ///< address; the source's first object owns the shared slot
    u64 shared_object; ///< address; objects with one are drawn through its node
    u64 extra_vertex_buffer; ///< address of a VertexBuffer; used when it has as many vertices as the model
    u32 lod_mask;
    u8 unused_0b4[0xc];
    float local_box[8]; ///< low and high corner
    GameArray lod_lists; ///< addresses of LodPartList
    u64 skeleton_key; ///< of a skinned object: finds its bone map
    u32 skin_slot_flags; ///< read together with skin_slot_index as one 64-bit key: the skinned object it belongs to
    u32 skin_slot_index;
    u8 unused_108[0x8];
    u8 skin_slot_value[0x10];
    u8 unused_120[0x40];
    u32 shade_word;
    u8 unused_164[0x20];
    u32 bounds_frame; ///< frame number the skinned bounds were last made
    u32 forced_views; ///< top bit: in once whatever the test says
    u32 skinned_this_frame; ///< not 0: its skinned vertices are there
    u8 unused_190[0x50];
    u64 skinned_buffers[2]; ///< the MeshBuffers, one a frame in turn
    u32 skinned_buffer_index; ///< the entry of skinned_buffers for this frame
    u8 unused_1f4[0xc];
    GameArray bone_spheres; ///< 16 bytes each: centre and radius
};
static_assert(offsetof(DrawItem, name_id) == 0xc);
static_assert(offsetof(DrawItem, class_record) == 0x18);
static_assert(offsetof(DrawItem, node) == 0x28);
static_assert(offsetof(DrawItem, live) == 0x30);
static_assert(offsetof(DrawItem, draw_kind) == 0x34);
static_assert(offsetof(DrawItem, draw_flags) == 0x38);
static_assert(offsetof(DrawItem, pass_kind) == 0x40);
static_assert(offsetof(DrawItem, category) == 0x48);
static_assert(offsetof(DrawItem, first_vertex) == 0x50);
static_assert(offsetof(DrawItem, first_index) == 0x54);
static_assert(offsetof(DrawItem, index_count) == 0x5c);
static_assert(offsetof(DrawItem, constant_word) == 0x64);
static_assert(offsetof(DrawItem, parts) == 0x68);
static_assert(offsetof(DrawItem, model) == 0x80);
static_assert(offsetof(DrawItem, preferred_model) == 0x88);
static_assert(offsetof(DrawItem, carried_to_batch) == 0x90);
static_assert(offsetof(DrawItem, instance_source) == 0x98);
static_assert(offsetof(DrawItem, shared_object) == 0xa0);
static_assert(offsetof(DrawItem, extra_vertex_buffer) == 0xa8);
static_assert(offsetof(DrawItem, lod_mask) == 0xb0);
static_assert(offsetof(DrawItem, local_box) == 0xc0);
static_assert(offsetof(DrawItem, lod_lists) == 0xe0);
static_assert(offsetof(DrawItem, skeleton_key) == 0xf8);
static_assert(offsetof(DrawItem, skin_slot_flags) == 0x100);
static_assert(offsetof(DrawItem, skin_slot_index) == 0x104);
static_assert(offsetof(DrawItem, skin_slot_value) == 0x110);
static_assert(offsetof(DrawItem, shade_word) == 0x160);
static_assert(offsetof(DrawItem, bounds_frame) == 0x184);
static_assert(offsetof(DrawItem, forced_views) == 0x188);
static_assert(offsetof(DrawItem, skinned_this_frame) == 0x18c);
static_assert(offsetof(DrawItem, skinned_buffers) == 0x1e0);
static_assert(offsetof(DrawItem, skinned_buffer_index) == 0x1f0);
static_assert(offsetof(DrawItem, bone_spheres) == 0x200);

/// one material part of a mesh
struct MeshPart {
    u8 unused_000[0x28];
    u64 material; ///< address
    u8 unused_030[0x8];
    u64 override_material; ///< address; used instead of material when set
    u8 unused_040[0x10];
    u64 material_source; ///< address of its PartGeometry, which leads to the material
    u8 primitive_kind;
    u8 unused_059[0x3];
    u32 first_index;
    u32 triangle_count;
};
static_assert(offsetof(MeshPart, material) == 0x28);
static_assert(offsetof(MeshPart, override_material) == 0x38);
static_assert(offsetof(MeshPart, material_source) == 0x50);
static_assert(offsetof(MeshPart, primitive_kind) == 0x58);
static_assert(offsetof(MeshPart, first_index) == 0x5c);
static_assert(offsetof(MeshPart, triangle_count) == 0x60);

struct IndexInfo {
    u8 unused_000[0x44];
    u32 stride;
    u8 unused_048[0x10];
    u32 bytes;
};
static_assert(offsetof(IndexInfo, stride) == 0x44);
static_assert(offsetof(IndexInfo, bytes) == 0x58);

/// the particle indices; it holds its GPU buffer itself
struct ParticleIndexBuffer {
    u8 unused_000[0x38];
    u64 gpu_buffer; ///< the GpuBuffer, 0 = not made yet
    u8 unused_040[0x8];
    u32 index_count;
};
static_assert(offsetof(ParticleIndexBuffer, gpu_buffer) == 0x38);
static_assert(offsetof(ParticleIndexBuffer, index_count) == 0x48);

/// a draw object of the class that carries its own sort order in the place of skeleton_key
struct SortedDrawItem {
    u8 unused_000[0xfc];
    float sort_order;
};
static_assert(offsetof(SortedDrawItem, sort_order) == 0xfc);

/// the parts of one level of detail
struct LodPartList {
    u8 unused_000[0x28];
    GameArray parts; ///< addresses of MeshPart
};
static_assert(offsetof(LodPartList, parts) == 0x28);

/// one entry of a view's draw lists
struct DrawListEntry {
    u64 object; ///< address of the DrawItem
    float distance; ///< sort key: distance to the eye, or the object's own order
    u8 unused_00c[0x4];
};
static_assert(offsetof(DrawListEntry, object) == 0x0);
static_assert(offsetof(DrawListEntry, distance) == 0x8);
static_assert(sizeof(DrawListEntry) == 0x10);

struct InstanceSource {
    u8 unused_000[0x38];
    u64 first_object; ///< address of the DrawItem that owns the shared slot
};
static_assert(offsetof(InstanceSource, first_object) == 0x38);

struct SharedObject {
    u8 unused_000[0x50];
    float bounds[8];
};
static_assert(offsetof(SharedObject, bounds) == 0x50);

} // namespace Core::Binding
