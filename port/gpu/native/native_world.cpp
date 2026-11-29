// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17d: the game world's per-frame tasks done by our code. Written from the engine's code read in Ghidra (asm and
// decompile read side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_WORLD=1, per part with TLG_WORLD_OFF=gom,region,
// step,events.

#include <intrin.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <utility>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <string>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_draw.h"
#include "native/native_world.h"

namespace Core::NativeWorld {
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
template <class... A>
u64 CallA(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
u64 Vcall(u64 object, u32 slot) {
    return R<u64>(R<u64>(object) + slot);
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

constexpr u64 App = 0x069a1b40, ClassTable = 0x069ae948, DeferredDelete = 0x01cd54c0, PthreadSelf = 0x024bdbd8, MutexLock = 0x024bdbf8,
              MutexUnlock = 0x024bdbb8, Gather = 0x01d89a30, Visit = 0x01d89d30, JobCreate = 0x01e462c0, JobRun = 0x01e4baf0,
              JobPool = 0x069f2b40;

bool Off(const char* part) {
    static const char* legacy = std::getenv("TLG_LEGACY_ENGINE_WORLD");
    static const char* parts = std::getenv("TLG_WORLD_OFF");
    return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, part) != nullptr);
}

std::atomic<u64> gom_runs{0}, gom_queued{0}, gom_objects{0}, gom_moved{0}, gom_expired{0}, region_runs{0}, region_loads{0},
    region_unloads{0}, step_runs{0}, step_jobs{0}, step_gathered[5]{}, event_runs[2]{}, event_handlers[2]{};

/// The wait between lock tries. The engine waits 100 us on a PS4 timer; a Windows sleep of 100 us lasts ~1 ms, which cost ~10 fps in the
/// cave (Modifier, 2026-11-29). Ours: CPU pauses first, then yields.
void Backoff(u32& tries) {
    if (++tries < 64) {
        _mm_pause();
    } else {
        std::this_thread::yield();
    }
}
/// A counted engine object's reference dropped (the last one destroys it, vtable + 0x10, on a thread that may; else the deferred delete).
void Release(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, 0x10))(object);
    } else {
        CallA(DeferredDelete, object);
    }
}
/// The engine's array spin lock (+ 0x14): 0 -> 1, else 100 us waits.
void ArrayLock(u64 array_at) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(array_at + 0x14));
    u32 tries = 0;
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        Backoff(tries);
    }
}
void ArrayUnlock(u64 array_at) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(array_at + 0x14)).compare_exchange_strong(held, 0);
}
/// A counted-pointer array (data + 0, count + 8) emptied: every slot cleared and released, the count to 0 (memory kept).
void ArrayReleaseAll(u64 array_at) {
    for (u32 i = 0; i < R<u32>(array_at + 8); ++i) {
        const u64 slot = R<u64>(array_at) + 8ull * i;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    W<u32>(array_at + 8, 0);
}
/// The class table's recursive lock (+ 0x201028 mutex, + 0x201030 owner, + 0x201038 depth).
void ClassLock() {
    const u64 t = R<u64>(Global(ClassTable));
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(t + 0x201030) != self) {
        CallA(MutexLock, t + 0x201028);
        W<u64>(t + 0x201030, self);
    }
    W<s32>(t + 0x201038, R<s32>(t + 0x201038) + 1);
}
void ClassUnlock() {
    const u64 t = R<u64>(Global(ClassTable));
    W<s32>(t + 0x201038, R<s32>(t + 0x201038) - 1);
    if (R<s32>(t + 0x201038) == 0) {
        W<u64>(t + 0x201030, 0);
        CallA(MutexUnlock, t + 0x201028);
    }
}
/// The live objects of a class (its global) gathered into `list` by the engine's enumerator with its filter callback, under the class lock.
void GatherClass(u64 list, u64 class_global, u64 filter) {
    ArrayReleaseAll(list);
    ClassLock();
    CallA(Gather, R<u64>(Global(class_global)), Global(filter), list);
    ClassUnlock();
}
/// A job made from a description (function, 0, 0, 0) by the scheduler and handed to the pool once its last creation reference goes.
void SubmitJob(u64 job) {
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(job + 0x28)).fetch_sub(1) != 1) {
        return;
    }
    const u64 pool = R<u64>(Global(JobPool));
    if ((R<u8>(pool + 0x100) & 1) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(pool, 0x70))(pool, job);
    } else {
        CallA(JobRun, pool, job, u64{0xffffffffu});
    }
}

/// An object's end of life (ghidra 0x01d1f3c0): its body (+ 0x28) told to go (vtable + 0x30) under the world write lock.
void Expire(u64 o) {
    const u64 body = R<u64>(o + 0x28);
    if (body == 0) {
        return;
    }
    CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
    // the owner's remove-component method takes the component too (rsi): it was missing here, which only worked while rsi held it by luck
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(body, 0x30))(body, o);
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + 0x240)).fetch_sub(1) == 1) {
        W<u64>(world + 0x248, 0);
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(world + 0x23c)).store(0);
    }
    ClassUnlock();
    gom_expired.fetch_add(1, std::memory_order_relaxed);
}

/// |now - was| (the engine's blend of the two differences) at or above 1e-5 (0x024ef870); unordered counts as not moved.
bool Moved(float now, float was) {
    const float d = now - was, back = was - now;
    return (0.f < d ? d : back) >= R<float>(Global(0x024ef870));
}

} // namespace

u64 PS4_SYSV_ABI GameObjectManagerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("gom")) {
        return 0;
    }
    gom_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(0x06832568)) + 0x48);
    // the objects queued since last frame (+ 0x10) filed into their buckets (0x018b3ba0) and taken off the queue (0x018b2fe0), last first
    ArrayLock(m + 0x10);
    for (s32 i = R<s32>(m + 0x18) - 1; i >= 0; --i) {
        CallA(0x018b3ba0, m, R<u64>(R<u64>(m + 0x10) + 8ull * static_cast<u32>(i)));
        CallA(0x018b2fe0, m + 0x10, u64{static_cast<u32>(i)});
        gom_queued.fetch_add(1, std::memory_order_relaxed);
    }
    ArrayUnlock(m + 0x10);
    const float dt = R<float>(R<u64>(Global(App)) + 0x19c);
    // the 256 name buckets (+ 0x28; node: + 8 its object array, + 0x10 next)
    u32 slot = 0;
    auto next_bucket = [&]() -> u64 {
        while (slot <= 0xff) {
            const u64 n = R<u64>(m + 0x28 + 8ull * slot);
            ++slot;
            if (n != 0) {
                return n;
            }
        }
        return 0;
    };
    for (u64 node = next_bucket(); node != 0;) {
        u64 next = R<u64>(node + 0x10);
        if (next == 0) {
            next = next_bucket();
        }
        const u64 objects = R<u64>(node + 8);
        for (s32 i = R<s32>(objects + 8) - 1; i >= 0; --i) {
            const u64 o = R<u64>(R<u64>(objects) + 8ull * static_cast<u32>(i));
            gom_objects.fetch_add(1, std::memory_order_relaxed);
            if (R<u32>(o + 8) == 1 && (R<u8>(o + 0x16) & 2) != 0) {
                CallA(0x018b2d20, m, o); // only the manager holds it: dropped
            } else if (R<u32>(o + 0x54) != R<u32>(o + 0x38)) {
                CallA(0x018b2d20, m, o); // renamed: filed again
                CallA(0x018b3ba0, m, o);
            }
            const u64 body = R<u64>(o + 0x28);
            if ((R<u8>(o + 0x5c) & 1) == 0 && body != 0 && R<u32>(o + 0x30) != 0) {
                const float x = R<float>(body + 0x120) + R<float>(body + 0x140);
                const float y = R<float>(body + 0x124) + R<float>(body + 0x144);
                const float z = R<float>(body + 0x128) + R<float>(body + 0x148);
                const u32 w = R<u32>(body + 0x12c);
                float wf;
                std::memcpy(&wf, &w, 4);
                const bool moved = Moved(x, R<float>(o + 0x40)) || Moved(y, R<float>(o + 0x44)) || Moved(z, R<float>(o + 0x48)) ||
                                   Moved(wf, R<float>(o + 0x4c));
                W<u32>(o + 0x3c, moved ? 1 : 0);
                W<float>(o + 0x40, x);
                W<float>(o + 0x44, y);
                W<float>(o + 0x48, z);
                W<u32>(o + 0x4c, w);
                if (moved) {
                    gom_moved.fetch_add(1, std::memory_order_relaxed);
                }
                const float life = R<float>(o + 0x98);
                if (!(0.f >= life)) {
                    const float age = dt + R<float>(o + 0x50);
                    W<float>(o + 0x50, age);
                    if (age > life) {
                        Expire(o);
                    }
                }
            } else {
                W<u32>(o + 0x3c, 0);
                W<u32>(o + 0x4c, 0);
            }
        }
        node = next;
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI RegionTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("region")) {
        return 0;
    }
    region_runs.fetch_add(1, std::memory_order_relaxed);
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(Global(0x068855b8)));
    u32 tries = 0;
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            break;
        }
        Backoff(tries);
    }
    const u32 read = R<u32>(Global(0x068855b0));
    const bool any = read != R<u32>(Global(0x068855b4));
    u64 region = 0;
    u32 load = 0;
    if (any) {
        const u64 entry = Global(0x06884db0) + 0x10ull * (read & 0x7f);
        region = R<u64>(entry);
        load = R<u32>(entry + 8);
        W<u32>(Global(0x068855b0), read + 1);
    }
    u32 held = 1;
    lock.compare_exchange_strong(held, 0);
    if (any) {
        if (load != 0) {
            CallA(0x018c7bf0, region);
            region_loads.fetch_add(1, std::memory_order_relaxed);
        } else {
            CallA(0x018c4eb0, region);
            region_unloads.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return 1ull << 63;
}

u64 PS4_SYSV_ABI WorldStep(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("step")) {
        return 0;
    }
    step_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    // 1: objects with a frame update (class 0x069ae2e0, filter 0x01e6fda0) -> one job each (0x01e6ff00, job vtable 0x026ed6e8), unless
    // the object is held (+ 0x2b1)
    GatherClass(world + 0x280, 0x069ae2e0, 0x01e6fda0);
    step_gathered[0].fetch_add(R<u32>(world + 0x288), std::memory_order_relaxed);
    {
        struct alignas(8) Description {
            u64 function;
            u64 zero0;
            u64 zero1;
            u64 zero2;
        } description{Global(0x01e6ff00), 0, 0, 0};
        const u32 n = R<u32>(world + 0x288);
        const u64 list = R<u64>(world + 0x280);
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(list + 8ull * i);
            if (R<u8>(o + 0x2b1) != 0) {
                continue;
            }
            const u64 job = CallA(JobCreate, reinterpret_cast<u64>(&description));
            W<u64>(job + 0x38, 0);
            W<u64>(job + 0x30, Global(0x026ed6e8));
            W<u64>(job + 0x40, o);
            const u64 owner = R<u64>(job + 0x10);
            W<u64>(job + 0x38, owner != 0 ? (u64{R<u32>(owner + 0x1c)} << 32) | R<u32>(owner + 0x20) : 0);
            SubmitJob(job);
            step_jobs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 2: class 0x069a1218 (filter 0x01e707d0), each stepped (0x01ce1820)
    GatherClass(world + 0x250, 0x069a1218, 0x01e707d0);
    step_gathered[1].fetch_add(R<u32>(world + 0x258), std::memory_order_relaxed);
    {
        const u32 n = R<u32>(world + 0x258); // count and list read once, as the engine does
        const u64 list = R<u64>(world + 0x250);
        for (u32 i = 0; i < n; ++i) {
            CallA(0x01ce1820, R<u64>(list + 8ull * i));
        }
    }
    // 3: class 0x069a35c0 (filter 0x01e70950): + 0x240 carried to + 0x238
    GatherClass(world + 0x268, 0x069a35c0, 0x01e70950);
    step_gathered[2].fetch_add(R<u32>(world + 0x270), std::memory_order_relaxed);
    {
        const u32 n = R<u32>(world + 0x270);
        const u64 list = R<u64>(world + 0x268);
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(list + 8ull * i);
            W<u32>(o + 0x238, R<u32>(o + 0x240));
        }
    }
    // 4, 5: classes 0x069a20e8 (filter 0x01e70a30) and 0x06af5b80 (filter 0x01e70b90) gathered for later readers
    GatherClass(world + 0x298, 0x069a20e8, 0x01e70a30);
    step_gathered[3].fetch_add(R<u32>(world + 0x2a0), std::memory_order_relaxed);
    GatherClass(world + 0x2b0, 0x06af5b80, 0x01e70b90);
    step_gathered[4].fetch_add(R<u32>(world + 0x2b8), std::memory_order_relaxed);
    // then every object of class 0x069b1e28 visited (0x01e70cf0)
    CallA(Visit, R<u64>(Global(0x069b1e28)), Global(0x01e70cf0), u64{0});
    return 1ull << 63;
}

