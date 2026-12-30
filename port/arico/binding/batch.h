// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: batch. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// draws one or more instances of a model
struct BatchHead {
    float bounds[8];
    u64 mesh_buffer; ///< address of its MeshBuffer
    u64 skinned_source; ///< address of the MeshBuffer with the skinned vertices
    u64 carried_from_item; ///< DrawItem's value of the same name
    u64 shared_node; ///< set when the item is drawn by an InstanceSystem (or draws itself)
    u64 extra_vertex_buffer; ///< address of a VertexBuffer
    u64 instance_source; ///< address of a MeshInstance; it can change the vertex shader
    u64 decal_source;
    u64 parts; ///< address of its InstanceRecord entries
    u32 base_vertex;
    u16 part_count;
    /// 1: also in one of the view's extra lists, 2: skinned or shared (not drawn by the depth passes), 4: stencil bit, 8:
    /// visibility tested
    u16 batch_flags;
    u64 scene_slot; ///< address of its SceneSlot
    u64 object; ///< address of the DrawItem, counted
    u8 unused_078[0x8];
};
static_assert(offsetof(BatchHead, bounds) == 0x0);
static_assert(offsetof(BatchHead, mesh_buffer) == 0x20);
static_assert(offsetof(BatchHead, skinned_source) == 0x28);
static_assert(offsetof(BatchHead, carried_from_item) == 0x30);
static_assert(offsetof(BatchHead, shared_node) == 0x38);
static_assert(offsetof(BatchHead, extra_vertex_buffer) == 0x40);
static_assert(offsetof(BatchHead, instance_source) == 0x48);
static_assert(offsetof(BatchHead, decal_source) == 0x50);
static_assert(offsetof(BatchHead, parts) == 0x58);
static_assert(offsetof(BatchHead, base_vertex) == 0x60);
static_assert(offsetof(BatchHead, part_count) == 0x64);
static_assert(offsetof(BatchHead, batch_flags) == 0x66);
static_assert(offsetof(BatchHead, scene_slot) == 0x68);
static_assert(offsetof(BatchHead, object) == 0x70);
static_assert(sizeof(BatchHead) == 0x80);

/// the triangles of a batch that share a material
struct InstanceRecord {
    u8 unused_000[0x4];
    float colour_scale;
    u64 texture;
    u32 first_index;
    u32 primitive_count; ///< for fur: the number of layers
    u64 material; ///< address
    u8 primitive_kind;
    u8 blend_bits;
    u8 unused_022[0x2];
    s32 stored_variant;
    u64 part_data; ///< address of what belongs to this part: the MeshPart, the PartDrawData or the TransformHistory, by the kind of batch
    u32 not_ready; ///< the material's render object cannot draw yet
    u8 unused_034[0x4];
};
static_assert(offsetof(InstanceRecord, colour_scale) == 0x4);
static_assert(offsetof(InstanceRecord, texture) == 0x8);
static_assert(offsetof(InstanceRecord, first_index) == 0x10);
static_assert(offsetof(InstanceRecord, primitive_count) == 0x14);
static_assert(offsetof(InstanceRecord, material) == 0x18);
static_assert(offsetof(InstanceRecord, primitive_kind) == 0x20);
static_assert(offsetof(InstanceRecord, blend_bits) == 0x21);
static_assert(offsetof(InstanceRecord, stored_variant) == 0x24);
static_assert(offsetof(InstanceRecord, part_data) == 0x28);
static_assert(offsetof(InstanceRecord, not_ready) == 0x30);
static_assert(sizeof(InstanceRecord) == 0x38);

struct PartSortKey {
    u32 batch_group; ///< of the six kinds of batches an object is split into; ~0: not drawn
    u8 unused_004[0x4];
    u64 geometry; ///< address of the PartGeometry
    u64 material; ///< address
};
static_assert(offsetof(PartSortKey, batch_group) == 0x0);
static_assert(offsetof(PartSortKey, geometry) == 0x8);
static_assert(offsetof(PartSortKey, material) == 0x10);
static_assert(sizeof(PartSortKey) == 0x18);

