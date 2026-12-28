// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17a: see native_memory.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include "native/native_intrin.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_a18_phantom.h"
#include "native/native_c_path.h"
#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_memory.h"

namespace Core::NativeMemory {
namespace {
/// A18 step 5: the garlic heap made at its small size (0 otherwise); its free-space answers get the removed bytes back (FreeSpace).
std::atomic<u64> garlic_heap{0};

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_MEMORY"); return e != nullptr && e[0] == '1'; }();
    return on;
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

constexpr u64 MutexLock = 0x024bdbf8, MutexUnlock = 0x024bdbb8, HeapDump = 0x0246cef0;

std::atomic<u64> sys_allocs{0}, sys_reallocs{0}, sys_frees{0}, sys_owns{0}, sys_rehomes{0}, sys_rehome_moved{0}, sys_destroyed{0};
std::atomic<u64> allocs{0}, alloc_bytes{0}, alloc_failed{0}, top_down{0}, long_life{0}, frees{0}, free_bytes{0}, free_unknown{0}, free_lost{0},
    queries{0}, splits{0}, no_record{0};

/// The heap mutex (+ 0xa0), the engine's own.
struct HeapLock {
    u64 heap;
    explicit HeapLock(u64 h) : heap(h) {
        if (const s32 r = reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(MutexLock))(heap + 0xa0); r < 0) {
            LOG_ERROR(Core, "[Gomalloc] scePthreadMutexLock(&mutex) failed {:08x}", static_cast<u32>(r));
        }
    }
    ~HeapLock() {
        if (const s32 r = reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(MutexUnlock))(heap + 0xa0); r < 0) {
            LOG_ERROR(Core, "[Gomalloc] scePthreadMutexUnlock has returned {:08x}", static_cast<u32>(r));
        }
    }
};

/// A chunk record: + 0 address, + 8 size, + 0x10 next, + 0x18 previous, + 0x20 kind, + 0x24 (cleared).
u64 Addr(u64 r) {
    return R<u64>(r);
}
u64 Size(u64 r) {
    return R<u64>(r + 8);
}
u64 Next(u64 r) {
    return R<u64>(r + 0x10);
}
u64 Prev(u64 r) {
    return R<u64>(r + 0x18);
}
void Clear(u64 r) {
    std::memset(reinterpret_cast<void*>(r), 0, 0x28);
}

/// An unused record from the pool (address 0), searched from the cursor to the end, then from the start up to the cursor; the cursor moves past it.
u64 TakeRecord(u64 heap) {
    const u64 pool = R<u64>(heap + 0x90);
    const u32 count = R<u32>(heap + 0x98), cursor = R<u32>(heap + 0x9c);
    const auto take = [&](u32 i) {
        W<u32>(heap + 0x9c, static_cast<u32>(u64{i + 1} % count));
        return pool + 0x28ull * i;
    };
    for (u32 i = cursor; i < count; ++i) {
        if (R<u64>(pool + 0x28ull * i) == 0) {
            return take(i);
        }
    }
    for (u32 i = 0; i < cursor; ++i) {
        if (R<u64>(pool + 0x28ull * i) == 0) {
            return take(i);
        }
    }
    LOG_ERROR(Core, "[Gomalloc] No Gomalloc memory block is available");
    W<u32>(heap + 0x9c, (R<u32>(heap + 0x9c) + 1) % count);
    no_record.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

/// The padding that aligns a chunk's start, with the engine's mask (alignment + 0xffffffff, kept as it is) and its 32-bit result.
u32 Padding(u64 chunk, u64 alignment) {
    const u64 mask = alignment + 0xffffffffull;
    return static_cast<u32>((alignment - (Addr(chunk) & mask)) & mask);
}

/// First fit going forward from `chunk` (+ 0x10), the allocation at the chunk's (aligned) start; the chunk keeps the rest. Ghidra 0x0246c9e0.
u64 TakeBottomUp(u64 heap, u64 chunk, u64 size, u64 alignment) {
    if (chunk == 0) {
        return 0;
    }
    u32 pad = 0;
    for (;; chunk = Next(chunk)) {
        if (chunk == 0) {
            return 0;
        }
        pad = Padding(chunk, alignment);
        if (Size(chunk) >= u64{pad} + size) {
            break;
        }
    }
    const u64 need = u64{pad} + size;
    const u64 rec = TakeRecord(heap);
    if (rec == 0) {
        return 0;
    }
    W<u64>(rec + 8, size);
    W<u64>(rec, Addr(chunk) + pad);
    if (Size(chunk) == need) {
        if (pad != 0) {
            W<u64>(chunk + 8, pad);
            return rec;
        }
        W<u64>(Prev(chunk) + 0x10, Next(chunk));
        W<u64>(Next(chunk) + 0x18, Prev(chunk));
        Clear(chunk);
        return rec;
    }
    if (pad != 0) {
        // the padding stays free as a chunk of its own, before this one
        const u64 front = TakeRecord(heap);
        if (front == 0) {
            return 0; // the engine leaves `rec` taken here too
        }
        W<u64>(front, Addr(chunk));
        W<u64>(front + 8, pad);
        W<u64>(front + 0x10, chunk);
        const u64 before = Prev(chunk);
        W<u64>(front + 0x18, before);
        W<u64>(before + 0x10, front);
        W<u64>(chunk + 0x18, front);
        splits.fetch_add(1, std::memory_order_relaxed);
    }
    W<u64>(chunk + 8, Size(chunk) - need);
    W<u64>(chunk, Addr(chunk) + need);
    return rec;
}

/// First fit going backward from `chunk` (+ 0x18), the allocation at the chunk's highest aligned place; the chunk keeps the start, a new record the
/// end when one is left. Ghidra 0x0246cc50.
u64 TakeTopDown(u64 heap, u64 chunk, u64 size, u64 alignment) {
    if (chunk == 0) {
        return 0;
    }
    u32 pad = 0;
    for (;; chunk = Prev(chunk)) {
        if (chunk == 0) {
            return 0;
        }
        pad = Padding(chunk, alignment);
        if (Size(chunk) >= u64{pad} + size) {
            break;
        }
    }
    const u64 need = u64{pad} + size;
    const u64 rec = TakeRecord(heap);
    if (rec == 0) {
        return 0;
    }
    W<u64>(rec + 8, size);
    const u64 at = Addr(chunk) + pad + ((0 - alignment) & (Size(chunk) - need));
    W<u64>(rec, at);
    if (Size(chunk) == need) {
        if (pad != 0) {
            W<u64>(chunk + 8, pad);
            return rec;
        }
        W<u64>(Prev(chunk) + 0x10, Next(chunk));
        W<u64>(Next(chunk) + 0x18, Prev(chunk));
        Clear(chunk);
        return rec;
    }
    if (Size(chunk) + Addr(chunk) != size + at) {
        // a tail is left after the allocation: a chunk of its own, after this one
        const u64 back = TakeRecord(heap);
        if (back == 0) {
            return 0;
        }
        const u64 back_at = Size(rec) + Addr(rec);
        W<u64>(back, back_at);
        W<u64>(back + 8, (Addr(chunk) - back_at) + Size(chunk));
        W<u64>(back + 0x10, Next(chunk));
        W<u64>(back + 0x18, chunk);
        W<u64>(chunk + 0x10, back);
        W<u64>(Next(back) + 0x18, back);
        splits.fetch_add(1, std::memory_order_relaxed);
    }
    W<u64>(chunk + 8, Addr(rec) - Addr(chunk));
    return rec;
}

/// The largest chunk of a free list (32-bit sizes, as the engine reports it).
u32 Largest(u64 chunk) {
    u32 largest = 0;
    for (; chunk != 0; chunk = Next(chunk)) {
        const u64 size = Size(chunk);
        largest = size <= u64{largest} ? largest : static_cast<u32>(size);
    }
    return largest;
}

} // namespace