namespace {
/// An object's class chain (+ 0x18, each class's parent at + 0) holds the class in `global`.
bool IsClass(u64 object, u64 global) {
    const u64 wanted = R<u64>(Global(global));
    u64 c = R<u64>(object + 0x18);
    if (c == wanted) {
        return true;
    }
    for (;;) {
        c = R<u64>(c);
        if (c == wanted) {
            return true;
        }
        if (c == 0) {
            return false;
        }
    }
}
/// The world's read lock (+ 0x23c), skipped by the thread that holds its write lock (+ 0x248).
void WorldReadLock(u64 world) {
    if (CallA(PthreadSelf) != R<u64>(world + 0x248)) {
        CallA(0x0120d030, world + 0x23c);
    }
}
void WorldReadUnlock(u64 world) {
    if (CallA(PthreadSelf) != R<u64>(world + 0x248)) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + 0x23c)).fetch_sub(1);
    }
}
/// The end of the world write lock taken by 0x01e6f300: its depth (+ 0x240) down, at 0 the holder and readers cleared; then the class lock.
void WorldWriteUnlock() {
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + 0x240)).fetch_sub(1) == 1) {
        W<u64>(world + 0x248, 0);
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(world + 0x23c)).store(0);
    }
    ClassUnlock();
}
u64 AllocatorAt(u32 index) {
    return R<u64>(Global(0x069ac2c0) + 8ull * index);
}

std::atomic<u64> transform_runs{0}, transform_attach{0}, transform_nodes{0}, transform_jobs{0};
} // namespace

u64 PS4_SYSV_ABI WorldTransform(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:WorldTransform (ghidra 0x01d0c5b0 -> 0x01e6d7e0 on the world)
    if (Off("transform")) {
        return 0;
    }
    transform_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    // the queued attachments (+ 0x8338, 0x18 bytes each: target + 0, object + 8, bone + 0x10): attached by class, then the queue emptied
    if (R<u32>(world + 0x8340) != 0) {
        const u64 queue = world + 0x8338;
        ArrayLock(queue);
        const u32 n = R<u32>(world + 0x8340);
        const u64 data = R<u64>(queue);
        for (u32 i = 0; i < n; ++i) {
            const u64 e = data + 0x18ull * i;
            const u64 o = R<u64>(e + 8);
            if (IsClass(o, 0x069a1f80)) {
                CallA(0x01d1b720, o, R<u64>(e), u64{R<u32>(e + 0x10)});
            } else if (IsClass(o, 0x069a20e0)) {
                const u64 target = R<u64>(e);
                CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(target, 0x28))(target, o);
                WorldWriteUnlock();
            }
            transform_attach.fetch_add(1, std::memory_order_relaxed);
        }
        u64 counts = R<u64>(world + 0x8340);
        for (u32 i = 0; i < static_cast<u32>(counts);) {
            CallA(0x01d1cfa0, R<u64>(queue) + 0x18ull * i);
            counts = R<u64>(world + 0x8340);
            ++i;
        }
        W<u32>(world + 0x8340, 0);
        if ((counts >> 32) != 0) {
            W<u32>(world + 0x8344, 0);
            const u64 old = R<u64>(queue);
            u64 fresh;
            if (old != 0) {
                const u64 a = AllocatorAt(R<u16>(old - 0xe));
                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, old, 0, 8, 1);
            } else {
                const u64 a = AllocatorAt(R<u32>(world + 0x8348));
                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, 0, 8, 1);
            }
            W<u64>(queue, fresh);
        }
        ArrayUnlock(queue);
    }
    WorldReadLock(world);
    W<u32>(world + 0x320, static_cast<u32>(CallA(0x01d1a360, world)));
    // the transform roots (+ 0x40): small trees whole; a big root (+ 0x28 above 1000 nodes) split into its children, its own node done here
    std::vector<u64> nodes;
    nodes.reserve(0x200);
    {
        const u32 n = R<u32>(world + 0x48);
        const u64 roots = R<u64>(world + 0x40);
        for (u32 i = 0; i < n; ++i) {
            const u64 root = R<u64>(roots + 8ull * i);
            if (R<u32>(root + 0x28) < 0x3e9) {
                nodes.push_back(root);
                continue;
            }
            const u32 kids = R<u32>(root + 0x48);
            const u64 kid_list = R<u64>(root + 0x40);
            for (u32 k = 0; k < kids; ++k) {
                nodes.push_back(R<u64>(kid_list + 8ull * k));
            }
            const u64 w = R<u64>(R<u64>(Global(App)) + 0x108);
            WorldReadLock(w);
            CallA(0x01d1b320, root);
            WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
        }
    }
    // smallest first (the engine's qsort with its comparer: node count + 0x28), so the order matches the engine's
    CallA(0x024bd948, reinterpret_cast<u64>(nodes.data()), u64{static_cast<u32>(nodes.size())}, u64{8}, Global(0x01e6df40));
    transform_nodes.fetch_add(nodes.size(), std::memory_order_relaxed);
    struct alignas(8) Description {
        u64 function, zero0, zero1, zero2;
    } description{Global(0x01e6df50), 0, 0, 0};
    const u64 total = world + 0x320;
    for (const u64 node : nodes) {
        if (R<u32>(node + 0x28) < 6) {
            // a tree of under 6 nodes: done here, its count added
            const u64 w = R<u64>(R<u64>(Global(App)) + 0x108);
            WorldReadLock(w);
            const s32 done = static_cast<s32>(CallA(0x01d1c3b0, node));
            WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(total)).fetch_add(done);
            continue;
        }
        const u64 job = CallA(JobCreate, reinterpret_cast<u64>(&description));
        W<u64>(job + 0x38, 0);
        W<u64>(job + 0x30, Global(0x026ed6a8));
        W<u64>(job + 0x40, total);
        W<u64>(job + 0x48, node);
        const u64 owner = R<u64>(job + 0x10);
        W<u64>(job + 0x38, owner != 0 ? (u64{R<u32>(owner + 0x1c)} << 32) | R<u32>(owner + 0x20) : 0);
        SubmitJob(job);
        transform_jobs.fetch_add(1, std::memory_order_relaxed);
    }
    WorldReadUnlock(world);
    return 1ull << 63;
}

namespace {
std::atomic<u64> volume_runs{0}, volume_nodes{0}, volume_big{0}, volume_pending{0};
void SpinLock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    u32 tries = 0;
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        Backoff(tries);
    }
}
void SpinUnlock(u64 word) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(held, 0);
}
void AddRef(u64 object) {
    if (object != 0 && R<u32>(object + 8) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(object + 8)).fetch_add(1);
    }
}
void WaitUntil(auto done) {
    u32 tries = 0;
    while (!done()) {
        Backoff(tries);
    }
}
} // namespace

u64 PS4_SYSV_ABI WorldVolumes(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:WorldVolumes (ghidra 0x01d0c990 -> 0x01e6dff0 on the world)
    if (Off("volumes")) {
        return 0;
    }
    volume_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    WorldReadLock(world);
    W<u32>(world + 0x21c, ~(R<u32>(world + 0x24) >> 9) & 1);
    // the trees to update: small roots whole, big roots (over 1000 nodes) by their children; each held while listed
    std::vector<u64> nodes, big;
    nodes.reserve(0x200);
    {
        const u32 n = R<u32>(world + 0x48);
        const u64 roots = R<u64>(world + 0x40);
        for (u32 i = 0; i < n; ++i) {
            const u64 root = R<u64>(roots + 8ull * i);
            if (R<u32>(root + 0x28) < 0x3e9) {
                AddRef(root);
                nodes.push_back(root);
                continue;
            }
            const u32 kids = R<u32>(root + 0x48);
            const u64 kid_list = R<u64>(root + 0x40);
            for (u32 k = 0; k < kids; ++k) {
                const u64 kid = R<u64>(kid_list + 8ull * k);
                AddRef(kid);
                nodes.push_back(kid);
            }
            AddRef(root);
            big.push_back(root);
            // the big root's "visible" flag (+ 0x21c): from its own bits (+ 0x24 & 0x600), else from its parent (+ 0x38: its flag, or the
            // match of this root's region + 0x218 with the parent's + 0x220)
            if ((R<u32>(root + 0x24) & 0x600) != 0) {
                W<u32>(root + 0x21c, ~(R<u32>(root + 0x24) >> 9) & 1);
            } else if (const u64 parent = R<u64>(root + 0x38); parent != 0) {
                const s32 region = R<s32>(parent + 0x220);
                W<u32>(root + 0x21c, region == -1 ? R<u32>(parent + 0x21c) : (R<s32>(root + 0x218) == region ? 1u : 0u));
            }
        }
    }
    volume_nodes.fetch_add(nodes.size(), std::memory_order_relaxed);
    volume_big.fetch_add(big.size(), std::memory_order_relaxed);
    // three helper jobs (0x01e6f280) and this thread take trees from the back of the list (0x01d1c410(node, 0)), counts summed
    struct alignas(8) Shared {
        u64 data;
    } shared{reinterpret_cast<u64>(nodes.data())};
    alignas(4) s32 remaining = static_cast<s32>(nodes.size()), done = -1, started = -1, sum = 0;
    struct alignas(8) Description {
        u64 function, zero0, group, zero2;
    } description{Global(0x01e6f280), 0, 0, 0};
    for (int j = 0; j < 3; ++j) {
        const u64 job = CallA(JobCreate, reinterpret_cast<u64>(&description));
        W<u64>(job + 0x38, 0);
        W<u64>(job + 0x30, Global(0x026ed6c8));
        W<u64>(job + 0x40, reinterpret_cast<u64>(&shared));
        W<u64>(job + 0x48, reinterpret_cast<u64>(&remaining));
        W<u64>(job + 0x50, reinterpret_cast<u64>(&done));
        W<u64>(job + 0x58, reinterpret_cast<u64>(&started));
        W<u64>(job + 0x60, reinterpret_cast<u64>(&sum));
        const u64 owner = R<u64>(job + 0x10);
        W<u64>(job + 0x38, owner != 0 ? (u64{R<u32>(owner + 0x1c)} << 32) | R<u32>(owner + 0x20) : 0);
        SubmitJob(job);
    }
    std::atomic_ref<s32> remaining_ref(remaining), done_ref(done), started_ref(started), sum_ref(sum);
    started_ref.fetch_add(1);
    for (s32 i; (i = remaining_ref.fetch_sub(1)) > 0;) {
        sum_ref.fetch_add(static_cast<s32>(CallA(0x01d1c410, nodes[static_cast<u32>(i) - 1], u64{0})));
    }
    done_ref.fetch_add(1);
    if (started_ref.load() != 0) {
        WaitUntil([&] { return done_ref.load() == started_ref.load(); });
    }
    WorldReadUnlock(world);
    WaitUntil([&] { return done_ref.load() == 3; });
    W<u32>(world + 0x28, static_cast<u32>(sum_ref.load()) + static_cast<u32>(big.size()));
    // the big roots' own nodes (0x01d1c410(root, 1))
    for (const u64 root : big) {
        AddRef(root);
        CallA(0x01d1c410, root, u64{1});
        Release(root);
    }
    // the pending ring (+ 0x328, 4096 counted entries; read + 0x8328, write + 0x832c, lock + 0x8330): under the world write lock each taken
    // and finished by class (0x069a1f80: 0x01d1d0b0; 0x069a20e0: the end of life 0x01d1f3c0)
    const u64 ring_lock = world + 0x8330;
    SpinLock(ring_lock);
    const bool pending = R<u32>(world + 0x8328) != R<u32>(world + 0x832c);
    SpinUnlock(ring_lock);
    if (pending) {
        CallA(0x01e6f300, world);
        u64 held = 0;
        for (;;) {
            SpinLock(ring_lock);
            if (R<u32>(world + 0x8328) == R<u32>(world + 0x832c)) {
                SpinUnlock(ring_lock);
                break;
            }
            const u32 slot = R<u32>(world + 0x8328) & 0xfff;
            const u64 entry = R<u64>(world + 0x328 + 8ull * slot);
            if (entry != held) {
                AddRef(entry);
                Release(held);
            }
            held = entry;
            W<u32>(world + 0x8328, R<u32>(world + 0x8328) + 1);
            if (const u64 o = R<u64>(world + 0x328 + 8ull * slot); o != 0) {
                W<u64>(world + 0x328 + 8ull * slot, 0);
                Release(o);
            }
            SpinUnlock(ring_lock);
            volume_pending.fetch_add(1, std::memory_order_relaxed);
            if (IsClass(held, 0x069a1f80)) {
                CallA(0x01d1d0b0, held);
            } else if (IsClass(held, 0x069a20e0)) {
                CallA(0x01d1f3c0, held);
            }
        }
        if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + 0x240)).fetch_sub(1) == 1) {
            W<u64>(world + 0x248, 0);
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(world + 0x23c)).store(0);
        }
        ClassUnlock();
        const u64 last = held;
        held = 0;
        Release(last);
    }
    if (description.group != 0) {
        CallA(0x01e4bd50, R<u64>(Global(JobPool)), description.group);
        description.group = 0;
    }
    for (u64& o : nodes) {
        const u64 x = o;
        o = 0;
        Release(x);
    }
    for (u64& o : big) {
        const u64 x = o;
        o = 0;
        Release(x);
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> sweep_runs{0}, sweep_dropped{0};
} // namespace