/// the place of an item in the world, as shader constants
struct SceneSlot {
    u8 unused_000[0x130];
    u64 buffer; ///< address of a MappedBuffer
    u8 unused_138[0x8];
};
static_assert(offsetof(SceneSlot, buffer) == 0x130);
static_assert(sizeof(SceneSlot) == 0x140);

/// what the shaders read of one object
struct ObjectValues {
    u8 unused_000[0x10];
    float world_view_projection[0x10];
    float world_matrix[0x10];
    float world_view[0x10];
    u32 first_vertex;
    u32 shade_word;
    u32 item_word;
    u8 unused_0dc[0x4];
    float previous_world_matrix[0x10];
    float inverse_scale[4]; ///< of the three axes
};
static_assert(offsetof(ObjectValues, world_view_projection) == 0x10);
static_assert(offsetof(ObjectValues, world_matrix) == 0x50);
static_assert(offsetof(ObjectValues, world_view) == 0x90);
static_assert(offsetof(ObjectValues, first_vertex) == 0xd0);
static_assert(offsetof(ObjectValues, shade_word) == 0xd4);
static_assert(offsetof(ObjectValues, item_word) == 0xd8);
static_assert(offsetof(ObjectValues, previous_world_matrix) == 0xe0);
static_assert(offsetof(ObjectValues, inverse_scale) == 0x120);
static_assert(sizeof(ObjectValues) == 0x130);

/// a shared object of the frame, in a linked list
struct SharedObjectNode {
    u64 next; ///< address of a SharedObjectNode
    u64 shared_object; ///< address of the SharedObject
    u64 last_batch; ///< address of the BatchHead
};
static_assert(offsetof(SharedObjectNode, next) == 0x0);
static_assert(offsetof(SharedObjectNode, shared_object) == 0x8);
static_assert(offsetof(SharedObjectNode, last_batch) == 0x10);
static_assert(sizeof(SharedObjectNode) == 0x18);

struct OccluderTriangles {
    u32 corner_count; ///< of the occluder itself
    u32 opening_corner_count; ///< of its openings, after them
    u64 corners; ///< address, 16 bytes each
};
static_assert(offsetof(OccluderTriangles, corner_count) == 0x0);
static_assert(offsetof(OccluderTriangles, opening_corner_count) == 0x4);
static_assert(offsetof(OccluderTriangles, corners) == 0x8);
static_assert(sizeof(OccluderTriangles) == 0x10);

/// what the passes look up for one part
struct PartDrawData {
    u8 unused_000[0x40];
    u64 colour_variant; ///< for the G-buffer
    u64 depth_variant;
    u8 unused_050[0x18];
    u64 visibility_nodes[8];
};
static_assert(offsetof(PartDrawData, colour_variant) == 0x40);
static_assert(offsetof(PartDrawData, depth_variant) == 0x48);
static_assert(offsetof(PartDrawData, visibility_nodes) == 0x68);

struct VisibilityEntry {
    u8 unused_000[0x8];
    u32 state; ///< 2 = hidden
    u8 unused_00c[0x4];
    u64 next;
};
static_assert(offsetof(VisibilityEntry, state) == 0x8);
static_assert(offsetof(VisibilityEntry, next) == 0x10);

struct VertexModifier {
    u8 unused_000[0x40];
    u64 variants;
};
static_assert(offsetof(VertexModifier, variants) == 0x40);

/// which entries of the transform buffer an object used in the last frames, 0xffffffff = none
struct TransformHistory {
    u8 unused_000[0xc8];
    u32 current_slot;
    u32 frame; ///< the last one it was brought up to date in
    u32 last_slot;
    u32 last_frame;
    u32 previous_slot; ///< the one before last_slot
    u32 previous_frame;
};
static_assert(offsetof(TransformHistory, current_slot) == 0xc8);
static_assert(offsetof(TransformHistory, frame) == 0xcc);
static_assert(offsetof(TransformHistory, last_slot) == 0xd0);
static_assert(offsetof(TransformHistory, last_frame) == 0xd4);
static_assert(offsetof(TransformHistory, previous_slot) == 0xd8);
static_assert(offsetof(TransformHistory, previous_frame) == 0xdc);

} // namespace Core::Binding
