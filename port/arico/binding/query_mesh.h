// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: query mesh. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct TriangleCorners {
    float first[4];
    float second[4];
    float third[4];
};
static_assert(offsetof(TriangleCorners, first) == 0x0);
static_assert(offsetof(TriangleCorners, second) == 0x10);
static_assert(offsetof(TriangleCorners, third) == 0x20);
static_assert(sizeof(TriangleCorners) == 0x30);

struct TriangleRecord {
    TriangleCorners corners;
    float normal[3];
    float plane_distance;
    u64 object; ///< address of the object it belongs to
    u64 other_object; ///< address of an object of the second class a body can stand on
    u32 frame_values[3]; ///< only handed on when the frame of a section is made; meaning not known
    s32 unset_index;
    u32 part; ///< part of the object; picks its surface
    u32 surface_mask;
    u8 unused_068[0x8];
};
static_assert(offsetof(TriangleRecord, corners) == 0x0);
static_assert(offsetof(TriangleRecord, normal) == 0x30);
static_assert(offsetof(TriangleRecord, plane_distance) == 0x3c);
static_assert(offsetof(TriangleRecord, frame_values) == 0x50);
static_assert(offsetof(TriangleRecord, object) == 0x40);
static_assert(offsetof(TriangleRecord, other_object) == 0x48);
static_assert(offsetof(TriangleRecord, unset_index) == 0x5c);
static_assert(offsetof(TriangleRecord, part) == 0x60);
static_assert(offsetof(TriangleRecord, surface_mask) == 0x64);
static_assert(sizeof(TriangleRecord) == 0x70);

/// triangle records sorted into a grid of cells
struct TriangleList {
    u64 pool; ///< address of the allocator; 0: the thread's
    GameArray records; ///< of TriangleRecord
    u64 grid; ///< address of the cells: each the address of a GameArray of record indices
    u8 unused_028[0x8];
    float box_min[4];
    float box_max[4];
    u32 cells[3]; ///< along x, y and z
    u8 unused_05c[0x4];
};
static_assert(offsetof(TriangleList, pool) == 0x0);
static_assert(offsetof(TriangleList, records) == 0x8);
static_assert(offsetof(TriangleList, grid) == 0x20);
static_assert(offsetof(TriangleList, box_min) == 0x30);
static_assert(offsetof(TriangleList, box_max) == 0x40);
static_assert(offsetof(TriangleList, cells) == 0x50);
static_assert(sizeof(TriangleList) == 0x60);

struct QueryContact {
    float position[4];
    u8 unused_010[0xa4];
    s32 triangle; ///< index; below 0: not usable
    u8 unused_0b8[0x8];
};
static_assert(offsetof(QueryContact, position) == 0x0);
static_assert(offsetof(QueryContact, triangle) == 0xb4);
static_assert(sizeof(QueryContact) == 0xc0);

/// the nodes found for one hit
struct NodeSlot {
    u32 active;
    s32 first;
    u32 count;
    u8 unused_00c[0x10];
};
static_assert(offsetof(NodeSlot, active) == 0x0);
static_assert(offsetof(NodeSlot, first) == 0x4);
static_assert(offsetof(NodeSlot, count) == 0x8);
static_assert(sizeof(NodeSlot) == 0x1c);

struct ProbeHit {
    u8 bytes[0x90];
};
static_assert(offsetof(ProbeHit, bytes) == 0x0);
static_assert(sizeof(ProbeHit) == 0x90);

