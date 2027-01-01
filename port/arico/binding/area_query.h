// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the question for the triangles around a place, and the parts of the collision world it is answered from. Known only from
// what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// what is asked and what came back
struct AreaQuery {
    u32 layers; ///< which layers count
    u32 which; ///< which things count, all bits set: every one
    GameArray records; ///< of AreaRecord
    GameArray things; ///< the AreaThings found in the box, counted
    u32 collect_anew; ///< set to 1 before the things are gathered again
    u32 boxes_made; ///< not 0: `boxes` belong to `records`
    float middle[4]; ///< of the asked box
    float half_size[4]; ///< of the asked box
    GameArray boxes; ///< of AreaBox, one for each record
};
static_assert(offsetof(AreaQuery, layers) == 0x0);
static_assert(offsetof(AreaQuery, which) == 0x4);
static_assert(offsetof(AreaQuery, records) == 0x8);
static_assert(offsetof(AreaQuery, things) == 0x20);
static_assert(offsetof(AreaQuery, collect_anew) == 0x38);
static_assert(offsetof(AreaQuery, boxes_made) == 0x3c);
static_assert(offsetof(AreaQuery, middle) == 0x40);
static_assert(offsetof(AreaQuery, half_size) == 0x50);
static_assert(offsetof(AreaQuery, boxes) == 0x60);

/// one triangle of the answer
struct AreaRecord {
    float first_corner[4];
    float second_corner[4];
    float third_corner[3];
    float box_word; ///< copied into the fourth number of both corners of the record's box
    float fourth_corner[4]; ///< counts only with has_fourth
    u32 has_fourth;
    u32 triangle; ///< the triangle's number
    u64 layers; ///< its layers and whom it meets
    u64 flags; ///< its flags, the material in the upper half
    u64 owner; ///< the SurfaceOwner, counted
};
static_assert(offsetof(AreaRecord, first_corner) == 0x0);
static_assert(offsetof(AreaRecord, second_corner) == 0x10);
static_assert(offsetof(AreaRecord, third_corner) == 0x20);
static_assert(offsetof(AreaRecord, box_word) == 0x2c);
static_assert(offsetof(AreaRecord, fourth_corner) == 0x30);
static_assert(offsetof(AreaRecord, has_fourth) == 0x40);
static_assert(offsetof(AreaRecord, triangle) == 0x44);
static_assert(offsetof(AreaRecord, layers) == 0x48);
static_assert(offsetof(AreaRecord, flags) == 0x50);
static_assert(offsetof(AreaRecord, owner) == 0x58);
static_assert(sizeof(AreaRecord) == 0x60);

struct AreaBox {
    float low[3];
    float low_word; ///< AreaRecord::box_word
    float high[3];
    float high_word; ///< AreaRecord::box_word
};
static_assert(offsetof(AreaBox, low) == 0x0);
static_assert(offsetof(AreaBox, low_word) == 0xc);
static_assert(offsetof(AreaBox, high) == 0x10);
static_assert(offsetof(AreaBox, high_word) == 0x1c);
static_assert(sizeof(AreaBox) == 0x20);

/// the job that asks anew around a place
struct AreaErrand {
    u8 unused_000[0x10];
    float middle[4];
    float half_size; ///< the same on all axes
    u8 unused_024[0x4];
    u64 query; ///< the AreaQuery
};
static_assert(offsetof(AreaErrand, middle) == 0x10);
static_assert(offsetof(AreaErrand, half_size) == 0x20);
static_assert(offsetof(AreaErrand, query) == 0x28);

/// a thing found in the box
struct AreaThing {
    u8 unused_000[0x48];
    u64 entry; ///< the CollisionEntry
    u8 unused_050[0x18];
    u64 shape; ///< the AreaThingShape, 0 = none
    u8 unused_070[0x38];
    u32 groups; ///< matched against AreaQuery::which
};
static_assert(offsetof(AreaThing, entry) == 0x48);
static_assert(offsetof(AreaThing, shape) == 0x68);
static_assert(offsetof(AreaThing, groups) == 0xa8);

