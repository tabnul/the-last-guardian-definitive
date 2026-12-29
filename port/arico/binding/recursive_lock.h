// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: recursive lock. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct RecursiveLock {
    u64 mutex;
    u64 holder; ///< the thread that has it, 0 = free
    s32 depth;
    u32 mutex_made;
};
static_assert(offsetof(RecursiveLock, mutex) == 0x0);
static_assert(offsetof(RecursiveLock, holder) == 0x8);
static_assert(offsetof(RecursiveLock, depth) == 0x10);
static_assert(offsetof(RecursiveLock, mutex_made) == 0x14);
static_assert(sizeof(RecursiveLock) == 0x18);

} // namespace Core::Binding