u64 PS4_SYSV_ABI AllocatorSweep(u64 classes_held, u64, u64, u64, u64, u64, u64, u64) {
    // ghidra 0x01d71f80 (edi: the caller holds the class lock): allocators only the table holds (refs 1) are dropped from the table
    // (0x069ac2c0, top index 0x069ae2c4); their index is freed for reuse unless the frame keeps it
    if (Off("allocators")) {
        return 0;
    }
    sweep_runs.fetch_add(1, std::memory_order_relaxed);
    const bool lock_classes = static_cast<u32>(classes_held) == 0;
    if (lock_classes) {
        ClassLock();
    }
    SpinLock(Global(0x069ac2b0));
    for (s64 i = R<s32>(Global(0x069ae2c4)); i >= 0; --i) {
        const u64 slot = Global(0x069ac2c0) + 8ull * static_cast<u64>(i);
        const u64 a = R<u64>(slot);
        if (a == 0 || R<u32>(a + 8) != 1) {
            continue;
        }
        if (static_cast<s32>(i) == R<s32>(Global(0x069ae2c4))) {
            W<s32>(Global(0x069ae2c4), static_cast<s32>(i) - 1);
        }
        const s32 index = R<s32>(a + 0x18);
        const u64 app = R<u64>(Global(App));
        const bool keep = app != 0 && R<u32>(app + 0xf38) == 1 && (R<u8>(Global(0x069ae2c0)) & 1) != 0 &&
                          index < R<s32>(Global(0x069ae2c8)) && R<u32>(app + 0xf88) != 0;
        if (!keep) {
            W<s32>(a + 0x18, -1);
            if (R<u64>(GuestTcb() - 0x40) == a) {
                W<u64>(GuestTcb() - 0x40, 0);
            }
            const s32 low = R<s32>(Global(0x069ae2cc));
            W<s32>(Global(0x069ae2cc), low <= index ? low : index);
            W<s32>(Global(0x069ae2d0), R<s32>(Global(0x069ae2d0)) - 1);
        }
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(0));
        sweep_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(0x069ac2b0))).store(0);
    if (lock_classes) {
        ClassUnlock();
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> event_task_runs{0}, event_added{0}, event_dropped{0};
/// The event lists' link (+ 0x38 next, + 0x40 the address that points at this node).
void EventUnlink(u64 node) {
    const u64 next = R<u64>(node + 0x38);
    if (next != 0) {
        W<u64>(next + 0x40, R<u64>(node + 0x40));
    }
    if (const u64 back = R<u64>(node + 0x40); back != 0) {
        W<u64>(back, R<u64>(node + 0x38));
    }
    W<u64>(node + 0x38, 0);
    W<u64>(node + 0x40, 0);
}
void EventPushFront(u64 head_at, u64 node) {
    if (const u64 first = R<u64>(head_at); first != 0) {
        W<u64>(first + 0x40, node + 0x38);
    }
    W<u64>(node + 0x38, R<u64>(head_at));
    W<u64>(node + 0x40, head_at);
    W<u64>(head_at, node);
}
/// One pointer appended to an engine array (data + 0, count + 8, capacity + 0xc, allocator + 0x10); growth count + min(count / 2 + 1,
/// 0x80000), reallocated by the block's owner (header kind 10).
void ArrayPush8(u64 array_at, u64 value) {
    const u32 index = R<u32>(array_at + 8);
    const u32 count = index + 1;
    W<u32>(array_at + 8, count);
    if (count > R<u32>(array_at + 0xc)) {
        u32 step = (count >> 1) + 1;
        step = step < 0x80000 ? step : 0x80000;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(array_at + 0xc, capacity);
        const u64 old = R<u64>(array_at);
        u64 fresh;
        if (old != 0) {
            const u32 header = R<u32>(old - 0x10);
            const u64 a = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, old, u64{capacity} * 8, 8, 1);
        } else {
            const u64 a = AllocatorAt(R<u32>(array_at + 0x10));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, u64{capacity} * 8, 8, 1);
        }
        W<u64>(array_at, fresh);
    }
    W<u64>(R<u64>(array_at) + 8ull * index, value);
}
} // namespace

u64 PS4_SYSV_ABI EventTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:Event (ghidra 0x01d0bd70 -> 0x01d2ab50(event manager, phase 0))
    if (Off("events")) {
        return 0;
    }
    event_task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 mgr = R<u64>(R<u64>(Global(App)) + 0xd0);
    // the manager's recursive lock (mutex + 0, owner + 8, depth + 0x10)
    if (const u64 self = CallA(PthreadSelf); R<u64>(mgr + 8) != self) {
        CallA(MutexLock, mgr);
        W<u64>(mgr + 8, self);
    }
    W<s32>(mgr + 0x10, R<s32>(mgr + 0x10) + 1);
    const u64 active = mgr + 0x30; // the handler array; lists: + 0x18 new, + 0x20 dropped, + 0x28 live
    ArrayLock(active);
    // the dropped list: handlers only the manager holds end (their sounds released, 0x01d2a190, once per count); the rest live again
    const u64 sounds = R<u64>(Global(0x069a25d0));
    for (u64 node = R<u64>(mgr + 0x20); node != 0;) {
        const u64 next = R<u64>(node + 0x38);
        EventUnlink(node);
        if (R<u32>(node + 8) == 1) {
            const u64 held_at = node + 0x48;
            if (const u64 held = R<u64>(held_at); held != 0 && R<u32>(held + 0x30) != 0) {
                for (s32 i = R<s32>(held + 0x30) - 1; i >= 0; --i) {
                    const u64 e = R<u64>(R<u64>(held_at) + 0x28) + 0xcull * static_cast<u32>(i);
                    for (u32 k = R<u32>(e + 8); k != 0; --k) {
                        CallA(0x01d2a190, sounds, e, e + 4, held_at);
                    }
                }
            }
            Release(node);
            event_dropped.fetch_add(1, std::memory_order_relaxed);
        } else {
            EventPushFront(mgr + 0x28, node);
            ArrayPush8(active, node);
        }
        node = next;
    }
    // the new list (under its own lock + 0x4c): live unless only the manager holds it
    SpinLock(mgr + 0x4c);
    for (u64 node = R<u64>(mgr + 0x18); node != 0;) {
        const u64 next = R<u64>(node + 0x38);
        EventUnlink(node);
        if (R<u32>(node + 8) == 1) {
            EventPushFront(mgr + 0x20, node);
        } else {
            EventPushFront(mgr + 0x28, node);
            ArrayPush8(active, node);
            event_added.fetch_add(1, std::memory_order_relaxed);
        }
        node = next;
    }
    SpinUnlock(mgr + 0x4c);
    // live handlers only the manager holds move to the dropped list (swap with the last)
    u32 n = R<u32>(mgr + 0x38);
    for (u32 i = 0; i < n; ++i) {
        const u64 node = R<u64>(R<u64>(active) + 8ull * i);
        if (R<u32>(node + 8) != 1) {
            continue;
        }
        EventUnlink(node);
        EventPushFront(mgr + 0x20, node);
        if (const u32 count = R<u32>(mgr + 0x38); count - 1 > i) {
            W<u64>(R<u64>(active) + 8ull * i, R<u64>(R<u64>(active) + 8ull * (count - 1)));
        }
        W<u32>(mgr + 0x38, R<u32>(mgr + 0x38) - 1);
        --n;
        --i;
    }
    W<u32>(mgr + 0x48, R<u32>(mgr + 0x38));
    ArrayUnlock(active);
    W<s32>(mgr + 0x10, R<s32>(mgr + 0x10) - 1);
    if (R<s32>(mgr + 0x10) == 0) {
        W<u64>(mgr + 8, 0);
        CallA(MutexUnlock, mgr);
    }
    // the phase-0 handlers run (0x01d27c60)
    for (u32 i = 0, count = R<u32>(mgr + 0x38); i < count; ++i) {
        const u64 h = R<u64>(R<u64>(mgr + 0x30) + 8ull * i);
        if (R<u32>(h + 0x68) == 0) {
            CallA(0x01d27c60, h);
        }
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> modifier_runs{0}, modifier_items{0}, modifier_moves{0};
/// The engine's managed-list pattern: an owner with three intrusive lists (new, dropped, live; link: next + `link`, back address + `link` +
/// 8) and the live array. Dropped items end (`end`) when only the owner holds them, else go live again; new items (under their lock) go
/// live, or straight to dropped; live items only the owner holds move to dropped (swap with the last, then `unlisted`). Returns whether any
/// item moved.
struct ListSet {
    u32 fresh, dropped, live, array, fresh_lock, link;
};
void LinkOut(u64 node, u32 link) {
    const u64 next = R<u64>(node + link);
    if (next != 0) {
        W<u64>(next + link + 8, R<u64>(node + link + 8));
    }
    if (const u64 back = R<u64>(node + link + 8); back != 0) {
        W<u64>(back, R<u64>(node + link));
    }
    W<u64>(node + link, 0);
    W<u64>(node + link + 8, 0);
}
void LinkFront(u64 head_at, u64 node, u32 link) {
    if (const u64 first = R<u64>(head_at); first != 0) {
        W<u64>(first + link + 8, node + link);
    }
    W<u64>(node + link, R<u64>(head_at));
    W<u64>(node + link + 8, head_at);
    W<u64>(head_at, node);
}
bool Settle(u64 owner, const ListSet& l, auto end, auto unlisted) {
    bool moved = false;
    const u64 array = owner + l.array;
    for (u64 node = R<u64>(owner + l.dropped); node != 0;) {
        const u64 next = R<u64>(node + l.link);
        LinkOut(node, l.link);
        if (R<u32>(node + 8) == 1) {
            end(node);
        } else {
            LinkFront(owner + l.live, node, l.link);
            ArrayPush8(array, node);
        }
        moved = true;
        node = next;
    }
    SpinLock(owner + l.fresh_lock);
    for (u64 node = R<u64>(owner + l.fresh); node != 0;) {
        const u64 next = R<u64>(node + l.link);
        LinkOut(node, l.link);
        if (R<u32>(node + 8) == 1) {
            LinkFront(owner + l.dropped, node, l.link);
        } else {
            LinkFront(owner + l.live, node, l.link);
            ArrayPush8(array, node);
        }
        moved = true;
        node = next;
    }
    SpinUnlock(owner + l.fresh_lock);
    u32 n = R<u32>(array + 8);
    for (u32 i = 0; i < n; ++i) {
        const u64 node = R<u64>(R<u64>(array) + 8ull * i);
        if (R<u32>(node + 8) != 1) {
            continue;
        }
        LinkOut(node, l.link);
        LinkFront(owner + l.dropped, node, l.link);
        if (const u32 count = R<u32>(array + 8); count - 1 > i) {
            W<u64>(R<u64>(array) + 8ull * i, R<u64>(R<u64>(array) + 8ull * (count - 1)));
        }
        W<u32>(array + 8, R<u32>(array + 8) - 1);
        unlisted(node);
        moved = true;
        --n;
        --i;
    }
    return moved;
}
void VcallVoid(u64 o, u32 slot) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, slot))(o);
}
} // namespace