u64 PS4_SYSV_ABI Alloc(u64 heap, u64 size, u64 alignment, u64 kind_arg, u64, u64) {
    const u32 kind = static_cast<u32>(kind_arg);
    HeapLock lock(heap);
    u64 align = alignment != 0 ? alignment : 1;
    const u64 rounded = size == 0 ? 0x40 : u64{static_cast<u32>(size + 0x3f) & ~0x3fu};
    if (align < 0x40) {
        align = 0x40;
    }
    u64 rec = 0;
    bool try_long = true;
    if (kind == 2 && R<u64>(heap + 0x80) != 0) {
        long_life.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a17a_long_life", "heap {:#x} size {:#x}", heap, size);
        rec = TakeBottomUp(heap, R<u64>(heap + 0x80), rounded, align);
        if (rec == 0) {
            rec = TakeBottomUp(heap, R<u64>(heap + 0x70), rounded, align);
        }
        try_long = false;
    } else if ((R<u8>(GuestTcb() - 8) & 1) == 0 && rounded >= R<u64>(heap + 0x60)) {
        rec = TakeBottomUp(heap, R<u64>(heap + 0x70), rounded, align);
    } else {
        top_down.fetch_add(1, std::memory_order_relaxed);
        rec = TakeTopDown(heap, R<u64>(heap + 0x78), rounded, align);
    }
    if (rec == 0 && try_long && R<u64>(heap + 0x80) != 0) {
        rec = TakeBottomUp(heap, R<u64>(heap + 0x80), rounded, align);
    }
    if (rec == 0) {
        u32 largest = Largest(R<u64>(heap + 0x70));
        if (R<u64>(heap + 0x80) != 0) {
            const u32 in_long = Largest(R<u64>(heap + 0x80));
            largest = in_long < largest ? largest : in_long;
        }
        LOG_ERROR(Core, "[Gomalloc] {}: Out of Memory! Largest block is {} bytes though {} bytes is required.", reinterpret_cast<const char*>(heap + 4),
                  largest, rounded);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(HeapDump))(heap, 0);
        alloc_failed.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a17a_out_of_memory", "heap {:#x} size {:#x}", heap, size);
        return 0;
    }
    const u64 bucket = heap + 0xf0 + ((Addr(rec) >> 3) & 0xff8);
    W<u64>(rec + 0x10, R<u64>(bucket));
    W<u64>(bucket, rec);
    W<u32>(rec + 0x20, kind);
    W<u32>(rec + 0x24, 0);
    allocs.fetch_add(1, std::memory_order_relaxed);
    alloc_bytes.fetch_add(rounded, std::memory_order_relaxed);
    return Addr(rec);
}

u64 PS4_SYSV_ABI Free(u64 heap, u64 address, u64, u64, u64, u64) {
    HeapLock lock(heap);
    if (address == 0) {
        return 1;
    }
    // the record out of its address bucket
    const u64 bucket = heap + 0xf0 + 8 * ((address >> 6) & 0x1ff);
    u64 rec = 0;
    for (u64 before = 0, r = R<u64>(bucket); r != 0; before = r, r = Next(r)) {
        if (Addr(r) == address) {
            W<u64>(before == 0 ? bucket : before + 0x10, Next(r));
            rec = r;
            break;
        }
    }
    if (rec == 0) {
        LOG_ERROR(Core, "[Gomalloc] Tried to release non-allocated pointer {:#x}", address);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(HeapDump))(heap, 1);
        free_unknown.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a17a_unknown_free", "heap {:#x} address {:#x}", heap, address);
        return 1;
    }
    W<u64>(rec + 0x10, 0);
    W<u64>(rec + 0x18, 0);
    frees.fetch_add(1, std::memory_order_relaxed);
    free_bytes.fetch_add(Size(rec), std::memory_order_relaxed);
    // back into the free list of its range, in address order, merged with its neighbours
    u64 prev = R<u64>(heap + 0x80);
    if (prev == 0 || address < R<u64>(heap + 0x68)) {
        prev = R<u64>(heap + 0x70);
    }
    u64 cur = Next(prev);
    if (cur == 0) {
        free_lost.fetch_add(1, std::memory_order_relaxed); // the engine drops it too
        return 1;
    }
    for (;;) {
        if (address < Addr(cur)) {
            const u64 size = Size(rec), prev_size = Size(prev);
            const u64 prev_end = Addr(prev) + prev_size;
            if (size + address == Addr(cur)) {
                if (prev_end == address) {
                    W<u64>(prev + 8, size + prev_size + Size(cur));
                    W<u64>(prev + 0x10, Next(cur));
                    W<u64>(Next(cur) + 0x18, prev);
                    Clear(rec);
                    Clear(cur);
                } else {
                    W<u64>(cur, address);
                    W<u64>(cur + 8, Size(cur) + size);
                    Clear(rec);
                }
            } else if (prev_end != address) {
                W<u64>(prev + 0x10, rec);
                W<u64>(rec + 0x18, prev);
                W<u64>(rec + 0x10, cur);
                W<u64>(cur + 0x18, rec);
            } else {
                W<u64>(prev + 8, size + prev_size);
                Clear(rec);
            }
            return 1;
        }
        prev = cur;
        cur = Next(cur);
        if (cur == 0) {
            free_lost.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
    }
}

u64 PS4_SYSV_ABI FreeSpace(u64 heap, u64 out, u64, u64, u64, u64) {
    HeapLock lock(heap);
    if (heap != 0) {
        u32 chunks = 0;
        u64 total = 0, in_long = 0;
        for (u64 c = R<u64>(heap + 0x70); c != 0; c = Next(c)) {
            total += Size(c);
            ++chunks;
        }
        for (u64 c = R<u64>(heap + 0x80); c != 0; c = Next(c)) {
            ++chunks;
            in_long += Size(c);
            total += Size(c);
        }
        // A18 step 5: the garlic heap lost its PS4 GPU block (256 MB instead of the eboot's size); every reader of its free space (the loader's wait,
        // the mip budget, the per-frame snapshot) sees the room the full heap had, which at A18 level 7 held nothing either
        if (heap == garlic_heap.load(std::memory_order_relaxed)) {
            total += GarlicRemovedBytes();
        }
        W<u64>(out, total);
        W<u64>(out + 8, in_long);
        W<u64>(out + 0x10, chunks);
    }
    queries.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

// ===== A17a, the engine's malloc-backed allocator class (vtable 0x026ea090, table 0x069ac2c0 entries of kind 0): every block carries a 16-byte header
// before it: kind byte 10, the allocator's table index (+ 0x18 of the allocator) at + 2, the rounded size at + 4, the C library size at + 8.
namespace {
constexpr u64 LibcMalloc = 0x024bdc18, LibcFree = 0x024bdc08, LibcMemalign = 0x024bee68, LibcRealloc = 0x024bee78, LibcReallocAlign = 0x024bee88,
              MspaceUsableSize = 0x024bd828, GlobalRealloc = 0x01208010, AllocatorBase = 0x026e9ff0, SplitAddress = 0x068322c0;
u64 Libc1(u64 fn, u64 a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Global(fn))(a);
}
u64 Libc2(u64 fn, u64 a, u64 b) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(fn))(a, b);
}
u64 Libc3(u64 fn, u64 a, u64 b, u64 c) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(fn))(a, b, c);
}
u64 Header(u64 allocator, u64 block, u32 rounded, u64 total) {
    W<u8>(block, 10);
    W<u16>(block + 2, R<u16>(allocator + 0x18));
    W<u32>(block + 4, rounded);
    W<u32>(block + 8, static_cast<u32>(total));
    return block + 0x10;
}
} // namespace

