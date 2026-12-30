// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: gpu heap. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// same record as in our own memory code
struct GpuHeap {
    u32 id; ///< 0 and 1 for the first two heaps, else -1
    char name[0x40];
    u8 unused_044[0x4];
    u64 block_start;
    u64 block_size;
    u64 long_life_size;
    u64 bottom_up_size; ///< from this size on, blocks are taken from the start of the heap
    u64 long_life_start; ///< -1 = no long-life range
    u64 first_free; ///< the HeapChunk before the first free one
    u64 last_free; ///< the HeapChunk after the last free one
    u64 first_long_life_free; ///< 0 = no long-life range
    u8 unused_088[0x8];
    u64 chunk_records; ///< the pool of HeapChunk records
    u32 chunk_record_count;
    u32 next_record; ///< where the search for an unused record starts
    u64 mutex;
    u8 unused_0a8[0x48];
    u64 used_buckets[0x200]; ///< used chunks by address
};
static_assert(offsetof(GpuHeap, id) == 0x0);
static_assert(offsetof(GpuHeap, name) == 0x4);
static_assert(offsetof(GpuHeap, block_start) == 0x48);
static_assert(offsetof(GpuHeap, block_size) == 0x50);
static_assert(offsetof(GpuHeap, long_life_size) == 0x58);
static_assert(offsetof(GpuHeap, bottom_up_size) == 0x60);
static_assert(offsetof(GpuHeap, long_life_start) == 0x68);
static_assert(offsetof(GpuHeap, first_free) == 0x70);
static_assert(offsetof(GpuHeap, last_free) == 0x78);
static_assert(offsetof(GpuHeap, first_long_life_free) == 0x80);
static_assert(offsetof(GpuHeap, chunk_records) == 0x90);
static_assert(offsetof(GpuHeap, chunk_record_count) == 0x98);
static_assert(offsetof(GpuHeap, next_record) == 0x9c);
static_assert(offsetof(GpuHeap, mutex) == 0xa0);
static_assert(offsetof(GpuHeap, used_buckets) == 0xf0);
static_assert(sizeof(GpuHeap) == 0x10f0);

struct HeapChunk {
    u64 address; ///< 0 = the record is unused
    u64 size;
    u64 next;
    u64 previous;
    u32 kind;
    u32 zeroed; ///< set to 0 when the chunk is handed out
};
static_assert(offsetof(HeapChunk, address) == 0x0);
static_assert(offsetof(HeapChunk, size) == 0x8);
static_assert(offsetof(HeapChunk, next) == 0x10);
static_assert(offsetof(HeapChunk, previous) == 0x18);
static_assert(offsetof(HeapChunk, kind) == 0x20);
static_assert(offsetof(HeapChunk, zeroed) == 0x24);
static_assert(sizeof(HeapChunk) == 0x28);

struct HeapFreeSpace {
    u64 free_bytes;
    u64 long_life_free_bytes;
    u64 free_chunks;
};
static_assert(offsetof(HeapFreeSpace, free_bytes) == 0x0);
static_assert(offsetof(HeapFreeSpace, long_life_free_bytes) == 0x8);
static_assert(offsetof(HeapFreeSpace, free_chunks) == 0x10);

/// What the graphics device keeps of a heap: the heap and its totals.
struct HeapTotals {
    u64 heap; ///< the GpuHeap
    u64 size;
    u64 cleared; ///< 0 when made
    u64 free[2]; ///< free bytes, and how many of them lie in the list for long lives
    u64 size_again; ///< the size when made
};
static_assert(offsetof(HeapTotals, size) == 0x8);
static_assert(offsetof(HeapTotals, cleared) == 0x10);
static_assert(offsetof(HeapTotals, free) == 0x18);
static_assert(offsetof(HeapTotals, size_again) == 0x28);

} // namespace Core::Binding