u64 PS4_SYSV_ABI ModifierTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    // Task:Modifier (ghidra 0x01d0db00 -> 0x01d78420 on the modifier manager, app + 0xf8)
    if (Off("modifier")) {
        return 0;
    }
    modifier_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 m = R<u64>(R<u64>(Global(App)) + 0xf8);
    const auto release = [](u64 node) { Release(node); };
    const auto none = [](u64) {};
    // the modifiers (new + 0x120, dropped + 0x128, live + 0x130, array + 0x138; link + 0x28)
    ArrayLock(m + 0x138);
    Settle(m, ListSet{0x120, 0x128, 0x130, 0x138, 0x154, 0x28}, release, none);
    W<u32>(m + 0x150, R<u32>(m + 0x140));
    ArrayUnlock(m + 0x138);
    // the stepped objects (new + 0x158, dropped + 0x160, live + 0x168, array + 0x170): told when they leave (vtable + 0x78)
    ArrayLock(m + 0x170);
    Settle(m, ListSet{0x158, 0x160, 0x168, 0x170, 0x18c, 0x28}, release, [](u64 node) { VcallVoid(node, 0x78); });
    W<u32>(m + 0x188, R<u32>(m + 0x178));
    ArrayUnlock(m + 0x170);
    const float dt = R<float>(R<u64>(Global(App)) + 0x19c);
    for (u64 a = R<u64>(m + 0x130); a != 0; a = R<u64>(a + 0x28)) {
        VcallVoid(a, 0x50); // begin
        SpinLock(a + 0x70);
        // the modifier's entries (new + 0x38, dropped + 0x40, live + 0x48, array + 0x50; link + 0x38)
        ArrayLock(a + 0x50);
        const bool moved = Settle(a, ListSet{0x38, 0x40, 0x48, 0x50, 0x6c, 0x38}, release, none);
        W<u32>(a + 0x68, R<u32>(a + 0x58));
        ArrayUnlock(a + 0x50);
        if (moved) {
            VcallVoid(a, 0x48); // its entries changed
            modifier_moves.fetch_add(1, std::memory_order_relaxed);
        }
        // each entry by its request (+ 0x4c: 3 leave, 2 enter, 1 check) while it is on (+ 0x30) with a target (+ 0x50), then stepped
        const u32 n = R<u32>(a + 0x58);
        const u64 entries = R<u64>(a + 0x50);
        for (u32 i = 0; i < n; ++i) {
            const u64 e = R<u64>(entries + 8ull * i);
            const s32 request = R<s32>(e + 0x4c);
            const bool active = R<u32>(e + 0x50) != 0 && R<u32>(e + 0x30) != 0;
            if (request == 3) {
                if (active) {
                    VcallVoid(e, 0x58);
                }
            } else if (request == 2) {
                if (active) {
                    VcallVoid(e, 0x50);
                }
            } else if (request == 1 && !active &&
                       static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(e, 0x48))(e)) == 0) {
                continue;
            }
            W<u32>(e + 0x4c, 0);
            if (R<u32>(e + 0x30) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(e, 0x60))(e, dt);
            }
            modifier_items.fetch_add(1, std::memory_order_relaxed);
        }
        VcallVoid(a, 0x58); // end
        SpinUnlock(a + 0x70);
    }
    for (u64 b = R<u64>(m + 0x168); b != 0; b = R<u64>(b + 0x28)) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(b, 0x60))(b, dt);
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> drain_runs{0}, drain_released{0}, drain_full{0};
/// An engine allocator block freed: blocks with the engine header (kind 10) go back to their allocator, others to the C library.
void FreeBlock(u64 data) {
    if (data == 0) {
        return;
    }
    const u32 header = R<u32>(data - 0x10);
    const u64 owner = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
    if (owner != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(owner, 0x30))(owner, data, 1);
    } else {
        W<u8>(data - 0x10, static_cast<u8>(header) | 0x80);
        CallA(0x024bdc08, data - 0x10);
    }
}
/// One object taken from the deferred-delete ring (0x06920428, 65536 entries; read 0x069a0428, write 0x069a042c, lock 0x069a0430).
bool TakeDeferred(u64& object) {
    SpinLock(Global(0x069a0430));
    const u32 read = R<u32>(Global(0x069a0428));
    const bool any = read != R<u32>(Global(0x069a042c));
    if (any) {
        object = R<u64>(Global(0x06920428) + 8ull * (read & 0xffff));
        W<u32>(Global(0x069a0428), read + 1);
    }
    SpinUnlock(Global(0x069a0430));
    return any;
}
} // namespace

u64 PS4_SYSV_ABI DeferredDrain(u64 budget_us, u64, u64, u64, u64, u64, u64, u64) {
    // ghidra 0x01cd5a40 (edi: time budget in microseconds), run by the main loop: objects whose last reference went on a thread that may not
    // destroy (0x01cd54c0) are released here, on a thread marked as one that may (TCB - 0x48); returns how many are left
    if (Off("deferred")) {
        return 0;
    }
    drain_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 tcb = GuestTcb();
    W<u8>(tcb - 0x48, 1);
    const u64 ticks = u64{static_cast<u32>(budget_us)} * CallA(0x024bede8); // budget x counter frequency
    const u64 start = CallA(0x024bedd8);
    if (ticks < 1000000 || R<u32>(Global(0x069a0440)) != 0) {
        // no budget (or held objects waiting): everything, then the held list (0x069a0438, lock 0x069a044c) released and freed
        drain_full.fetch_add(1, std::memory_order_relaxed);
        for (u64 o = 0; TakeDeferred(o);) {
            Release(o);
            drain_released.fetch_add(1, std::memory_order_relaxed);
        }
        SpinLock(Global(0x069a044c));
        const u32 n = R<u32>(Global(0x069a0440));
        const u64 held = R<u64>(Global(0x069a0438));
        for (u32 i = 0; i < n; ++i) {
            Release(R<u64>(held + 8ull * i));
        }
        W<u32>(Global(0x069a0440), 0);
        FreeBlock(R<u64>(Global(0x069a0438)));
        W<u64>(Global(0x069a0438), 0);
        W<u32>(Global(0x069a0444), 0);
        SpinUnlock(Global(0x069a044c));
    } else {
        const u64 limit = ticks / 1000000;
        while (CallA(0x024bedd8) - start < limit) {
            u64 o = 0;
            if (!TakeDeferred(o)) {
                break;
            }
            Release(o);
            drain_released.fetch_add(1, std::memory_order_relaxed);
        }
    }
    W<u8>(tcb - 0x48, 0);
    SpinLock(Global(0x069a0430));
    const u32 left = R<u32>(Global(0x069a042c)) - R<u32>(Global(0x069a0428));
    SpinUnlock(Global(0x069a0430));
    return (1ull << 63) | left;
}

// ---- the event handler run (ghidra 0x01d27c60), called by the three event phases ----
namespace {
constexpr u64 EventRegistry = 0x069a25d0, NameTableAt = 0x02716230;
std::atomic<u64> handler_runs{0}, handler_events{0}, handler_actions[6]{};

const char* NameTextOf(u32 id) {
    return reinterpret_cast<const char*>(R<u64>(Global(NameTableAt) + 0x20ull * id));
}
void NameRefRaw(u32 id) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTableAt) + 0x20ull * id + 0x10)).fetch_add(1);
}
void NameUnref(u32 id) {
    if (id != 0 && std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTableAt) + 0x20ull * id + 0x10)).fetch_sub(1) == 1) {
        CallA(0x01e45a60, u64{id});
    }
}
/// A name slot cleared (its reference dropped).
void NameDrop(u64 slot) {
    if (const u32 id = R<u32>(slot); id != 0) {
        NameUnref(id);
        W<u32>(slot, 0);
    }
}
/// A name slot set to `id` (the engine's order: the new reference first, even for name 0).
void NameSet(u64 slot, u32 id) {
    if (R<u32>(slot) == id) {
        return;
    }
    NameRefRaw(id);
    NameDrop(slot);
    W<u32>(slot, id);
}
/// The event registry's callback for an action id (16 chains at registry + 0x870; node: id + 0, function + 8, next + 0x10). The first node
/// with the id answers, with or without a function.
u64 EventCallback(u32 id) {
    for (u64 n = R<u64>(R<u64>(Global(EventRegistry)) + 0x870 + 8ull * (id & 0xf)); n != 0; n = R<u64>(n + 0x10)) {
        if (R<u32>(n) == id) {
            return R<u64>(n + 8);
        }
    }
    return 0;
}

// Havok Script (Lua) entry points the engine calls; its stack top is state + 0x48, base + 0x50, 16-byte values (tag + 0, value + 8)
struct LuaValue {
    u64 tag;
    u64 value;
};
void LuaLock() {
    const u64 o = R<u64>(R<u64>(Global(App)) + 0x40);
    if (const u64 self = CallA(PthreadSelf); R<u64>(o + 0x10) != self) {
        CallA(MutexLock, o + 8);
        W<u64>(o + 0x10, self);
    }
    W<s32>(o + 0x18, R<s32>(o + 0x18) + 1);
}
void LuaUnlock() {
    const u64 o = R<u64>(R<u64>(Global(App)) + 0x40);
    W<s32>(o + 0x18, R<s32>(o + 0x18) - 1);
    if (R<s32>(o + 0x18) == 0) {
        W<u64>(o + 0x10, 0);
        CallA(MutexUnlock, o + 8);
    }
}
u64 LuaState() {
    const u64 holder = R<u64>(R<u64>(R<u64>(Global(App)) + 0x40) + 0x20);
    return holder != 0 ? R<u64>(holder + 8) : 0;
}
/// The Lua global named like "a.b.c" looked up segment by segment (each table lookup left on the stack); true when it ends on a function.
bool LuaFindFunction(u64 L, u32 name) {
    char text[0x400];
    std::strncpy(text, NameTextOf(name), 0x3ff);
    text[0x3ff] = 0;
    char* segment = text;
    for (;;) {
        char* dot = std::strchr(segment, '.');
        if (dot != nullptr) {
            *dot = 0;
        }
        u32 tag;
        u64 value;
        if (segment == text) {
            tag = R<u32>(L + 0x70); // the globals table
            value = R<u64>(L + 0x78);
        } else {
            tag = R<u32>(R<u64>(L + 0x48) - 0x10);
            value = R<u64>(R<u64>(L + 0x48) - 8);
        }
        CallA(0x01d505e0, L, reinterpret_cast<u64>(segment), u64{std::strlen(segment)});
        const u64 key = R<u64>(L + 0x48);
        const LuaValue r = reinterpret_cast<LuaValue(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(0x01ebb360))(
            L, tag, value, R<u32>(key - 0x10), R<u64>(key - 8));
        const u64 top = R<u64>(L + 0x48);
        W<u32>(top - 0x10, static_cast<u32>(r.tag));
        W<u64>(top - 8, r.value);
        W<u64>(L + 0x48, top);
        if (top - 0x10 < R<u64>(L + 0x50)) {
            break;
        }
        const u32 t = R<u32>(top - 0x10) & 0xf;
        if (t - 9 < 2 || t > 8 || dot == nullptr) {
            break;
        }
        segment = dot + 1;
        if (t != 5) { // only a table goes on
            break;
        }
    }
    const u64 top = R<u64>(L + 0x48);
    return top - 0x10 >= R<u64>(L + 0x50) && (R<u32>(top - 0x10) & 0xf) - 9 < 2;
}
/// The handler function called with (handler, binding, the event's three names), one result.
s32 LuaCallHandler(u64 L, u64 h, u64 b, u64 ev) {
    CallA(0x01d519c0, L, h);
    CallA(0x01d519c0, L, b);
    for (const u32 off : {0xcu, 0x10u, 0x14u}) {
        const u32 id = R<u32>(ev + off);
        CallA(0x01d505e0, L, reinterpret_cast<u64>(NameTextOf(id)), u64{R<u16>(Global(NameTableAt) + 0x20ull * id + 0x14)});
    }
    return static_cast<s32>(CallA(0x01e9aa50, L, u64{5}, u64{1}, u64{0}));
}
/// A failed call: its message (or "Lua unknown error") popped and printed.
void LuaReportError(u64 L) {
    u64 top = R<u64>(L + 0x48);
    u64 message = 0;
    if (top - 0x10 >= R<u64>(L + 0x50)) {
        message = CallA(0x01e75cd0, L, top - 0x10, u64{0});
        top = R<u64>(L + 0x48);
    }
    W<u64>(L + 0x48, top - 0x10);
    reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, ...)>(Global(0x01d4cc10))(L, Global(0x025937c6), message != 0 ? message : Global(0x025937b4));
}
/// The stack back to `saved` bytes above its base (new slots cleared), as the engine's inlined settop does.
void LuaRestore(u64 L, u64 saved) {
    const u64 shifted = saved << 0x1c;
    u64 target;
    if (static_cast<s32>(saved >> 4) >= 0) {
        target = static_cast<u64>(static_cast<s64>(shifted) >> 0x1c) + R<u64>(L + 0x50);
        for (u64 p = R<u64>(L + 0x48); p < target; p += 0x10) {
            W<u32>(p, 0);
        }
    } else {
        target = static_cast<u64>(static_cast<s64>(shifted + 0x100000000ull) >> 0x1c) + R<u64>(L + 0x48);
    }
    W<u64>(L + 0x48, target);
}
/// An engine array of 4-byte entries (data + 0, count + 8, capacity + 0xc, allocator + 0x10, lock + 0x14), on this thread's allocator.
struct NameArray {
    u64 data = 0;
    u32 count = 0, capacity = 0, allocator = 0, lock = 0;
};
u32 ThreadAllocatorIndex() {
    const u64 a = R<u64>(GuestTcb() - 0x40);
    return a != 0 ? R<u32>(a + 0x18) : 0;
}
void FreeNames(NameArray& a, bool names) {
    if (names) {
        for (u32 k = 0; k < a.count; ++k) {
            NameDrop(a.data + 4ull * k);
        }
    }
    if (a.data != 0) {
        FreeBlock(a.data);
    }
}

