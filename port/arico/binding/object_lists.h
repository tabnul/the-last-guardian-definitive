// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: object lists. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct ObjectLists {
    u64 fresh; ///< address of the first new object
    u64 dropped; ///< address of the first dropped object
    u64 live; ///< address of the first live object
    GameArray objects; ///< addresses of the live objects
    u32 live_count;
    u32 fresh_lock;
};
static_assert(offsetof(ObjectLists, fresh) == 0x0);
static_assert(offsetof(ObjectLists, dropped) == 0x8);
static_assert(offsetof(ObjectLists, live) == 0x10);
static_assert(offsetof(ObjectLists, objects) == 0x18);
static_assert(offsetof(ObjectLists, live_count) == 0x30);
static_assert(offsetof(ObjectLists, fresh_lock) == 0x34);
static_assert(sizeof(ObjectLists) == 0x38);

} // namespace Core::Binding
