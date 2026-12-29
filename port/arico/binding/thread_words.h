// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// The words the game keeps for each of its threads, right below the thread's own block (the record ends where the block starts).
// Read from what the game's functions store and test there.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct ThreadWords {
    u8 destroys; ///< bit 0: the thread destroys objects itself, else they go on the list of late deletes
    u8 unused_001[0x7];
    u64 allocator; ///< HeapAllocator the thread's new blocks come from, 0 = the default one
    u8 loads; ///< bit 0: a thread that loads; it may use objects that are not finished
    u8 unused_011[0x7];
    u64 loader; ///< LoaderThreadRecord of a thread that loads
    u64 sleep_queue; ///< the event queue the thread sleeps on
    s32 kind; ///< which of the game's threads it is
    u8 unused_02c[0x4];
    u64 job_owner; ///< the owner of the job the thread runs, 0 = no job
    u8 unused_038[0x8];
    u8 takes_from_top; ///< bit 0: the graphics heap gives this thread its blocks from the top down, however large they are
    u8 unused_041[0x7];
};
static_assert(offsetof(ThreadWords, destroys) == 0x0);
static_assert(offsetof(ThreadWords, allocator) == 0x8);
static_assert(offsetof(ThreadWords, loads) == 0x10);
static_assert(offsetof(ThreadWords, loader) == 0x18);
static_assert(offsetof(ThreadWords, sleep_queue) == 0x20);
static_assert(offsetof(ThreadWords, kind) == 0x28);
static_assert(offsetof(ThreadWords, job_owner) == 0x30);
static_assert(offsetof(ThreadWords, takes_from_top) == 0x40);
static_assert(sizeof(ThreadWords) == 0x48);

} // namespace Core::Binding