struct CollisionEntry {
    u8 unused_000[0x34];
    s32 body_number; ///< place in CollisionWorld::bodies
};
static_assert(offsetof(CollisionEntry, body_number) == 0x34);

struct AreaThingShape {
    u8 unused_000[0xb0];
    u32 kind; ///< 5 and 6 are asked
};
static_assert(offsetof(AreaThingShape, kind) == 0xb0);

struct CollisionWorld {
    u8 unused_000[0x20];
    u64 bodies; ///< a row of CollisionBody
    u8 unused_028[0x190];
    u64 queries; ///< the CollisionQuerySetup
    u8 unused_1c0[0x4f8];
    u64 codec; ///< object whose class is checked
};
static_assert(offsetof(CollisionWorld, bodies) == 0x20);
static_assert(offsetof(CollisionWorld, queries) == 0x1b8);
static_assert(offsetof(CollisionWorld, codec) == 0x6b8);

struct CollisionQuerySetup {
    u8 unused_000[0x568];
    u64 filter; ///< object whose class is checked
};
static_assert(offsetof(CollisionQuerySetup, filter) == 0x568);

struct CollisionBody {
    float matrix[0x10]; ///< three columns and the place
    u8 unused_040[0x4];
    u32 filter_word;
    u64 shape;
    u8 unused_050[0x38];
    u64 description; ///< the BodyDescription, 0 = none
};
static_assert(offsetof(CollisionBody, matrix) == 0x0);
static_assert(offsetof(CollisionBody, filter_word) == 0x44);
static_assert(offsetof(CollisionBody, shape) == 0x48);
static_assert(offsetof(CollisionBody, description) == 0x88);
static_assert(sizeof(CollisionBody) == 0x90);

struct BodyDescription {
    u8 unused_000[0x20];
    u64 owner; ///< the SurfaceOwner, 0 = none
};
static_assert(offsetof(BodyDescription, owner) == 0x20);

/// the counted object a triangle's record names
struct SurfaceOwner {
    u8 unused_000[0x5c];
    u32 layers; ///< read together with `meets` as one 64-bit value for a record
    u32 meets;
    u8 unused_064[0x4];
    u64 kind_record; ///< the SurfaceOwnerKind, 0 = none
};
static_assert(offsetof(SurfaceOwner, layers) == 0x5c);
static_assert(offsetof(SurfaceOwner, meets) == 0x60);
static_assert(offsetof(SurfaceOwner, kind_record) == 0x68);

struct SurfaceOwnerKind {
    u8 unused_000[0x80];
    u32 kind; ///< picks flags of the owner's records
};
static_assert(offsetof(SurfaceOwnerKind, kind) == 0x80);

/// a shape made of parts
struct CompoundShape {
    u8 unused_000[0x12];
    u8 part_number_bits;
    u8 unused_013[0x4d];
    u64 parts; ///< a row of CompoundPart
    u8 unused_068[0x50];
    u64 tree; ///< the TriangleTree over the parts
};
static_assert(offsetof(CompoundShape, part_number_bits) == 0x12);
static_assert(offsetof(CompoundShape, parts) == 0x60);
static_assert(offsetof(CompoundShape, tree) == 0xb8);

struct CompoundPart {
    float first_column[3];
    u32 flags; ///< bit 2: is turned, bit 3: has a size, bit 6: counts
    float other_columns[8];
    float place[4];
    float scale[4];
    u64 shape;
    u16 tag; ///< makes the part's filter word
    u8 unused_05a[0x26];
};
static_assert(offsetof(CompoundPart, first_column) == 0x0);
static_assert(offsetof(CompoundPart, flags) == 0xc);
static_assert(offsetof(CompoundPart, other_columns) == 0x10);
static_assert(offsetof(CompoundPart, place) == 0x30);
static_assert(offsetof(CompoundPart, scale) == 0x40);
static_assert(offsetof(CompoundPart, shape) == 0x50);
static_assert(offsetof(CompoundPart, tag) == 0x58);
static_assert(sizeof(CompoundPart) == 0x80);

