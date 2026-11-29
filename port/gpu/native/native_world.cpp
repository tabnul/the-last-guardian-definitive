// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17d: the game world's per-frame tasks done by our code. Written from the engine's code read in Ghidra (asm and
// decompile read side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_WORLD=1, per part with TLG_WORLD_OFF=gom,region,
// step,events.

#include <intrin.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>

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
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(body, 0x30))(body);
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
    for (const auto& g : step_gathered) {
        gathered.push_back(g.load());
    }
    return {{"gom", {{"runs", gom_runs.load()}, {"queued", gom_queued.load()}, {"objects", gom_objects.load()}, {"moved", gom_moved.load()},
                     {"expired", gom_expired.load()}}},
            {"region", {{"runs", region_runs.load()}, {"loads", region_loads.load()}, {"unloads", region_unloads.load()}}},
            {"step", {{"runs", step_runs.load()}, {"jobs", step_jobs.load()}, {"gathered", gathered}}},
            {"modifier", {{"runs", modifier_runs.load()}, {"entries_stepped", modifier_items.load()}, {"entry_changes", modifier_moves.load()},
                          {"live", {R<u32>(R<u64>(R<u64>(Global(App)) + 0xf8) + 0x140), R<u32>(R<u64>(R<u64>(Global(App)) + 0xf8) + 0x178)}}}},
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
