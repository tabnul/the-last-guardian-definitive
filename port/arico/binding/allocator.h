// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: allocator. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct HeapAllocator {
    u64 functions;
    u32 references;
    u8 unused_00c[0x4];
    u64 name; ///< text
    s32 table_index; ///< place in the table of allocators, -1 = none yet; also written in front of every block
    u32 kind; ///< 0 = plain, 1 = a memory space of its own
    u32 set_word;
    u8 unused_024[0x4];
    u64 cleared_a; ///< an allocator with a space of its own starts with 0 here
    u32 cleared_b;
    u8 unused_034[0x4];
    u64 space; ///< the MemorySpace of an allocator that has one
    u32 cleared_c;
};
static_assert(offsetof(HeapAllocator, functions) == 0x0);
static_assert(offsetof(HeapAllocator, references) == 0x8);
static_assert(offsetof(HeapAllocator, name) == 0x10);
static_assert(offsetof(HeapAllocator, table_index) == 0x18);
static_assert(offsetof(HeapAllocator, kind) == 0x1c);
static_assert(offsetof(HeapAllocator, set_word) == 0x20);
static_assert(offsetof(HeapAllocator, cleared_a) == 0x28);
static_assert(offsetof(HeapAllocator, cleared_b) == 0x30);
static_assert(offsetof(HeapAllocator, space) == 0x38);
static_assert(offsetof(HeapAllocator, cleared_c) == 0x40);

/// in front of every block of an allocator
struct HeapBlockHeader {
    u8 kind; ///< 0xc for a block that belongs to no allocator
    u8 freed; ///< 0 in a block in use
    u16 allocator_index;
    u32 wanted_bytes;
    u32 block_bytes; ///< with this header
    u8 unused_00c[0x4];
};
static_assert(offsetof(HeapBlockHeader, kind) == 0x0);
static_assert(offsetof(HeapBlockHeader, freed) == 0x1);
static_assert(offsetof(HeapBlockHeader, allocator_index) == 0x2);
static_assert(offsetof(HeapBlockHeader, wanted_bytes) == 0x4);
static_assert(offsetof(HeapBlockHeader, block_bytes) == 0x8);
static_assert(sizeof(HeapBlockHeader) == 0x10);

struct MemorySpace {
    u8 unused_000[0x18];
    u64 start;
    u8 unused_020[0x340];
    u64 size;
};
static_assert(offsetof(MemorySpace, start) == 0x18);
static_assert(offsetof(MemorySpace, size) == 0x360);

/// one heap to make: a built-in one or one from memory.cfg
struct MemoryRecord {
    u8 name[0x40];
    u32 name_length;
    u32 kind; ///< as HeapAllocator::kind
    u32 size;
};
static_assert(offsetof(MemoryRecord, name) == 0x0);
static_assert(offsetof(MemoryRecord, name_length) == 0x40);
static_assert(offsetof(MemoryRecord, kind) == 0x44);
static_assert(offsetof(MemoryRecord, size) == 0x48);
static_assert(sizeof(MemoryRecord) == 0x4c);

} // namespace Core::Binding