/// a shape made of triangles
struct TriangleShape {
    u8 unused_000[0x12];
    u8 triangle_number_bits;
    u8 kind; ///< 2 = the one we read ourselves
    u8 unused_014[0x4c];
    u64 geometry; ///< the TriangleGeometry
    u64 tree; ///< the TriangleTree over the triangles
    u64 surfaces; ///< the TriangleSurfaces, the game's own data
};
static_assert(offsetof(TriangleShape, triangle_number_bits) == 0x12);
static_assert(offsetof(TriangleShape, kind) == 0x13);
static_assert(offsetof(TriangleShape, geometry) == 0x60);
static_assert(offsetof(TriangleShape, tree) == 0x68);
static_assert(offsetof(TriangleShape, surfaces) == 0x70);

struct TriangleGeometry {
    u64 functions;
    u8 unused_008[0x10];
    u64 corners; ///< a row of MeshCorner
    u64 triangles; ///< a row of MeshTriangle
};
static_assert(offsetof(TriangleGeometry, functions) == 0x0);
static_assert(offsetof(TriangleGeometry, corners) == 0x18);
static_assert(offsetof(TriangleGeometry, triangles) == 0x20);

struct TriangleSurfaces {
    u8 unused_000[0x20];
    u64 triangles; ///< a row of MeshTriangle, the same ones as the geometry's
    u8 unused_028[0x4];
    u32 count;
};
static_assert(offsetof(TriangleSurfaces, triangles) == 0x20);
static_assert(offsetof(TriangleSurfaces, count) == 0x2c);

struct MeshCorner {
    float position[3];
};
static_assert(offsetof(MeshCorner, position) == 0x0);
static_assert(sizeof(MeshCorner) == 0xc);

struct MeshTriangle {
    u16 corners[3];
    s16 material; ///< -1: none
    u32 flags;
    u32 layers; ///< read together with `meets` as one 64-bit value for a record
    u32 meets;
};
static_assert(offsetof(MeshTriangle, corners) == 0x0);
static_assert(offsetof(MeshTriangle, material) == 0x6);
static_assert(offsetof(MeshTriangle, flags) == 0x8);
static_assert(offsetof(MeshTriangle, layers) == 0xc);
static_assert(offsetof(MeshTriangle, meets) == 0x10);
static_assert(sizeof(MeshTriangle) == 0x14);

/// a tree of boxes
struct TriangleTree {
    u8 unused_000[0x10];
    u64 nodes; ///< a row of TriangleTreeNode
    u32 count;
    u8 unused_01c[0x4];
    float low[4];
    float high[4];
    u8 unused_040[0x8];
    u64 wide; ///< the WideTriangleTree, of the tree over a shape's triangles
};
static_assert(offsetof(TriangleTree, nodes) == 0x10);
static_assert(offsetof(TriangleTree, count) == 0x18);
static_assert(offsetof(TriangleTree, low) == 0x20);
static_assert(offsetof(TriangleTree, high) == 0x30);
static_assert(offsetof(TriangleTree, wide) == 0x48);

struct TriangleTreeNode {
    u8 steps[3]; ///< per axis, low and high half: how far inside the parent's box
    u8 flags; ///< bit 7: has children; the rest: upper bits of `data`
    u16 data; ///< a leaf's number, or how far behind the second child lies
};
static_assert(offsetof(TriangleTreeNode, steps) == 0x0);
static_assert(offsetof(TriangleTreeNode, flags) == 0x3);
static_assert(offsetof(TriangleTreeNode, data) == 0x4);
static_assert(sizeof(TriangleTreeNode) == 0x6);

/// the second kind of tree a shape may have
struct WideTriangleTree {
    u8 unused_000[0x70];
    float low[4];
    float high[4];
};
static_assert(offsetof(WideTriangleTree, low) == 0x70);
static_assert(offsetof(WideTriangleTree, high) == 0x80);

} // namespace Core::Binding
