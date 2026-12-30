// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the tables of virtual functions of the game's classes. Known only from which function our own code in port/arico calls for what.
// The offset of a field is the slot: Vcall(object, offsetof(ObjectFunctions, destroy)).

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// what every counted object has
struct ObjectFunctions {
    u8 unused_000[0x8];
    u64 destroy_and_free;
    u64 destroy; ///< (object): its last reference is gone
};
static_assert(offsetof(ObjectFunctions, destroy_and_free) == 0x8);
static_assert(offsetof(ObjectFunctions, destroy) == 0x10);

/// of a HeapAllocator
struct AllocatorFunctions {
    u64 destroy;
    u64 destroy_and_free;
    u8 unused_010[0x8];
    u64 rehome; ///< (allocator, block): a block that lies in the wrong space moves
    u64 allocate; ///< (allocator, bytes, alignment, 1)
    u64 resize; ///< (allocator, block, bytes, alignment, 1)
    u64 free; ///< (allocator, block, 1)
    u64 owns; ///< (allocator, block)
};
static_assert(offsetof(AllocatorFunctions, destroy) == 0x0);
static_assert(offsetof(AllocatorFunctions, destroy_and_free) == 0x8);
static_assert(offsetof(AllocatorFunctions, rehome) == 0x18);
static_assert(offsetof(AllocatorFunctions, allocate) == 0x20);
static_assert(offsetof(AllocatorFunctions, resize) == 0x28);
static_assert(offsetof(AllocatorFunctions, free) == 0x30);
static_assert(offsetof(AllocatorFunctions, owns) == 0x38);

/// of the object a file is read through
struct FileReaderFunctions {
    u8 unused_000[0x18];
    u64 read; ///< (reader, file, where to, bytes): the bytes read
};
static_assert(offsetof(FileReaderFunctions, read) == 0x18);

} // namespace Core::Binding