struct QueryMesh {
    u8 unused_000[0x10];
    u64 body; ///< address of the QueryBody
    float radius;
    float box_reach;
    u8 unused_020[0x8];
    GameArray probes; ///< of Float4
    u32 surface_mask;
    u32 hit_settings[2];
    s32 chosen_probe; ///< below 0: all
    u32 query_group;
    u8 unused_054[0x1c];
    GameArray wanted_parts; ///< interned names
    u32 has_filters;
    u8 unused_08c[0x4];
    GameArray filters; ///< of SurfaceFilter
    GameArray object_filters;
    u32 stands;
    u32 may_attach;
    u32 sweeps;
    u32 collects_triangles;
    u32 turns;
    u8 unused_0d4[0xc];
    float direction[4]; ///< all zero: the body's heading is used
    u8 unused_0f0[0x8];
    u64 triangle_settings;
    u8 unused_100[0x10];
    u64 owner_word;
    u8 unused_118[0x8];
    u32 attached;
    u8 unused_124[0x3c];
    float attached_offset[3];
    u8 unused_16c[0x14];
    float attached_rotation[4];
    float rotation[4];
    float position[4];
    u32 triangle_changed;
    s32 triangle; ///< record the body stands on; -1: none
    GameArray hits; ///< of ProbeHit
    TriangleList triangles;
    GameArray nodes; ///< of QueryContact
    GameArray node_slots; ///< of NodeSlot, two for each hit
    u64 given_triangles; ///< address of the GivenTriangles
    u8 unused_268[0x28];
    u64 result_list;
};
static_assert(offsetof(QueryMesh, body) == 0x10);
static_assert(offsetof(QueryMesh, radius) == 0x18);
static_assert(offsetof(QueryMesh, box_reach) == 0x1c);
static_assert(offsetof(QueryMesh, probes) == 0x28);
static_assert(offsetof(QueryMesh, surface_mask) == 0x40);
static_assert(offsetof(QueryMesh, hit_settings) == 0x44);
static_assert(offsetof(QueryMesh, chosen_probe) == 0x4c);
static_assert(offsetof(QueryMesh, query_group) == 0x50);
static_assert(offsetof(QueryMesh, wanted_parts) == 0x70);
static_assert(offsetof(QueryMesh, has_filters) == 0x88);
static_assert(offsetof(QueryMesh, filters) == 0x90);
static_assert(offsetof(QueryMesh, object_filters) == 0xa8);
static_assert(offsetof(QueryMesh, stands) == 0xc0);
static_assert(offsetof(QueryMesh, may_attach) == 0xc4);
static_assert(offsetof(QueryMesh, sweeps) == 0xc8);
static_assert(offsetof(QueryMesh, collects_triangles) == 0xcc);
static_assert(offsetof(QueryMesh, turns) == 0xd0);
static_assert(offsetof(QueryMesh, direction) == 0xe0);
static_assert(offsetof(QueryMesh, triangle_settings) == 0xf8);
static_assert(offsetof(QueryMesh, owner_word) == 0x110);
static_assert(offsetof(QueryMesh, attached) == 0x120);
static_assert(offsetof(QueryMesh, attached_offset) == 0x160);
static_assert(offsetof(QueryMesh, attached_rotation) == 0x180);
static_assert(offsetof(QueryMesh, rotation) == 0x190);
static_assert(offsetof(QueryMesh, position) == 0x1a0);
static_assert(offsetof(QueryMesh, triangle_changed) == 0x1b0);
static_assert(offsetof(QueryMesh, triangle) == 0x1b4);
static_assert(offsetof(QueryMesh, hits) == 0x1b8);
static_assert(offsetof(QueryMesh, triangles) == 0x1d0);
static_assert(offsetof(QueryMesh, nodes) == 0x230);
static_assert(offsetof(QueryMesh, node_slots) == 0x248);
static_assert(offsetof(QueryMesh, given_triangles) == 0x260);
static_assert(offsetof(QueryMesh, result_list) == 0x290);

struct GivenTriangles {
    u8 unused_000[0x18];
    u32 count;
};
static_assert(offsetof(GivenTriangles, count) == 0x18);