u64 PS4_SYSV_ABI SysAlloc(u64 allocator, u64 size_arg, u64 align_arg, u64, u64, u64, u64, u64) {
    // vtable + 0x20 (ghidra 0x01d723f0): size, alignment (both 32-bit); the alignment at least 32, the size rounded to it, + 16 for the header
    if (LegacyOn()) {
        return 0;
    }
    sys_allocs.fetch_add(1, std::memory_order_relaxed);
    const u32 size = static_cast<u32>(size_arg), align = static_cast<u32>(align_arg);
    if (size == 0) {
        return 1ull << 63;
    }
    const u32 a = align > 0x20 ? align : 0x20;
    const u32 rounded = (size + a - 1) & (0 - a);
    const u64 total = u64{rounded} + 0x10;
    const u64 block = align >= 0x21 ? Libc2(LibcMemalign, a, total) : Libc1(LibcMalloc, total);
    return (1ull << 63) | (block == 0 ? 0 : Header(allocator, block, rounded, total));
}

u64 PS4_SYSV_ABI SysRealloc(u64 allocator, u64 ptr, u64 size_arg, u64 align_arg, u64, u64, u64, u64) {
    // vtable + 0x28 (ghidra 0x01d72470): size 0 frees; the same rounded size keeps the block; else the C library's realloc (or memalign for none)
    if (LegacyOn()) {
        return 0;
    }
    sys_reallocs.fetch_add(1, std::memory_order_relaxed);
    const u32 size = static_cast<u32>(size_arg), align = static_cast<u32>(align_arg);
    if (size == 0) {
        if (ptr != 0) {
            Libc1(LibcFree, ptr - 0x10);
        }
        return 1ull << 63;
    }
    const u32 a = align > 0x20 ? align : 0x20;
    u32 rounded = (size + a - 1) & (0 - a);
    u64 block = 0, total = 0;
    if (ptr != 0) {
        if (R<u32>(ptr - 0xc) == rounded) {
            return (1ull << 63) | ptr;
        }
        total = u64{rounded} + 0x10;
        block = align >= 0x21 ? Libc3(LibcReallocAlign, ptr - 0x10, total, a) : Libc2(LibcRealloc, ptr - 0x10, total);
    } else {
        if (rounded == 0) {
            return 1ull << 63;
        }
        rounded = (a - 1 + rounded) & (0 - a);
        total = u64{rounded} + 0x10;
        block = align >= 0x21 ? Libc2(LibcMemalign, a, total) : Libc1(LibcMalloc, total);
    }
    return (1ull << 63) | (block == 0 ? 0 : Header(allocator, block, rounded, total));
}

