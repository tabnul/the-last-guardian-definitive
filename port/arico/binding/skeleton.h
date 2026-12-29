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
    u8 unused_03c[0xbc];
    u64 skin; ///< 0 = none
    u8 unused_100[0x8c];
    u32 skin_ready; ///< not 0: its skin setup has run
    u8 unused_190[0x4];
    u32 skin_word;
};
static_assert(offsetof(SkinnedObject, model) == 0x28);
static_assert(offsetof(SkinnedObject, flags) == 0x38);
static_assert(offsetof(SkinnedObject, skin) == 0xf8);
static_assert(offsetof(SkinnedObject, skin_ready) == 0x18c);
static_assert(offsetof(SkinnedObject, skin_word) == 0x194);

/// "model of a skinned object"
struct SkinnedModel {
    u8 unused_000[0x21c];
    u32 morph_count; ///< not 0: the object needs a skin job
};
static_assert(offsetof(SkinnedModel, morph_count) == 0x21c);

} // namespace Core::Binding