struct QueryBody {
    u8 unused_000[0x10];
    float rotation[4];
    float position[4];
    u8 unused_030[0xf0];
    u64 triangles; ///< address of the BodyTriangles
    u8 unused_128[0x80];
    u64 stood_object; ///< address of the object the body stands on
    u8 unused_1b0[0x30];
    float heading[4];
    u8 unused_1f0[0x10];
    u32 stood_part;
    u8 unused_204[0x7c];
    float stand_rotation[4];
    float stand_offset[3];
};
static_assert(offsetof(QueryBody, rotation) == 0x10);
static_assert(offsetof(QueryBody, position) == 0x20);
static_assert(offsetof(QueryBody, triangles) == 0x120);
static_assert(offsetof(QueryBody, stood_object) == 0x1a8);
static_assert(offsetof(QueryBody, heading) == 0x1e0);
static_assert(offsetof(QueryBody, stood_part) == 0x200);
static_assert(offsetof(QueryBody, stand_rotation) == 0x280);
static_assert(offsetof(QueryBody, stand_offset) == 0x290);

struct BodyTriangles {
    u8 unused_000[0x10];
    u64 single_object; ///< address, used when there is no list of objects
    GameArray objects; ///< addresses
    u8 unused_030[0x18];
    GameArray triangles; ///< of BodyTriangle
};
static_assert(offsetof(BodyTriangles, single_object) == 0x10);
static_assert(offsetof(BodyTriangles, objects) == 0x18);
static_assert(offsetof(BodyTriangles, triangles) == 0x48);

struct BodyTriangle {
    TriangleCorners corners; ///< of the last step
    u8 unused_030[0x10];
    TriangleCorners current_corners;
    u8 unused_070[0x34];
    s32 object_index;
    u32 part;
    u8 unused_0ac[0x4];
};
static_assert(offsetof(BodyTriangle, corners) == 0x0);
static_assert(offsetof(BodyTriangle, current_corners) == 0x40);
static_assert(offsetof(BodyTriangle, object_index) == 0xa4);
static_assert(offsetof(BodyTriangle, part) == 0xa8);
static_assert(sizeof(BodyTriangle) == 0xb0);

struct SweptTriangle {
    TriangleCorners before;
    float before_plane[4];
    TriangleCorners now;
    float now_plane[4];
};
static_assert(offsetof(SweptTriangle, before) == 0x0);
static_assert(offsetof(SweptTriangle, before_plane) == 0x30);
static_assert(offsetof(SweptTriangle, now) == 0x40);
static_assert(offsetof(SweptTriangle, now_plane) == 0x70);
static_assert(sizeof(SweptTriangle) == 0x80);

struct SurfaceRayHit {
    float distance;
    u8 unused_004[0xc];
    float position[4];
    float normal[4];
    s32 triangle;
};
static_assert(offsetof(SurfaceRayHit, distance) == 0x0);
static_assert(offsetof(SurfaceRayHit, position) == 0x10);
static_assert(offsetof(SurfaceRayHit, normal) == 0x20);
static_assert(offsetof(SurfaceRayHit, triangle) == 0x30);

/// a section of a query mesh with its own probes
struct MeshSection {
    u8 unused_000[0xc];
    float radius;
    GameArray probes; ///< of Float4
    u32 surface_mask;
    u32 hit_settings[2];
    s32 chosen_probe; ///< below 0: all
    u64 mesh; ///< address of the QueryMesh
    s32 slot_index;
    u8 unused_044[0xc];
    float placement[4];
    u64 owner_word;
    u8 unused_068[0x8];
    s32 triangle;
    u32 on_later_node;
    u8 unused_078[0x8];
    float node_position[4];
    float frame[0xc];
    float direction[4];
    u8 unused_0d0[0x30];
    GameArray hits; ///< of ProbeHit
    GameArray nodes; ///< of QueryContact
    GameArray node_slots; ///< of NodeSlot, two for each hit
    u64 result_list;
};
static_assert(offsetof(MeshSection, radius) == 0xc);
static_assert(offsetof(MeshSection, probes) == 0x10);
static_assert(offsetof(MeshSection, surface_mask) == 0x28);
static_assert(offsetof(MeshSection, hit_settings) == 0x2c);
static_assert(offsetof(MeshSection, chosen_probe) == 0x34);
static_assert(offsetof(MeshSection, mesh) == 0x38);
static_assert(offsetof(MeshSection, slot_index) == 0x40);
static_assert(offsetof(MeshSection, placement) == 0x50);
static_assert(offsetof(MeshSection, owner_word) == 0x60);
static_assert(offsetof(MeshSection, triangle) == 0x70);
static_assert(offsetof(MeshSection, on_later_node) == 0x74);
static_assert(offsetof(MeshSection, node_position) == 0x80);
static_assert(offsetof(MeshSection, frame) == 0x90);
static_assert(offsetof(MeshSection, direction) == 0xc0);
static_assert(offsetof(MeshSection, hits) == 0x100);
static_assert(offsetof(MeshSection, nodes) == 0x118);
static_assert(offsetof(MeshSection, node_slots) == 0x130);
static_assert(offsetof(MeshSection, result_list) == 0x148);