/// One action of a binding for event `ev`; `go_on` (the binding's + 0x38) may be changed by a Lua handler's boolean result.
void HandlerAction(u64 h, u64 b, u64 ev, u32& go_on) {
    const u32 kind = R<u32>(b + 0x2c);
    if (kind > 5) {
        return;
    }
    handler_actions[kind].fetch_add(1, std::memory_order_relaxed);
    switch (kind) {
    case 0: { // a registered callback by id (+ 0x30) with the binding's argument (+ 0x34)
        if (const u64 fn = EventCallback(R<u32>(b + 0x30)); fn != 0) {
            u32 zero = 0;
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(fn)(h, ev, b + 0x34, reinterpret_cast<u64>(&zero),
                                                                              Global(0x069a2504));
        }
        return;
    }
    case 1:
    case 2: { // a message to a named object (+ 0x30, resolved relative to the handler): the binding's name (1) or the event's (2)
        if (R<u32>(b + 0x30) == 0) {
            return;
        }
        alignas(16) u32 out[4] = {};
        CallA(0x01e1ca70, reinterpret_cast<u64>(out), h, b + 0x30);
        const u32 id = out[0];
        if (id != 0) {
            alignas(16) u8 target[0x400] = {};
            u64 extra = 0;
            if (CallA(0x01d8d2f0, reinterpret_cast<u64>(NameTextOf(id)), reinterpret_cast<u64>(target), reinterpret_cast<u64>(&extra)) != 0) {
                const u64 name_at = kind == 2 ? ev + 0x14 : b + 0x34;
                alignas(16) u8 message[0x20] = {};
                CallA(0x01e22b00, reinterpret_cast<u64>(message), reinterpret_cast<u64>(NameTextOf(R<u32>(name_at))), reinterpret_cast<u64>(target));
                CallA(0x01d25700, reinterpret_cast<u64>(target), extra, reinterpret_cast<u64>(message), u64{1});
            }
            NameDrop(reinterpret_cast<u64>(target) + 0x18);
            NameDrop(reinterpret_cast<u64>(target) + 0x14);
        }
        NameDrop(reinterpret_cast<u64>(&out[2]));
        NameDrop(reinterpret_cast<u64>(&out[1]));
        NameUnref(id);
        return;
    }
    case 3: { // a Lua chunk (+ 0x30 its text) run
        if (R<u32>(b + 0x30) == 0) {
            return;
        }
        LuaLock();
        const u64 L = LuaState();
        if (L == 0) {
            LOG_CRITICAL(Core, "[world] Havok Script: no Lua state for an event chunk (the engine asserts here)");
            std::abort();
        }
        if (static_cast<s32>(CallA(0x01e7e2a0, L, R<u64>(L + 0x10) + 0x558, reinterpret_cast<u64>(NameTextOf(R<u32>(b + 0x30))))) != 0 ||
            static_cast<s32>(CallA(0x01e9aa50, L, u64{0}, u64{0xffffffffu}, u64{0})) != 0) {
            LuaReportError(L);
        }
        LuaUnlock();
        return;
    }
    case 4: { // a Lua function (+ 0x30 "a.b.c"): a boolean result says whether later bindings still run
        if (R<u32>(b + 0x30) == 0) {
            return;
        }
        LuaLock();
        const u64 L = LuaState();
        const u64 saved = R<u64>(L + 0x48) - R<u64>(L + 0x50);
        if (LuaFindFunction(L, R<u32>(b + 0x30))) {
            if (LuaCallHandler(L, h, b, ev) != 0) {
                LuaReportError(L);
            } else if (const u64 top = R<u64>(L + 0x48); top - 0x10 >= R<u64>(L + 0x50)) {
                const u32 t = R<u32>(top - 0x10) & 0xf;
                if (t - 9 >= 2 && t <= 8 && t == 1) {
                    go_on = R<u32>(top - 8) != 0 ? 1 : 0;
                }
            }
        }
        LuaRestore(L, saved);
        LuaUnlock();
        return;
    }
    case 5: { // a Lua function returning callback lists: each (id, two names, a value) run as a registered callback
        const u32 index = ThreadAllocatorIndex();
        NameArray ids, names_b, values, names_d;
        names_d.allocator = ids.allocator = names_b.allocator = values.allocator = index;
        if (R<u32>(b + 0x30) != 0) {
            LuaLock();
            const u64 L = LuaState();
            const u64 saved = R<u64>(L + 0x48) - R<u64>(L + 0x50);
            if (LuaFindFunction(L, R<u32>(b + 0x30))) {
                if (LuaCallHandler(L, h, b, ev) != 0) {
                    LuaReportError(L);
                } else if (const u64 top = R<u64>(L + 0x48); top - 0x10 >= R<u64>(L + 0x50)) {
                    const u32 t = R<u32>(top - 0x10) & 0xf;
                    if (t == 0xc || t == 5) {
                        CallA(0x01d25010, L, reinterpret_cast<u64>(&ids), reinterpret_cast<u64>(&names_b), reinterpret_cast<u64>(&values),
                              reinterpret_cast<u64>(&names_d));
                    }
                }
            }
            LuaRestore(L, saved);
            LuaUnlock();
            for (u32 k = 0; k < ids.count; ++k) {
                const u32 id = R<u32>(ids.data + 4ull * k);
                if (id == R<u32>(Global(0x069a2500))) {
                    continue;
                }
                if (const u64 fn = EventCallback(id); fn != 0) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(fn)(h, ev, names_b.data + 4ull * k, values.data + 4ull * k,
                                                                                      names_d.data + 4ull * k);
                }
            }
        }
        FreeNames(values, false);
        FreeNames(names_b, true);
        FreeNames(ids, true);
        FreeNames(names_d, true);
        return;
    }
    default:
        return;
    }
}
} // namespace

u64 PS4_SYSV_ABI EventHandlerRun(u64 h, u64, u64, u64, u64, u64, u64, u64) {
    // ghidra 0x01d27c60 (rdi = the handler): its bindings (+ 0x50, 0x48... each) kept matched to their event sources, then every queued event
    // of its source (+ 0x48) offered to the bindings that match it
    if (Off("events")) {
        return 0;
    }
    handler_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(h + 0x30) == 0) {
        if (R<u32>(h + 0x70) != 0 && R<u64>(h + 0x48) != 0) {
            CallA(0x01777320, R<u64>(h + 0x48));
        }
        return 1ull << 63;
    }
    const u64 bindings = h + 0x50;
    const u64 source_at = h + 0x48;
    const u64 registry = R<u64>(Global(EventRegistry));
    ArrayLock(bindings);
    // the source changed (+ 0x20 bits 0-1): old subscriptions dropped, a new source (bit 0) taken from + 0x6c, the bindings' links cleared
    if (const u32 flags = R<u32>(h + 0x20); (flags & 3) != 0) {
        if (const u64 rec = R<u64>(source_at); rec != 0 && R<u32>(rec + 0x30) != 0) {
            for (s32 i = R<s32>(rec + 0x30) - 1; i >= 0; --i) {
                const u64 e = R<u64>(R<u64>(source_at) + 0x28) + 0xcull * static_cast<u32>(i);
                for (u32 k = R<u32>(e + 8); k != 0; --k) {
                    CallA(0x01d2a190, registry, e, e + 4, source_at);
                }
            }
        }
        if ((flags & 1) != 0) {
            const u64 fresh = CallA(0x01d2b460, u64{R<u32>(h + 0x6c)});
            const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(source_at)).exchange(fresh);
            if (fresh != old) {
                AddRef(fresh);
                Release(old);
            }
        }
        for (u32 i = 0, n = R<u32>(h + 0x58); i < n; ++i) {
            const u64 b = R<u64>(R<u64>(bindings) + 8ull * i);
            NameDrop(b + 0x3c);
            NameDrop(R<u64>(R<u64>(bindings) + 8ull * i) + 0x40);
        }
        W<u8>(h + 0x20, R<u8>(h + 0x20) & 0xfc);
    }
    const u32 nb = R<u32>(h + 0x58);
    if (R<u64>(source_at) != 0 && nb != 0) {
        // each binding's target name (+ 0x28; ".x" resolved relative to the handler, else "[invalid]") and its subscription (+ 0x24 / + 0x44
        // against the subscribed + 0x3c / + 0x40)
        for (u32 i = 0; i < nb; ++i) {
            const auto binding = [&] { return R<u64>(R<u64>(bindings) + 8ull * i); };
            u64 b = binding();
            if (R<u32>(b + 0x48) != R<u32>(b + 0x28)) {
                NameSet(b + 0x48, R<u32>(b + 0x28));
                const u32 target = R<u32>(b + 0x28);
                if (NameTextOf(target)[0] == '.') {
                    alignas(16) u32 out[4] = {};
                    CallA(0x01e1ca70, reinterpret_cast<u64>(out), h, b + 0x28);
                    u32 resolved = out[0];
                    if (resolved == 0) {
                        static const u32 invalid = [] {
                            const char* text = reinterpret_cast<const char*>(Global(0x02592da4)); // "[invalid]"
                            const u64 hash = CallA(0x01e45080, reinterpret_cast<u64>(text));
                            return static_cast<u32>(CallA(0x01e45240, reinterpret_cast<u64>(text), hash & 0xffffffffu, u64{9}, u64{0}));
                        }();
                        // the engine keeps this name in its own static (0x069a25c8, guard 0x069a25c0); ours is the same interned id
                        resolved = R<u8>(Global(0x069a25c0)) != 0 ? R<u32>(Global(0x069a25c8)) : invalid;
                    }
                    NameSet(b + 0x44, resolved);
                    NameDrop(reinterpret_cast<u64>(&out[2]));
                    NameDrop(reinterpret_cast<u64>(&out[1]));
                    NameDrop(reinterpret_cast<u64>(&out[0]));
                } else {
                    NameSet(b + 0x44, target);
                }
            }
            if (R<u32>(b + 0x24) != R<u32>(b + 0x3c) || R<u32>(b + 0x44) != R<u32>(b + 0x40)) {
                const u64 wanted = b + 0x24, wanted_target = b + 0x44;
                if (R<u32>(b + 0x3c) != 0 || R<u32>(b + 0x40) != 0) {
                    CallA(0x01d2a190, registry, b + 0x3c, b + 0x40, source_at);
                    NameDrop(binding() + 0x3c);
                    NameDrop(binding() + 0x40);
                }
                if ((R<u32>(wanted) != 0 || R<u32>(wanted_target) != 0) &&
                    static_cast<u32>(CallA(0x01d2b600, registry, wanted, wanted_target, source_at)) != 0) {
                    const u32 event_name = R<u32>(wanted);
                    NameSet(binding() + 0x3c, event_name);
                    const u32 target_name = R<u32>(wanted_target);
                    NameSet(binding() + 0x40, target_name);
                }
            }
        }
        // the queued events (popped by 0x013c8d70 into a counted slot), each offered to the matching bindings in order; a binding whose
        // + 0x38 is 0 (or a Lua handler that answered false) ends the offer
        if (const u64 rec = R<u64>(source_at); R<u32>(rec + 0x30) != 0 && R<u32>(rec + 0x40) != 0) {
            const u32 count = R<u32>(h + 0x58);
            u64 ev = 0;
            if (static_cast<u32>(CallA(0x013c8d70, rec, reinterpret_cast<u64>(&ev))) != 0) {
                if (count == 0) {
                    while (static_cast<u32>(CallA(0x013c8d70, R<u64>(source_at), reinterpret_cast<u64>(&ev))) != 0) {
                    }
                } else {
                    do {
                        handler_events.fetch_add(1, std::memory_order_relaxed);
                        for (u32 j = 0; j < count; ++j) {
                            const u64 b = R<u64>(R<u64>(bindings) + 8ull * j);
                            const u32 event_name = R<u32>(b + 0x3c), target_name = R<u32>(b + 0x40);
                            if ((event_name != 0 && event_name != R<u32>(ev + 0xc)) || (target_name != 0 && target_name != R<u32>(ev + 0x10))) {
                                continue;
                            }
                            u32 go_on = R<u32>(b + 0x38);
                            HandlerAction(h, b, ev, go_on);
                            if (go_on == 0) {
                                break;
                            }
                        }
                    } while (static_cast<u32>(CallA(0x013c8d70, R<u64>(source_at), reinterpret_cast<u64>(&ev))) != 0);
                }
            }
            const u64 last = ev;
            ev = 0;
            Release(last);
        }
    }
    ArrayUnlock(bindings);
    return 1ull << 63;
}

