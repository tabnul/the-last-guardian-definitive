// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: object table. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct ObjectTable {
    u8 unused_000[0x20];
    u64 entries; ///< ObjectTableEntry
    u32 sized_count; ///< what the id buffers are sized for
    u8 unused_02c[0x14];
    u32 count;
    u8 unused_044[0xc];
    u32 lock;
};
static_assert(offsetof(ObjectTable, entries) == 0x20);
static_assert(offsetof(ObjectTable, sized_count) == 0x28);
static_assert(offsetof(ObjectTable, count) == 0x40);
static_assert(offsetof(ObjectTable, lock) == 0x50);

struct ObjectTableEntry {
    u8 unused_000[0x8];
    u64 groups[8]; ///< two groups of four TableObjects
    u64 single_object; ///< the TableObject
};
static_assert(offsetof(ObjectTableEntry, groups) == 0x8);
static_assert(offsetof(ObjectTableEntry, single_object) == 0x48);
static_assert(sizeof(ObjectTableEntry) == 0x50);

/// an object as the id buffers use it
struct TableObject {
    u8 unused_000[0x24];
    u8 state_flags; ///< bit 0: active
    u8 unused_025[0x1f7];
    u32 placed;
    u8 unused_220[0x20];
    u8 other_flags; ///< bit 0: hidden
    u8 unused_241[0x17];
    float size;
    u8 unused_25c[0x78];
    s32 single_id; ///< -1 = none
    u8 unused_2d8[0xd0];
    s32 group_id; ///< -1 = none
};
static_assert(offsetof(TableObject, state_flags) == 0x24);
static_assert(offsetof(TableObject, placed) == 0x21c);
static_assert(offsetof(TableObject, other_flags) == 0x240);
static_assert(offsetof(TableObject, size) == 0x258);
static_assert(offsetof(TableObject, single_id) == 0x2d4);
static_assert(offsetof(TableObject, group_id) == 0x3a8);

/// the ids of the objects of one group, packed to the front; what the id buffers get
struct ObjectGroupIds {
    u32 ids[4]; ///< the group_id + 1 of each, 0 = none
};
static_assert(offsetof(ObjectGroupIds, ids) == 0x0);
static_assert(sizeof(ObjectGroupIds) == 0x10);

} // namespace Core::Binding