u64 PS4_SYSV_ABI SysFree(GuestHooks::MidContext* c) {
    // vtable + 0x30 (ghidra 0x01d72550; mid hook after its null test, at 0x01d72555): the block with its header back to the C library
    if (LegacyOn()) {
        return 0;
    }
    sys_frees.fetch_add(1, std::memory_order_relaxed);
    Libc1(LibcFree, c->rsi - 0x10);
    return Global(0x01d72561); // its ret
}

u64 PS4_SYSV_ABI SysOwns(u64 allocator, u64 ptr, u64, u64, u64, u64, u64, u64) {
    // vtable + 0x38 (ghidra 0x01d72570): the block's header names this allocator
    if (LegacyOn()) {
        return 0;
    }
    sys_owns.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a17a_sys_owns", "allocator {:#x} ptr {:#x}", allocator, ptr);
    const u32 header = R<u32>(ptr - 0x10);
    const u64 owner = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
    return (1ull << 63) | (allocator == owner ? 1u : 0u);
}

u64 PS4_SYSV_ABI SysRehome(u64, u64 ptr, u64, u64, u64, u64, u64, u64) {
    // vtable + 0x18 (ghidra 0x01d72390): a block in the wrong one of the C library's two spaces (small below 0x480001 bytes, large; split at the
    // address 0x068322c0 holds) moved over by the global realloc; the new block, or the old when it failed
    if (LegacyOn()) {
        return 0;
    }
    sys_rehomes.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a17a_sys_rehome", "ptr {:#x}", ptr);
    if (ptr == 0) {
        return 1ull << 63;
    }
    const u64 block = ptr - 0x10;
    const u64 usable = Libc1(MspaceUsableSize, block);
    const bool high = block >= R<u64>(Global(SplitAddress));
    const bool small = usable < 0x480001;
    if (small != high) { // issue 63: a small block in the space of the large ones or the reverse (setae / sbb / cmp / je, 01d723b4)
        sys_rehome_moved.fetch_add(1, std::memory_order_relaxed);
        const u64 moved = Libc2(GlobalRealloc, block, usable);
        return (1ull << 63) | (moved != 0 ? moved + 0x10 : ptr);
    }
    return (1ull << 63) | ptr;
}

u64 PS4_SYSV_ABI SysDestroy(u64 allocator, u64, u64, u64, u64, u64, u64, u64) {
    // vtable + 0 (ghidra 0x01d72330): back to the base allocator class, its name freed
    if (LegacyOn()) {
        return 0;
    }
    sys_destroyed.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a17a_sys_destroy", "allocator {:#x}", allocator);
    W<u64>(allocator, Global(AllocatorBase));
    Libc1(LibcFree, R<u64>(allocator + 0x10));
    return 1;
}

u64 PS4_SYSV_ABI SysDelete(u64 allocator, u64, u64, u64, u64, u64, u64, u64) {
    // vtable + 8 (ghidra 0x01d72350): as + 0, then the allocator object itself freed (its own header's freed bit set)
    if (LegacyOn()) {
        return 0;
    }
    sys_destroyed.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a17a_sys_delete", "allocator {:#x}", allocator);
    W<u64>(allocator, Global(AllocatorBase));
    Libc1(LibcFree, R<u64>(allocator + 0x10));
    if (allocator != 0) {
        W<u8>(allocator - 0x10, R<u8>(allocator - 0x10) | 0x80);
        Libc1(LibcFree, allocator - 0x10);
    }
    return 1;
}

// ===== A17a, the rest: Gomalloc's set-up and stats print, the allocator registration, the dlmalloc spaces' ownership test.
namespace {
std::atomic<u64> heaps_made{0}, dumps{0}, registered{0}, space_owns{0};
constexpr u64 LibcStrlcpy = 0x024bdc98, LibcStrdup = 0x024bee58, MutexattrInit = 0x024bec88, MutexattrSettype = 0x024bed78, MutexInit = 0x024bed98,
              MutexattrDestroy = 0x024becd8, RegistryLock = 0x015fed00, LibcMemset = 0x024bf4e8;
} // namespace

u64 PS4_SYSV_ABI HeapInit(u64 holder, u64 name, u64 base, u64 size, u64 bottom_up_from, u64 records_arg, u64, u64) {
    // Gomalloc set-up (ghidra 0x0248f4a0: holder, name, block base, block size, bottom-up threshold, record count): the holder keeps the size; a
    // zeroed 0x10f0-byte heap (its id: 0 for the first heap made, 1 for the second, else -1), the block as base + 0x48 / size + 0x50, the threshold
    // + 0x60, no long-life range (+ 0x58 0, + 0x68 -1); the record pool; the free list: a head sentinel (address 1), the one free chunk (the whole
    // block), a tail sentinel (address -1); the recursive heap mutex; then the stats print.
    if (LegacyOn()) {
        return 0;
    }
    if (base == 0 || size == 0) {
        LOG_CRITICAL(Core, "[Gomalloc] JsGraphics.cpp Initialize ASSERT({})", base == 0 ? "pBufferTop != nullptr" : "bufferSize > 0");
        std::abort(); // the engine traps (int 0x41)
    }
    // A18 step 5: the garlic heap at its small size shows the size the eboot asked for (its totals and first free snapshot), like its FreeSpace
    const bool garlic_small_heap = size == (256ull << 20) && GarlicRemovedBytes() != 0;
    const u64 shown = garlic_small_heap ? size + GarlicRemovedBytes() : size;
    W<u64>(holder + 8, shown);
    W<u64>(holder + 0x18, shown);
    W<u64>(holder + 0x10, 0);
    W<u64>(holder + 0x20, 0);
    W<u64>(holder + 0x28, shown);
    const u64 heap = Libc1(LibcMalloc, 0x10f0);
    Libc3(LibcMemset, heap, 0, 0x10f0);
    W<u64>(holder, heap);
    W<u32>(heap, 0xffffffffu);
    if (R<u32>(Global(0x06b033c4)) == 0) {
        W<u32>(heap, 0);
        W<u32>(Global(0x06b033c4), 1);
    } else if (R<u32>(Global(0x06b033c8)) == 0) {
        W<u32>(heap, 1);
        W<u32>(Global(0x06b033c8), 1);
    }
    W<u64>(heap + 0x58, 0);
    W<u64>(heap + 0x68, ~0ull);
    W<u64>(heap + 0x48, base);
    W<u64>(heap + 0x50, size);
    W<u64>(heap + 0x60, bottom_up_from);
    if (name != 0) {
        Libc3(LibcStrlcpy, heap + 4, name, 0x3f);
    }
    const u32 records = static_cast<u32>(records_arg);
    const u64 pool = Libc1(LibcMalloc, 0x28ull * records);
    Libc3(LibcMemset, pool, 0, 0x28ull * records);
    W<u64>(heap + 0x90, pool);
    W<u32>(heap + 0x98, records);
    const u64 head = TakeRecord(heap), chunk = TakeRecord(heap), tail = TakeRecord(heap);
    W<u64>(head, 1);
    W<u64>(head + 8, 0);
    W<u64>(head + 0x18, 0);
    W<u64>(heap + 0x70, head);
    W<u64>(chunk, base);
    W<u64>(chunk + 8, size);
    W<u64>(chunk + 0x10, 0);
    W<u64>(chunk + 0x18, head);
    W<u64>(head + 0x10, chunk);
    W<u64>(tail, ~0ull);
    W<u64>(tail + 8, 0);
    W<u64>(tail + 0x18, chunk);
    W<u64>(chunk + 0x10, tail);
    W<u64>(heap + 0x78, tail);
    alignas(16) u8 attr[0x40] = {};
    const u64 a = reinterpret_cast<u64>(attr);
    Libc1(MutexattrInit, a);
    Libc2(MutexattrSettype, a, 2); // recursive: the stats print takes it again
    const s32 r = static_cast<s32>(Libc3(MutexInit, heap + 0xa0, a, name));
    Libc1(MutexattrDestroy, a);
    if (r < 0) {
        LOG_ERROR(Core, "[Gomalloc] scePthreadMutexInit failed ret={:x}", static_cast<u32>(r));
        Libc1(LibcFree, heap);
    }
    if (garlic_small_heap) { // the garlic heap at its A18 step 5 size (the onion heap is 96 MB)
        garlic_heap.store(heap, std::memory_order_relaxed);
    }
    heaps_made.fetch_add(1, std::memory_order_relaxed);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(HeapDump))(R<u64>(holder), 1);
    return 1;
}

u64 PS4_SYSV_ABI HeapDumpOurs(u64 heap, u64 detail_arg, u64, u64, u64, u64, u64, u64) {
    // Gomalloc's stats print (ghidra 0x0246cef0: heap, with the per-kind table): used blocks per kind, vacant records, free chunks, largest block,
    // used / free / total MB (and the "block is broken" check), long-life free
    if (LegacyOn()) {
        return 0;
    }
    dumps.fetch_add(1, std::memory_order_relaxed);
    const bool detail = static_cast<u8>(detail_arg) != 0;
    HeapLock lock(heap);
    u32 used = 0, count[8] = {}, bytes[8] = {};
    if (!detail) {
        LOG_INFO(Core, "GomallocSpace {}:", reinterpret_cast<const char*>(heap + 4));
    }
    for (u32 b = 0; b < 0x200; ++b) {
        for (u64 r = R<u64>(heap + 0xf0 + 8ull * b); r != 0 && Addr(r) != ~0ull; r = Next(r)) {
            if (Size(r) != 0) {
                ++used;
                const u32 kind = R<u32>(r + 0x20) & 7;
                ++count[kind];
                bytes[kind] += static_cast<u32>(Size(r));
            }
        }
    }
    u32 vacant = 0, free_chunks = 0;
    for (u32 i = 0, n = R<u32>(heap + 0x98); i < n; ++i) {
        vacant += R<u64>(R<u64>(heap + 0x90) + 0x28ull * i) == 0 ? 1 : 0;
    }
    for (u64 c = R<u64>(heap + 0x70); c != 0; c = Next(c)) {
        ++free_chunks;
    }
    if (detail) {
        static constexpr const char* kinds[] = {"RenderTarget", "Depth/Stencil", "Texture", "Buffer", "CommandBuffer", "Shader", "Other"};
        LOG_INFO(Core, "[Memblock statistics(Type)]");
        for (int k = 0; k < 7; ++k) {
            LOG_INFO(Core, "{:<16} n={:<8} size={}KB", kinds[k], count[k], bytes[k] >> 10);
        }
    }
    u32 largest = Largest(R<u64>(heap + 0x70));
    if (R<u64>(heap + 0x80) != 0) {
        const u32 in_long = Largest(R<u64>(heap + 0x80));
        largest = in_long < largest ? largest : in_long;
    }
    const float mb = R<float>(Global(0x024fa898));
    // issue 66: the engine prints the length of the list + 0x70 as Vacant and the empty records + 0x90 as Free (0246d4c7)
    LOG_INFO(Core, "Chunk stats [Use {}][Vacant {}][Free {}], Largest Block {:.3f} MB", used, free_chunks, vacant, static_cast<float>(largest) * mb);
    u64 space[3] = {};
    FreeSpace(heap, reinterpret_cast<u64>(space), 0, 0, 0, 0);
    u64 used_bytes = 0;
    for (u32 b = 0; b < 0x200; ++b) {
        for (u64 r = R<u64>(heap + 0xf0 + 8ull * b); r != 0; r = Next(r)) {
            used_bytes += Size(r);
        }
    }
    // A18 step 5: FreeSpace answers the small garlic heap with the removed bytes added (what the engine's readers expect); the check and this print
    // use the heap's own free room (issue 235: the added bytes made every start log a broken block)
    if (heap == garlic_heap.load(std::memory_order_relaxed)) {
        space[0] -= std::min(space[0], GarlicRemovedBytes());
    }
    if (R<u64>(heap + 0x50) != used_bytes + space[0]) {
        LOG_ERROR(Core, "Gomalloc block is broken {} != {}(used) + {}(free)", R<u64>(heap + 0x50), used_bytes, space[0]);
    }
    LOG_INFO(Core, "Used {:.3f} MB, Free {:.3f} MB, Total {:.3f} MB{}", static_cast<float>(used_bytes) * mb, static_cast<float>(space[0]) * mb,
             static_cast<float>(R<u64>(heap + 0x50)) * mb,
             R<u64>(heap + 0x80) == 0 ? std::string{}
                                       : fmt::format(", [Longlife] Free {:.3f}/{:.3f} MB", static_cast<float>(space[1]) * mb,
                                                     static_cast<float>(R<u64>(heap + 0x58)) * mb));
    return 1;
}

u64 PS4_SYSV_ABI RegisterAllocator(u64 allocator, u64 name, u64, u64, u64, u64, u64, u64) {
    // The allocator base class's constructor (ghidra 0x01d67b50: allocator, name): no references, the base vtable, its name copied, index -1, + 0x20
    // = 1; under the registry lock it takes the next free table slot (after start-up: the first empty one from the hint), the table holds a
    // reference, the slot count, highest index and hint move.
    if (LegacyOn()) {
        return 0;
    }
    registered.fetch_add(1, std::memory_order_relaxed);
    W<u32>(allocator + 8, 0);
    W<u64>(allocator, Global(AllocatorBase));
    W<u64>(allocator + 0x10, Libc1(LibcStrdup, name));
    W<u32>(allocator + 0x18, 0xffffffffu);
    W<u32>(allocator + 0x20, 1);
    Libc1(RegistryLock, Global(0x069ac2b0));
    s64 index = 0;
    if ((R<u8>(Global(0x069ae2c0)) & 1) == 1) {
        index = R<s32>(Global(0x069ae2cc));
        while (index < 0x400 && R<u64>(Global(0x069ac2c0) + 8 * index) != 0) {
            ++index;
        }
    } else {
        index = R<u32>(Global(0x069ae2c8));
        W<u32>(Global(0x069ae2c8), static_cast<u32>(index) + 1);
    }
    const s32 slot_index = static_cast<s32>(index);
    W<s32>(allocator + 0x18, slot_index);
    const u64 slot = Global(0x069ac2c0) + 8ll * slot_index;
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(allocator);
    if (allocator != old) {
        if (allocator != 0 && R<u32>(allocator + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(allocator + 8)).fetch_add(1);
        }
        if (old != 0 && R<u32>(old + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(old + 8));
            if (refs.fetch_sub(1) == 1) {
                if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
                    refs.store(0xdeadc0deu);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(old) + 0x10))(old);
                } else {
                    Libc1(0x01cd54c0, old); // the engine's deferred delete
                }
            }
        }
    }
    W<u32>(Global(0x069ae2d0), R<u32>(Global(0x069ae2d0)) + 1);
    if (R<s32>(Global(0x069ae2c4)) < slot_index) {
        W<s32>(Global(0x069ae2c4), slot_index);
    }
    W<s32>(Global(0x069ae2cc), slot_index + 1);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(0x069ac2b0))).store(0);
    return 1;
}