// ---- region load (ghidra 0x018c7bf0), run by RegionTick ----
namespace {
std::atomic<u64> rload_runs{0}, rload_tags{0}, rload_kept{0}, rload_queued{0};
/// The live object behind a name (name table + 0x18), if it is a finished resource (+ 0x16 bit 2) or this is a loading thread.
u64 NamedLive(u32 name) {
    const u64 o = R<u64>(Global(NameTableAt) + 0x20ull * name + 0x18);
    if (o == 0 || ((R<u8>(o + 0x16) & 4) == 0 && (R<u8>(GuestTcb() - 0x38) & 1) == 0)) {
        return 0;
    }
    return o;
}
/// A region tag (class 0x06884458: the region kind 0x068855c0 + 0x54, the region's name + 0x58) made and attached to `o` under the world
/// write lock.
void AttachRegionTag(u64 o, u64 region) {
    u32 zero = 0;
    const u64 tag = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(0x06884458)), reinterpret_cast<u64>(&zero), u64{0});
    NameSet(tag + 0x54, R<u32>(Global(0x068855c0)));
    NameSet(tag + 0x58, R<u32>(region + 0x2c));
    CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, 0x28))(o, tag);
    WorldWriteUnlock();
    rload_tags.fetch_add(1, std::memory_order_relaxed);
}
/// `o` handed to an engine list (0x01246340 adds its own reference).
void QueueObject(u64 list, u64 o) {
    AddRef(o);
    u64 slot = o;
    CallA(0x01246340, list, reinterpret_cast<u64>(&slot));
    Release(o);
    rload_queued.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI RegionLoad(u64 region, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("region")) {
        return 0;
    }
    rload_runs.fetch_add(1, std::memory_order_relaxed);
    CallA(0x018c79a0, region);
    // the region's objects (names + 0x50, count + 0x58): placed nodes get the region's tag (parented to the region root + 0x118 when
    // 0x018c45d0 says so, else to the shared-items region unless tagged already); other objects go to the region's list (+ 0x120 + 0x80)
    const u32 n = R<u32>(region + 0x58);
    for (u32 i = 0; i < n; ++i) {
        const u64 o = NamedLive(R<u32>(R<u64>(region + 0x50) + 4ull * i));
        if (o == 0) {
            continue;
        }
        if (!IsClass(o, 0x069a1f80)) {
            QueueObject(R<u64>(region + 0x120) + 0x80, o);
            continue;
        }
        if (static_cast<u32>(CallA(0x018c45d0, o, R<u64>(region + 0x68) + 4ull * i)) != 0) {
            CallA(0x01d1b720, o, R<u64>(region + 0x118), u64{0});
            AttachRegionTag(o, region);
            continue;
        }
        // an existing region tag on the object (its components + 0x58, count + 0x60, read lock + 0x30)?
        const u64 tag_class = R<u64>(Global(0x06884458));
        u32 next = 0;
        const auto find = [&]() -> u64 {
            CallA(0x0120d030, o + 0x30);
            u64 found = 0;
            const u32 count = R<u32>(o + 0x60);
            const u64 list = R<u64>(o + 0x58);
            for (u32 k = next; k < count; ++k) {
                const u64 c = R<u64>(list + 8ull * k);
                if (c == 0) {
                    continue;
                }
                bool match = false;
                for (u64 k2 = R<u64>(c + 0x18); k2 != 0; k2 = R<u64>(k2)) {
                    if (k2 == tag_class) {
                        match = true;
                        break;
                    }
                }
                if (R<u64>(c + 0x18) == tag_class) {
                    match = true;
                }
                if (match) {
                    found = c;
                    next = k + 1;
                    break;
                }
            }
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(o + 0x30)).fetch_sub(1);
            return found;
        };
        bool tagged = false;
        for (u64 c = find(); c != 0; c = find()) {
            if (R<u32>(c + 0x54) == R<u32>(Global(0x068855c0)) && R<u32>(c + 0x58) == R<u32>(region + 0x2c)) {
                tagged = true;
                break;
            }
        }
        if (tagged) {
            rload_kept.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const char* shared_name = reinterpret_cast<const char*>(Global(0x02577bc3)); // "Region[common_shared_items]"
        const u64 hash = CallA(0x01e45080, reinterpret_cast<u64>(shared_name));
        const u32 id = static_cast<u32>(CallA(0x01e45240, reinterpret_cast<u64>(shared_name), hash & 0xffffffffu, u64{0x1b}, u64{0}));
        const u64 shared = NamedLive(id);
        NameUnref(id);
        if (shared == 0) {
            continue;
        }
        if (IsClass(shared, 0x069a1f80)) {
            // re-parented to the shared-items region, keeping its world matrix (+ 0x70)
            const u64 w = R<u64>(R<u64>(Global(App)) + 0x108);
            WorldReadLock(w);
            CallA(0x01d1b320, o);
            WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
            alignas(16) u8 matrix[0x40];
            std::memcpy(matrix, reinterpret_cast<const void*>(o + 0x70), sizeof(matrix));
            CallA(0x01d1b720, o, shared, u64{0});
            CallA(0x01d1e960, o, reinterpret_cast<u64>(matrix), u64{1});
        }
        AttachRegionTag(o, region);
    }
    // the region's connected objects (names + 0x80, count + 0x88) to the connected list 0x06884d80, each told its slot (+ 0x98)
    const u32 m = R<u32>(region + 0x88);
    for (u32 i = 0; i < m; ++i) {
        const u64 o = NamedLive(R<u32>(R<u64>(region + 0x80) + 4ull * i));
        if (o == 0) {
            continue;
        }
        QueueObject(Global(0x06884d80), o);
        CallA(0x018c45d0, o, R<u64>(region + 0x98) + 4ull * i);
    }
    // the script's "RegionSetting.<region>.OnConnect" (true, the root's name, the region's name)
    char function[0x110];
    std::snprintf(function, sizeof(function), "RegionSetting.%s.OnConnect", NameTextOf(R<u32>(region + 0x2c)));
    struct alignas(8) Argument {
        u32 type, pad;
        u64 value;
    } arguments[3] = {{3, 0, 1},
                      {2, 0, reinterpret_cast<u64>(NameTextOf(R<u32>(R<u64>(region + 0x118) + 0xc)))},
                      {2, 0, reinterpret_cast<u64>(NameTextOf(R<u32>(region + 0x2c)))}};
    CallA(0x01ad4610, reinterpret_cast<u64>(function), u64{3}, reinterpret_cast<u64>(arguments), u64{0});
    CallA(0x0188d550, region + 0xc8, u64{0});
    return 1ull << 63;
}

// ---- the game step (ghidra 0x0126b200, rdi = the game object at app + 0x30), run by Task:Game ----
namespace {
std::atomic<u64> game_runs{0}, game_commands{0}, game_saves{0};
/// A name kept in one of the engine's function statics (guard byte + id), interned on first use exactly as the engine does.
u32 StaticName(u64 guard, u64 slot, u64 text, u32 length) {
    if (R<u8>(Global(guard)) == 0 && static_cast<u32>(CallA(0x024bd958, Global(guard))) != 0) {
        const u64 hash = CallA(0x01e45080, Global(text));
        W<u32>(Global(slot), static_cast<u32>(CallA(0x01e45240, Global(text), hash & 0xffffffffu, u64{length}, u64{0})));
        CallA(0x024bd8c8, Global(0x012086b0), Global(slot), Global(0x027040d0));
        CallA(0x024bd8e8, Global(guard));
    }
    return R<u32>(Global(slot));
}
/// The live object of `name` when it is of the class held in global `class_global` (null class = none).
u64 NamedOfClass(u32 name, u64 class_global) {
    if (R<u64>(Global(class_global)) == 0) {
        return 0;
    }
    const u64 o = NamedLive(name);
    return o != 0 && IsClass(o, class_global) ? o : 0;
}
/// Start-up: the world base region connected first, then the first area's regions; once the base reports ready (+ 0x24 == 2) and the
/// boot countdown 0x02706d40 runs out, the script's StartTitleScreen() and the menu mode 7.
void BootRegions(u64 game) {
    const u64 state_at = Global(0x06832b2c);
    if (R<s32>(state_at) > 1) {
        return;
    }
    const u32 base_name = StaticName(0x06832b30, 0x06832b38, 0x0253eb57, 0x14); // "RG_common_world_base"
    constexpr u64 RegionClass = 0x06884c40;
    if (R<s32>(state_at) == 1) {
        if (R<u32>(R<u64>(game + 0x128) + 0x20) != 0) {
            return;
        }
        const u64 base = NamedOfClass(base_name, RegionClass);
        if (base == 0 || R<u32>(base + 0x24) != 2) {
            return;
        }
        const u64 countdown = Global(0x02706d40);
        W<s32>(countdown, R<s32>(countdown) - 1);
        if (R<s32>(countdown) != 0) {
            return;
        }
        CallA(0x01ad3e30, u64{0}, Global(0x0253eb82), u64{0}, u64{0}, u64{0}); // "StartTitleScreen()"
        const u64 mode = R<u64>(game + 0x128);
        W<u32>(mode + 0xfc, 7);
        W<u32>(mode + 0xf8, 0);
        W<u16>(mode + 0x100, 1);
        W<s32>(state_at, R<s32>(state_at) + 1);
        return;
    }
    if (R<s32>(state_at) != 0) {
        return;
    }
    const u64 base = NamedOfClass(base_name, RegionClass);
    if (base == 0) {
        return;
    }
    CallA(0x018c6930, base);
    W<u32>(base + 0xf8, 1);
    W<s32>(state_at, R<s32>(state_at) + 1);
    // "RG_s01_a01", "RG_s01_b01", "RG_s01_a01_2D"
    for (const auto& [text, length] : {std::pair<u64, u32>{0x0253eb6c, 10}, {0x0253eb77, 10}, {0x0253ebd3, 13}}) {
        const u64 hash = CallA(0x01e45080, Global(text));
        const u32 id = static_cast<u32>(CallA(0x01e45240, Global(text), hash & 0xffffffffu, u64{length}, u64{0}));
        const u64 region = NamedOfClass(id, RegionClass);
        NameUnref(id);
        if (region != 0) {
            CallA(0x018c6930, region);
        }
    }
}
/// The PlayGo (download progress) dialog's states at app + 0xf58: 1 wait for the request, 2 open, 3 wait for it to finish, 4 close and
/// signal the waiter.
void PlayGoDialog() {
    const u64 p = R<u64>(R<u64>(Global(App)) + 0xf58);
    switch (R<u32>(p + 0xc)) {
    case 1:
        if (R<u32>(p + 0x48) == 0) {
            W<u32>(p + 0xc, 2);
        }
        return;
    case 2: {
        CallA(0x024bf098); // scePlayGoDialogInitialize
        // the chunks 0..count (+ 0x10) to show
        const s32 last = R<s32>(p + 0x10);
        std::vector<u16> chunks(static_cast<u32>(last) + 1u == 0 ? 0 : static_cast<u32>(last) + 1u);
        for (u32 k = 0; k < chunks.size(); ++k) {
            chunks[k] = static_cast<u16>(k);
        }
        alignas(16) u8 chunk_list[0x38] = {};
        alignas(16) u8 option[0x50] = {};
        alignas(16) u8 param[0x68] = {};
        const auto put = [](u8* base, u32 at, auto value) { std::memcpy(base + at, &value, sizeof(value)); };
        put(chunk_list, 8, reinterpret_cast<u64>(chunks.data()));
        put(chunk_list, 0x10, static_cast<u32>(chunks.size()));
        put(option, 8, reinterpret_cast<u64>(chunk_list));
        put(option, 0x10, u32{1});
        put(param, 0, u64{0x30});                                                                    // common dialog base size
        put(param, 0x2c, static_cast<u32>(reinterpret_cast<u64>(param)) + 0xc0d1a109u);           // its magic
        put(param, 0x30, u64{0x68});
        put(param, 0x38, R<u32>(p + 8)); // user
        put(param, 0x3c, u32{1});
        put(param, 0x40, reinterpret_cast<u64>(option));
        CallA(0x024bf088, reinterpret_cast<u64>(param)); // scePlayGoDialogOpen
        W<u32>(p + 0xc, R<u32>(p + 0xc) + 1);
        return;
    }
    case 3:
        if (static_cast<s32>(CallA(0x024bf108)) == 3) { // scePlayGoDialogUpdateStatus: finished
            W<u32>(p + 0xc, R<u32>(p + 0xc) + 1);
        }
        return;
    case 4: {
        alignas(16) u8 result[0x28] = {};
        CallA(0x024bf0c8, reinterpret_cast<u64>(result)); // scePlayGoDialogGetResult
        CallA(0x024bf078);                                // scePlayGoDialogTerminate
        W<u32>(p + 0xc, 0);
        if (R<u32>(p + 0x48) == 0) {
            W<u32>(p + 0x48, 1);
            CallA(0x024bf028, R<u64>(p + 0x38), u64{1}); // sceKernelSignalSema
        }
        return;
    }
    default:
        return;
    }
}
/// Play time while the player controller is active in normal play: whole seconds (+ 0x30) and the remainder (+ 0x34) of the save's
/// counters (game + 0x108 -> + 0x38), and time weighted by the active companions' count (+ 0x58).
void PlayTime(u64 game) {
    if ((R<u8>(R<u64>(Global(0x06832568)) + 0x184) & 2) == 0) {
        return;
    }
    const u64 counters = R<u64>(R<u64>(game + 0x108) + 0x38);
    const float dt = R<float>(R<u64>(Global(App)) + 0x19c);
    const u32 controller_name = StaticName(0x06890008, 0x06890010, 0x02583eb0, 0x15); // "Player_controller-ext"
    const u64 controller = NamedOfClass(controller_name, 0x0687d320);
    if (controller == 0 || R<u32>(controller + 0x38) == 0) {
        return;
    }
    const u64 g = R<u64>(Global(0x06832568));
    if (R<u32>(R<u64>(g + 0x70) + 0x2e8c) != 0 || (R<u8>(R<u64>(g + 0xb8) + 0x60) & 2) == 0) {
        return;
    }
    const float t = dt + R<float>(counters + 0x34);
    W<float>(counters + 0x34, t);
    if (t >= 1.0f) {
        const u32 whole = static_cast<u32>(static_cast<s64>(t));
        W<u32>(counters + 0x30, R<u32>(counters + 0x30) + whole);
        W<float>(counters + 0x34, R<float>(counters + 0x34) - static_cast<float>(whole));
    }
    const u64 party = R<u64>(R<u64>(g + 0x58) + 0x18);
    CallA(0x01a9f030, party + 0x10);
    u32 active = 0;
    for (s32 k = 0, n = R<s32>(party + 0x18); k < n; ++k) {
        active += R<u8>(R<u64>(R<u64>(party + 0x10) + 0xd0 + 0xf0ull * k) + 0x7c);
    }
    s32 expected = 1;
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(party + 0x24)).compare_exchange_strong(expected, 0);
    W<float>(counters + 0x58, static_cast<float>(active) * dt + R<float>(counters + 0x58));
}
/// The save countdown (game + 0x108 -> + 0x60): when it runs out, the save memory is synced.
void SaveCountdown(u64 game) {
    const u64 s = R<u64>(game + 0x108);
    float left = R<float>(s + 0x60);
    if (0.0f >= left) {
        return;
    }
    left -= R<float>(R<u64>(Global(App)) + 0x190);
    W<float>(s + 0x60, left);
    if (left > 0.0f) {
        return;
    }
    alignas(16) u8 param[0x28] = {};
    const u32 user = R<u32>(R<u64>(R<u64>(Global(App)) + 0xf50) + 8);
    std::memcpy(param, &user, sizeof(user));
    CallA(0x024be978, reinterpret_cast<u64>(param)); // sceSaveDataSyncSaveDataMemory
    game_saves.fetch_add(1, std::memory_order_relaxed);
}
/// The command queue at app + 0xf68 (80 ids from + 4, -1 = empty): when its worker is idle (+ 0x178 == 0), the first id is taken, marked
/// in the done bits (+ 0x14c) and handed over (+ 0x15c) with the worker's semaphore (+ 0x168).
void CommandQueue() {
    const u64 c = R<u64>(R<u64>(Global(App)) + 0xf68);
    if (R<u8>(c) == 0) {
        return;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (R<u32>(c + 0x178) != 0) {
        return;
    }
    const u64 m = R<u64>(c + 0x170);
    CallA(MutexLock, m);
    W<u32>(m + 8, 1);
    const s32 id = R<s32>(c + 4);
    if (id == -1) {
        W<u32>(R<u64>(c + 0x170) + 8, 0);
        CallA(MutexUnlock, R<u64>(c + 0x170));
        return;
    }
    std::memmove(reinterpret_cast<void*>(c + 4), reinterpret_cast<const void*>(c + 8), 0x13c);
    W<s32>(c + 0x140, -1);
    W<u32>(R<u64>(c + 0x170) + 8, 0);
    CallA(MutexUnlock, R<u64>(c + 0x170));
    W<s32>(c + 0x15c, id);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(c + 0x178)).exchange(1);
    W<u32>(c + 0x14c + 4ull * static_cast<u64>(id >> 5), R<u32>(c + 0x14c + 4ull * static_cast<u64>(id >> 5)) | (1u << (id & 31)));
    CallA(0x024bf028, R<u64>(c + 0x168), u64{1}); // sceKernelSignalSema
    game_commands.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI GameStep(u64 game, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("game")) {
        return 0;
    }
    game_runs.fetch_add(1, std::memory_order_relaxed);
    BootRegions(game);
    W<u32>(R<u64>(R<u64>(Global(App)) + 0x98) + 0xc, R<u32>(R<u64>(game + 0x100) + 0x3c));
    PlayGoDialog();
    PlayTime(game);
    SaveCountdown(game);
    CommandQueue();
    W<u32>(game + 0x184, R<u32>(game + 0x188));
    W<u32>(game + 0x188, R<u32>(game + 0x188) & ~1u);
    // a system overlay (app + 0x20) blocks play: menu mode 7 while it is up, back to 0 when it goes
    const u64 app = R<u64>(Global(App));
    const u64 mode = R<u64>(game + 0x128);
    const s32 current = R<s32>(mode + 0xfc);
    bool changed = false;
    if (R<u32>(app + 0x20) != 0) {
        if (current == 0) {
            CallA(0x01d4cc10, u64{0}, Global(0x0253eb95), u64{R<u32>(app + 0x1a8)}); // "%d : blocking overlay started.\n"
            W<u32>(R<u64>(game + 0x128) + 0xfc, 7);
            changed = true;
        }
    } else if (current == 7) {
        CallA(0x01d4cc10, u64{0}, Global(0x0253ebb5), u64{R<u32>(app + 0x1a8)}); // "%d : blocking overlay ended.\n"
        W<u32>(R<u64>(game + 0x128) + 0xfc, 0);
        changed = true;
    }
    if (changed) {
        const u64 m2 = R<u64>(game + 0x128);
        W<u32>(m2 + 0xf8, 0);
        W<u16>(m2 + 0x100, 1);
    }
    // the input repeat (app + 0x38 -> + 0x110): 1 frame while playing (not paused, time running, mode <= 4), else 0x20
    u32 repeat = 0x20;
    const float dt = R<float>(R<u64>(Global(App)) + 0x19c);
    if ((R<u8>(R<u64>(game + 0xb8) + 0x60) & 4) == 0 && (dt < 0.0f || dt > 0.0f) && R<s32>(R<u64>(game + 0x128) + 0xfc) <= 4) {
        repeat = 1;
    }
    W<u32>(R<u64>(R<u64>(Global(App)) + 0x38) + 0x110, repeat);
    return 1ull << 63;
}

