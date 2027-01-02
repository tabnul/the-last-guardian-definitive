// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: skeleton. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct SkinnedComponent {
    u8 unused_000[0x18];
    u64 class_record;
    u8 unused_020[0x18];
    u64 parent; ///< address; the search for the skeleton goes up this way
    u8 unused_040[0x248];
    GameArray bone_maps; ///< BoneMap
    u8 unused_2a0[0x10];
    u8 ready;
};
static_assert(offsetof(SkinnedComponent, class_record) == 0x18);
static_assert(offsetof(SkinnedComponent, parent) == 0x38);
static_assert(offsetof(SkinnedComponent, bone_maps) == 0x288);
static_assert(offsetof(SkinnedComponent, ready) == 0x2b0);

/// the bones one skinned mesh uses
struct BoneMap {
    u64 mesh; ///< address
    GameArray bone_indices; ///< u32 each
};
static_assert(offsetof(BoneMap, mesh) == 0x0);
static_assert(offsetof(BoneMap, bone_indices) == 0x8);
static_assert(sizeof(BoneMap) == 0x20);

struct BoneName {
    u32 name; ///< the first half of the 64-bit key
    u32 second_name; ///< the same id again
    u16 bone;
    u8 unused_00a[0x6];
    u64 next; ///< address
};
static_assert(offsetof(BoneName, name) == 0x0);
static_assert(offsetof(BoneName, second_name) == 0x4);
static_assert(offsetof(BoneName, bone) == 0x8);
static_assert(offsetof(BoneName, next) == 0x10);

/// starts with the fields of SceneNode
struct Bone {
    u8 unused_000[0x210];
    u32 name_key;
};
static_assert(offsetof(Bone, name_key) == 0x210);

/// an object of the scene that is skinned
struct SkinnedObject {
    u8 unused_000[0x28];
    u64 model;
    u8 unused_030[0x8];
    u32 flags;
    u8 unused_03c[0x44];
    u64 skin_buffers; ///< 0 and skin_ready 0: they are still to be made
    u8 unused_088[0x70];
    u64 skin; ///< the MeshSkin, 0 = none
    u8 unused_100[0x50];
    float root_place[4]; ///< where the root bone is
    s32 device_slot; ///< below 0: none taken yet
    u8 unused_164[0x4];
    u64 bone_matrices; ///< 4x4 floats each
    u32 matrix_count;
    u8 unused_174[0x14];
    u32 skin_bits; ///< 4 = the root bone's place is kept and a device slot taken
    u32 skin_ready; ///< not 0: its skin setup has run
    u8 unused_190[0x4];
    u32 skin_word; ///< 0 = its matrices are to be made again
    u32 blur_wanted; ///< goes with the primitive's stream 2
    u8 unused_19c[0x4];
    u32 animated_data; ///< with animated_wanted, both not 0: the primitive has its stream 8
    u32 animated_wanted;
    u8 unused_1a8[0x18];
    float root_places[2][4]; ///< the root bone's place, one for each of two frames
    u8 unused_1e0[0x10];
    u32 root_place_in_use; ///< which of root_places is written
    u8 unused_1f4[0x4];
    u64 primitive; ///< the MeshBuffer drawn with the skinned vertices, 0 = none
    u8 unused_200[0x8];
    u32 bounds_ready; ///< not 0: the bones' bounds are known
};
static_assert(offsetof(SkinnedObject, model) == 0x28);
static_assert(offsetof(SkinnedObject, flags) == 0x38);
static_assert(offsetof(SkinnedObject, skin_buffers) == 0x80);
static_assert(offsetof(SkinnedObject, skin) == 0xf8);
static_assert(offsetof(SkinnedObject, root_place) == 0x150);
static_assert(offsetof(SkinnedObject, device_slot) == 0x160);
static_assert(offsetof(SkinnedObject, bone_matrices) == 0x168);
static_assert(offsetof(SkinnedObject, matrix_count) == 0x170);
static_assert(offsetof(SkinnedObject, skin_bits) == 0x188);
static_assert(offsetof(SkinnedObject, skin_ready) == 0x18c);
static_assert(offsetof(SkinnedObject, skin_word) == 0x194);
static_assert(offsetof(SkinnedObject, blur_wanted) == 0x198);
static_assert(offsetof(SkinnedObject, animated_data) == 0x1a0);
static_assert(offsetof(SkinnedObject, animated_wanted) == 0x1a4);
static_assert(offsetof(SkinnedObject, root_places) == 0x1c0);
static_assert(offsetof(SkinnedObject, root_place_in_use) == 0x1f0);
static_assert(offsetof(SkinnedObject, primitive) == 0x1f8);
static_assert(offsetof(SkinnedObject, bounds_ready) == 0x208);

/// what SkinnedObject.skin points at
struct MeshSkin {
    u8 unused_000[0x48];
    u32 bone_count;
};
static_assert(offsetof(MeshSkin, bone_count) == 0x48);

/// an entry of a list of callbacks, with the data for its call inside
struct NodeCallback {
    u64 functions; ///< address of its function table
    u8 unused_008[0x8];
    u64 data; ///< what it calls with
    u8 unused_018[0x28];
    u64 target; ///< points at the object that holds the function, 0 = none
};
static_assert(offsetof(NodeCallback, functions) == 0x0);
static_assert(offsetof(NodeCallback, data) == 0x10);
static_assert(offsetof(NodeCallback, target) == 0x40);

/// the data of the callback that refreshes a model's nodes and marks one of its skins
struct SkinRefreshData {
    u8 unused_000[0x8];
    u64 mesh; ///< the SkinnedObject
    u64 root; ///< the SceneNode the walk starts at
};
static_assert(offsetof(SkinRefreshData, mesh) == 0x8);
static_assert(offsetof(SkinRefreshData, root) == 0x10);

/// "model of a skinned object"
struct SkinnedModel {
    u8 unused_000[0x21c];
    u32 morph_count; ///< not 0: the object needs a skin job
};
static_assert(offsetof(SkinnedModel, morph_count) == 0x21c);

} // namespace Core::Binding