u64 PS4_SYSV_ABI SpaceOwns(u64 allocator, u64 ptr, u64, u64, u64, u64, u64, u64) {
    // A dlmalloc space allocator's ownership test (vtable 0x026ea040 + 0x38, ghidra 0x01d71880): the pointer inside its space (state + 0x38: base
    // + 0x18, size + 0x360), both ends excluded
    if (LegacyOn()) {
        return 0;
    }
    space_owns.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a17a_space_owns", "allocator {:#x} ptr {:#x}", allocator, ptr);
    const u64 state = R<u64>(allocator + 0x38);
    if (state == 0) {
        return 1ull << 63;
    }
    const u64 start = R<u64>(state + 0x18);
    return (1ull << 63) | (start < ptr && ptr < start + R<u64>(state + 0x360) ? 1u : 0u);
}

namespace {
std::atomic<u64> garlic_small{0}, garlic_removed{0}, garlic_asked{0};
/// A18 step 5 (2026-12-01): the render set-up 0x01dd39d0 sizes the garlic (GPU) heap at 0x01dd3a46 (mov r15d, imm32; the eboot patch makes it 4064 MB).
/// With every engine GPU allocation in our own memory (A18 level 7) the heap keeps only Gomalloc's bookkeeping (~4 MB), so it gets 256 MB and the
/// PS4 GPU block is gone (the runtime's direct memory pool shrinks to match). TLG_VKB_A18_NO_GUEST below 7, or the PS4 path (TLG_VKB not 1), keeps the full size.
constexpr u64 GarlicSmallBytes = 256ull << 20;
u64 PS4_SYSV_ABI GarlicSize(GuestHooks::MidContext* c) {
    // the same rule as the runtime's pool (src/runtime_memory.c): our Vulkan backend on (TLG_VKB=1) and A18 level 7 or more
    static const bool vkb = [] { const char* e = std::getenv("TLG_VKB"); return e != nullptr && e[0] == '1'; }();
    static const bool full = [] { const char* e = std::getenv("TLG_A18_GARLIC_FULL"); return e != nullptr && e[0] == '1'; }(); // bisect switch
    if (!vkb || Core::A18::NoGuestLevel() < 7 || full) {
        return 0;
    }
    const u64 asked = garlic_asked.load(std::memory_order_relaxed); // the displaced mov r15d's imm32 (the eboot patch's size), read before the hook
    garlic_removed.store(asked > GarlicSmallBytes ? asked - GarlicSmallBytes : 0, std::memory_order_relaxed);
    c->r15 = GarlicSmallBytes;
    if (garlic_small.fetch_add(1, std::memory_order_relaxed) == 0) {
        LOG_INFO(Core, "A18: garlic heap {} MB (PS4 GPU block removed; TLG_VKB_A18_NO_GUEST=0 restores it)", GarlicSmallBytes >> 20);
    }
    return Global(0x01dd3a4c);
}
} // namespace

u64 GarlicRemovedBytes() {
    return garlic_removed.load(std::memory_order_relaxed);
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "mem_a18_garlic_size") {
        // resolved while the hooks are read, before any is written: the site still holds the eboot's mov r15d, imm32
        garlic_asked.store(R<u32>(Global(0x01dd3a48)), std::memory_order_relaxed);
        return reinterpret_cast<u64>(&GarlicSize);
    }
    if (n == "mem_gomalloc_init") {
        return reinterpret_cast<u64>(&HeapInit);
    }
    if (n == "mem_gomalloc_dump") {
        return reinterpret_cast<u64>(&HeapDumpOurs);
    }
    if (n == "mem_allocator_register") {
        return reinterpret_cast<u64>(&RegisterAllocator);
    }
    if (n == "mem_space_owns") {
        return reinterpret_cast<u64>(&SpaceOwns);
    }
    if (n == "mem_sys_alloc") {
        return reinterpret_cast<u64>(&SysAlloc);
    }
    if (n == "mem_sys_realloc") {
        return reinterpret_cast<u64>(&SysRealloc);
    }
    if (n == "mem_sys_free") {
        return reinterpret_cast<u64>(&SysFree);
    }
    if (n == "mem_sys_owns") {
        return reinterpret_cast<u64>(&SysOwns);
    }
    if (n == "mem_sys_rehome") {
        return reinterpret_cast<u64>(&SysRehome);
    }
    if (n == "mem_sys_destroy") {
        return reinterpret_cast<u64>(&SysDestroy);
    }
    if (n == "mem_sys_delete") {
        return reinterpret_cast<u64>(&SysDelete);
    }
    return 0;
}

