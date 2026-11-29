// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17a: see native_memory.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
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
    return {{"enabled", !LegacyOn()},
            {"garlic", holder != 0 ? CheckHeap(R<u64>(holder + 0x100b8)) : nlohmann::json(nullptr)},
            {"onion", holder != 0 ? CheckHeap(R<u64>(holder + 0x100e8)) : nlohmann::json(nullptr)},
            {"gomalloc",
             {{"allocs", allocs.load()}, {"alloc_bytes", alloc_bytes.load()}, {"failed", alloc_failed.load()}, {"top_down", top_down.load()},
              {"long_life", long_life.load()}, {"splits", splits.load()}, {"no_record", no_record.load()}, {"frees", frees.load()},
              {"free_bytes", free_bytes.load()}, {"free_unknown", free_unknown.load()}, {"free_lost", free_lost.load()}, {"queries", queries.load()}}}};
}

} // namespace Core::NativeMemory
