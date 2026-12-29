// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: object manager. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct ObjectManager {
    u8 unused_000[0x10];
    GameArray queued; ///< addresses of objects not filed yet
    u64 buckets[0x100]; ///< addresses of the first ObjectBucket
};
static_assert(offsetof(ObjectManager, queued) == 0x10);
static_assert(offsetof(ObjectManager, buckets) == 0x28);

struct ObjectBucket {
    u32 name; ///< interned name
    u32 second_name; ///< interned name
    u64 objects; ///< address of a GameArray with the addresses of ManagedObject
    u64 next; ///< address of the next bucket
};
static_assert(offsetof(ObjectBucket, name) == 0x0);
static_assert(offsetof(ObjectBucket, second_name) == 0x4);
static_assert(offsetof(ObjectBucket, objects) == 0x8);
static_assert(offsetof(ObjectBucket, next) == 0x10);

struct ManagedObject {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0xa];
    u8 state_bits;
    u8 unused_017[0x11];
    u64 owner_node; ///< address of the SceneNode
    u32 active;
    u8 unused_034[0x4];
    u32 group_name; ///< interned name
    u32 moved; ///< set while the node moves
    float last_position[4];
    float age; ///< seconds
    u32 filed_name; ///< the group_name it is filed under
    u8 unused_058[0x4];
    u8 motion_bits; ///< bit 0: motion ignored
    u8 unused_05d[0x3b];
    float lifetime; ///< seconds; 0: no end
};
static_assert(offsetof(ManagedObject, references) == 0x8);
static_assert(offsetof(ManagedObject, state_bits) == 0x16);
static_assert(offsetof(ManagedObject, owner_node) == 0x28);
static_assert(offsetof(ManagedObject, active) == 0x30);
static_assert(offsetof(ManagedObject, group_name) == 0x38);
static_assert(offsetof(ManagedObject, moved) == 0x3c);
static_assert(offsetof(ManagedObject, last_position) == 0x40);
static_assert(offsetof(ManagedObject, age) == 0x50);
static_assert(offsetof(ManagedObject, filed_name) == 0x54);
static_assert(offsetof(ManagedObject, motion_bits) == 0x5c);
static_assert(offsetof(ManagedObject, lifetime) == 0x98);

} // namespace Core::Binding