bool Owned() {
    return !LegacyOn();
}

u64 Entry(const char* hook) {
    const std::string_view n{hook};
    if (Owned()) {
        if (n == "GomallocAlloc") {
            return reinterpret_cast<u64>(&Alloc);
        }
        if (n == "GomallocFree") {
            return reinterpret_cast<u64>(&Free);
        }
        if (n == "GomallocStats") {
            return reinterpret_cast<u64>(&FreeSpace);
        }
    }
    return GuestHooks::OriginalEntry(hook);
}

namespace {
/// The engine's own consistency rule for a heap (its stats dump prints "Gomalloc block is broken" otherwise): used (the address buckets) + free (both
/// free lists) == total (+ 0x50); and each free list in address order without overlaps. Under the heap mutex.
nlohmann::json CheckHeap(u64 heap) {
    if (heap == 0) {
        return nullptr;
    }
    HeapLock lock(heap);
    u64 used = 0, used_blocks = 0, free = 0, free_chunks = 0, disorder = 0;
    for (u32 b = 0; b < 0x200; ++b) {
        for (u64 r = R<u64>(heap + 0xf0 + 8ull * b); r != 0 && Addr(r) != ~0ull; r = Next(r)) {
            used += Size(r);
            ++used_blocks;
        }
    }
    for (const u64 head : {R<u64>(heap + 0x70), R<u64>(heap + 0x80)}) {
        u64 end = 0;
        for (u64 c = head; c != 0; c = Next(c)) {
            free += Size(c);
            ++free_chunks;
            if (Addr(c) < end) {
                ++disorder;
            }
            end = Addr(c) + Size(c);
        }
    }
    const u64 total = R<u64>(heap + 0x50);
    return {{"total", total}, {"used", used}, {"used_blocks", used_blocks}, {"free", free}, {"free_chunks", free_chunks}, {"disorder", disorder},
            {"ok", used + free == total && disorder == 0}};
}
} // namespace