struct SurfaceFilter {
    u32 kind; ///< index of the SurfaceKind
    u8 unused_004[0x4];
    GameArray part_names; ///< interned names; none: every part
    GameArray values;
    u32 hit_mask;
    u32 hit_mask_otherwise;
    u32 miss_mask;
    u32 miss_mask_otherwise;
};
static_assert(offsetof(SurfaceFilter, kind) == 0x0);
static_assert(offsetof(SurfaceFilter, part_names) == 0x8);
static_assert(offsetof(SurfaceFilter, values) == 0x20);
static_assert(offsetof(SurfaceFilter, hit_mask) == 0x38);
static_assert(offsetof(SurfaceFilter, hit_mask_otherwise) == 0x3c);
static_assert(offsetof(SurfaceFilter, miss_mask) == 0x40);
static_assert(offsetof(SurfaceFilter, miss_mask_otherwise) == 0x44);
static_assert(sizeof(SurfaceFilter) == 0x48);

/// where a surface value sits in its word
struct SurfaceKind {
    u8 unused_000[0x18];
    u8 shift;
    u8 unused_019[0x3];
    u8 width;
    u8 unused_01d[0xb];
};
static_assert(offsetof(SurfaceKind, shift) == 0x18);
static_assert(offsetof(SurfaceKind, width) == 0x1c);
static_assert(sizeof(SurfaceKind) == 0x28);

struct SurfaceComponent {
    u8 unused_000[0x38];
    u64 surface_data; ///< address of the SurfaceSet, or a VertexBuffer with one word for each triangle
};
static_assert(offsetof(SurfaceComponent, surface_data) == 0x38);

struct SurfaceSet {
    u8 unused_000[0x38];
    u64 source; ///< address of the SurfaceSource
    u32 source_state; ///< 1 or 2: the source is not used
    u8 unused_044[0xc];
    u64 values; ///< address of the own surface words
};
static_assert(offsetof(SurfaceSet, source) == 0x38);
static_assert(offsetof(SurfaceSet, source_state) == 0x40);
static_assert(offsetof(SurfaceSet, values) == 0x50);

struct SurfaceSource {
    u8 unused_000[0x20];
    u64 shared; ///< address of the SharedSurfaces
};
static_assert(offsetof(SurfaceSource, shared) == 0x20);

struct SharedSurfaces {
    u8 unused_000[0x30];
    u64 values; ///< address of the surface words
};
static_assert(offsetof(SharedSurfaces, values) == 0x30);

/// one ray hit as the GPU wrote it
struct RayHit {
    u8 unused_000[0xc];
    float distance;
    u8 unused_010[0x58];
    u16 test_index; ///< the ray's place in its group
    u16 group_index;
    u32 mesh_word; ///< high half: the mesh's place in the group; low half: handed to the group's filter
};
static_assert(offsetof(RayHit, distance) == 0xc);
static_assert(offsetof(RayHit, test_index) == 0x68);
static_assert(offsetof(RayHit, group_index) == 0x6a);
static_assert(offsetof(RayHit, mesh_word) == 0x6c);
static_assert(sizeof(RayHit) == 0x70);

} // namespace Core::Binding