// ---- region unload (ghidra 0x018c4eb0), run by RegionTick ----
namespace {
std::atomic<u64> runload_runs{0}, runload_expired{0}, runload_moved{0};
/// The next component of `o` (array + 0x58, count + 0x60, read lock + 0x30) of the class in `class_global`, from index `next` on.
u64 NextComponent(u64 o, u64 class_global, u32& next) {
    const u64 wanted = R<u64>(Global(class_global));
    CallA(0x0120d030, o + 0x30);
    u64 found = 0;
    for (u32 k = next, n = R<u32>(o + 0x60); k < n; ++k) {
        const u64 c = R<u64>(R<u64>(o + 0x58) + 8ull * k);
        if (c == 0) {
            continue;
        }
        bool match = R<u64>(c + 0x18) == wanted;
        for (u64 cls = R<u64>(c + 0x18); !match && cls != 0;) {
            cls = R<u64>(cls);
            match = cls == wanted;
        }
        if (match) {
            found = c;
            next = k + 1;
            break;
        }
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(o + 0x30)).fetch_sub(1);
    return found;
}
/// The region object "Region[<name>]", if loaded.
u64 RegionNamed(u32 name) {
    char text[0x40];
    std::snprintf(text, sizeof(text), "Region[%s]", NameTextOf(name));
    u32 id = 0;
    if (text[0] != 0) {
        const u64 hash = CallA(0x01e45080, reinterpret_cast<u64>(text));
        id = static_cast<u32>(CallA(0x01e45240, reinterpret_cast<u64>(text), hash & 0xffffffffu, u64{std::strlen(text)}, u64{0}));
    }
    const u64 region = NamedOfClass(id, 0x069a1f80);
    NameUnref(id);
    return region;
}
/// Components expired (0x01d1f3c0) after the scan that found them; true when there were any.
bool ExpireAll(std::vector<u64>& held) {
    for (const u64 c : held) {
        Expire(c);
    }
    for (const u64 c : held) {
        Release(c);
    }
    runload_expired.fetch_add(held.size(), std::memory_order_relaxed);
    const bool any = !held.empty();
    held.clear();
    return any;
}
/// Re-parents node `o` under `parent`, keeping its world matrix (+ 0x70).
void Reparent(u64 o, u64 parent) {
    WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
    CallA(0x01d1b320, o);
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
    alignas(16) u8 matrix[0x40];
    std::memcpy(matrix, reinterpret_cast<const void*>(o + 0x70), sizeof(matrix));
    CallA(0x01d1b720, o, parent, u64{0});
    CallA(0x01d1e960, o, reinterpret_cast<u64>(matrix), u64{1});
    runload_moved.fetch_add(1, std::memory_order_relaxed);
}
/// An engine array emptied of its storage (data + 0, count + 8, capacity + 0xc, allocator + 0x10): reallocated to 0 bytes as the engine does.
void ShrinkToNothing(u64 array) {
    W<u32>(array + 8, 0);
    if (R<u32>(array + 0xc) == 0) {
        return;
    }
    W<u32>(array + 0xc, 0);
    const u64 data = R<u64>(array);
    u64 fresh;
    if (data != 0) {
        const u64 a = AllocatorAt(R<u16>(data - 0xe));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, data, 0, 8, 1);
    } else {
        const u64 a = AllocatorAt(R<u32>(array + 0x10));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, 0, 8, 1);
    }
    W<u64>(array, fresh);
}
/// `o` removed from an object list (data + 0, count + 8) at its first place; true when it is (still) in it afterwards.
bool StillListedAfterRemove(u64 list, u64 o, bool by_engine) {
    const auto find = [&]() -> s32 {
        for (u32 k = 0, n = R<u32>(list + 8); k < n; ++k) {
            if (R<u64>(R<u64>(list) + 8ull * k) == o) {
                return static_cast<s32>(k);
            }
        }
        return -1;
    };
    if (const s32 at = find(); at >= 0) {
        if (by_engine) {
            CallA(0x018c66e0, list, u64{static_cast<u32>(at)});
        } else {
            const u32 n = R<u32>(list + 8);
            if (static_cast<u32>(at) < n - 1) {
                W<u64>(R<u64>(list) + 8ull * at, R<u64>(R<u64>(list) + 8ull * (n - 1)));
            }
            W<u32>(list + 8, n - 1);
        }
    }
    return find() >= 0;
}
} // namespace

u64 PS4_SYSV_ABI RegionUnload(u64 region, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("region")) {
        return 0;
    }
    runload_runs.fetch_add(1, std::memory_order_relaxed);
    const u32 state = R<u32>(region + 0x24);
    constexpr u64 RegionClass = 0x069a1f80, TagClass = 0x06884458;
    // the region's loaded parts (+ 0xe0) leave the active parts list 0x06884d98; their streamed components (class 0x0691f218) are told
    for (u32 i = 0, n = R<u32>(region + 0xe8); i < n; ++i) {
        const u64 part = R<u64>(R<u64>(region + 0xe0) + 8ull * i);
        if (StillListedAfterRemove(Global(0x06884d98), part, false)) {
            continue;
        }
        for (u32 k = 0, m = R<u32>(part + 0x50); k < m; ++k) {
            const u64 c = R<u64>(R<u64>(part + 0x48) + 8ull * k);
            if (c != 0 && IsClass(c, 0x0691f218)) {
                // the engine leaves rsi unset here; in practice it is 0 (or count - 1 of a one-entry list), and the method (0x01d1a170 for
                // most classes) does nothing more with a null second argument than return early: 0 stated explicitly
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(c, 0x40))(c, 0);
            }
        }
    }
    W<u32>(region + 0x100, 0);
    ShrinkToNothing(region + 0x128);
    CallA(0x0188d550, region + 0xc8, u64{0});
    for (u32 i = 0; i < R<u32>(region + 0xe8); ++i) {
        const u64 slot = R<u64>(region + 0xe0) + 8ull * i;
        if (const u64 part = R<u64>(slot); part != 0) {
            W<u64>(slot, 0);
            Release(part);
        }
    }
    ShrinkToNothing(region + 0xe0);
    W<u32>(region + 0x24, 0);
    if (state == 3) {
        // a full unload: the script's RegionSetting.<name>.OnDisconnect, connected objects leave the connected list and are detached
        char function[0x110];
        std::snprintf(function, sizeof(function), "RegionSetting.%s.OnDisconnect", NameTextOf(R<u32>(region + 0x2c)));
        CallA(0x01ad4610, reinterpret_cast<u64>(function), u64{0}, u64{0}, u64{0});
        for (u32 i = 0, n = R<u32>(region + 0x88); i < n; ++i) {
            const u64 o = NamedLive(R<u32>(R<u64>(region + 0x80) + 4ull * i));
            if (o == 0) {
                continue;
            }
            AddRef(o);
            if (!StillListedAfterRemove(Global(0x06884d80), o, true) && IsClass(o, RegionClass)) {
                CallA(0x01d1d1b0, o);
            }
            Release(o);
        }
    }
    if (const u64 root = R<u64>(region + 0x120); root != 0) {
        Expire(root);
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(region + 0x120)).exchange(0));
    }
    if (const u64 node = R<u64>(region + 0x118); node != 0) {
        CallA(0x01d1d1b0, node);
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(region + 0x118)).exchange(0));
    }
    if (state == 3) {
        bool expired_any = false;
        std::vector<u64> held;
        const char* shared_name = reinterpret_cast<const char*>(Global(0x02577bc3)); // "Region[common_shared_items]"
        const u64 hash = CallA(0x01e45080, reinterpret_cast<u64>(shared_name));
        const u32 id = static_cast<u32>(CallA(0x01e45240, reinterpret_cast<u64>(shared_name), hash & 0xffffffffu, u64{0x1b}, u64{0}));
        const u64 shared = NamedOfClass(id, RegionClass);
        NameUnref(id);
        if (shared != 0 && R<u32>(shared + 0x48) != 0) {
            // the shared-items region's children lose this region's tags and tags of regions no longer loaded
            for (u32 i = 0; i < R<u32>(shared + 0x48); ++i) {
                const u64 child = R<u64>(R<u64>(shared + 0x40) + 8ull * i);
                u32 next = 0;
                for (u64 tag = NextComponent(child, TagClass, next); tag != 0; tag = NextComponent(R<u64>(R<u64>(shared + 0x40) + 8ull * i), TagClass, next)) {
                    if (R<u32>(tag + 0x58) == R<u32>(region + 0x2c) || RegionNamed(R<u32>(tag + 0x58)) == 0) {
                        AddRef(tag);
                        held.push_back(tag);
                    }
                }
                expired_any |= ExpireAll(held);
            }
            // from the last child back: one tag left -> moved to that tag's region; none -> detached
            for (s64 k = R<s32>(shared + 0x48); k >= 1; --k) {
                const u64 child = R<u64>(R<u64>(shared + 0x40) + 8ull * (k - 1));
                if (child == 0) {
                    continue;
                }
                u32 next = 0, tags = 0, name = 0;
                for (u64 tag = NextComponent(child, TagClass, next); tag != 0; tag = NextComponent(child, TagClass, next)) {
                    NameSet(reinterpret_cast<u64>(&name), R<u32>(tag + 0x58));
                    ++tags;
                }
                if (tags <= 1) {
                    if (const u64 home = RegionNamed(name); home != 0) {
                        W<u8>(child + 0x20, R<u8>(child + 0x20) | 1);
                        Reparent(child, home);
                    }
                    if (tags == 0) {
                        CallA(0x01d1d1b0, child);
                    }
                }
                NameUnref(name);
            }
            if (expired_any) {
                goto parts;
            }
        }
        // this region's own objects lose all their region tags
        for (u32 i = 0, n = R<u32>(region + 0x58); i < n; ++i) {
            const u64 o = NamedLive(R<u32>(R<u64>(region + 0x50) + 4ull * i));
            if (o == 0) {
                continue;
            }
            AddRef(o);
            if (IsClass(o, RegionClass)) {
                u32 next = 0;
                for (u64 tag = NextComponent(o, TagClass, next); tag != 0; tag = NextComponent(o, TagClass, next)) {
                    if (R<u32>(tag + 0x54) == R<u32>(Global(0x068855c0))) {
                        AddRef(tag);
                        held.push_back(tag);
                    }
                }
                ExpireAll(held);
            }
            Release(o);
        }
    }
