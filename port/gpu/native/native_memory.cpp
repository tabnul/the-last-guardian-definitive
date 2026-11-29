// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17a: see native_memory.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_memory.h"

namespace Core::NativeMemory {
namespace {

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
    if (ptr == 0) {
        return 1ull << 63;
    }
    const u64 block = ptr - 0x10;
    const u64 usable = Libc1(MspaceUsableSize, block);
    const bool high = block >= R<u64>(Global(SplitAddress));
    const bool small = usable < 0x480001;
    if (small == high) {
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
    W<u64>(allocator, Global(AllocatorBase));
    Libc1(LibcFree, R<u64>(allocator + 0x10));
    if (allocator != 0) {
        W<u8>(allocator - 0x10, R<u8>(allocator - 0x10) | 0x80);
        Libc1(LibcFree, allocator - 0x10);
    }
    return 1;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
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
