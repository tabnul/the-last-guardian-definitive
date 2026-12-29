// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: occluder. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// starts with the fields of SceneNode
struct SceneOccluder {
    u8 unused_000[0x238];
    u64 mesh; ///< address of the DrawItem its shape is taken from
    u32 mesh_ready; ///< not 0: the arrays below are made
    u8 unused_244[0x4];
    GameArray vertices; ///< 16 bytes each
    GameArray face_planes; ///< 16 bytes each
    GameArray faces; ///< OccluderFace
    GameArray edges; ///< OccluderEdge
    float push_out; ///< distance the planes are moved outward
    float volume_result; ///< 1: a volume was made, 0: not, -1: the eye is inside
};
static_assert(offsetof(SceneOccluder, mesh) == 0x238);
static_assert(offsetof(SceneOccluder, mesh_ready) == 0x240);
static_assert(offsetof(SceneOccluder, vertices) == 0x248);
static_assert(offsetof(SceneOccluder, face_planes) == 0x260);
static_assert(offsetof(SceneOccluder, faces) == 0x278);
static_assert(offsetof(SceneOccluder, edges) == 0x290);
static_assert(offsetof(SceneOccluder, push_out) == 0x2a8);
static_assert(offsetof(SceneOccluder, volume_result) == 0x2ac);

struct OccluderFace {
    u32 vertices[3];
    u32 plane;
};
static_assert(offsetof(OccluderFace, vertices) == 0x0);
static_assert(offsetof(OccluderFace, plane) == 0xc);
static_assert(sizeof(OccluderFace) == 0x10);

struct OccluderEdge {
    u32 from_vertex;
    u32 to_vertex;
    u32 face;
    u32 other_face;
};
static_assert(offsetof(OccluderEdge, from_vertex) == 0x0);
static_assert(offsetof(OccluderEdge, to_vertex) == 0x4);
static_assert(offsetof(OccluderEdge, face) == 0x8);
static_assert(offsetof(OccluderEdge, other_face) == 0xc);
static_assert(sizeof(OccluderEdge) == 0x10);

/// what an occluder hides from the eye of a view
struct OccluderVolume {
    GameArray planes; ///< 16 bytes each
    GameArray openings; ///< OccluderOpening
    u64 occluder; ///< address
};
static_assert(offsetof(OccluderVolume, planes) == 0x0);
static_assert(offsetof(OccluderVolume, openings) == 0x18);
static_assert(offsetof(OccluderVolume, occluder) == 0x30);
static_assert(sizeof(OccluderVolume) == 0x38);

/// a hole in an occluder
struct OccluderOpening {
    GameArray planes; ///< 16 bytes each
    u64 object; ///< address
};
static_assert(offsetof(OccluderOpening, planes) == 0x0);
static_assert(offsetof(OccluderOpening, object) == 0x18);
static_assert(sizeof(OccluderOpening) == 0x20);

/// one vertex of the mesh an occluder is made from: only the position is read
struct OccluderVertex {
    float position[3];
    u8 unused_0c[0x14];
};
static_assert(offsetof(OccluderVertex, position) == 0x0);
static_assert(sizeof(OccluderVertex) == 0x20);

} // namespace Core::Binding
