// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: class registry. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/recursive_lock.h"

namespace Core::Binding {

struct ClassRecord {
    u64 parent; ///< the ClassRecord it extends
    u8 unused_008[0x24];
    u8 flags; ///< bit 1: has no instance list
    u8 unused_02d[0xb];
    u64 member_buckets; ///< address of the addresses of the first NamedMember of each chain, by the name's number
    u32 member_bucket_count; ///< 0: no members of its own
    u8 unused_044[0x44];
    u32 live_objects; ///< count of live objects of the class
};
static_assert(offsetof(ClassRecord, parent) == 0x0);
static_assert(offsetof(ClassRecord, flags) == 0x2c);
static_assert(offsetof(ClassRecord, member_buckets) == 0x38);
static_assert(offsetof(ClassRecord, member_bucket_count) == 0x40);
static_assert(offsetof(ClassRecord, live_objects) == 0x88);

/// one interned name
struct NameEntry {
    u64 text; ///< address of the characters
    u32 hash; ///< of the text
    u8 unused_00c[0x4];
    u32 references;
    u16 length;
    u8 unused_016[0x2];
    u64 object; ///< address of the object registered under the name
};
static_assert(offsetof(NameEntry, text) == 0x0);
static_assert(offsetof(NameEntry, hash) == 0x8);
static_assert(offsetof(NameEntry, references) == 0x10);
static_assert(offsetof(NameEntry, length) == 0x14);
static_assert(offsetof(NameEntry, object) == 0x18);
static_assert(sizeof(NameEntry) == 0x20);

/// the table of the game's classes (the global at ObjectManager)
struct ClassRegistry {
    u64 buckets[0x200]; ///< each the first ClassTableEntry of a chain; the class id's low 9 bits say which
    u8 unused_1000[0x10];
    u32 list_count; ///< 0x200 at the start
    u32 entry_size; ///< 0x18 at the start
    u32 cleared_word; ///< 0 at the start
    u8 unused_101c[0x4];
    u32 second_word; ///< 0 at the start
    u32 position; ///< where a loading thread is in the table
    u8 more_buckets[0x200000]; ///< only cleared by us
    RecursiveLock lock; ///< its owner can take it again
    GameArray live_objects; ///< gathered anew every frame
    GameArray second_list; ///< only emptied by us at the start; what it holds is not known
};
static_assert(offsetof(ClassRegistry, buckets) == 0x0);
static_assert(offsetof(ClassRegistry, list_count) == 0x1010);
static_assert(offsetof(ClassRegistry, entry_size) == 0x1014);
static_assert(offsetof(ClassRegistry, cleared_word) == 0x1018);
static_assert(offsetof(ClassRegistry, second_word) == 0x1020);
static_assert(offsetof(ClassRegistry, position) == 0x1024);
static_assert(offsetof(ClassRegistry, more_buckets) == 0x1028);
static_assert(offsetof(ClassRegistry, lock) == 0x201028);
static_assert(offsetof(ClassRegistry, live_objects) == 0x201040);
static_assert(offsetof(ClassRegistry, second_list) == 0x201058);
static_assert(sizeof(ClassRegistry) == 0x201070);

struct ClassTableEntry {
    u32 id;
    u8 unused_004[0x4];
    u64 class_record;
    u64 next;
};
static_assert(offsetof(ClassTableEntry, id) == 0x0);
static_assert(offsetof(ClassTableEntry, class_record) == 0x8);
static_assert(offsetof(ClassTableEntry, next) == 0x10);

} // namespace Core::Binding
