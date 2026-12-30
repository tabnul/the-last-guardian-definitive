// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: modifiers. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/object_lists.h"

namespace Core::Binding {

/// batch F's part: the render jobs it keeps
struct ModifierManager {
    u8 unused_000[0x120];
    ObjectLists modifiers; ///< addresses of Modifier; the ones with a render job of their own are RenderJob entries
    ObjectLists stepped_objects; ///< of SteppedObject
};
static_assert(offsetof(ModifierManager, modifiers) == 0x120);
static_assert(offsetof(ModifierManager, stepped_objects) == 0x158);

struct Modifier {
    u8 unused_000[0x28];
    u64 next; ///< address of the next modifier
    u8 unused_030[0x8];
    ObjectLists entries; ///< of ModifierEntry
    u32 lock;
};
static_assert(offsetof(Modifier, next) == 0x28);
static_assert(offsetof(Modifier, entries) == 0x38);
static_assert(offsetof(Modifier, lock) == 0x70);

struct ModifierEntry {
    u8 unused_000[0x30];
    u32 active;
    u8 unused_034[0x4];
    u64 next; ///< address of the next entry
    u8 unused_040[0xc];
    s32 request; ///< 1 check, 2 enter, 3 leave
    u32 target; ///< set: there is a target
};
static_assert(offsetof(ModifierEntry, active) == 0x30);
static_assert(offsetof(ModifierEntry, next) == 0x38);
static_assert(offsetof(ModifierEntry, request) == 0x4c);
static_assert(offsetof(ModifierEntry, target) == 0x50);

/// stepped after the modifiers
struct SteppedObject {
    u8 unused_000[0x28];
    u64 next; ///< address of the next object
};
static_assert(offsetof(SteppedObject, next) == 0x28);

struct RenderJob {
    u8 unused_000[0x74];
    u32 queue_kind; ///< 1 = async compute queue, 0 = graphics queue
};
static_assert(offsetof(RenderJob, queue_kind) == 0x74);

} // namespace Core::Binding
