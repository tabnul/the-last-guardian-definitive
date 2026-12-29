// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: cull job. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct CullJobWork {
    u64 functions; ///< address of its function table
    u8 unused_008[0x8];
    u64 function; ///< address
    u64 object_offset; ///< added to the scene address for the call
    u64 scene; ///< address
    u64 view; ///< address of the CullView
    u64 objects; ///< address of the GameArray to test
    s32 first;
    s32 last;
    u32 pass;
    s32 category;
    u64 kept_counter; ///< address
    u64 pending_counter; ///< address
};
static_assert(offsetof(CullJobWork, functions) == 0x0);
static_assert(offsetof(CullJobWork, function) == 0x10);
static_assert(offsetof(CullJobWork, object_offset) == 0x18);
static_assert(offsetof(CullJobWork, scene) == 0x20);
static_assert(offsetof(CullJobWork, view) == 0x28);
static_assert(offsetof(CullJobWork, objects) == 0x30);
static_assert(offsetof(CullJobWork, first) == 0x38);
static_assert(offsetof(CullJobWork, last) == 0x3c);
static_assert(offsetof(CullJobWork, pass) == 0x40);
static_assert(offsetof(CullJobWork, category) == 0x44);
static_assert(offsetof(CullJobWork, kept_counter) == 0x48);
static_assert(offsetof(CullJobWork, pending_counter) == 0x50);
static_assert(sizeof(CullJobWork) == 0x58);

struct SceneJob {
    u8 unused_000[0x30];
    CullJobWork work;
};
static_assert(offsetof(SceneJob, work) == 0x30);

} // namespace Core::Binding