parts:
    // its sub-parts (+ 0x38, count + 0x40) unloaded from the last, told whether this was a partial unload (state 2)
    for (s32 k = R<s32>(region + 0x40) - 1; k >= 0; --k) {
        CallA(0x018c4ca0, R<u64>(R<u64>(region + 0x38) + 8ull * k), region, u64{state == 2 ? 1u : 0u});
    }
    if (R<u32>(region + 0x104) != 0) {
        CallA(0x018c6930, region);
        W<u32>(region + 0x104, 0);
    }
    return 1ull << 63;
}

// ---- Task:WorldPostAnim (the World task's second method, ghidra 0x01d0c7b0 -> 0x01e6f490(world, a, b)) ----
namespace {
std::atomic<u64> postanim_runs{0}, postanim_calls[4]{};
// the class walk (0x01d89a30) calls these with (object, 0)
u64 PS4_SYSV_ABI PostAnimNode(u64 o, u64) { // nodes flagged for detach (+ 0x25 bit 3)
    if ((R<u8>(o + 0x25) & 8) != 0) {
        CallA(0x01d1d1b0, o);
    }
    postanim_calls[0].fetch_add(1, std::memory_order_relaxed);
    return 1;
}
u64 PS4_SYSV_ABI PostAnimActive(u64 o, u64) { // active objects (+ 0x30) told the frame's animation is done
    if (R<u32>(o + 0x30) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, 0x48))(o, 0);
    }
    postanim_calls[1].fetch_add(1, std::memory_order_relaxed);
    return 1;
}
u64 PS4_SYSV_ABI PostAnimDirty(u64 o, u64) { // changed (+ 0x24 bit 0) or pending (+ 0x270) objects updated
    if ((R<u8>(o + 0x24) & 1) != 0 || R<u32>(o + 0x270) != 0) {
        CallA(0x01e22760, o, u64{0});
    }
    postanim_calls[2].fetch_add(1, std::memory_order_relaxed);
    return 1;
}
} // namespace

u64 PS4_SYSV_ABI WorldPostAnim(u64 world, u64 a, u64 b, u64, u64, u64, u64, u64) {
    // the task runner calls it per phase b with a == 0 (a != 0: nothing, done); phases 0-2 walk three classes, phase 3 runs the world
    // transform, the scene update (app + 0xb0) and the scene's listeners (+ 0x3c8, count + 0x3d0, vtable + 0x48); 1 = done, 0 = go on
    if (Off("postanim")) {
        return 0;
    }
    postanim_runs.fetch_add(1, std::memory_order_relaxed);
    if (static_cast<u32>(a) != 0) {
        return (1ull << 63) | 1;
    }
    const u32 phase = static_cast<u32>(b);
    const auto walk = [](u64 class_global, u64 fn) { CallA(Gather, R<u64>(Global(class_global)), fn, u64{0}); };
    switch (phase) {
    case 0:
        walk(0x069a1f80, reinterpret_cast<u64>(&PostAnimNode));
        return 1ull << 63;
    case 1:
        walk(0x069af508, reinterpret_cast<u64>(&PostAnimActive));
        return 1ull << 63;
    case 2:
        walk(0x069b1a20, reinterpret_cast<u64>(&PostAnimDirty));
        return 1ull << 63;
    case 3: {
        // the world transform on this world (rdi, which the decompile hides): ours, or the engine's when that part is off
        if (Off("transform")) {
            CallA(0x01e6d7e0, world);
        } else {
            WorldTransform(0, 0, 0, 0, 0, 0, 0, 0);
        }
        const u64 scene = R<u64>(R<u64>(Global(App)) + 0xb0);
        CallA(0x01db9ab0, scene);
        const u64 listeners = R<u64>(R<u64>(R<u64>(Global(App)) + 0xb0) + 0x3c8);
        for (u32 k = 0, n = R<u32>(R<u64>(R<u64>(Global(App)) + 0xb0) + 0x3d0); k < n; ++k) {
            const u64 l = R<u64>(listeners + 8ull * k);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(l, 0x48))(l);
        }
        postanim_calls[3].fetch_add(1, std::memory_order_relaxed);
        return (1ull << 63) | 1;
    }
    default:
        return 1ull << 63;
    }
}

namespace {
void EventPhase(u32 phase) {
    event_runs[phase - 1].fetch_add(1, std::memory_order_relaxed);
    const u64 events = R<u64>(R<u64>(Global(App)) + 0xd0);
    const u32 n = R<u32>(events + 0x38);
    for (u32 i = 0; i < n; ++i) {
        const u64 h = R<u64>(R<u64>(events + 0x30) + 8ull * i);
        if (R<u32>(h + 0x68) == phase) {
            CallA(0x01d27c60, h);
            event_handlers[phase - 1].fetch_add(1, std::memory_order_relaxed);
        }
    }
}
} // namespace

u64 PS4_SYSV_ABI EventPrePhysics(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("events")) {
        return 0;
    }
    EventPhase(1);
    return 1ull << 63;
}
u64 PS4_SYSV_ABI EventBeginFrame(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("events")) {
        return 0;
    }
    EventPhase(2);
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "world_gom_tick") {
        return reinterpret_cast<u64>(&GameObjectManagerTick);
    }
    if (n == "world_region_tick") {
        return reinterpret_cast<u64>(&RegionTick);
    }
    if (n == "world_step") {
        return reinterpret_cast<u64>(&WorldStep);
    }
    if (n == "world_post_anim") {
        return reinterpret_cast<u64>(&WorldPostAnim);
    }
    if (n == "world_region_unload") {
        return reinterpret_cast<u64>(&RegionUnload);
    }
    if (n == "world_game_step") {
        return reinterpret_cast<u64>(&GameStep);
    }
    if (n == "world_region_load") {
        return reinterpret_cast<u64>(&RegionLoad);
    }
    if (n == "world_event_handler") {
        return reinterpret_cast<u64>(&EventHandlerRun);
    }
    if (n == "world_deferred_drain") {
        return reinterpret_cast<u64>(&DeferredDrain);
    }
    if (n == "world_modifier") {
        return reinterpret_cast<u64>(&ModifierTask);
    }
    if (n == "world_event") {
        return reinterpret_cast<u64>(&EventTask);
    }
    if (n == "world_allocator_sweep") {
        return reinterpret_cast<u64>(&AllocatorSweep);
    }
    if (n == "world_volumes") {
        return reinterpret_cast<u64>(&WorldVolumes);
    }
    if (n == "world_transform") {
        return reinterpret_cast<u64>(&WorldTransform);
    }
    if (n == "world_event_pre_physics") {
        return reinterpret_cast<u64>(&EventPrePhysics);
    }
    if (n == "world_event_begin_frame") {
        return reinterpret_cast<u64>(&EventBeginFrame);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json gathered = nlohmann::json::array();
    // Task:Game (ghidra 0x01d0c3b0) calls app + 0x30's vtable + 0x30: named here so the next step knows its function
    std::string game_target;
    if (const u64 app = R<u64>(Global(App)); app != 0 && R<u64>(app + 0x30) != 0) {
        game_target = fmt::format("{:x}", R<u64>(R<u64>(R<u64>(app + 0x30)) + 0x30) - NativeDraw::ImageBase() + 0x1000000);
    }
    for (const auto& g : step_gathered) {
        gathered.push_back(g.load());
    }
    return {{"game_task_target", game_target},
            {"post_anim", {{"runs", postanim_runs.load()}, {"nodes", postanim_calls[0].load()}, {"active", postanim_calls[1].load()},
                           {"dirty", postanim_calls[2].load()}, {"finals", postanim_calls[3].load()}}},
            {"game", {{"runs", game_runs.load()}, {"commands", game_commands.load()}, {"saves", game_saves.load()}}},
            {"gom", {{"runs", gom_runs.load()}, {"queued", gom_queued.load()}, {"objects", gom_objects.load()}, {"moved", gom_moved.load()},
                     {"expired", gom_expired.load()}}},
            {"region", {{"runs", region_runs.load()}, {"loads", region_loads.load()}, {"unloads", region_unloads.load()},
                        {"load_body", {{"runs", rload_runs.load()}, {"tags", rload_tags.load()}, {"kept", rload_kept.load()}, {"queued", rload_queued.load()}}},
                        {"unload_body", {{"runs", runload_runs.load()}, {"expired", runload_expired.load()}, {"moved", runload_moved.load()}}}}},
            {"step", {{"runs", step_runs.load()}, {"jobs", step_jobs.load()}, {"gathered", gathered}}},
            {"modifier", {{"runs", modifier_runs.load()}, {"entries_stepped", modifier_items.load()}, {"entry_changes", modifier_moves.load()},
                          {"live", {R<u32>(R<u64>(R<u64>(Global(App)) + 0xf8) + 0x140), R<u32>(R<u64>(R<u64>(Global(App)) + 0xf8) + 0x178)}}}},
            {"event_handler", {{"runs", handler_runs.load()}, {"events", handler_events.load()},
                               {"actions", {handler_actions[0].load(), handler_actions[1].load(), handler_actions[2].load(), handler_actions[3].load(),
                                            handler_actions[4].load(), handler_actions[5].load()}}}},
            {"deferred_drain", {{"runs", drain_runs.load()}, {"released", drain_released.load()}, {"full", drain_full.load()}}},
            {"allocator_sweep", {{"runs", sweep_runs.load()}, {"dropped", sweep_dropped.load()}}},
            {"volumes", {{"runs", volume_runs.load()}, {"nodes", volume_nodes.load()}, {"big", volume_big.load()},
                         {"pending", volume_pending.load()}, {"last_total", R<u32>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x28)}}},
            {"transform", {{"runs", transform_runs.load()}, {"attached", transform_attach.load()}, {"nodes", transform_nodes.load()},
                           {"jobs", transform_jobs.load()}, {"last_total", R<u32>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x320)}}},
            {"events", {{"task", {event_task_runs.load(), event_added.load(), event_dropped.load()}},
                        {"live", R<u32>(R<u64>(R<u64>(Global(App)) + 0xd0) + 0x38)},
                        {"pre_physics", {event_runs[0].load(), event_handlers[0].load()}},
                        {"begin_frame", {event_runs[1].load(), event_handlers[1].load()}}}}};
}

} // namespace Core::NativeWorld