nlohmann::json Report() {
    if (NativeDraw::ImageBase() == 0) {
        return nlohmann::json::object(); // the old renderer (TLG_VKB=0) never sets it: reading the game's heap would fault
    }
    const u64 holder = R<u64>(Global(0x06b03558));
    // the allocator table: index -> class (vtable) and name
    nlohmann::json table = nlohmann::json::object();
    for (u32 i = 0; i < 0x400; ++i) {
        const u64 a = R<u64>(Global(0x069ac2c0) + 8ull * i);
        if (a == 0) {
            continue;
        }
        const u64 vt = R<u64>(a) - NativeDraw::ImageBase() + 0x1000000;
        const u64 name = R<u64>(a + 0x10);
        table[fmt::format("{}", i)] = fmt::format("{:x} {}", vt, name != 0 ? reinterpret_cast<const char*>(name) : "");
    }
    return {{"enabled", !LegacyOn()},
            {"allocators", table},
            {"setup", {{"heaps_made", heaps_made.load()}, {"dumps", dumps.load()}, {"registered", registered.load()}, {"space_owns", space_owns.load()}, {"a18_garlic_small", garlic_small.load()}, {"a18_garlic_removed_mb", garlic_removed.load() >> 20}}},
            {"sys", {{"allocs", sys_allocs.load()}, {"reallocs", sys_reallocs.load()}, {"frees", sys_frees.load()}, {"owns", sys_owns.load()},
                     {"rehomes", sys_rehomes.load()}, {"rehome_moved", sys_rehome_moved.load()}, {"destroyed", sys_destroyed.load()}}},
            {"garlic", holder != 0 ? CheckHeap(R<u64>(holder + 0x100b8)) : nlohmann::json(nullptr)},
            {"onion", holder != 0 ? CheckHeap(R<u64>(holder + 0x100e8)) : nlohmann::json(nullptr)},
            {"gomalloc",
             {{"allocs", allocs.load()}, {"alloc_bytes", alloc_bytes.load()}, {"failed", alloc_failed.load()}, {"top_down", top_down.load()},
              {"long_life", long_life.load()}, {"splits", splits.load()}, {"no_record", no_record.load()}, {"frees", frees.load()},
              {"free_bytes", free_bytes.load()}, {"free_unknown", free_unknown.load()}, {"free_lost", free_lost.load()}, {"queries", queries.load()}}}};
}

} // namespace Core::NativeMemory
