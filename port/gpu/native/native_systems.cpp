// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17h: game systems and UI tasks done by our code. Written from the engine's code read in Ghidra (asm and
// decompile side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_SYSTEMS=1, per part with TLG_SYSTEMS_OFF=cond,timer,
// subtitle,animal.

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>
#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "native/native_c_path.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_log.h"
#include "native/new_engine/bird_rays.h"
#include "native/native_systems.h"
#include "native/shadps4/core/guest_heap.h"

namespace Core::NativeSystems {
using namespace Core::NativeGuest;
namespace {

bool Off(const char* part) {
    static const char* legacy = std::getenv("TLG_LEGACY_ENGINE_SYSTEMS");
    static const char* parts = std::getenv("TLG_SYSTEMS_OFF");
    return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, part) != nullptr);
}

float FrameTime() {
    return R<float>(R<u64>(Global(App)) + 0x19c);
}

std::atomic<u64> cond_runs{0}, cond_objects{0}, cond_dropped{0}, timer_runs{0}, timer_objects{0}, subtitle_runs{0}, animal_runs{0},
    animal_count{0}, animal_hidden{0}, animal_refreshes{0};

/// The engine's 0x01ad0ce0: a condition evaluator (conditions + 0x38, count + 0x40) evaluates each (vtable + 0x28: condition, value,
/// evaluator), then from the back drops the finished ones (+ 0x28 bit 4) that only it holds (closing the gap).
u64 PS4_SYSV_ABI CondEvalEach(u64 o, u64 user) {
    const u64 body = R<u64>(o + 0x28);
    if (body == 0 || (R<u8>(body + 0x24) & 1) == 0 || (R<u8>(o + 0x50) & 1) != 0) {
        return 1;
    }
    const s32 n = R<s32>(o + 0x40);
    if (n <= 0) {
        return 1;
    }
    cond_objects.fetch_add(1, std::memory_order_relaxed);
    const u32 value = R<u32>(user);
    for (s32 k = 0; k != n; ++k) {
        const u64 c = R<u64>(R<u64>(o + 0x38) + 8ull * static_cast<u32>(k));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(c, 0x28))(c, value, o);
    }
    for (s32 i = n;; --i) {
        const u64 data = R<u64>(o + 0x38);
        const u64 at = data + 8ull * static_cast<u32>(i - 1);
        const u64 c = R<u64>(at);
        if ((R<u8>(c + 0x28) & 0x10) != 0 && R<u32>(c + 8) == 1) {
            if (const u64 d = R<u64>(at); d != 0) {
                W<u64>(at, 0);
                Release(d);
            }
            const u32 bytes = static_cast<u32>(R<s32>(o + 0x40) - (i - 1)) * 8u - 8u;
            std::memmove(reinterpret_cast<void*>(R<u64>(o + 0x38) + 8ull * static_cast<u32>(i - 1)),
                         reinterpret_cast<const void*>(R<u64>(o + 0x38) + 8ull * static_cast<u32>(i)), bytes);
            W<s32>(o + 0x40, R<s32>(o + 0x40) - 1);
            cond_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        if (i <= 1) {
            break;
        }
    }
    return 1;
}

/// The engine's 0x018c9210: an active timer (+ 0x30) steps by its vtable + 0x48 with the frame time (xmm0).
u64 PS4_SYSV_ABI TimerEach(u64 o, u64 user) {
    if (R<u32>(o + 0x30) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, 0x48))(o, R<float>(user));
        timer_objects.fetch_add(1, std::memory_order_relaxed);
    }
    return 1;
}


} // namespace

u64 PS4_SYSV_ABI CondEvalTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("cond")) {
        return 0;
    }
    cond_runs.fetch_add(1, std::memory_order_relaxed);
    u32 value = R<u32>(R<u64>(Global(App)) + 0x1a8);
    ClassLock();
    CallA(Gather, R<u64>(Global(0x06890270)), reinterpret_cast<u64>(&CondEvalEach), reinterpret_cast<u64>(&value));
    ClassUnlock();
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TimerExtTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("timer")) {
        return 0;
    }
    timer_runs.fetch_add(1, std::memory_order_relaxed);
    float dt = FrameTime();
    if (R<float>(Global(0x024eb060)) > dt) {
        return 1ull << 63;
    }
    ClassLock();
    CallA(Gather, R<u64>(Global(0x06885660)), reinterpret_cast<u64>(&TimerEach), reinterpret_cast<u64>(&dt));
    ClassUnlock();
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SubtitleTick(u64 task, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("subtitle")) {
        return 0;
    }
    subtitle_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u8>(task + 0xa0) == 0) {
        return 1ull << 63;
    }
    if (R<u32>(R<u64>(Global(App)) + 0x1bc) == 0) {
        CallA(0x01c2f260, task + 0x98);
    }
    CallA(0x01c30320, task + 0x98);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SmallAnimalPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("animal")) {
        return 0;
    }
    animal_runs.fetch_add(1, std::memory_order_relaxed);
    const float dt = FrameTime();
    if (0.f >= dt) {
        return 1ull << 63;
    }
    const u64 m = R<u64>(R<u64>(Global(0x06832568)) + 0xc8);
    const u64 animals = m + 0xd8;
    ArrayLock(animals);
    for (u32 i = 0; i < R<u32>(m + 0xe0); ++i) {
        const u64 a = R<u64>(R<u64>(animals) + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(a, 0x98))(a, dt);
    }
    ArrayUnlock(animals);
    const s32 n = R<s32>(m + 0xe0);
    animal_count.fetch_add(n > 0 ? static_cast<u32>(n) : 0u, std::memory_order_relaxed);
    for (s32 i = n; i >= 1; --i) {
        const u64 a = R<u64>(R<u64>(animals) + 8ull * static_cast<u32>(i - 1));
        if (R<u8>(a + 0x180) != 0) {
            CallA(0x01d1d1b0, R<u64>(a + 0x28));
            animal_hidden.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const u64 queue = m + 0x150;
    for (u32 i = 0; i < R<u32>(queue + 8); ++i) {
        const u64 o = R<u64>(R<u64>(queue) + 8ull * i);
        const u64 set = Vcall(o, 0x118);
        const u32 state = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(o, 0x110))(o));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(set)(o, state | 1);
        animal_refreshes.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseAllAndShrink(queue);
    return 1ull << 63;
}

namespace {
std::atomic<u64> limiter_runs{0}, limiter_switches{0};
/// A frame task by name (interned with create = 1, as the engine does), if it is a task (class 0x069f2a08); the name reference dropped.
u64 TaskNamed(u64 text, u32 length) {
    const u64 hash = CallA(0x01e45080, Global(text));
    const u32 id = static_cast<u32>(CallA(0x01e45240, Global(text), hash & 0xffffffffu, u64{length}, u64{1}));
    const u64 task = NamedOfClass(id, 0x069f2a08);
    NameUnref(id);
    return task;
}
} // namespace

u64 PS4_SYSV_ABI FramerateLimitterTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("limiter")) {
        return 0;
    }
    limiter_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 g = R<u64>(Global(0x06832568));
    W<u64>(g + 0x158, CallA(0x024bef68)); // sceKernelReadTsc
    const u32 mode = (R<u32>(R<u64>(R<u64>(Global(App)) + 0x50) + 0x100) >> 3) & 1;
    if (R<u32>(g + 0x19c) == mode) {
        return 1ull << 63;
    }
    W<u32>(g + 0x19c, mode);
    limiter_switches.fetch_add(1, std::memory_order_relaxed);
    const u64 lua = TaskNamed(0x0259269a, 0xc);           // Task:LuaTick
    const u64 gc = TaskNamed(0x025926b7, 0x10);           // Task:ScriptMgrGc
    const u64 behind = TaskNamed(0x0253e5ad, 0x1c);       // Task:BehindPhysicsScriptTick
    const u64 transform = TaskNamed(0x02592205, 0x13);    // Task:WorldTransform
    const u64 editor = TaskNamed(0x0259270f, 0xb);        // Task:Editor
    const u64 objects = TaskNamed(0x0253df33, 0x1a);      // Task:GameObjectManagerTick
    const u64 interests = TaskNamed(0x0253dd9a, 0x15);    // Task:Ai2InterestsTick
    // the two task orders: the same eight edges, made (0x01e473b0) or unmade (0x01e47530) by mode; mode 1 swaps the two calls
    const u64 add = mode == 0 ? 0x01e473b0 : 0x01e47530, remove = mode == 0 ? 0x01e47530 : 0x01e473b0;
    if (editor != 0) {
        CallA(add, editor, lua);
    }
    CallA(add, R<u64>(g + 0x80), lua);
    CallA(add, objects, lua);
    CallA(add, transform, lua);
    CallA(remove, lua, behind);
    CallA(add, gc, behind);
    CallA(add, gc, lua);
    CallA(remove, interests, gc);
    return 1ull << 63;
}

namespace {
std::atomic<u64> break_runs{0}, break_commands{0}, break_dropped{0};
}

// Trico registers attachment queries in table C. Order registration after the
// reset, so that a worker timing change cannot erase an unrecorded group.
namespace {
const bool sr2_enabled = [] { const char* e = std::getenv("TLG_SR2_EDGE"); return e != nullptr && e[0] == '1'; }();
std::atomic<u64> sr2_adds{0}, sr2_refused{0}, sr2_missing{0};

bool SafeToOrder(u64 prepare, u64 trico) {
    // Refuse the new dependency if Trico is already a prerequisite of the
    // reset, or if we cannot check the entire active and staged graph.
    std::vector<u64> todo{prepare}, seen;
    while (!todo.empty()) {
        const u64 node = todo.back();
        todo.pop_back();
        if (node == trico || seen.size() >= 4096) {
            return false;
        }
        if (std::find(seen.begin(), seen.end(), node) != seen.end()) {
            continue;
        }
        seen.push_back(node);
        for (const u64 list : {node + 0x40, node + 0x28}) {
            const u32 count = R<u32>(list + 8);
            const u64 data = R<u64>(list);
            if (count > 256 || (count != 0 && data == 0)) {
                return false;
            }
            for (u32 i = 0; i < count; ++i) {
                if (const u64 dep = R<u64>(data + 8ull * i); dep != 0) {
                    todo.push_back(dep);
                }
            }
        }
    }
    return true;
}
} // namespace

void Sr2EdgeCycle() {
    if (!sr2_enabled) {
        return;
    }
    // Resolve every cycle so level loads and graph rebuilds need no cached pointers.
    const u64 prepare = TaskNamed(0x0253e5df, 0x15); // Task:DelayPrepareTick
    const u64 trico = TaskNamed(0x0253dfc2, 0x31);   // Task:TricoPhysicsExtTick_AnimationPostPhysicsTick
    if (prepare == 0 || trico == 0) {
        ++sr2_missing;
        return;
    }
    const u32 count = R<u32>(trico + 0x30);
    const u64 staged = R<u64>(trico + 0x28);
    if (count > 256 || (count != 0 && staged == 0)) {
        ++sr2_refused;
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        if (R<u64>(staged + 8ull * i) == prepare) {
            return;
        }
    }
    if (!SafeToOrder(prepare, trico)) {
        if (sr2_refused.fetch_add(1) == 0) {
            TLG_LOG(CP, Warn, "SR2 dependency refused because the task graph may contain a cycle");
        }
        return;
    }
    CallA(0x01e473b0, trico, prepare); // Task_AddDependency, staged for the next graph run
    ++sr2_adds;
}

u64 PS4_SYSV_ABI MissionCommandsBreakTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("break")) {
        return 0;
    }
    break_runs.fetch_add(1, std::memory_order_relaxed);
    // the mission command list ([0x068883a8] + 0x168, count + 0x170, lock + 0x17c): from the back, finished commands (+ 0x16 bit 1) only
    // the list holds are dropped (the last one moved into the gap); the rest copied with a reference each, then, outside the lock, each
    // copy gets its break step (0x01953380)
    const u64 m = R<u64>(Global(0x068883a8));
    const u64 list = m + 0x168;
    ArrayLock(list);
    for (s64 k = R<s32>(m + 0x170); k >= 1; --k) {
        const u64 data = R<u64>(list);
        const u32 i = static_cast<u32>(k - 1);
        const u64 c = R<u64>(data + 8ull * i);
        if (R<u32>(c + 8) != 1 || (R<u8>(c + 0x16) & 2) == 0) {
            continue;
        }
        const u32 last = R<u32>(m + 0x170) - 1;
        if (i < last) {
            const u64 moved = R<u64>(data + 8ull * last);
            const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(data + 8ull * i)).exchange(moved);
            if (moved != old) {
                AddRef(moved);
                Release(old);
            }
        }
        const u64 tail = R<u64>(list) + 8ull * (R<u32>(m + 0x170) - 1);
        if (const u64 o = R<u64>(tail); o != 0) {
            W<u64>(tail, 0);
            Release(o);
        }
        W<u32>(m + 0x170, R<u32>(m + 0x170) - 1);
        break_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    std::vector<u64> copies;
    copies.reserve(R<u32>(m + 0x170));
    for (u32 i = 0, n = R<u32>(m + 0x170); i < n; ++i) {
        const u64 c = R<u64>(R<u64>(list) + 8ull * i);
        copies.push_back(c);
        AddRef(c);
    }
    ArrayUnlock(list);
    for (const u64 c : copies) {
        AddRef(c);
        CallA(0x01953380, c);
        Release(c);
    }
    for (const u64 c : copies) {
        Release(c);
    }
    break_commands.fetch_add(copies.size(), std::memory_order_relaxed);
    return 1ull << 63;
}

namespace {
std::atomic<u64> pre_runs{0}, pre_spawned{0}, pre_flocks{0}, pre_simple{0}, pre_instanced{0};

/// The view whose list takes render instances: the camera holder's own (+ 0x28) unless it defers to the app's current view (+ 0x134 bit 0).
u64 InstanceView() {
    const u64 holder = R<u64>(R<u64>(Global(0x06832568)) + 0x98);
    if ((R<u8>(holder + 0x134) & 1) == 0) {
        return R<u64>(holder + 0x28);
    }
    const u64 app = R<u64>(Global(App));
    return R<u64>(app + 0x58 + 8ull * R<u32>(app + 0x88));
}

/// 32 bytes appended to an engine array of 32-byte entries (data + 0x10, count + 0x18, capacity + 0x1c, allocator + 0x20 of `owner`;
/// growth count + min(count / 2 + 1, 0x20000), 16-byte aligned); returns the new entry's index.
u32 Push32(u64 owner, const void* entry) {
    const u32 index = R<u32>(owner + 0x18);
    const u32 count = index + 1;
    W<u32>(owner + 0x18, count);
    if (count > R<u32>(owner + 0x1c)) {
        u32 step = (count >> 1) + 1;
        step = step < 0x20000 ? step : 0x20000;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(owner + 0x1c, capacity);
        const u64 old = R<u64>(owner + 0x10);
        u64 fresh;
        if (old != 0) {
            const u32 header = R<u32>(old - 0x10);
            const u64 a = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, old, u64{capacity} << 5, 0x10, 1);
        } else {
            const u64 a = AllocatorAt(R<u32>(owner + 0x20));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, u64{capacity} << 5, 0x10, 1);
        }
        W<u64>(owner + 0x10, fresh);
    }
    std::memcpy(reinterpret_cast<void*>(R<u64>(owner + 0x10) + 0x20ull * index), entry, 0x20);
    return index;
}
} // namespace

u64 PS4_SYSV_ABI SmallAnimalPreComputeTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("precompute")) {
        return 0;
    }
    pre_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(App));
    if (0.f >= R<float>(app + 0x19c)) {
        return 1ull << 63;
    }
    const u64 m = R<u64>(R<u64>(Global(0x06832568)) + 0xc8);
    // the frame's draw list for small animals (+ 0x110): reset (0x015847c0), its bounds reset (0x017f3e00 with [0x024eafd4] in xmm0 and the
    // 16 bytes at 0x02507a20), then every animal (+ 0xf8, count + 0x100) adds itself (vtable + 0xa8)
    CallA(0x015847c0, R<u64>(m + 0x110));
    alignas(16) u8 bounds[16];
    std::memcpy(bounds, reinterpret_cast<const void*>(Global(0x02507a20)), 16);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(0x017f3e00))(R<u64>(m + 0x110) + 0x28, reinterpret_cast<u64>(bounds),
                                                                               R<float>(Global(0x024eafd4)));
    for (u32 i = 0; i < R<u32>(m + 0x100); ++i) {
        const u64 a = R<u64>(R<u64>(m + 0xf8) + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(a, 0xa8))(a, R<u64>(m + 0x110));
    }
    if (!(0.f >= R<float>(app + 0x19c))) {
        // the flocks (+ 0x118, count + 0x120): made once around Trico ("Condor", created by name if missing): 11 flocks (0x140 bytes,
        // constructor 0x01556a80) placed at Trico's position plus each table offset (0x024faa40, 32 bytes each: offset, direction) turned
        // by Trico's rotation (0x01272150), + 0x50 = 1, added by 0x015845d0
        if (R<u32>(m + 0x120) == 0) {
            const u64 hash = CallA(0x01e45080, Global(0x025a5c7b));
            const u32 id = static_cast<u32>(CallA(0x01e45240, Global(0x025a5c7b), hash & 0xffffffffu, u64{6}, u64{1}));
            const u64 condor = NamedLive(id);
            NameUnref(id);
            if (condor != 0) {
                for (u32 k = 0; k < 11; ++k) {
                    const u64 f = CallA(0x024bd918, u64{0x140}); // operator new
                    CallA(0x01556a80, f);
                    AddRef(f);
                    const float px = R<float>(condor + 0x120), py = R<float>(condor + 0x124), pz = R<float>(condor + 0x128);
                    alignas(16) u8 rotation[16];
                    std::memcpy(rotation, reinterpret_cast<const void*>(condor + 0x140), 16);
                    alignas(16) float turned[4];
                    const u64 table = Global(0x024faa40) + 0x20ull * k;
                    CallA(0x01272150, reinterpret_cast<u64>(turned), table, reinterpret_cast<u64>(rotation));
                    W<float>(f + 0x10, px + turned[0]);
                    W<float>(f + 0x14, py + turned[1]);
                    W<float>(f + 0x18, pz + turned[2]);
                    W<float>(f + 0x1c, turned[3]);
                    alignas(16) u8 direction[16];
                    CallA(0x01272150, reinterpret_cast<u64>(direction), table + 0x10, reinterpret_cast<u64>(rotation));
                    std::memcpy(reinterpret_cast<void*>(f + 0x20), direction, 16);
                    W<u8>(f + 0x50, 1);
                    u64 holder = f;
                    CallA(0x015845d0, m + 0x118, reinterpret_cast<u64>(&holder));
                    Release(f);
                    pre_spawned.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        // every flock stepped (0x01584470 with a counted holder)
        for (u32 i = 0; i < R<u32>(m + 0x120); ++i) {
            const u64 f = R<u64>(R<u64>(m + 0x118) + 8ull * i);
            AddRef(f);
            u64 holder = f;
            CallA(0x01584470, m, reinterpret_cast<u64>(&holder));
            Release(f);
            pre_flocks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // the visible animals (+ 0x138, count + 0x140) under + 0x130: plain ones add their 32-byte box (+ 0x10) to the draw list; those with a
    // render instance (+ 0x50 set, + 0x53 clear, + 0x54 set) refresh it (0x01281800, 0x01282190 with the block below), swap its model
    // (+ 0x130 into instance + 0x10) and queue it on the view
    SpinLock(m + 0x130);
    for (u32 i = 0; i < R<u32>(m + 0x140); ++i) {
        const u64 a = R<u64>(R<u64>(m + 0x138) + 8ull * i);
        if (R<u8>(a + 0x54) == 0 || R<u8>(a + 0x50) == 0 || R<u8>(a + 0x53) != 0) {
            alignas(16) u8 box[32];
            std::memcpy(box, reinterpret_cast<const void*>(a + 0x10), 32);
            W<u32>(a + 0x120, Push32(R<u64>(m + 0x110), box));
            W<u16>(a + 0x53, 0);
            pre_simple.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const u64 instance = R<u64>(a + 0x128);
        CallA(0x01281800, instance);
        alignas(16) u8 block[0x100] = {};
        std::memcpy(block + 0xc0, reinterpret_cast<const void*>(Global(0x024faba0)), 32);
        const u8 lit = R<u8>(a + 0x51);
        const u64 src = (lit != 0 && R<u8>(a + 0x52) != 0 && R<u8>(a + 0xb0) != 0) ? a + 0xc0 : a + 0x70; // the lit pose or the base one
        std::memcpy(block, reinterpret_cast<const void*>(src), 0x38);
        std::memcpy(block + 0x38, reinterpret_cast<const void*>(src + 0x38), 4);
        const u32 model_index = R<u32>(instance + 0x38);
        W<u64>(reinterpret_cast<u64>(block) + 0xe0, model_index);
        W<u32>(reinterpret_cast<u64>(block) + 0x3c, lit);
        std::memcpy(block + 0x40, reinterpret_cast<const void*>(a + 0x30), 16);
        W<float>(reinterpret_cast<u64>(block) + 0x50, R<float>(a + 0x40) + R<float>(a + 0x30));
        W<float>(reinterpret_cast<u64>(block) + 0x54, R<float>(a + 0x44) + R<float>(a + 0x34));
        W<float>(reinterpret_cast<u64>(block) + 0x58, R<float>(a + 0x38) + R<float>(a + 0x48));
        W<u32>(reinterpret_cast<u64>(block) + 0x5c, R<u32>(a + 0x3c));
        const u64 model = R<u64>(a + 0x130);
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(instance + 0x10)).exchange(model);
        if (model != old) {
            AddRef(model);
            Release(old);
        }
        W<u32>(a + 0x120, model_index);
        CallA(0x01282190, R<u64>(a + 0x128) + 0x30, reinterpret_cast<u64>(block));
        CallA(0x01ce5bd0, InstanceView() + 0x31e30, R<u64>(a + 0x128));
        pre_instanced.fetch_add(1, std::memory_order_relaxed);
    }
    SpinUnlock(m + 0x130);
    if (R<u32>(R<u64>(m + 0x110) + 0x30) != 0) {
        CallA(0x01ce5a10, InstanceView() + 0x31e30, R<u64>(m + 0x110)); // rsi = the draw list (asm; the decompile hides it)
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> menu_runs{0}, menu_debug_frames{0}, menu_paints{0};

/// Trico's paint colours: the engine builds two 8-entry tables ({ colour, float } each; A = Trico's colour, B = the spray material's)
/// on its stack from immediates in its code (0x019159a2-0x01915b6c). We read them from that code once, so no game data lives here.
struct PaintTables {
    u32 a_colour[8], b_colour[8];
    float a_value[8], b_value[8];
    bool ok;
};
const PaintTables& Paint() {
    static const PaintTables tables = [] {
        PaintTables t{};
        u8 frame[0x100] = {}; // rbp - 0x100 .. rbp
        u32 stores = 0;
        for (u64 pc = Global(0x019159a2), end = Global(0x01915b6c); pc < end;) {
            const u8 op = R<u8>(pc), modrm = R<u8>(pc + 1);
            const bool byte_store = op == 0xc6, dword_store = op == 0xc7;
            if ((!byte_store && !dword_store) || (modrm != 0x45 && modrm != 0x85)) {
                return t; // not the expected code: leave ok false
            }
            const s32 disp = modrm == 0x45 ? static_cast<s8>(R<u8>(pc + 2)) : R<s32>(pc + 2);
            const u64 imm_at = pc + (modrm == 0x45 ? 3 : 6);
            if (disp >= 0 || disp < -0x100) {
                return t;
            }
            if (byte_store) {
                frame[0x100 + disp] = R<u8>(imm_at);
                pc = imm_at + 1;
            } else {
                std::memcpy(frame + 0x100 + disp, reinterpret_cast<const void*>(imm_at), 4);
                pc = imm_at + 4;
            }
            ++stores;
        }
        for (u32 i = 0; i < 8; ++i) {
            std::memcpy(&t.a_colour[i], frame + 0x100 - 0x70 + 8 * i, 4);
            std::memcpy(&t.a_value[i], frame + 0x100 - 0x6c + 8 * i, 4);
            std::memcpy(&t.b_colour[i], frame + 0x100 - 0xb0 + 8 * i, 4);
            std::memcpy(&t.b_value[i], frame + 0x100 - 0xac + 8 * i, 4);
        }
        t.ok = stores == 80;
        return t;
    }();
    return tables;
}

/// The live object of a name (interned with create = 1) when it is of the class in `class_global`; the name reference dropped.
u64 ObjectNamed(u64 text, u32 length, u64 class_global) {
    const u64 hash = CallA(0x01e45080, Global(text));
    const u32 id = static_cast<u32>(CallA(0x01e45240, Global(text), hash & 0xffffffffu, u64{length}, u64{1}));
    const u64 o = NamedOfClass(id, class_global);
    NameUnref(id);
    return o;
}
} // namespace

u64 PS4_SYSV_ABI MenuManagerTick(u64 menu, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("menu") || !Paint().ok) {
        return 0;
    }
    const u64 g = R<u64>(Global(0x06832568));
    // the debug treasure-state overlay (a dev display, printed with varargs float calls) stays the engine's: such frames are handed back
    if (R<u64>(Global(0x06890220)) != 0 && R<u32>(R<u64>(g + 0x100) + 0x80) != 0) {
        menu_debug_frames.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    menu_runs.fetch_add(1, std::memory_order_relaxed);
    SpinLock(menu + 0x21c);
    const u64 app = R<u64>(Global(App));
    if (R<u8>(menu + 0x220) != 0) {
        W<u8>(menu + 0x220, 0);
    } else if (R<u32>(app + 0xf38) != 1 && R<u32>(app + 0x204) != 0) {
        W<u8>(menu + 0x221, 1);
    }
    // whether a pending request (list + 0x1e8, walked by 0x013c8d70 with a counted cursor) names the paint request ([0x068873a8])
    bool paint_request = false;
    if (const u64 list = R<u64>(menu + 0x1e8); list != 0) {
        u64 cursor = 0;
        while (static_cast<u32>(CallA(0x013c8d70, R<u64>(menu + 0x1e8), reinterpret_cast<u64>(&cursor))) != 0) {
            if (R<u32>(Global(0x068873a8)) == R<u32>(cursor + 0xc)) {
                paint_request = true;
            }
        }
        if (cursor != 0) {
            const u64 c = cursor;
            cursor = 0;
            Release(c);
        }
    }
    if (R<u8>(menu + 0x222) == 0 && R<u8>(menu + 0x221) != 0 && R<u32>(R<u64>(menu + 0x238) + 0x60) != 0) {
        CallA(0x01916040, menu);
    }
    // the menu state machine: a requested state (+ 0x210) becomes current (+ 0x20c; state 0 clears + 0xa0 and resets three parts); the
    // HUD mode ([0x06832568] + 0x100 -> + 0x5c) follows; states 1-5 step (vtable + 0x98 .. + 0xb8) while they ask to go on
    u64 next = R<u32>(menu + 0x210);
    for (;;) {
        const s32 requested = static_cast<s32>(next);
        if (requested != -1) {
            W<s32>(menu + 0x20c, requested);
            W<u32>(menu + 0x210, 0xffffffffu);
            if (requested == 0) {
                W<u64>(menu + 0xa0, 0);
                CallA(0x01916c60, menu + 0xa8, u64{0});
                CallA(0x01916e00, menu + 0xe0);
                CallA(0x01916f60, menu + 0x110);
            }
        }
        const u64 hud = R<u64>(g + 0x100);
        const u32 state = R<u32>(menu + 0x20c);
        bool hidden = state - 1 < 4;
        if (!hidden) {
            const u32 screen = R<u32>(R<u64>(g + 0x128) + 0xfc);
            hidden = screen == 3 || R<u32>(menu + 0x1dc) != 0 || screen == 4;
        }
        if (hidden) {
            W<u32>(hud + 0x5c, 0);
        } else {
            const u32 id = R<u32>(R<u64>(R<u64>(g + 0x108) + 0x38) + 0x2cc);
            NameRefRaw(id);
            if (id == 0) {
                W<u32>(R<u64>(g + 0x100) + 0x5c, 1);
            } else {
                NameUnref(id);
                W<u32>(R<u64>(g + 0x100) + 0x5c, 2);
            }
        }
        const u32 current = R<u32>(menu + 0x20c);
        if (current - 1 > 4) {
            next = R<u64>(menu + 0x210);
            break;
        }
        const u32 slot = 0x98 + 8 * (current - 1);
        u8 go_on;
        if (current == 5) {
            go_on = static_cast<u8>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Vcall(menu, slot))(menu, 0));
        } else {
            go_on = static_cast<u8>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(menu, slot))(menu));
        }
        next = R<u64>(menu + 0x210);
        if (go_on == 0) {
            break;
        }
    }
    const s32 pending = static_cast<s32>(next);
    if ((pending == -1 ? static_cast<s32>(R<u32>(menu + 0x20c)) : pending) != 5) {
        while (static_cast<u8>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Vcall(menu, 0xb8))(menu, 1)) != 0) {
        }
    }
    W<s32>(menu + 0x210, pending);
    W<u8>(menu + 0x214, static_cast<u8>(next >> 32));
    if ((R<u32>(menu + 0x20c) & ~1u) != 4) {
        VcallVoid(menu, 0x80);
        if (R<u32>(menu + 0x20c) == 0 && R<u32>(R<u64>(R<u64>(g + 0x108) + 0x38) + 0x2d4) != 0) {
            // Trico's paint: the colour index (+ 0x224) moves with two buttons (App + 0xe7c bits 4 / 5); Trico's colour goes to the player
            // settings and his paint component (class 0x06844270 on "condorA_model"), the spray material (class 0x069a3a28) gets its colour
            menu_paints.fetch_add(1, std::memory_order_relaxed);
            u64 paint = 0;
            if (const u64 condor = ObjectNamed(0x025a5c7b, 6, 0x069a1f80); condor != 0) {
                u32 index = 0;
                for (;;) {
                    const u64 c = CallA(0x01d1d340, condor, R<u64>(Global(0x069b1a20)), reinterpret_cast<u64>(&index));
                    if (c == 0) {
                        break;
                    }
                    if (CallA(0x024bda38, reinterpret_cast<u64>(NameTextOf(R<u32>(c + 0xc))), Global(0x02579dad)) != 0) { // strstr
                        u32 from = 0;
                        paint = NextComponent(c, 0x06844270, from);
                        break;
                    }
                }
            }
            const PaintTables& t = Paint();
            u32 colour_index = R<u32>(menu + 0x224);
            u32 buttons = R<u32>(app + 0xe7c);
            if ((buttons & 0x10) != 0) {
                colour_index = (colour_index + 1) & 7;
                W<u32>(menu + 0x224, colour_index);
                buttons = R<u32>(app + 0xe7c);
            }
            if ((buttons & 0x20) != 0) {
                colour_index = (colour_index + 7) & 7;
                W<u32>(menu + 0x224, colour_index);
            }
            const float shade = 0.f > t.a_value[colour_index] ? R<float>(Global(0x024efa40)) : R<float>(Global(0x024efa44));
            const u64 settings = R<u64>(R<u64>(g + 0x108) + 0x30);
            W<float>(settings + 0x344, shade);
            W<u64>(R<u64>(R<u64>(g + 0x108) + 0x30) + 0x33c, u64{t.a_colour[colour_index]} | 0x3f80000000000000ull);
            const u32 spray = R<u32>(menu + 0x224);
            const u32 spray_colour = t.b_colour[spray];
            const float spray_value = t.b_value[spray];
            if (paint != 0) {
                W<u64>(paint + 0x14c, R<u64>(R<u64>(R<u64>(g + 0x108) + 0x30) + 0x33c));
                if ((R<u32>(paint + 0x50) & 0x20000) == 0) {
                    W<u32>(paint + 0x50, R<u32>(paint + 0x50) | 0x10000);
                } else {
                    CallA(0x01d87210, R<u64>(app + 0xf68), Global(0x02579dbb)); // the trophy "TROPHY_Paint_Trico"
                }
            }
            if (const u64 material = ObjectNamed(0x02579dce, 0x27, 0x069a3a28); material != 0) {
                W<u32>(material + 0x98, spray_colour);
                W<float>(material + 0x9c, spray_value);
            }
            if (R<u8>(menu + 0x230) != 0) {
                W<u8>(menu + 0x230, 0);
            }
            if (paint_request) {
                if (paint != 0) {
                    W<u8>(paint + 0x51, R<u8>(paint + 0x51) | 0x20);
                }
                W<u8>(menu + 0x230, 1);
            }
        }
    }
    SpinUnlock(menu + 0x21c);
    return 1ull << 63;
}

namespace {
std::atomic<u64> mc_runs{0}, mc_commands{0}, mc_links{0}, mc_blends{0}, mc_blend_ends{0}, mc_ticks{0};

/// clear() of an engine array whose block owner is taken from the header's upper half without the kind check (as this engine code does).
void ShrinkRaw(u64 a, u64 align = 8) {
    const u32 capacity = R<u32>(a + 0xc);
    W<u32>(a + 8, 0);
    if (capacity == 0) {
        return;
    }
    W<u32>(a + 0xc, 0);
    const u64 data = R<u64>(a);
    u64 fresh;
    if (data == 0) {
        const u64 owner = AllocatorAt(R<u32>(a + 0x10));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, 0x20))(owner, 0, align, 1);
    } else {
        const u64 owner = AllocatorAt(R<u16>(data - 0xe));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, 0x28))(owner, data, 0, align, 1);
    }
    W<u64>(a, fresh);
}
/// A counted object pushed onto a mission list by the engine's 0x0195fca0 (with a reference held around the call, as the engine does).
void PushHeld(u64 list, u64 o) {
    AddRef(o);
    u64 holder = o;
    CallA(0x0195fca0, list, reinterpret_cast<u64>(&holder));
    Release(o);
}
/// From the back of a mission list: entries only the list holds that are finished (+ 0x16 bit 1) leave (the last one moved into the
/// gap); others get `step`.
template <class Step>
void SweepList(u64 list, Step step) {
    for (s64 k = R<s32>(list + 8); k >= 1; --k) {
        const u32 i = static_cast<u32>(k - 1);
        const u64 data = R<u64>(list);
        const u64 e = R<u64>(data + 8ull * i);
        if (R<u32>(e + 8) == 1 && (R<u8>(e + 0x16) & 2) != 0) {
            const u32 last = R<u32>(list + 8) - 1;
            if (i < last) {
                const u64 moved = R<u64>(data + 8ull * last);
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(data + 8ull * i)).exchange(moved);
                if (moved != old) {
                    AddRef(moved);
                    Release(old);
                }
            }
            const u64 tail = R<u64>(list) + 8ull * (R<u32>(list + 8) - 1);
            if (const u64 o = R<u64>(tail); o != 0) {
                W<u64>(tail, 0);
                Release(o);
            }
            W<u32>(list + 8, R<u32>(list + 8) - 1);
        } else {
            step(e);
        }
    }
}
/// The mission light blend (+ 0x148 node, from + 0x150, to + 0x158, duration + 0x160, time + 0x164): rotation slerped (nlerp when the
/// two are close), colour bytes and level mixed; at the end the node leaves the world and Lua's MissionCallback_Tick_Light(to's name)
/// is called.
void LightBlend(u64 mc) {
    const float duration = R<float>(mc + 0x160);
    if (!Differs(duration, R<float>(mc + 0x164))) {
        return;
    }
    mc_blends.fetch_add(1, std::memory_order_relaxed);
    const float stepped = R<float>(mc + 0x164) + FrameTime();
    const float now = duration < stepped ? duration : stepped;
    W<float>(mc + 0x164, now);
    const u64 from = R<u64>(mc + 0x150), to = R<u64>(mc + 0x158);
    float q0[4], q1[4];
    std::memcpy(q0, reinterpret_cast<const void*>(from + 0x110), 16);
    std::memcpy(q1, reinterpret_cast<const void*>(to + 0x110), 16);
    const auto dot = [&] { return (q1[1] * q0[1] + q1[0] * q0[0]) + (q1[2] * q0[2] + q1[3] * q0[3]); };
    const auto flip = [&] {
        for (float& v : q1) {
            v = -v;
        }
    };
    const float d = dot();
    if (!(d >= 0.f)) {
        flip();
    }
    const float f = now / duration;
    const float ad = std::fabs(d);
    const float one = R<float>(Global(0x024efc24)), half = R<float>(Global(0x024efc1c)), three = R<float>(Global(0x024efc20));
    const auto rsq = [&](float x) {
        const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
        return (r * r * x + three) * (r * half);
    };
    float out[4];
    if (!(ad >= R<float>(Global(0x024efc14)))) {
        // slerp: theta = acos(clamp(|dot|)), weights sin(theta (1 - f)) / sin(theta) and sin(theta f) / sin(theta)
        const float low = R<float>(Global(0x024efc28));
        const float clamped = ad < low ? low : (ad < one ? ad : one);
        const float theta = reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(0x024bda68))(clamped); // acosf
        const float inv = rsq(one - ad * ad);
        const auto fsin = reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(0x024bda08)); // _FSin
        const float a = fsin(theta * (one - f), 0, 0) * inv;
        const float b = fsin(theta * f, 0, 0) * inv;
        for (u32 k = 0; k < 4; ++k) {
            out[k] = b * q1[k] + a * q0[k];
        }
    } else {
        if (!(dot() >= 0.f)) {
            flip();
        }
        for (u32 k = 0; k < 4; ++k) {
            out[k] = (q1[k] - q0[k]) * f + q0[k];
        }
        const float len2 = (out[1] * out[1] + out[0] * out[0]) + (out[2] * out[2] + out[3] * out[3]);
        if (len2 > R<float>(Global(0x024efc18))) {
            const float k = rsq(len2);
            for (float& v : out) {
                v = k * v;
            }
        } else {
            std::memcpy(out, reinterpret_cast<const void*>(Global(0x068883c0)), 16); // the identity rotation
        }
    }
    u64 node = R<u64>(mc + 0x148);
    if (Differs(out[0], R<float>(node + 0x110)) || Differs(out[1], R<float>(node + 0x114)) || Differs(out[2], R<float>(node + 0x118)) ||
        Differs(out[3], R<float>(node + 0x11c))) {
        std::memcpy(reinterpret_cast<void*>(node + 0x110), out, 16);
        W<u8>(node + 0x20, R<u8>(node + 0x20) | 1);
        node = R<u64>(mc + 0x148);
    }
    const float g = one - f;
    const u32 c0 = R<u32>(from + 0x248), c1 = R<u32>(to + 0x248);
    const auto mix = [&](u32 shift) {
        return static_cast<u32>(static_cast<s32>(static_cast<float>(static_cast<s32>((c1 >> shift) & 0xff)) * f +
                                                 static_cast<float>(static_cast<s32>((c0 >> shift) & 0xff)) * g));
    };
    W<u32>(node + 0x248, (mix(0) & 0xff) | ((mix(8) & 0xff) << 8) | ((mix(16) & 0xff) << 16) | (mix(24) << 24));
    W<float>(node + 0x24c, f * R<float>(to + 0x24c) + g * R<float>(from + 0x24c));
    if (Differs(R<float>(mc + 0x160), R<float>(mc + 0x164))) {
        return;
    }
    mc_blend_ends.fetch_add(1, std::memory_order_relaxed);
    CallA(0x01d1d1b0, R<u64>(mc + 0x148));
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mc + 0x148)).exchange(0));
    W<u32>(to + 0x240, R<u32>(to + 0x240) & ~1u);
    // Lua (Havok Script), under the script lock (App + 0x40: mutex + 8, owner + 0x10, depth + 0x18), as the engine does it inline
    const u64 lock = R<u64>(R<u64>(Global(App)) + 0x40);
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(lock + 0x10) != self) {
        CallA(MutexLock, lock + 8);
        W<u64>(lock + 0x10, self);
    }
    W<s32>(lock + 0x18, R<s32>(lock + 0x18) + 1);
    const u64 vm = R<u64>(R<u64>(R<u64>(Global(App)) + 0x40) + 0x20);
    const u64 L = vm != 0 ? R<u64>(vm + 8) : 0;
    const u64 saved = R<u64>(L + 0x48) - R<u64>(L + 0x50);
    const u32 globals = R<u32>(L + 0x70);
    const u64 globals_value = R<u64>(L + 0x78);
    CallA(0x01d505e0, L, Global(0x0257c3ae), u64{0x1a}); // push "MissionCallback_Tick_Light"
    {
        const u64 top = R<u64>(L + 0x48);
        struct Pair {
            u64 type, value;
        };
        const Pair got = reinterpret_cast<Pair(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(0x01ebb360))(
            L, globals, globals_value, R<u32>(top - 0x10), R<u64>(top - 8)); // the global's value (rax, rdx)
        const u64 t = R<u64>(L + 0x48);
        W<u32>(t - 0x10, static_cast<u32>(got.type));
        W<u64>(t - 8, got.value);
        W<u64>(L + 0x48, t);
    }
    const u64 slot = R<u64>(L + 0x48) - 0x10;
    if (slot >= R<u64>(L + 0x50) && (R<u32>(slot) & 0xf) - 9 <= 1) { // a function
        if (const char* s = NameTextOf(R<u32>(R<u64>(mc + 0x158) + 0xc)); s != nullptr) {
            CallA(0x01d505e0, L, reinterpret_cast<u64>(s), static_cast<u64>(CallA(0x024bd938, reinterpret_cast<u64>(s)))); // strlen
        } else {
            const u64 t = R<u64>(L + 0x48);
            W<u32>(t, 0); // nil
            W<u64>(L + 0x48, t + 0x10);
        }
        if (static_cast<u32>(CallA(0x01e9aa50, L, u64{1}, u64{0}, u64{0})) != 0) { // pcall(1 argument)
            u64 message = 0;
            if (R<u64>(L + 0x48) - 0x10 >= R<u64>(L + 0x50)) {
                message = CallA(0x01e75cd0, L, R<u64>(L + 0x48) - 0x10, u64{0}); // the error text
            }
            W<u64>(L + 0x48, R<u64>(L + 0x48) - 0x10);
            CallA(0x01d4cc10, u64{0}, Global(0x025937c6), message != 0 ? message : Global(0x025937b4)); // the engine's log
        }
    }
    // settop(saved): the stack back to its height before the call, new slots nil
    const s64 index = static_cast<s64>(saved << 28) >> 28;
    const s32 slots = static_cast<s32>(saved >> 4);
    u64 top = R<u64>(L + 0x48);
    u64 target;
    if (slots < 0) {
        target = top + static_cast<u64>((static_cast<s64>(saved << 28) + 0x100000000ll) >> 28);
    } else {
        target = R<u64>(L + 0x50) + static_cast<u64>(index);
        for (; top < target; top += 0x10) {
            W<u32>(top, 0);
        }
    }
    W<u64>(L + 0x48, target);
    const u64 unlock = R<u64>(R<u64>(Global(App)) + 0x40);
    W<s32>(unlock + 0x18, R<s32>(unlock + 0x18) - 1);
    if (R<s32>(unlock + 0x18) == 0) {
        W<u64>(unlock + 0x10, 0);
        CallA(MutexUnlock, unlock + 8);
    }
}
} // namespace

u64 PS4_SYSV_ABI MissionCommandsTick(u64 mc, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("missions")) {
        return 0;
    }
    mc_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. queued commands (+ 0x250: 16-byte { op, counted object }) under their lock: op != 0 adds the object to the running list (+ 0x180);
    // op 0 moves it from the running list to the finishing list (+ 0x198)
    const u64 queue = mc + 0x250, running = mc + 0x180, finishing = mc + 0x198;
    CallA(0x0195f640, queue);
    if (const u32 n = R<u32>(mc + 0x258); n != 0) {
        for (u32 c = 0; c < n; ++c) {
            const u64 entry = R<u64>(queue) + 0x10ull * c;
            const u64 o = R<u64>(entry + 8);
            mc_commands.fetch_add(1, std::memory_order_relaxed);
            if (R<u32>(entry) != 0) {
                CallA(0x0195fb70, running);
                PushHeld(running, o);
                ArrayUnlock(running);
                continue;
            }
            CallA(0x0195fb70, running);
            CallA(0x0195fb70, finishing);
            AddRef(o);
            s32 found = -1;
            for (u32 k = 0; k < R<u32>(running + 8); ++k) {
                if (R<u64>(R<u64>(running) + 8ull * k) == o) {
                    found = static_cast<s32>(k);
                    break;
                }
            }
            Release(o);
            if (found >= 0) {
                const u64 at = R<u64>(running) + 8ull * static_cast<u32>(found);
                if (const u64 old = R<u64>(at); old != 0) {
                    W<u64>(at, 0);
                    Release(old);
                }
                std::memmove(reinterpret_cast<void*>(R<u64>(running) + 8ull * static_cast<u32>(found)),
                             reinterpret_cast<const void*>(R<u64>(running) + 8ull * static_cast<u32>(found) + 8),
                             static_cast<u32>(R<s32>(mc + 0x188) - found) * 8u - 8u);
                W<s32>(mc + 0x188, R<s32>(mc + 0x188) - 1);
                PushHeld(finishing, o);
            }
            ArrayUnlock(finishing);
            ArrayUnlock(running);
        }
        for (u32 c = 0; c < R<u32>(mc + 0x258); ++c) {
            const u64 at = R<u64>(queue) + 0x10ull * c + 8;
            if (const u64 o = R<u64>(at); o != 0) {
                W<u64>(at, 0);
                Release(o);
            }
        }
    }
    ShrinkRaw(queue);
    ArrayUnlock(queue);
    // 2. the link records (+ 0xb0, 0xa8 bytes each) rebuilt from the link list (+ 0x98): a link whose two ends are both in one of the
    // groups (+ 0xc8, 24-byte { objects, count }) is recorded once
    CallA(0x0195f770, mc + 0xb0, u64{0});
    if (const u64 links = R<u64>(mc + 0x98); links != 0) {
        u64 cursor = 0;
        while (static_cast<u32>(CallA(0x013c8d70, R<u64>(mc + 0x98), reinterpret_cast<u64>(&cursor))) != 0) {
            struct alignas(8) {
                u32 name_a, name_b;
                u64 a, b;
                u8 block[0x80];
                u8 tail[16];
            } t{};
            CallA(0x0195f8b0, reinterpret_cast<u64>(&t.a), cursor + 0x20); // ends (counted) and the 0x80-byte block copied
            std::memcpy(t.tail, reinterpret_cast<const void*>(cursor + 0xb0), 16);
            if (R<u64>(t.a + 0x28) != 0 && R<u64>(t.b + 0x28) != 0) {
                bool done = false;
                for (u32 g = 0; !done && g < R<u32>(mc + 0xd0); ++g) {
                    const u64 group = R<u64>(mc + 0xc8) + 0x18ull * g;
                    for (u32 k = 0, m = R<u32>(group + 8); k < m; ++k) {
                        const u64 p = R<u64>(R<u64>(group) + 8ull * k);
                        if (p != t.a && p != t.b) {
                            continue;
                        }
                        // append a record (+ 0xb0: data, count + 0xb8, capacity + 0xbc, allocator + 0xc0; growth cap 0x6186)
                        const u32 index = R<u32>(mc + 0xb8);
                        const u32 count = index + 1;
                        W<u32>(mc + 0xb8, count);
                        if (count > R<u32>(mc + 0xbc)) {
                            u32 grow = (count >> 1) + 1;
                            grow = grow < 0x6186 ? grow : 0x6186;
                            u32 capacity = grow + count;
                            capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
                            W<u32>(mc + 0xbc, capacity);
                            const u64 old = R<u64>(mc + 0xb0);
                            u64 fresh;
                            if (old != 0) {
                                const u32 header = R<u32>(old - 0x10);
                                const u64 a = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
                                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(
                                    a, old, u64{capacity * 0xa8u}, 8, 1);
                            } else {
                                const u64 a = AllocatorAt(R<u32>(mc + 0xc0));
                                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(
                                    a, u64{capacity * 0xa8u}, 8, 1);
                            }
                            W<u64>(mc + 0xb0, fresh);
                        }
                        const u64 r = R<u64>(mc + 0xb0) + 0xa8ull * index;
                        NameRefRaw(t.name_a);
                        W<u32>(r, t.name_a);
                        NameRefRaw(t.name_b);
                        W<u32>(r + 4, t.name_b);
                        W<u64>(r + 8, t.a);
                        AddRef(t.a);
                        W<u64>(r + 0x10, t.b);
                        AddRef(t.b);
                        std::memcpy(reinterpret_cast<void*>(r + 0x18), t.block, 0x80);
                        std::memcpy(reinterpret_cast<void*>(r + 0x98), t.tail, 16);
                        mc_links.fetch_add(1, std::memory_order_relaxed);
                        done = true;
                        break;
                    }
                }
            }
            if (const u64 b = t.b; b != 0) {
                t.b = 0;
                Release(b);
            }
            if (const u64 a = t.a; a != 0) {
                t.a = 0;
                Release(a);
            }
            NameUnref(t.name_b);
            NameUnref(t.name_a);
        }
        if (cursor != 0) {
            const u64 c = cursor;
            cursor = 0;
            Release(c);
        }
    }
    // 3. the groups cleared (0x012841f0 each) and their array emptied
    for (u32 g = 0; g < R<u32>(mc + 0xd0); ++g) {
        CallA(0x012841f0, R<u64>(mc + 0xc8) + 0x18ull * g);
    }
    ShrinkToNothing(mc + 0xc8);
    CallA(0x0195fa60, mc);
    // 4. the light blend
    LightBlend(mc);
    // 5. finishing commands step (vtable + 0x48, from the back) and are let go
    CallA(0x0195fb70, finishing);
    for (s64 k = R<s32>(mc + 0x1a0); k >= 1; --k) {
        VcallVoid(R<u64>(R<u64>(finishing) + 8ull * static_cast<u64>(k - 1)), 0x48);
        mc_ticks.fetch_add(1, std::memory_order_relaxed);
    }
    ArrayUnlock(finishing);
    for (u32 k = 0; k < R<u32>(mc + 0x1a0); ++k) {
        const u64 at = R<u64>(finishing) + 8ull * k;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    ShrinkRaw(finishing);
    // 6. running commands: finished ones leave, the others step unless paused (+ 0x40)
    CallA(0x0195fb70, running);
    SweepList(running, [](u64 e) {
        if (R<u32>(e + 0x40) == 0) {
            VcallVoid(e, 0x48);
            mc_ticks.fetch_add(1, std::memory_order_relaxed);
        }
    });
    ArrayUnlock(running);
    // 7. the third list (+ 0x1b0): finished ones leave, the others step outside its lock
    const u64 third = mc + 0x1b0;
    CallA(0x0195fd90, third);
    SweepList(third, [third](u64 e) {
        ArrayUnlock(third);
        VcallVoid(e, 0x48);
        mc_ticks.fetch_add(1, std::memory_order_relaxed);
        CallA(0x0195fd90, third);
    });
    ArrayUnlock(third);
    // 8. timed entries (+ 0x1f0 -> + 0x28 list) count down (+ 0x28); those at their end removed (0x018c66e0)
    if (R<u64>(mc + 0x1f0) != 0) {
        SpinLock(mc + 0x1e8);
        const u64 timed = R<u64>(mc + 0x1f0);
        for (s32 i = R<s32>(timed + 0x30) - 1; i >= 0; --i) {
            const u64 e = R<u64>(R<u64>(timed + 0x28) + 8ull * static_cast<u32>(i));
            const s32 left = R<s32>(e + 0x28);
            W<s32>(e + 0x28, left - 1);
            if (left < 2) {
                CallA(0x018c66e0, timed + 0x28, static_cast<u64>(static_cast<u32>(i)));
            }
        }
        SpinUnlock(mc + 0x1e8);
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> bh_runs{0}, bh_heads{0}, bh_cells{0}, bh_grids{0}, bh_probes{0}, bh_stamps{0};

float Fsin(float x, u32 quarter) { // the C library's _FSin: quarter 0 = sin, 1 = cos
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(0x024bda08))(x, quarter, 0);
}
float Gf(u64 ghidra) {
    return R<float>(Global(ghidra));
}
/// A grid cell (0x40 bytes): + 0 index, + 4 distance, + 0x10 direction, + 0x20 touched, + 0x24 far enough, + 0x30 weight.
void Stamp(u64 head, u64 cell, float dist) {
    if (!(dist >= R<float>(cell + 4))) {
        W<float>(cell + 4, dist);
        W<u32>(cell + 0x20, 1);
        W<u32>(cell + 0x24, dist >= R<float>(head + 0x90) ? 1u : 0u);
    }
}
/// One head's grid (head = object + 0x4e8, state = head + 0x160, ghidra 0x0125d170's loop body).
void BirdHead(u64 head) {
    const u64 state = R<u64>(head + 0x160);
    u32 box[8];
    std::memcpy(box, reinterpret_cast<const void*>(head + 0x170), 32);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, float, float)>(Global(0x01a1b5e0))(
        state, reinterpret_cast<u64>(box), R<u64>(head + 0x168), 0, 0x6000000, state + 0x3120, state + 0x3870, R<float>(state + 0x3a50),
        R<float>(state + 0x3a54));
    u8 pose[32];
    std::memcpy(pose, reinterpret_cast<const void*>(state), 32);
    const u32 f24 = R<u32>(state + 0x24), across = R<u32>(state + 0x2c), down = R<u32>(state + 0x30), f20 = R<u32>(state + 0x20);
    // 1. the cell block (re)made when the grid size changed
    if (const u64 old = R<u64>(head + 0xc0); old == 0 || R<u32>(head + 0xf4) != down || R<u32>(head + 0xfc) != across) {
        if (old != 0) {
            CallA(0x024bd9f8, old); // delete[]
            W<u64>(head + 0xc0, 0);
        }
        const u64 tcb = GuestTcb();
        const u64 fallback = R<u64>(Global(0x069ac2c0));
        u64 saved = R<u64>(tcb - 0x40);
        if (saved == 0) {
            saved = fallback;
            W<u64>(tcb - 0x40, fallback);
        }
        const u32 n = down * across;
        W<u64>(tcb - 0x40, fallback);
        const u64 cells = CallA(0x024bd9e8, u64{n} << 6); // new[] from the default allocator
        for (u32 i = 0; i < n; ++i) {
            const u64 c = cells + 0x40ull * i;
            W<u64>(c, 0);
            std::memset(reinterpret_cast<void*>(c + 0x10), 0, 0x20);
            W<u32>(c + 0x30, 0);
        }
        W<u64>(head + 0xc0, cells);
        W<u64>(tcb - 0x40, saved);
        float fa, fd;
        std::memcpy(&fa, &f24, 4);
        std::memcpy(&fd, &f20, 4);
        const float half = Gf(0x024eb0cc);
        W<u32>(head + 0xf4, down);
        W<u32>(head + 0xfc, across);
        W<u32>(head + 0xf0, f20);
        W<u32>(head + 0xf8, f24);
        W<u32>(head + 0x100, R<u32>(state + 0x28));
        W<float>(head + 0x108, fa / static_cast<float>(static_cast<s64>(across)));
        W<float>(head + 0x10c, fd / static_cast<float>(static_cast<s64>(down)));
        W<float>(head + 0x110, fa * half);
        W<float>(head + 0x114, fd * half);
        W<u32>(head + 0x118, n);
        bh_grids.fetch_add(1, std::memory_order_relaxed);
    }
    // 2. the pose and its rotation matrix (the quaternion's vector part negated)
    std::memcpy(reinterpret_cast<void*>(head + 0xd0), pose, 32);
    const u32 sign = R<u32>(Global(0x02507af0));
    alignas(16) u32 q[4] = {R<u32>(head + 0xe0) ^ sign, R<u32>(head + 0xe4) ^ sign, R<u32>(head + 0xe8) ^ sign, R<u32>(head + 0xec)};
    alignas(16) u8 matrix[64];
    CallA(0x013731a0, reinterpret_cast<u64>(matrix), reinterpret_cast<u64>(q));
    std::memcpy(reinterpret_cast<void*>(head + 0x120), matrix, 64);
    // 3. every cell from the animation's samples: distance, touched, far enough, and its direction on the sphere
    const u32 count = R<u32>(head + 0xf4) * R<u32>(head + 0xfc);
    bh_cells.fetch_add(count, std::memory_order_relaxed);
    if (count != 0) {
        const u64 samples = R<u64>(state + 0x38);
        const float half = Gf(0x024eb0cc), scale = Gf(0x024eb0d0);
        const float b0 = half * R<float>(head + 0x10c) - R<float>(head + 0x114);
        const float a0 = half * R<float>(head + 0x108) - R<float>(head + 0x110);
        for (u32 i = 0; i < count; ++i) {
            const u64 c = R<u64>(head + 0xc0) + 0x40ull * i;
            W<u32>(c, i);
            W<u32>(c + 4, R<u32>(samples + 0x20ull * i + 0xc));
            W<u32>(c + 0x20, R<u32>(samples + 0x20ull * i + 0x10));
            W<u32>(c + 0x24, R<float>(c + 4) >= R<float>(head + 0x90) ? 1u : 0u);
            W<u32>(c + 0x28, 0);
            W<u32>(c + 0x2c, 0);
            const u32 w = R<u32>(head + 0xf4);
            const u32 row = i / w, col = i % w;
            const float a = (static_cast<float>(static_cast<s64>(row)) * R<float>(head + 0x108) + a0) * scale;
            const float b = (static_cast<float>(static_cast<s64>(col)) * R<float>(head + 0x10c) + b0) * scale;
            const float sa = Fsin(a, 0), cb = Fsin(b, 1);
            W<float>(c + 0x10, cb * sa);
            W<float>(c + 0x14, Fsin(b, 0));
            const float ca = Fsin(a, 1);
            W<float>(c + 0x18, Fsin(b, 1) * ca);
        }
    }
    // 4. weights: 20 for far cells, 15 for near, 5 less when touched, 2 less per near or touched neighbour (the engine's neighbour tests)
    const s32 total = static_cast<s32>(R<u32>(head + 0xf4) * R<u32>(head + 0xfc));
    for (s32 ci = 0; ci != total; ++ci) {
        const u64 data = R<u64>(head + 0xc0);
        const u64 c = data + 0x40ull * static_cast<u32>(ci);
        const s32 base = (R<u32>(c + 0x24) == 1 ? 20 : 15) - (R<u32>(c + 0x20) != 0 ? 5 : 0);
        W<s32>(c + 0x30, base);
        const s32 idx = R<s32>(c);
        const s32 w = R<s32>(head + 0xf4);
        s32 near = 0;
        const auto score = [&](s64 at) {
            const u64 e = R<u64>(head + 0xc0) + static_cast<u64>(at) * 0x40;
            near += (R<u32>(e + 0x24) == 0 ? 1 : 0) + (R<u32>(e + 0x20) == 1 ? 1 : 0);
        };
        if (idx >= 0) {
            const s32 n = R<s32>(head + 0xfc) * w;
            if (idx < n) {
                const s32 row = idx / w;
                const s64 prev = static_cast<s64>(idx - 1), sw = w, sn = n;
                for (s64 k = 0; k < 3; ++k) {
                    if ((idx - 1 + static_cast<s32>(k)) / w != row) {
                        continue;
                    }
                    const s64 up = prev - sw + k, mid = prev + k, down_at = sw + prev + k;
                    if (up < sn && static_cast<u32>(w + 1) != static_cast<u32>(k) && up >= 0) {
                        score(up);
                    }
                    if (mid < sn && k != 1 && mid >= 0) {
                        score(mid);
                    }
                    if (down_at < sn && static_cast<u32>(w + static_cast<s32>(k) - 1) != 0 && down_at >= 0) {
                        score(down_at);
                    }
                }
            }
        }
        W<s32>(c + 0x30, base - 2 * near);
    }
    W<u32>(head + 0x104, 1);
    // 5. contact probes (+ 0x9c0, 0x30 bytes: centre + 0x10, + 0x1c, radius + 0x20) stamp their distance into the cell they point at and
    // its row / column neighbours
    const u32 probes = R<u32>(head + 0x9c8);
    const s32 w = R<s32>(head + 0xf4);
    const float k00 = Gf(0x0688ae00), k04 = Gf(0x0688ae04), k08 = Gf(0x0688ae08), k0c = Gf(0x0688ae0c);
    alignas(16) float zero4[4];
    std::memcpy(zero4, reinterpret_cast<const void*>(Global(0x0688add0)), 16);
    for (u32 p = 0; p < probes; ++p) {
        bh_probes.fetch_add(1, std::memory_order_relaxed);
        const u64 e = R<u64>(head + 0x9c0) + 0x30ull * p;
        const float dx = R<float>(e + 0x10) - R<float>(head + 0xd0);
        const float dy = R<float>(e + 0x14) - R<float>(head + 0xd4);
        const float dz = R<float>(e + 0x18) - R<float>(head + 0xd8);
        const float len2 = (dy * dy + dx * dx) + dz * dz;
        float len = 0.f;
        if (len2 != 0.f) {
            const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len2)));
            len = (r * r * len2 + Gf(0x024eb0d4)) * (r * Gf(0x024eb0d8) * len2);
        }
        // the length vector with the engine's small-value guards (lane 0 by a compare mask, lanes 1-3 by unordered-low tests)
        const float d0 = len < k00 ? zero4[0] : len;
        const float d1 = !(len >= k04) ? zero4[1] : len;
        const float d2 = !(len >= k08) ? zero4[2] : len;
        const float d3 = !(len >= k0c) ? zero4[3] : len;
        const __m128 d = _mm_setr_ps(d0, d1, d2, d3);
        const __m128 rcp = _mm_rcp_ps(d);
        const __m128 one = _mm_loadu_ps(reinterpret_cast<const float*>(Global(0x02507b00)));
        const __m128 inv = _mm_add_ps(rcp, _mm_mul_ps(rcp, _mm_sub_ps(one, _mm_mul_ps(d, rcp))));
        alignas(16) float unit[4];
        _mm_store_ps(unit, _mm_mul_ps(_mm_setr_ps(dx, dy, dz, R<float>(e + 0x1c)), inv));
        const float sub = len - R<float>(e + 0x20);
        const float dist = 0.f > sub ? 0.f : sub;
        if (dist >= R<float>(head + 0x100)) {
            continue;
        }
        const float nx = !(len >= k00) ? 0.f : unit[0];
        const float ny = !(len >= k04) ? 0.f : unit[1];
        const float nz = !(len >= k08) ? 0.f : unit[2];
        const auto m = [&](u32 off) { return R<float>(head + off); };
        const float a = (ny * m(0x130) + nx * m(0x120)) + nz * m(0x140);
        const float b = (ny * m(0x134) + nx * m(0x124)) + nz * m(0x144);
        const float cc = (ny * m(0x138) + nx * m(0x128)) + nz * m(0x148);
        const float l2 = (b * b + a * a) + cc * cc;
        float k = 0.f;
        if (l2 + Gf(0x024eb0dc) > 0.f) {
            const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(l2)));
            k = (r * r * l2 + Gf(0x024eb0d4)) * (r * Gf(0x024eb0d8));
        }
        alignas(16) float dir[4] = {k * a, k * b, k * cc, 1.f};
        const s32 cell = static_cast<s32>(CallA(0x01a20050, head, reinterpret_cast<u64>(dir), u64{1}));
        if (cell < 0) {
            continue;
        }
        bh_stamps.fetch_add(1, std::memory_order_relaxed);
        const u64 cells = R<u64>(head + 0xc0);
        const auto angles = [&](float x, float y, float z, float* out) {
            alignas(16) float rot[4];
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float, float, float)>(Global(0x01272270))(
                reinterpret_cast<u64>(rot), Gf(0x0688af50), Gf(0x0688af54), Gf(0x0688af58), x, y, z);
            CallA(0x0131dfb0, reinterpret_cast<u64>(out), reinterpret_cast<u64>(rot));
        };
        alignas(16) float hit[4], at[4];
        angles(nx, ny, nz, hit);
        const u64 cp = cells + 0x40ull * static_cast<u32>(cell);
        angles(R<float>(cp + 0x10), R<float>(cp + 0x14), R<float>(cp + 0x18), at);
        s32 vert = hit[1] > at[1] ? 1 : -1;
        s32 horiz = hit[0] > at[0] ? -1 : 1;
        const s32 row = cell / w;
        const s32 row2 = (horiz + cell) / w;
        if (row != row2) {
            horiz = 0;
        }
        vert *= w;
        const auto at_cell = [&](s32 i) { return R<u64>(head + 0xc0) + 0x40ull * static_cast<u32>(i); };
        if (cell != 0 && cell < R<s32>(head + 0x118)) {
            Stamp(head, at_cell(cell), dist);
        }
        vert += cell;
        const s32 side = cell + horiz;
        if (row == row2 && side >= 0 && side < R<s32>(head + 0x118)) {
            Stamp(head, at_cell(side), dist);
        }
        if (side != vert && vert >= 0 && vert < R<s32>(head + 0x118)) {
            Stamp(head, at_cell(vert), dist);
        }
        const s32 corner = horiz + vert;
        if (row == row2 && corner >= 0 && corner < R<s32>(head + 0x118)) {
            Stamp(head, at_cell(corner), dist);
        }
    }
    // 6. finish: 0x01a203f0, four jobs (0x01a20f20, part 1-4) plus our 0x01a20fc0 calls, then wait until all five are done
    CallA(0x01a203f0, head);
    const auto from = std::chrono::steady_clock::now();
    const auto took = [&] {
        Core::NewEngine::BirdRays::SegmentsTook(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()));
    };
    if (Core::NewEngine::BirdRays::Segments(head)) { // new engine part "birds": one list of elements for the workers instead
        took();
        W<u64>(head + 0x160, 0);
        W<u64>(head + 0x168, 0);
        return;
    }
    s32 done = 0;
    for (u32 part = 1; part <= 4; ++part) {
        Job(Global(0x01a20f20), 0, 0x026de2b8, [&](u64 job) {
            W<u64>(job + 0x40, head);
            W<u32>(job + 0x48, part);
            W<u64>(job + 0x50, reinterpret_cast<u64>(&done));
        });
    }
    if (const s32 n = R<s32>(head + 0x298); n > 0) {
        const u64 target = R<u64>(head + 0x280) + 0x1a0;
        for (s32 i = 0; i < n; ++i) {
            CallA(0x01a20fc0, head, R<u64>(head + 0x290) + 0x50ull * static_cast<u32>(i), u64{0}, target);
        }
    }
    std::atomic_ref<s32> finished(done);
    finished.fetch_add(1);
    for (u32 tries = 0; finished.load() != 5;) {
        Backoff(tries);
    }
    took();
    W<u64>(head + 0x160, 0);
    W<u64>(head + 0x168, 0);
}
} // namespace

u64 PS4_SYSV_ABI BirdHeadPostAnimTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("birdhead")) {
        return 0;
    }
    bh_runs.fetch_add(1, std::memory_order_relaxed);
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } all{0, 0, 0, 0, 0};
    if (const u64 a = R<u64>(GuestTcb() - 0x40); a != 0) {
        all.allocator = R<u32>(a + 0x18);
    }
    CallA(0x01d897c0, R<u64>(Global(0x068445e8)), reinterpret_cast<u64>(&all));
    for (u32 i = 0; i < all.count; ++i) {
        const u64 o = R<u64>(all.data + 8ull * i);
        const u64 body = R<u64>(o + 0x28);
        if (body == 0 || (R<u8>(body + 0x24) & 1) == 0) {
            continue;
        }
        const u64 head = R<u64>(o + 0x4e8);
        if (head == 0 || R<u64>(head + 0x160) == 0 || R<u64>(head + 0x168) == 0) {
            continue;
        }
        bh_heads.fetch_add(1, std::memory_order_relaxed);
        BirdHead(head);
    }
    FreeBlock(all.data);
    return 1ull << 63;
}

namespace {
std::atomic<u64> dm_runs{0}, dm_idle{0}, dm_demos{0}, dm_links{0}, dm_unlinks{0}, dm_missing_names{0}, dm_switches{0};
} // namespace

u64 PS4_SYSV_ABI DemoManagerTick(u64 dm, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("demo")) {
        return 0;
    }
    dm_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. the demo lists settled (new + 0xa0, dropped + 0xa8, live + 0xb0; link + 0x238; live array + 0xb8 under its lock + 0xcc)
    CallA(0x01879290, dm + 0xb8);
    Settle(dm, ListSet{0xa0, 0xa8, 0xb0, 0xb8, 0xd4, 0x238}, [](u64 node) { Release(node); }, [](u64) {});
    W<u32>(dm + 0xd0, R<u32>(dm + 0xc0));
    ArrayUnlock(dm + 0xb8);
    // time stopped and not forced (+ 0x2e94 bit 4): nothing more this frame
    if (!Differs(0.f, FrameTime()) && (R<u8>(dm + 0x2e94) & 0x10) == 0) {
        dm_idle.fetch_add(1, std::memory_order_relaxed);
        return 1ull << 63;
    }
    CallA(0x0187abd0, dm);
    // 2. the linked actors (+ 0xd8 array; each holds a counted link + 0x80 to the live object named + 0x24 of class [0x069a1f80])
    for (u32 i = 0; i < R<u32>(dm + 0xe0); ++i) {
        const u64 e = R<u64>(R<u64>(dm + 0xd8) + 8ull * i);
        const u64 slot = e + 0x80;
        if (const u64 cur = R<u64>(slot); cur != 0) {
            if ((R<u8>(cur + 0x24) & 1) == 0) { // gone: the link dropped
                Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(0));
                dm_unlinks.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        const u64 o = NamedOfClass(R<u32>(e + 0x24), 0x069a1f80);
        if (o == 0 || (R<u8>(o + 0x24) & 1) == 0) {
            continue;
        }
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(o);
        if (o != old) {
            AddRef(o);
            Release(old);
            dm_links.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 3. the name slots of + 0xf0 cleared, its array emptied
    for (u32 i = 0; i < R<u32>(dm + 0xf8); ++i) {
        const u64 e = R<u64>(R<u64>(dm + 0xf0) + 8ull * i);
        if (R<u32>(e + 0x88) != 0) {
            NameSet(e + 0x88, 0);
        }
    }
    ShrinkRaw(dm + 0xf0);
    // 4. the sequence player (+ 0xdc8) reset and fed every entry of the list at + 0x2e70
    CallA(0x0127a110, dm + 0xdc8, u64{0});
    if (const u64 list = R<u64>(dm + 0x2e70); list != 0) {
        u64 cursor = 0;
        while (static_cast<u32>(CallA(0x013c8d70, R<u64>(dm + 0x2e70), reinterpret_cast<u64>(&cursor))) != 0) {
            CallA(0x0127f000, dm + 0xdc8, cursor + 0x10);
        }
        if (cursor != 0) {
            const u64 c = cursor;
            cursor = 0;
            Release(c);
        }
    }
    // 5. watched objects (+ 0x550, 0x18 bytes, counted object + 8) that are gone leave, from the back
    for (s32 i = R<s32>(dm + 0x558) - 1; i >= 0; --i) {
        const u64 entry = R<u64>(dm + 0x550) + 0x18ull * static_cast<u32>(i);
        const u64 o = R<u64>(entry + 8);
        if (o != 0 && (R<u8>(o + 0x24) & 1) != 0) {
            continue;
        }
        if (o != 0) {
            W<u64>(entry + 8, 0);
            Release(o);
        }
        const u64 at = R<u64>(dm + 0x550) + 0x18ull * static_cast<u32>(i);
        std::memmove(reinterpret_cast<void*>(at), reinterpret_cast<const void*>(at + 0x18),
                     static_cast<u32>((R<s32>(dm + 0x558) - i) * 0x18 - 0x18));
        W<s32>(dm + 0x558, R<s32>(dm + 0x558) - 1);
    }
    // 6. the 128 hash buckets of resource names (+ 0x138, chain + 0x18, text + 0): names with no live object of class [0x069a1f80]
    // are collected and handed to 0x0187ae10 (+ 0x130)
    {
        const u32 allocator = ThreadAllocatorIndex();
        u64 ids = 0;
        u32 count = 0, capacity = 0;
        for (u32 b = 0; b < 0x80; ++b) {
            for (u64 node = R<u64>(dm + 0x138 + 8ull * b); node != 0; node = R<u64>(node + 0x18)) {
                const u64 text = R<u64>(node);
                u32 id = 0;
                if (text != 0 && R<u8>(text) != 0) {
                    const u32 hash = static_cast<u32>(CallA(0x01e45080, text));
                    const u64 length = CallA(0x024bd938, text);
                    id = static_cast<u32>(CallA(0x01e45240, text, u64{hash}, length, u64{0}));
                }
                if (NamedOfClass(id, 0x069a1f80) == 0) {
                    const u32 index = count++;
                    if (count > capacity) {
                        u32 step = (count >> 1) + 1;
                        step = step < 0x100000 ? step : 0x100000;
                        capacity = step + count;
                        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
                        if (ids != 0) {
                            const u32 header = R<u32>(ids - 0x10);
                            const u64 a = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
                            ids = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, ids, u64{capacity * 4u},
                                                                                                                4, 1);
                        } else {
                            const u64 a = AllocatorAt(allocator);
                            ids = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, u64{capacity * 4u}, 4, 1);
                        }
                    }
                    NameRefRaw(id);
                    W<u32>(ids + 4ull * index, id);
                }
                NameUnref(id);
            }
        }
        dm_missing_names.fetch_add(count, std::memory_order_relaxed);
        for (u32 k = 0; k < count; ++k) {
            CallA(0x0187ae10, dm + 0x130, reinterpret_cast<u64>(NameTextOf(R<u32>(ids + 4ull * k))));
        }
        for (u32 k = 0; k < count; ++k) {
            if (const u32 id = R<u32>(ids + 4ull * k); id != 0) {
                NameUnref(id);
                W<u32>(ids + 4ull * k, 0);
            }
        }
        FreeBlock(ids);
    }
    // 7. whether every live demo lets the world go on (0 when one is playing a cut that holds the player)
    u32 free_run = 1;
    if ((R<u8>(dm + 0x2e90) & 1) == 0) {
        const u32 demos = R<u32>(dm + 0xc0);
        for (u32 k = 0; k < demos; ++k) {
            const u64 d = R<u64>(R<u64>(dm + 0xb8) + 8ull * k);
            dm_demos.fetch_add(1, std::memory_order_relaxed);
            if (R<u32>(d + 0x414) == 0) {
                continue;
            }
            W<u32>(d + 0x410, 0);
            if ((R<u8>(d + 0x24) & 1) == 0 || static_cast<u32>(CallA(0x018941d0, d, dm)) == 0) {
                continue;
            }
            const u64 cut = R<u64>(d + 0x320);
            if (cut == 0 || (R<u8>(cut + 0xe4) & 1) == 0) {
                free_run = 0;
                continue;
            }
            const u32 n = R<u32>(d + 0x350);
            const u32 player = n != 0 ? R<u32>(R<u64>(d + 0x260) + 0x2e38) : 0;
            for (u32 j = 0; j < n; ++j) {
                if (R<u32>(R<u64>(R<u64>(d + 0x348) + 8ull * j) + 0x24) == player) {
                    free_run = 0;
                    break;
                }
            }
        }
    }
    // 8. the player's control component (class [0x0687d320] on [0x06832568] + 0x40 -> + 0x1e8) told when that changes
    const u64 holder = R<u64>(Global(0x06832568)) + 0x40;
    if (R<u32>(dm + 0x2e04) != 0) {
        free_run = 1;
    }
    bool tell = true;
    if (R<u32>(dm + 0x2e00) == free_run) {
        tell = false;
        if (free_run == 0) {
            if (const u64 p = R<u64>(R<u64>(holder) + 0x1e8); p != 0) {
                u32 next = 0;
                const u64 c = NextComponent(p, 0x0687d320, next);
                tell = c == 0 || R<u32>(c + 0x38) != 0;
            }
        }
    }
    if (tell) {
        if (const u64 p = R<u64>(R<u64>(holder) + 0x1e8); p != 0) {
            u32 next = 0;
            if (const u64 c = NextComponent(p, 0x0687d320, next); c != 0) {
                W<u32>(c + 0x38, free_run);
                W<u32>(dm + 0x2e00, free_run);
                dm_switches.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    W<u32>(dm + 0x568, R<u32>(dm + 0x558));
    W<u32>(dm + 0x2e78, R<u32>(dm + 0x2e78) + 1);
    return 1ull << 63;
}

namespace {
std::atomic<u64> nv_runs{0}, nv_requests{0}, nv_no_id{0}, nv_curve{0}, nv_nodes{0}, nv_found{0}, nv_steps{0}, nv_boxes{0}, nv_child{0};

/// An entry appended to an engine array (data, count + 8, capacity + 0xc, allocator + 0x10) with this code's growth (count / 2 + 1, at
/// most `step_cap`) and the block owner from the header's upper half; the new entry's address.
u64 AppendRaw(u64 a, u32 size, u32 step_cap, u64 align) {
    const u32 index = R<u32>(a + 8);
    const u32 count = index + 1;
    W<u32>(a + 8, count);
    if (count > R<u32>(a + 0xc)) {
        u32 step = (count >> 1) + 1;
        step = step < step_cap ? step : step_cap;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(a + 0xc, capacity);
        const u64 data = R<u64>(a);
        u64 fresh;
        if (data == 0) {
            const u64 owner = AllocatorAt(R<u32>(a + 0x10));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, 0x20))(owner, u64{capacity * size}, align, 1);
        } else {
            const u64 owner = AllocatorAt(R<u16>(data - 0xe));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, 0x28))(owner, data, u64{capacity * size},
                                                                                                    align, 1);
        }
        W<u64>(a, fresh);
    }
    return R<u64>(a) + u64{size} * index;
}
/// The unit vector scale this code uses: rsqrt with one Newton step when |v|^2 + epsilon > 0, else 0 (|v|^2 summed y, x, then z).
float UnitScale(const float* v) {
    const float len2 = (v[1] * v[1] + v[0] * v[0]) + v[2] * v[2];
    if (!(len2 + Gf(0x024edeb4) > 0.f)) {
        return 0.f;
    }
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len2)));
    return (r * r * len2 + Gf(0x024edebc)) * (r * Gf(0x024edeb8));
}
/// A rotation from two axes (each normalised) and their third (their cross product), as a 4x4 the engine's 0x012705b0 turns into a
/// quaternion (16 bytes at `out`). `aw` / `bw` are the raw fourth words of the two axis rows.
void AxesToQuat(u64 out, const float* a_in, u32 aw, const float* b_in, u32 bw) {
    const float ka = UnitScale(a_in);
    const float a[3] = {ka * a_in[0], ka * a_in[1], ka * a_in[2]};
    const float kb = UnitScale(b_in);
    const float b[3] = {kb * b_in[0], kb * b_in[1], kb * b_in[2]};
    alignas(16) u32 m[16];
    const float c[3] = {b[2] * a[1] - b[1] * a[2], b[0] * a[2] - b[2] * a[0], b[1] * a[0] - b[0] * a[1]};
    std::memcpy(&m[0], c, 12);
    m[3] = 0;
    std::memcpy(&m[4], a, 12);
    m[7] = aw;
    std::memcpy(&m[8], b, 12);
    m[11] = bw;
    std::memcpy(&m[12], reinterpret_cast<const void*>(Global(0x06843330)), 16);
    CallA(0x012705b0, out, reinterpret_cast<u64>(m));
}
/// A navigation request's result fields reset to the engine's defaults (+ 0x60 .. + 0x11f).
void ResetRequest(u64 r) {
    W<u8>(r + 0x60, 0);
    std::memcpy(reinterpret_cast<void*>(r + 0x70), reinterpret_cast<const void*>(Global(0x024fb900)), 32);
    std::memcpy(reinterpret_cast<void*>(r + 0x90), reinterpret_cast<const void*>(Global(0x025113c0)), 16);
    W<u32>(r + 0xa0, 0);
    W<u32>(r + 0xa4, 0);
    W<u32>(r + 0xa8, 0);
    W<u8>(r + 0xb0, 0);
    std::memcpy(reinterpret_cast<void*>(r + 0xc0), reinterpret_cast<const void*>(Global(0x024fb900)), 32);
    std::memcpy(reinterpret_cast<void*>(r + 0xe0), reinterpret_cast<const void*>(Global(0x025113c0)), 16);
    W<u32>(r + 0xf0, 0);
    W<u32>(r + 0xf4, 0);
    W<u32>(r + 0xf8, 0);
    std::memcpy(reinterpret_cast<void*>(r + 0x100), reinterpret_cast<const void*>(Global(0x024fb900)), 32);
    W<u8>(r + 0x54, 0);
}
/// A request for a point of the area's navigation points (manager + 0x110: points + 0x10, links + 0x28, nodes + 0x58 of 0x80 bytes).
void PointRequest(u64 mgr, u64 r) {
    ResetRequest(r);
    const u64 m = R<u64>(mgr + 0x110);
    CallA(0x01583580, m + 0x10);
    CallA(0x01271ab0, m + 0x28);
    CallA(0x015836b0, m + 0x58);
    const u64 area = R<u64>(mgr + 0x110);
    const s32 want = R<s32>(r + 0x120);
    nv_nodes.fetch_add(R<u32>(area + 0x60), std::memory_order_relaxed);
    for (u32 i = 0, n = R<u32>(area + 0x60); i < n; ++i) {
        const u64 e = R<u64>(area + 0x58) + 0x80ull * i;
        if (want != R<s32>(e + 0x6c)) {
            continue;
        }
        nv_found.fetch_add(1, std::memory_order_relaxed);
        const u64 p = R<u64>(area + 0x10) + 0x20ull * static_cast<u64>(static_cast<s64>(want));
        const float f = R<float>(e + 0xc);
        W<u8>(r + 0x60, 1);
        W<float>(r + 0x70, f * R<float>(p + 0x10) + R<float>(p));
        W<float>(r + 0x74, f * R<float>(p + 0x14) + R<float>(p + 4));
        W<float>(r + 0x78, f * R<float>(p + 0x18) + R<float>(p + 8));
        W<u32>(r + 0x7c, R<u32>(p + 0xc));
        std::memcpy(reinterpret_cast<void*>(r + 0x80), reinterpret_cast<const void*>(e), 32);
        W<u32>(r + 0xa0, R<u32>(e + 0x60));
        W<u32>(r + 0xa4, R<u32>(e + 0x64));
        W<u32>(r + 0xa8, R<u32>(e + 0x70));
        const u64 link = R<u64>(R<u64>(R<u64>(mgr + 0x110) + 0x28) + 8ull * static_cast<u64>(static_cast<s64>(R<s32>(e + 0x68))));
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(r + 0x130)).exchange(link);
        if (link != old) {
            AddRef(link);
            Release(old);
        }
        W<u8>(r + 0x54, R<u8>(r + 0x50));
        break;
    }
    const u64 done = R<u64>(mgr + 0x110);
    ArrayUnlock(done + 0x10);
    ArrayUnlock(done + 0x28);
    ArrayUnlock(done + 0x58);
}
/// A request for a frame of the request's own curve (+ 0x128: frames + 0x30 of 0xf0 bytes): the offset from the old position, the old
/// and new frame rotations, the frame copied.
void CurveRequest(u64 r) {
    float old_pos[3] = {R<float>(r + 0x70), R<float>(r + 0x74), R<float>(r + 0x78)};
    const float old_a[3] = {R<float>(r + 0x80), R<float>(r + 0x84), R<float>(r + 0x88)};
    const float old_b[3] = {R<float>(r + 0x90), R<float>(r + 0x94), R<float>(r + 0x98)};
    const u32 old_aw = R<u32>(r + 0x8c), old_bw = R<u32>(r + 0x9c);
    ResetRequest(r);
    const u64 curve = R<u64>(r + 0x128);
    CallA(0x012819c0, curve + 0x30);
    CallA(0x01271ab0, curve + 0x18);
    CallA(0x01281af0, curve + 0x48);
    const u64 frames = R<u64>(r + 0x128);
    const s32 want = R<s32>(r + 0x120);
    for (u32 i = 0, n = R<u32>(frames + 0x38); i < n; ++i) {
        const u64 e = R<u64>(frames + 0x30) + 0xf0ull * i;
        if (want != R<s32>(e + 0xe0)) {
            continue;
        }
        nv_found.fetch_add(1, std::memory_order_relaxed);
        W<float>(r + 0x100, R<float>(e) - old_pos[0]);
        W<float>(r + 0x104, R<float>(e + 4) - old_pos[1]);
        W<float>(r + 0x108, R<float>(e + 8) - old_pos[2]);
        W<u32>(r + 0x10c, R<u32>(e + 0xc));
        alignas(16) u8 unused[16];
        AxesToQuat(reinterpret_cast<u64>(unused), old_a, old_aw, old_b, old_bw); // the engine computes and drops it
        const float a[3] = {R<float>(e + 0x10), R<float>(e + 0x14), R<float>(e + 0x18)};
        const float b[3] = {R<float>(e + 0x20), R<float>(e + 0x24), R<float>(e + 0x28)};
        alignas(16) u8 q[16];
        AxesToQuat(reinterpret_cast<u64>(q), a, R<u32>(e + 0x1c), b, R<u32>(e + 0x2c));
        std::memcpy(reinterpret_cast<void*>(r + 0x110), q, 16);
        W<u8>(r + 0x60, 1);
        std::memcpy(reinterpret_cast<void*>(r + 0x70), reinterpret_cast<const void*>(e), 48);
        W<u32>(r + 0xa0, R<u32>(e + 0x30));
        W<u32>(r + 0xa4, R<u32>(e + 0x34));
        W<u32>(r + 0xa8, R<u32>(e + 0x38));
        if (R<u32>(e + 0x3c) != 0) {
            W<u8>(r + 0xb0, R<u32>(e + 0x60) == 1 ? 1 : 0);
            std::memcpy(reinterpret_cast<void*>(r + 0xc0), reinterpret_cast<const void*>(e + 0x70), 48);
            W<u32>(r + 0xf0, R<u32>(e + 0xa0));
            W<u32>(r + 0xf4, R<u32>(e + 0xa4));
            W<u32>(r + 0xf8, R<u32>(e + 0xac));
        }
        W<u8>(r + 0x54, R<u8>(r + 0x50));
        break;
    }
    const u64 done = R<u64>(r + 0x128);
    ArrayUnlock(done + 0x30);
    ArrayUnlock(done + 0x18);
    ArrayUnlock(done + 0x48);
}
} // namespace

u64 PS4_SYSV_ABI SmallAnimalNaviPointTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("navipoint")) {
        return 0;
    }
    nv_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. the debug child (+ 0x188) made when + 0x184 is 1, else taken down
    const u64 child_at = mgr + 0x188;
    if (const u64 child = R<u64>(child_at); R<u32>(mgr + 0x184) == 1) {
        if (child == 0) {
            CallA(0x01270080, child_at, u64{0}, u64{0});
            W<u32>(R<u64>(child_at) + 0x100, R<u32>(R<u64>(child_at) + 0x100) & ~2u);
            nv_child.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (child != 0) {
        struct alignas(8) {
            u64 owner, two;
        } walk{child, 2};
        for (u32 b = 0; b < 0x80; ++b) {
            for (u64 node = R<u64>(child + 0x110 + 8ull * b); node != 0; node = R<u64>(node + 0x18)) {
                CallA(0x0126d530, reinterpret_cast<u64>(&walk), R<u64>(node), R<u64>(node + 0x10));
            }
        }
        CallA(0x0126dfd0, child + 0x108);
        CallA(0x01d1f3c0, child);
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(child_at)).exchange(0));
        nv_child.fetch_add(1, std::memory_order_relaxed);
    }
    const float dt = FrameTime();
    if (0.f >= dt) {
        return 1ull << 63;
    }
    // 2. queued point requests (+ 0x138 under + 0x130): curve frames (+ 0x54 set) or navigation points
    SpinLock(mgr + 0x130);
    for (u32 i = 0; i < R<u32>(mgr + 0x140); ++i) {
        const u64 r = R<u64>(R<u64>(mgr + 0x138) + 8ull * i);
        nv_requests.fetch_add(1, std::memory_order_relaxed);
        if (R<s32>(r + 0x120) == -1) {
            nv_no_id.fetch_add(1, std::memory_order_relaxed);
        }
        if (R<u8>(r + 0x54) != 0) {
            nv_curve.fetch_add(1, std::memory_order_relaxed);
            CurveRequest(r);
        } else {
            PointRequest(mgr, r);
        }
        W<s32>(r + 0x120, -1);
        W<u8>(r + 0xc, 1);
    }
    for (u32 i = 0; i < R<u32>(mgr + 0x140); ++i) {
        const u64 at = R<u64>(mgr + 0x138) + 8ull * i;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    ShrinkRaw(mgr + 0x138);
    SpinUnlock(mgr + 0x130);
    // 3. listeners (+ 0xf8) told the area (vtable + 0xa0)
    for (u32 i = 0; i < R<u32>(mgr + 0x100); ++i) {
        const u64 o = R<u64>(R<u64>(mgr + 0xf8) + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, 0xa0))(o, R<u64>(mgr + 0x110));
    }
    // 4. the animals (+ 0xb0) copied with a reference under their lock, then the active ones (+ 0x30) step (vtable + 0x48) from the back
    {
        struct alignas(8) {
            u64 data;
            u32 count, capacity, allocator, lock;
        } held{0, 0, 0, ThreadAllocatorIndex(), 0};
        CallA(0x015837e0, mgr + 0xb0);
        for (u32 i = 0; i < R<u32>(mgr + 0xb8); ++i) {
            const u64 o = R<u64>(R<u64>(mgr + 0xb0) + 8ull * i);
            W<u64>(AppendRaw(reinterpret_cast<u64>(&held), 8, 0x80000, 8), o);
            AddRef(o);
        }
        ArrayUnlock(mgr + 0xb0);
        for (s64 k = held.count; k >= 1; --k) {
            const u64 o = R<u64>(held.data + 8ull * static_cast<u64>(k - 1));
            if (R<u32>(o + 0x30) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, 0x48))(o, dt);
                nv_steps.fetch_add(1, std::memory_order_relaxed);
            }
        }
        for (u32 i = 0; i < held.count; ++i) {
            const u64 at = held.data + 8ull * i;
            if (const u64 o = R<u64>(at); o != 0) {
                W<u64>(at, 0);
                Release(o);
            }
        }
        FreeBlock(held.data);
    }
    // 5. the live points (+ 0x98, under the engine's lock) step (vtable + 0x50) from the back
    CallA(0x01581e70, mgr + 0x98);
    for (s64 k = R<s32>(mgr + 0xa0); k >= 1; --k) {
        const u64 o = R<u64>(R<u64>(mgr + 0x98) + 8ull * static_cast<u64>(k - 1));
        if ((R<u8>(o + 0x24) & 1) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, 0x50))(o, dt);
            nv_steps.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ArrayUnlock(mgr + 0x98);
    // 6. the blocking boxes (+ 0x168, 0x20 bytes) rebuilt from the gathered bodies (0x0199b860, 16-byte entries)
    ShrinkRaw(mgr + 0x168, 0x10);
    {
        struct alignas(8) {
            u64 data;
            u32 count, capacity, allocator, lock;
        } all{0, 0, 0, ThreadAllocatorIndex(), 0};
        CallA(0x0199b860, reinterpret_cast<u64>(&all));
        for (s32 i = static_cast<s32>(all.count) - 1; i >= 0; --i) {
            const u64 c = R<u64>(R<u64>(all.data + 0x10ull * static_cast<u32>(i)) + 0x38);
            if (c == 0 || R<u32>(c + 0x30) == 0) {
                continue;
            }
            const u64 b = R<u64>(c + 0x28);
            if (b == 0) {
                continue;
            }
            const u64 slot = AppendRaw(mgr + 0x168, 0x20, 0x20000, 0x10);
            std::memcpy(reinterpret_cast<void*>(slot), reinterpret_cast<const void*>(b + 0x170), 32);
            nv_boxes.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 i = 0; i < all.count; ++i) {
            const u64 at = all.data + 0x10ull * i;
            if (const u64 o = R<u64>(at); o != 0) {
                W<u64>(at, 0);
                Release(o);
            }
        }
        FreeBlock(all.data);
    }
    // 7. the cooldown (+ 0xd0) runs down to 0, the clock (+ 0xc8) runs on
    const float cool = R<float>(mgr + 0xd0);
    W<float>(mgr + 0xd0, 0.f < cool ? cool - dt : 0.f);
    W<float>(mgr + 0xc8, dt + R<float>(mgr + 0xc8));
    return 1ull << 63;
}

namespace {
std::atomic<u64> env_runs{0}, env_enters{0}, env_leaves{0}, env_blends{0}, env_settled{0};

/// The environment parameter set: bit in the override flags (+ 0xb4), offset in the area defaults ([[mgr + 0xb0] + 0x2b0]), offset in a
/// parameter block (+ 0x38 of an environment component, [mgr + 0xd0] + 0x38, [mgr + 0xf8]), size.
struct EnvField {
    u32 bit, area, block, size;
};
constexpr EnvField kEnvFields[] = {{0x1, 0x50, 0x24, 4},      {0x2, 0x54, 0x28, 4},      {0x4, 0x90, 0x30, 16},     {0x8, 0xf4, 0x40, 4},
                                   {0x10, 0xf8, 0x44, 4},     {0x2000, 0x268, 0x48, 4},  {0x20, 0x150, 0x70, 16},   {0x40, 0x160, 0x80, 16},
                                   {0x80, 0x170, 0x90, 8},    {0x100, 0x178, 0x98, 8},   {0x200, 0x180, 0xa0, 8},   {0x400, 0x188, 0xa8, 4},
                                   {0x800, 0x18c, 0xac, 4},   {0x1000, 0x190, 0xb0, 4},  {0x4000, 0x1a0, 0x50, 16}, {0x8000, 0x1e0, 0x60, 4}};
void CopyBytes(u64 to, u64 from, u32 n) {
    std::memmove(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(from), n);
}
u64 AreaDefaults(u64 mgr) {
    return R<u64>(R<u64>(mgr + 0xb0) + 0x2b0);
}
/// A parameter block filled from the area defaults.
void EnvDefaults(u64 mgr, u64 block) {
    const u64 area = AreaDefaults(mgr);
    for (const EnvField& f : kEnvFields) {
        CopyBytes(block + f.block, area + f.area, f.size);
    }
}
/// The live parameters ([mgr + 0xd0] + 0x38) from a volume's block: overridden fields from it, the rest from the area defaults.
void EnvOverride(u64 mgr, u64 source) {
    const u64 area = AreaDefaults(mgr);
    const u32 flags = R<u32>(source + 0xb4);
    for (const EnvField& f : kEnvFields) {
        const u64 from = (flags & f.bit) != 0 ? source + f.block : area + f.area;
        CopyBytes(R<u64>(R<u64>(mgr + 0xd0) + 0x38) + f.block, from, f.size);
    }
}
u64 VcallU64(u64 o, u32 slot) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(o, slot))(o);
}
/// The current volume's look applied through vtable + 0x68 (to the "environment" target or the world's other one), then mixed by
/// 0x018e6d90 into [mgr + 0xf8] with `weight`.
void EnvApply(u64 mgr, u64 volume, u64 flags, u64 target, u64 block, float* weight) {
    if ((flags & 8) != 0) {
        const u64 name_at = VcallU64(volume, 0x78);
        const u32 env = InternFixed(Global(0x0259c353), 0xb); // "environment"
        const u32 name = R<u32>(name_at);
        NameUnref(env);
        const u64 to = name == env ? target : R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0x40) + 0x1e8);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(volume, 0x68))(volume, to, reinterpret_cast<u64>(weight));
    }
    CallA(0x018e6d90, mgr, R<u64>(mgr + 0xf8), R<u64>(R<u64>(mgr + 0xd0) + 0x38), block, reinterpret_cast<u64>(weight));
}
} // namespace

u64 PS4_SYSV_ABI EnvironmentMgrTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("environment")) {
        return 0;
    }
    env_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. volume events (+ 0xe0): "Volume.Environment.enter" / ".leave" with the volume named + 0x10 (class [0x06885aa0])
    if (R<u64>(mgr + 0xe0) != 0) {
        u64 ev = 0;
        while (static_cast<u32>(CallA(0x013c8d70, R<u64>(mgr + 0xe0), reinterpret_cast<u64>(&ev))) != 0) {
            const u32 enter = InternFixed(Global(0x025786f6), 0x18);
            const u32 kind = R<u32>(ev + 0xc);
            NameUnref(enter);
            if (kind == enter) {
                const u64 vol = NamedOfClass(R<u32>(ev + 0x10), 0x06885aa0);
                if (vol == 0) {
                    continue;
                }
                env_enters.fetch_add(1, std::memory_order_relaxed);
                if (static_cast<u32>(CallA(0x018e6af0, mgr, vol)) != 0) {
                    W<u32>(mgr + 0xf0, 0);
                    EnvDefaults(mgr, R<u64>(R<u64>(mgr + 0xd0) + 0x38));
                } else if (R<u64>(mgr + 0xd8) != 0) {
                    u32 next = 0;
                    if (const u64 mine = NextComponent(vol, 0x0689a7f8, next); mine != 0) {
                        u32 next2 = 0;
                        const u64 current = NextComponent(R<u64>(mgr + 0xd8), 0x0689a7f8, next2);
                        if (current == 0 || 0.f >= R<float>(current + 0x40)) {
                            EnvOverride(mgr, R<u64>(mine + 0x38));
                        } else {
                            EnvDefaults(mgr, R<u64>(R<u64>(mgr + 0xd0) + 0x38));
                        }
                    }
                }
                u64 mark = 0x3f800000ffff0000ull;
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(vol, 0xd8))(vol, reinterpret_cast<u64>(&mark));
                AddRef(vol);
                u64 held = vol;
                CallA(0x01783860, mgr + 0x98, reinterpret_cast<u64>(&held));
                Release(vol);
                continue;
            }
            const u32 leave = InternFixed(Global(0x0257870f), 0x18);
            const u32 kind2 = R<u32>(ev + 0xc);
            NameUnref(leave);
            if (kind2 != leave) {
                continue;
            }
            env_leaves.fetch_add(1, std::memory_order_relaxed);
            const u64 vol = NamedOfClass(R<u32>(ev + 0x10), 0x06885aa0);
            AddRef(vol);
            s32 index = -1;
            for (u32 k = 0; k < R<u32>(mgr + 0xa0); ++k) {
                if (R<u64>(R<u64>(mgr + 0x98) + 8ull * k) == vol) {
                    index = static_cast<s32>(k);
                    break;
                }
            }
            if (vol != 0) {
                Release(vol);
            }
            u32 count = R<u32>(mgr + 0xa0);
            if (index >= 0) {
                u64 mark = 0x3f800000ff00ff00ull;
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(vol, 0xd8))(vol, reinterpret_cast<u64>(&mark));
                const u64 at = R<u64>(mgr + 0x98) + 8ull * static_cast<u32>(index);
                if (const u64 o = R<u64>(at); o != 0) {
                    W<u64>(at, 0);
                    Release(o);
                }
                std::memmove(reinterpret_cast<void*>(at), reinterpret_cast<const void*>(at + 8),
                             static_cast<u32>(R<s32>(mgr + 0xa0) - index) * 8u - 8u);
                count = R<u32>(mgr + 0xa0) - 1;
                W<u32>(mgr + 0xa0, count);
            }
            const u64 current = R<u64>(mgr + 0xd8);
            if (count == 0) {
                if (current == 0) {
                    continue;
                }
                Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + 0xd8)).exchange(0));
                W<u32>(mgr + 0xf0, 0);
                EnvDefaults(mgr, R<u64>(R<u64>(mgr + 0xd0) + 0x38));
                continue;
            }
            if (current == vol) {
                Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + 0xd8)).exchange(0));
            }
            for (u32 k = 0; k < R<u32>(mgr + 0xa0); ++k) {
                if (static_cast<u32>(CallA(0x018e6af0, mgr, R<u64>(R<u64>(mgr + 0x98) + 8ull * k))) != 0) {
                    W<u32>(mgr + 0xf0, 0);
                }
            }
        }
        if (ev != 0) {
            const u64 e = ev;
            ev = 0;
            Release(e);
        }
    }
    // 2. the eye adaptation level (area + 0x60): fixed from the camera, or eased toward the light's target
    const u64 globals = R<u64>(Global(0x06832568));
    if (const u64 area = AreaDefaults(mgr); R<u32>(area + 0x64) == 0) {
        if (R<u32>(mgr + 0x10c) == 0) {
            const float v = R<float>(R<u64>(globals + 0x100) + 0x48);
            const float a = (v + v) + Gf(0x024ef978), floor = Gf(0x024ef97c);
            W<float>(area + 0x60, a > floor ? a : floor);
        } else {
            const float d = R<float>(R<u64>(mgr + 0xb0) + 0x294);
            const float lo = R<float>(area + 0x6c), hi = R<float>(area + 0x70);
            const float t = R<float>(R<u64>(globals + 0x100) + 0x48) * Gf(0x024ef96c) + Gf(0x024ef970);
            const float g = R<float>(t > d ? area + 0x74 : area + 0x78);
            W<float>(Global(0x06885f7c), g);
            const float x = (t / d) * R<float>(area + 0x68);
            const float capped = x < hi ? x : hi;
            const float target = x < lo ? lo : capped;
            W<float>(Global(0x06885f74), target);
            const float step = R<float>(R<u64>(Global(App)) + 0x194);
            const float level = R<float>(Global(0x06885f70));
            const float gs = g * step;
            const float den = gs + Gf(0x024ef974);
            const float speed = (gs * g * (target - level) + R<float>(Global(0x06885f78))) / (den * den);
            W<float>(Global(0x06885f78), speed);
            const float now = speed * step + level;
            W<float>(Global(0x06885f70), now);
            W<float>(area + 0x60, !(now >= lo) ? lo : (now < hi ? now : hi));
        }
    }
    // 3. the blend toward the current volume's look ([mgr + 0xf8]), or the settled state
    const u64 target = R<u64>(R<u64>(globals + 0x40) + 0x1148);
    if (target == 0) {
        return 1ull << 63;
    }
    {
        const u64 f8 = R<u64>(mgr + 0xf8);
        W<u32>(f8 + 0x24, 0);
        W<u32>(f8 + 0x28, 0);
        std::memset(reinterpret_cast<void*>(f8 + 0x30), 0, 0x1c);
        std::memset(reinterpret_cast<void*>(f8 + 0x50), 0, 0x10);
        W<u32>(f8 + 0x60, 0);
        std::memset(reinterpret_cast<void*>(f8 + 0x70), 0, 0x40);
        W<u64>(f8 + 0xb0, 0);
    }
    u64 comp;
    if (const u64 cur = R<u64>(mgr + 0xd8); cur != 0) {
        u32 next = 0;
        comp = NextComponent(cur, 0x0689a7f8, next);
    } else {
        comp = R<u64>(mgr + 0xc8);
    }
    const float one = Gf(0x024ef974);
    bool blending = false;
    float f = one;
    bool settled = false;
    if (const float len = R<float>(comp + 0x40); 0.f >= len) {
        settled = !(one > R<float>(mgr + 0xf4));
    } else {
        const float r = R<float>(mgr + 0xf0) / (len * Gf(0x024ef980));
        if (!(r >= 0.f)) {
            blending = true;
            f = 0.f;
        } else if (r >= one) {
            settled = !(one > R<float>(mgr + 0xf4));
        } else {
            blending = true;
            f = r;
        }
    }
    if (settled) {
        env_settled.fetch_add(1, std::memory_order_relaxed);
        if (const u64 cur = R<u64>(mgr + 0xd8); cur != 0) {
            const u64 area = AreaDefaults(mgr);
            u32 next = 0;
            const u64 c1 = NextComponent(cur, 0x0689a7f8, next);
            const u64 ed = R<u64>(c1 + 0x38);
            if (ed != 0) {
                u32 next2 = 0;
                const u64 c2 = NextComponent(R<u64>(mgr + 0xd8), 0x0689a7f8, next2);
                const u64 other = R<u64>(c2 + 0x38);
                float weight = 1.f;
                const u64 v = R<u64>(mgr + 0xd8);
                if (const u64 vflags = VcallU64(v, 0x110); (vflags & 8) == 0) {
                    for (const EnvField& fl : kEnvFields) {
                        CopyBytes(R<u64>(mgr + 0xf8) + fl.block, ed + fl.block, fl.size);
                    }
                } else {
                    EnvApply(mgr, v, vflags, target, other, &weight);
                }
                const u32 flags = R<u32>(ed + 0xb4);
                for (const EnvField& fl : kEnvFields) {
                    if ((flags & fl.bit) != 0) {
                        CopyBytes(area + fl.area, R<u64>(mgr + 0xf8) + fl.block, fl.size);
                    }
                }
            }
        }
        const u64 g40 = R<u64>(R<u64>(Global(0x06832568)) + 0x40);
        W<float>(AreaDefaults(mgr) + 0x278, R<float>(g40 + 0x1020) * R<float>(g40 + 0x101c));
        return 1ull << 63;
    }
    env_blends.fetch_add(1, std::memory_order_relaxed);
    if (const u64 cur = R<u64>(mgr + 0xd8); cur == 0) {
        EnvDefaults(mgr, R<u64>(mgr + 0xf8));
    } else {
        u32 next = 0;
        const u64 c = NextComponent(cur, 0x0689a7f8, next);
        const u64 ed = R<u64>(c + 0x38);
        float weight = 1.f;
        EnvApply(mgr, cur, VcallU64(cur, 0x110), target, ed, &weight);
        W<u32>(R<u64>(mgr + 0xf8) + 0xb4, R<u32>(ed + 0xb4));
    }
    const float was = R<float>(mgr + 0xf0);
    W<float>(mgr + 0xf4, was);
    alignas(4) float pick_one = 1.f, pick_zero = 0.f, w = 1.f;
    const float* use;
    if (R<u32>(mgr + 0x108) != 0) {
        W<u32>(mgr + 0xf0, 0x47d2f000);
        use = &pick_one;
    } else {
        W<float>(mgr + 0xf0, was + FrameTime());
        w = one;
        if (blending) {
            const float twice = f + f;
            if (twice >= one) {
                w = ((twice + Gf(0x024ef984)) * (twice + Gf(0x024ef988)) + Gf(0x024ef984)) * Gf(0x024ef98c);
            } else {
                w = twice * f;
            }
        }
        const float* below = !(w >= one) ? &w : &pick_one;
        use = w >= 0.f ? below : &pick_zero;
    }
    CallA(0x018e76d0, mgr, R<u64>(R<u64>(mgr + 0xd0) + 0x38), R<u64>(mgr + 0xf8), reinterpret_cast<u64>(use));
    return 1ull << 63;
}

namespace {
std::atomic<u64> gd_ns{0}, gd_runs{0}, gd_guides{0}, gd_removed{0}, gd_switches{0}, gd_panels{0}, gd_icons{0};

/// A guide's C++ pointer-to-member callback (function + `fn`, this-adjustment + `adj`, object base + 0x18): a virtual one (odd value) is
/// looked up in the object's vtable. Returns the low byte (a bool).
u32 GuidePmf(u64 g, u32 fn, u32 adj) {
    u64 f = R<u64>(g + fn);
    const u64 self = g + 0x18 + R<u64>(g + adj);
    if ((f & 1) != 0) {
        f = R<u64>(R<u64>(self) + f - 1);
    }
    return static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(f)(self)) & 0xff;
}
/// The fade toward the guide's count-based alpha (+ 0xc8 shown of + 0xcc; + 0x17 forces full): fade A fields + 0x90 .. + 0xa4 set;
/// whether the alpha changes.
bool GuideFadeSetup(u64 g) {
    const float cur = static_cast<float>(R<u8>(g + 0xef));
    float target = Gf(0x024efa00);
    if (R<u8>(g + 0x17) == 0) {
        const s32 shown = R<s32>(g + 0xc8), total = R<s32>(g + 0xcc);
        if (shown <= 0) {
            target = 0.f;
        } else if (total >= 2) {
            const float v = static_cast<float>(shown - 1) / static_cast<float>(total - 1) * Gf(0x024efa04) + Gf(0x024efa08);
            target = static_cast<float>(static_cast<u8>(static_cast<s32>(v)));
        }
    }
    const float d = target - cur;
    const bool changed = Differs(d, 0.f);
    W<u8>(g + 0x90, changed ? 1 : 0);
    W<float>(g + 0x94, changed ? 0.f : Gf(0x024ef9f0));
    W<float>(g + 0x98, R<float>(Global(0x02538938) + 4ull * (changed ? 1 : 0)));
    W<float>(g + 0x9c, changed ? d : 0.f);
    W<float>(g + 0xa0, cur);
    W<float>(g + 0xa4, target);
    return changed;
}
void GuideFade(u64 g, u32 mode, float speed) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(0x01bc3000))(g, mode, speed);
}
void GuideShow(u64 mgr, u64 g, u32 mode, float speed) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float)>(Global(0x01bba020))(mgr + 0x98, g, mode, speed);
}
/// The guide removed from an engine pointer list (data + 0, count + 8) by index, with a reference held around it as the engine does.
void GuideUnlist(u64 list, u64 g) {
    AddRef(g);
    for (u32 k = 0; k < R<u32>(list + 8); ++k) {
        const u64 at = R<u64>(list) + 8ull * k;
        if (R<u64>(at) != g) {
            continue;
        }
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
        std::memmove(reinterpret_cast<void*>(at), reinterpret_cast<const void*>(at + 8), (R<u32>(list + 8) - k) * 8u - 8u);
        W<u32>(list + 8, R<u32>(list + 8) - 1);
        break;
    }
    Release(g);
}
void GuideLua(u64 text, u32 value) {
    struct alignas(8) {
        u32 type, pad, value, pad2;
    } arg{3, 0, value, 0};
    CallA(0x01ad4610, Global(text), u64{1}, reinterpret_cast<u64>(&arg), u64{0});
}
void Sprite(u32 color, float x, float y, float w, float h, float u0, float v0, float u1, float v1) {
    const u64 app = R<u64>(Global(App));
    const u64 ctx = R<u64>(app + 0x78 + 8ull * R<u32>(app + 0x90));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float, float, float, float, float, float, float, float)>(Global(0x01d30100))(
        ctx, color, x, y, w, h, u0, v0, u1, v1);
}
void SpriteTexture(u64 texture) {
    const u64 app = R<u64>(Global(App));
    const u64 ctx = R<u64>(app + 0x78 + 8ull * R<u32>(app + 0x90));
    u32 zero4 = 0;
    alignas(16) u8 a[16]{}, b[16]{};
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, float)>(Global(0x01d2fd30))(
        ctx, reinterpret_cast<u64>(&zero4), texture, texture, reinterpret_cast<u64>(a), reinterpret_cast<u64>(b), 0.f);
}
} // namespace

u64 GuideBody(u64 mgr);
u64 PS4_SYSV_ABI GuideSystemTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("guide")) {
        return 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const u64 r = GuideBody(mgr);
    gd_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    return r;
}
u64 GuideBody(u64 mgr) {
    if (R<u32>(R<u64>(R<u64>(Global(0x06832568)) + 0x100) + 0x2c) == 0 || R<u8>(mgr + 0xa0) == 0) {
        return 1ull << 63;
    }
    gd_runs.fetch_add(1, std::memory_order_relaxed);
    W<u32>(mgr + 0x1b0, 0);
    const float one = Gf(0x024ef9f0), dt = R<float>(R<u64>(Global(App)) + 0x194);
    bool active = false;
    // 1. every guide (+ 0x118, from the back): fades, state machine, finished ones leave
    for (s64 idx = R<s32>(mgr + 0x120); idx >= 1; --idx) {
        const u64 g = R<u64>(R<u64>(mgr + 0x118) + 8ull * static_cast<u64>(idx - 1));
        gd_guides.fetch_add(1, std::memory_order_relaxed);
        const u32 state = R<u32>(g + 0x10);
        bool post = true;
        const auto apply = [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(0x01bc2cd0))(g + 0x248, dt); };
        if (state == 4) {
            if (GuidePmf(g, 0x18, 0x20) == 0) {
                GuideFade(g, 0, Gf(0x024ef9fc));
            } else if (R<u8>(g + 0x16) == 0) {
                apply();
            } else if (R<u32>(g + 0x10) != 4) {
                W<u8>(g + 0x16, 1);
            } else {
                W<u8>(g + 0x16, 0);
                if (GuideFadeSetup(g)) {
                    W<u32>(g + 0x10, 5);
                    post = false;
                }
            }
        } else {
            bool fade_a = R<u8>(g + 0x90) != 0;
            if (fade_a) {
                const float t = R<float>(g + 0x94) + dt;
                W<float>(g + 0x94, t);
                const float dur = R<float>(g + 0x98);
                float v;
                if (t >= dur) {
                    W<u8>(g + 0x90, 0);
                    fade_a = false;
                    v = R<float>(g + 0xa4);
                } else {
                    v = t * R<float>(g + 0x9c) / dur + R<float>(g + 0xa0);
                }
                const u8 alpha = static_cast<u8>(static_cast<s32>(v));
                for (const u32 at : {0xefu, 0x13fu, 0x1dfu, 0x237u, 0x287u, 0x18fu}) {
                    W<u8>(g + at, alpha);
                }
            }
            bool fade_b = R<u8>(g + 0xa8) != 0;
            if (fade_b) {
                const float t = R<float>(g + 0xac) + dt;
                W<float>(g + 0xac, t);
                const float q = t / R<float>(g + 0xb0);
                const float r = one < q ? one : q;
                const float s = (r * r) * (r * Gf(0x024ef9f4) + Gf(0x024ef9f8));
                float x, y;
                if (s >= one) {
                    W<u8>(g + 0xa8, 0);
                    fade_b = false;
                    x = R<float>(g + 0xbc);
                    y = R<float>(g + 0xc0);
                } else {
                    const float u = one - s;
                    x = s * R<float>(g + 0xbc) + u * R<float>(g + 0xb4);
                    y = s * R<float>(g + 0xc0) + u * R<float>(g + 0xb8);
                }
                const auto at = [&](u32 o, float v) { W<float>(g + o, v); };
                at(0xf4, x), at(0xf8, y), at(0x110, x), at(0x114, y);
                at(0x120, x + R<float>(g + 0x118)), at(0x124, y + R<float>(g + 0x11c));
                at(0x160, x), at(0x164, y);
                at(0x170, x + R<float>(g + 0x168)), at(0x174, y + R<float>(g + 0x16c));
                at(0x208, x), at(0x20c, y);
                const float x3 = x + R<float>(g + 0x210), y3 = y + R<float>(g + 0x214);
                at(0x218, x3), at(0x21c, y3);
                at(0x1b0, x), at(0x1b4, y);
                at(0x1c0, x + R<float>(g + 0x1b8)), at(0x1c4, y + R<float>(g + 0x1bc));
                at(0x258, x3), at(0x25c, y3);
                at(0x268, x3 + R<float>(g + 0x260)), at(0x26c, y3 + R<float>(g + 0x264));
            }
            switch (state) {
            case 2:
            case 3:
                if (fade_b) {
                    if (!fade_a) {
                        apply();
                    }
                } else if (!fade_a) {
                    W<u32>(g + 0x10, 4);
                    apply();
                }
                break;
            case 5:
                if (!fade_a) {
                    W<u32>(g + 0x10, 4);
                    apply();
                }
                break;
            case 6:
                if (!fade_b) {
                    W<u32>(g + 0x10, 4);
                }
                if (!fade_a) {
                    apply();
                }
                break;
            case 7:
                if (!fade_a) {
                    W<u32>(g + 0x10, 1);
                    apply();
                }
                break;
            default:
                if (!fade_a) {
                    apply();
                }
                break;
            }
        }
        if (!post) {
            active = true;
            continue;
        }
        const u32 now = R<u32>(g + 0x10);
        if (static_cast<s32>(now) >= 2) {
            if (now != 4 && now != 7) {
                active = true;
            }
            continue;
        }
        // finished (state 0 / 1)
        gd_removed.fetch_add(1, std::memory_order_relaxed);
        if (R<u8>(g + 0xd1) != 0) {
            bool in_b = false;
            for (u32 k = 0; k < R<u32>(mgr + 0x108); ++k) {
                if (R<u64>(R<u64>(mgr + 0x100) + 8ull * k) == g) {
                    in_b = true;
                    break;
                }
            }
            GuideUnlist(in_b ? mgr + 0x100 : mgr + 0xe8, g);
            W<u8>(g + 0xd1, 0);
            if (R<u8>(g + 0x14) != 0) {
                W<u8>(g + 0x14, 0);
                W<u32>(g + 0x88, 0);
                if (R<u64>(g + 0x48) != 0) {
                    GuidePmf(g, 0x48, 0x50);
                }
                if (R<u8>(g + 0x83) != 0) {
                    GuideLua(0x0258bf78, R<u32>(g + 0x8c)); // GuideSystem.CallExit
                }
            }
        }
        if (R<u64>(mgr + 0xb0) == g) {
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + 0xb0)).exchange(0));
        }
        if (R<u8>(g + 0x15) != 0) {
            W<u8>(g + 0x15, 0);
            W<u32>(g + 0x88, 0);
            if (R<u8>(g + 0x85) != 0) {
                GuideLua(0x0258bf5e, R<u32>(g + 0x8c)); // GuideSystem.CallOutOfView
            }
        }
        GuideUnlist(mgr + 0x118, g);
        W<u8>(mgr + 0xa1, 1);
    }
    const u64 player = mgr + 0x98;
    const auto refresh = [&] {
        if (R<u8>(mgr + 0xa1) != 0) {
            CallA(0x01bbbcf0, player);
        }
    };
    bool countdown = true;
    if (0.f >= R<float>(R<u64>(Global(App)) + 0x198)) {
        refresh();
        countdown = false;
    } else if (!active) {
        if (R<u32>(mgr + 0x150) == 0) {
            // 2. which guide shows: a higher-priority (+ 0xc) ready one replaces the current one (+ 0xb0)
            W<u8>(mgr + 0x188, 1);
            u64 shown = 0;
            const auto take = [&](u64 e) {
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + 0xb0)).exchange(e);
                if (e != old) {
                    AddRef(e);
                    Release(old);
                }
                gd_switches.fetch_add(1, std::memory_order_relaxed);
            };
            if (const u64 cur = R<u64>(mgr + 0xb0); cur != 0) {
                const u32 prio = R<u32>(cur + 0xc);
                for (u32 k = 0, n = R<u32>(mgr + 0xf0); k < n; ++k) {
                    const u64 e = R<u64>(R<u64>(mgr + 0xe8) + 8ull * k);
                    if (R<u32>(e + 0xc) <= prio) {
                        break;
                    }
                    if (GuidePmf(e, 0x18, 0x20) == 0) {
                        continue;
                    }
                    const u64 c = R<u64>(mgr + 0xb0);
                    if (R<u32>(e + 0xe4) == R<u32>(c + 0xe4)) {
                        GuideFade(c, 0, Gf(0x024efa0c));
                        GuideShow(mgr, e, 1, Gf(0x024efa10));
                    } else {
                        GuideFade(c, 0, Gf(0x024ef9fc));
                        GuideShow(mgr, e, 0, Gf(0x024ef9fc));
                    }
                    take(e);
                    break;
                }
                shown = R<u64>(mgr + 0xb0);
            } else {
                for (u32 k = 0, n = R<u32>(mgr + 0xf0); k < n; ++k) {
                    const u64 e = R<u64>(R<u64>(mgr + 0xe8) + 8ull * k);
                    if (GuidePmf(e, 0x18, 0x20) == 0) {
                        continue;
                    }
                    GuideShow(mgr, e, 0, Gf(0x024ef9fc));
                    take(e);
                    shown = e;
                    break;
                }
            }
            if (shown != 0 && R<u8>(shown + 0xd2) != 0) {
                if (R<u32>(mgr + 0x120) >= 2) {
                    for (u32 k = 0; k < R<u32>(mgr + 0x120); ++k) {
                        const u64 g = R<u64>(R<u64>(mgr + 0x118) + 8ull * k);
                        if (g != R<u64>(mgr + 0xb0)) {
                            GuideFade(g, 0, Gf(0x024ef9fc));
                        }
                    }
                }
            } else {
                // 3. side guides (+ 0x100): a ready one shows unless a visible sibling of its group (+ 0xe4) outranks it
                for (u32 k = 0, n = R<u32>(mgr + 0x108); k < n; ++k) {
                    const u64 e = R<u64>(R<u64>(mgr + 0x100) + 8ull * k);
                    if (R<u8>(e + 0x15) != 0 || GuidePmf(e, 0x18, 0x20) == 0 || R<u8>(e + 0x14) == 0) {
                        continue;
                    }
                    const u64 group = R<u64>(mgr + 0xd0) + 0x18ull * static_cast<u64>(static_cast<s64>(R<s32>(e + 0xe4) - 1));
                    u64 sel = 0;
                    s32 visible = 0;
                    for (s32 j = R<s32>(group + 8) - 1; j >= 0; --j) {
                        const u64 s = R<u64>(R<u64>(group) + 8ull * static_cast<u32>(j));
                        if (R<u8>(s + 0x15) == 0) {
                            continue;
                        }
                        if (sel == 0 && (R<u32>(s + 0x10) == 7 || R<u32>(e + 0xc) > R<u32>(s + 0xc))) {
                            sel = s;
                        }
                        ++visible;
                    }
                    if (visible > 0 && sel != 0) {
                        GuideFade(sel, 0, Gf(0x024efa0c));
                        GuideShow(mgr, e, 1, Gf(0x024efa10));
                    } else if (visible == 0) {
                        GuideShow(mgr, e, 0, Gf(0x024ef9fc));
                    }
                }
            }
            W<u8>(mgr + 0x188, 0);
            if (const u32 n = R<u32>(mgr + 0x198); n != 0) {
                for (u32 k = 0; k < n; ++k) {
                    const u64 q = R<u64>(mgr + 0x190) + 0x10ull * k;
                    CallA(0x01bba340, player, R<u64>(q), u64{R<u8>(q + 8)});
                }
                W<u32>(mgr + 0x198, 0);
            }
        }
        refresh();
    }
    if (R<u32>(mgr + 0x120) == 0) {
        return 1ull << 63;
    }
    // 4. shown counts run down; at zero the guide's next round starts (+ 0xd8 of + 0xdc)
    if (countdown) {
        for (u32 k = 0; k < R<u32>(mgr + 0x120); ++k) {
            const u64 g = R<u64>(R<u64>(mgr + 0x118) + 8ull * k);
            if (R<u8>(g + 0x90) != 0 || R<u8>(g + 0xa8) != 0 || R<u8>(g + 0x86) == 0 || GuidePmf(g, 0x28, 0x30) == 0) {
                continue;
            }
            s32 left = R<s32>(g + 0xc8) - 1;
            left = left < 0 ? 0 : left;
            W<s32>(g + 0xc8, left);
            if (left > 0) {
                if (R<u32>(g + 0x10) == 4) {
                    W<u8>(g + 0x16, 0);
                    if (GuideFadeSetup(g)) {
                        W<u32>(g + 0x10, 5);
                    }
                } else {
                    W<u8>(g + 0x16, 1);
                }
            } else {
                s32 round = 1;
                if (R<u32>(g + 0xdc) != 0) {
                    const s32 cur = R<s32>(g + 0xd8), last = R<s32>(g + 0xdc);
                    round = cur >= last ? last : cur + 1;
                }
                W<s32>(g + 0xd8, round);
                GuideFade(g, 1, Gf(0x024ef9fc));
            }
        }
    }
    // 5. the panels: a 9-slice frame around each guide, its parts, the button icons
    const u32 count = R<u32>(mgr + 0x120);
    if (count == 0) {
        return 1ull << 63;
    }
    const u64 screen = R<u64>(R<u64>(R<u64>(Global(App)) + 0xe8) + 0x40);
    const float sw = static_cast<float>(static_cast<s64>(static_cast<u32>(screen)));
    const float sh = static_cast<float>(static_cast<s64>(screen >> 32));
    const float sx = sw * Gf(0x024efa14), sy = sh * Gf(0x024efa18);
    const float cw = sw * Gf(0x024efa20), ch = sh * Gf(0x024efa24);
    alignas(8) float scale[2] = {sx, sy};
    const float a28 = Gf(0x024efa28), a30 = Gf(0x024efa30), a34 = Gf(0x024efa34), a2c = Gf(0x024efa2c), a1c = Gf(0x024efa1c);
    for (u32 i = 0; i != count; ++i) {
        const u64 g = R<u64>(R<u64>(mgr + 0x118) + 8ull * i);
        gd_panels.fetch_add(1, std::memory_order_relaxed);
        SpriteTexture(R<u64>(g + 0x1e8));
        const u32 color = R<u32>(g + 0x1dc);
        const float x0 = R<float>(g + 0x1c0), y0 = R<float>(g + 0x1c4);
        const float ew = a1c + R<float>(g + 0x1f0), eh = a1c + R<float>(g + 0x1f4);
        const float w = 0.f > ew ? 0.f : ew, h = 0.f > eh ? 0.f : eh;
        const float X0 = sx * x0, WS = sx * w, HS = sy * h, Y0 = sy * y0;
        const float x1 = a2c + x0, X1 = x1 * sx, X2 = (x1 + w) * sx;
        const float y1 = a2c + y0, Y1 = y1 * sy, Y2 = (y1 + h) * sy;
        Sprite(color, X0, Y0, cw, ch, 0.f, 0.f, a28, a28);
        Sprite(color, X1, Y0, WS, ch, a28, 0.f, a30, a28);
        Sprite(color, X2, Y0, cw, ch, a30, 0.f, a34, a28);
        Sprite(color, X0, Y1, cw, HS, 0.f, a28, a28, a30);
        Sprite(color, X1, Y1, WS, HS, a28, a28, a30, a30);
        Sprite(color, X2, Y1, cw, HS, a30, a28, a34, a30);
        Sprite(color, X0, Y2, cw, ch, 0.f, a30, a28, a34);
        Sprite(color, X1, Y2, WS, ch, a28, a30, a30, a34);
        Sprite(color, X2, Y2, cw, ch, a30, a30, a34, a34);
        if (R<u32>(g + 0x138) != 0) {
            CallA(0x01bc2a40, g + 0x100, reinterpret_cast<u64>(scale));
        }
        CallA(0x01bc2a40, g + 0x1f8, reinterpret_cast<u64>(scale));
        if (R<u8>(g + 0x298) != 0) {
            SpriteTexture(R<u64>(g + 0x290));
            const u8 alpha = R<u8>(g + 0x287);
            W<u8>(g + 0x2fb, alpha);
            W<u8>(g + 0x303, alpha);
            W<u8>(g + 0x30b, alpha);
            for (u32 k = 0, n = R<u32>(g + 0x2e8); k < n; ++k) {
                const u64 e = R<u64>(R<u64>(g + 0x2e0) + 8ull * k);
                u64 tint;
                if (R<u8>(e + 0x29) != 0) {
                    tint = R<u8>(e + 0x2a) != 0 ? g + 0x300 : g + 0x2f8;
                } else {
                    tint = R<u8>(e + 0x28) != 0 ? g + 0x308 : g + 0x2f8;
                }
                Sprite(R<u32>(tint), (R<float>(e + 0x10) + R<float>(g + 0x268)) * sx, (R<float>(e + 0x14) + R<float>(g + 0x26c)) * sy,
                       Gf(0x024efa38) * sw, Gf(0x024efa3c) * sh, R<float>(e + 0x18), R<float>(e + 0x1c), R<float>(e + 0x20),
                       R<float>(e + 0x24));
                gd_icons.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (R<u64>(g + 0x198) != 0) {
            CallA(0x01bc2a40, g + 0x150, reinterpret_cast<u64>(scale));
        }
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> fur_ns{0}, fur_runs{0}, fur_parts{0}, fur_setups{0}, fur_records{0};

u32 InternCreate(u64 text, u32 length) {
    const u64 hash = CallA(0x01e45080, text);
    return static_cast<u32>(CallA(0x01e45240, text, hash & 0xffffffffu, u64{length}, u64{1}));
}
/// Whether `owner` is `p` or above it on the parent chain (+ 0x38), stopping at an object named "_world".
bool FurUnder(u64 p, u64 owner) {
    if (p == owner) {
        return true;
    }
    for (;;) {
        const u32 world = InternFixed(Global(0x025920d6), 6); // "_world"
        NameUnref(world);
        if (R<u32>(p + 0xc) == world) {
            return false;
        }
        p = R<u64>(p + 0x38);
        if (p == owner) {
            return true;
        }
    }
}
/// A counted-pointer array resized to exactly `n` bytes of slots (the engine's shrink / grow to a fixed capacity, align 8).
void FurRealloc(u64 a, u32 bytes) {
    const u64 old = R<u64>(a);
    u64 fresh;
    if (old != 0) {
        const u32 header = R<u32>(old - 0x10);
        const u64 owner = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, 0x28))(owner, old, bytes, 8, 1);
    } else {
        const u64 owner = AllocatorAt(R<u32>(a + 0x10));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, 0x20))(owner, bytes, 8, 1);
    }
    W<u64>(a, fresh);
}
/// First frame of a fur control: its six fur slots (+ 0x60: FurWing00..02, FurTail00..02) from the "FurType" list items owned by the body.
void FurSlots(u64 f, u64 body) {
    const u64 types = R<u64>(R<u64>(Global(0x06832568)) + 0x48);
    const u32 type = InternFixed(Global(0x02598a18), 7); // "FurType"
    u64 list = 0;
    for (u64 n = R<u64>(types + 0x28 + 8ull * (type & 0xff)); n != 0; n = R<u64>(n + 0x10)) {
        if (R<u32>(n) == type && R<u32>(n + 4) == type) {
            list = R<u64>(n + 8);
            break;
        }
    }
    NameUnref(type);
    if (list == 0) {
        return;
    }
    fur_setups.fetch_add(1, std::memory_order_relaxed);
    const u64 a = f + 0x60;
    const u64 cc = R<u64>(a + 8);
    const u32 old = static_cast<u32>(cc), count = old + 6;
    W<u32>(a + 8, count);
    if (count > static_cast<u32>(cc >> 32)) {
        W<u32>(a + 0xc, count);
        FurRealloc(a, count * 8);
    }
    for (u32 k = 0; k < 6; ++k) {
        W<u64>(R<u64>(a) + 8ull * (old + k), 0);
    }
    static constexpr u64 kNames[6] = {0x0255125c, 0x02551266, 0x02551270, 0x0255127a, 0x02551284, 0x0255128e};
    for (u32 i = 0; i < R<u32>(list + 8); ++i) {
        const u64 it = R<u64>(R<u64>(list) + 8ull * i);
        if (R<u32>(it + 0x30) == 0 || !FurUnder(R<u64>(it + 0x28), body)) {
            continue;
        }
        for (u32 k = 0; k < 6; ++k) {
            const u32 id = InternFixed(Global(kNames[k]), 9);
            const u32 name = R<u32>(R<u64>(R<u64>(list) + 8ull * i) + 0x58);
            NameUnref(id);
            if (name == id) {
                SwapRef(R<u64>(a) + 8ull * k, R<u64>(R<u64>(R<u64>(list) + 8ull * i) + 0x28));
            }
        }
    }
    u64 q = R<u64>(a + 8);
    for (u32 j = 0; j < static_cast<u32>(q); ++j) {
        if (R<u64>(R<u64>(a) + 8ull * j) != 0) {
            return;
        }
    }
    for (u32 j = 0; j < static_cast<u32>(q);) {
        const u64 at = R<u64>(a) + 8ull * j;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
        q = R<u64>(a + 8);
        ++j;
    }
    W<u32>(a + 8, 0);
    if (static_cast<u32>(q >> 32) != 0) {
        W<u32>(a + 0xc, 0);
        FurRealloc(a, 0);
    }
}
/// The fur parameter objects (+ 0x178, one per fur part in + 0x38): bounds reset, a free "<base>_param_NN" name found and its object
/// made (class [06844268]), the part's two textures referenced, and the base name's hash.
void FurParams(u64 f) {
    CallA(0x015b0d40, f + 0x38, R<u64>(f + 0x28));
    const u32 n = R<u32>(f + 0x40);
    if (n == 0) {
        return;
    }
    const u64 a = f + 0x178;
    u64 q = R<u64>(a + 8);
    for (u32 j = 0; j < static_cast<u32>(q);) {
        const u64 at = R<u64>(a) + 8ull * j;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
        q = R<u64>(a + 8);
        ++j;
    }
    W<u32>(a + 8, 0);
    if (static_cast<u32>(q >> 32) != n) {
        W<u32>(a + 0xc, n);
        FurRealloc(a, n * 8);
    }
    W<u32>(a + 8, n);
    for (u32 j = 0; j < R<u32>(a + 8); ++j) {
        W<u64>(R<u64>(a) + 8ull * j, 0);
    }
    for (u32 i = 0; i < R<u32>(f + 0x40); ++i) {
        const u64 c = R<u64>(R<u64>(f + 0x38) + 8ull * i);
        for (const auto& [at, v] : {std::pair{0xc0u, 0xc1f00000u}, {0xc4u, 0xc1f00000u}, {0xc8u, 0xc1f00000u}, {0xccu, 0x3f800000u},
                                    {0xd0u, 0x41f00000u}, {0xd4u, 0x41f00000u}, {0xd8u, 0x41f00000u}, {0xdcu, 0x3f800000u}}) {
            W<u32>(c + at, v);
        }
        const u64 m = R<u64>(c + 0xa0);
        if (m == 0) {
            continue;
        }
        const char* full = NameTextOf(R<u32>(R<u64>(c + 0x28) + 0x210));
        const char* base = full;
        if (full != nullptr && std::strchr(full, '/') != nullptr) {
            const char* at = full;
            for (;;) {
                const char* next = std::strchr(at + 1, '/');
                base = at + 1;
                if (next == nullptr) {
                    break;
                }
                at = next;
            }
        }
        char text[0x200];
        for (u32 k = 0;; ++k) {
            reinterpret_cast<int(PS4_SYSV_ABI*)(char*, const char*, ...)>(Global(0x024bdb58))(
                text, reinterpret_cast<const char*>(Global(0x025512ab)), base, reinterpret_cast<const char*>(Global(0x025512b5)), k);
            u32 id = 0;
            if (text[0] != 0) {
                id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
            }
            const u64 live = NamedLive(id);
            NameUnref(id);
            if (live == 0) {
                break;
            }
        }
        u32 id = 0;
        if (text[0] != 0) {
            id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
        }
        u32 key = id;
        const u64 param = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(0x06844268)), reinterpret_cast<u64>(&key), u64{0});
        SwapRef(R<u64>(f + 0x178) + 8ull * i, param);
        NameUnref(id);
        SwapRef(R<u64>(R<u64>(f + 0x178) + 8ull * i) + 0x28, R<u64>(m + 0x120));
        SwapRef(R<u64>(R<u64>(f + 0x178) + 8ull * i) + 0x30, R<u64>(m + 0x128));
        u32 h[3] = {0xdeadbeefu, 0xdeadbeefu, 0xdeadbeefu};
        CallA(0x01d32850, reinterpret_cast<u64>(h), reinterpret_cast<u64>(base), u64{static_cast<u32>(std::strlen(base))});
        u32 aa = h[0], b = h[1], cc = h[2];
        const auto rol = [](u32 x, u32 r) { return (x << r) | (x >> (32 - r)); };
        cc ^= b;
        cc -= rol(b, 14);
        aa ^= cc;
        aa -= rol(cc, 11);
        b ^= aa;
        b -= rol(aa, 25);
        cc ^= b;
        cc -= rol(b, 16);
        aa ^= cc;
        aa -= rol(cc, 4);
        b ^= aa;
        b -= rol(aa, 14);
        cc ^= b;
        cc -= rol(b, 24);
        W<u32>(R<u64>(R<u64>(f + 0x178) + 8ull * i) + 0x38, cc);
    }
}
/// The fur buffers in the effect world (+ 0x108 of [06832568]): kind 0 or 1 records (one per fur part, 0x01e64c90 writes its words) and,
/// for kind 1, a kind 2 record of the skin bits (+ 0x1a8 skin set: per "_skin_#" entry its name hash 0x019a1020, count and bits).
u64 FurRecords(u64 f, u32 kind, u32 fill, u64 buffer, bool skin) {
    const u32 parts = R<u32>(f + 0x40);
    W<u32>(buffer, parts + (skin ? 1 : 0));
    u64 cur = buffer + 4 + 12ull * (parts + (skin ? 1 : 0));
    const auto record = [&](u32 i) -> u64 {
        return static_cast<s32>(i) >= 0 && R<s32>(buffer) > static_cast<s32>(i) ? buffer + 4 + 12ull * i : 0;
    };
    u32 i = 0;
    for (; i < R<u32>(f + 0x40); ++i) {
        const u32 words = static_cast<u32>(CallA(0x01e64c90, R<u64>(R<u64>(R<u64>(f + 0x38) + 8ull * i) + 0xa0), cur, u64{fill}));
        const u64 r = record(i);
        W<u32>(r, kind);
        W<u32>(r + 4, words * 4);
        W<u32>(r + 8, static_cast<u32>(cur) - static_cast<u32>(buffer));
        cur += 4ull * words;
        fur_records.fetch_add(1, std::memory_order_relaxed);
    }
    if (skin) {
        if (const u64 s = R<u64>(f + 0x1a8); s != 0) {
            CallA(0x0199dbd0, s + 0x1a0);
            u32 total = R<u32>(s + 0x1a8);
            for (u32 k = 0, n = R<u32>(s + 0x1a8); k < n; ++k) {
                total += R<u32>(R<u64>(s + 0x1a0) + 0x20ull * k + 0x18) << 16;
            }
            SpinUnlock(s + 0x1b4);
            W<u32>(cur, total);
            CallA(0x0199dbd0, s + 0x1a0);
            u32 w = 1;
            for (u32 k = 0, n = R<u32>(s + 0x1a8); k < n; ++k) {
                const u64 e = R<u64>(s + 0x1a0) + 0x20ull * k;
                if (R<u64>(e + 0x10) == 0) {
                    continue;
                }
                W<u32>(cur + 4ull * w, static_cast<u32>(CallA(0x019a1020, reinterpret_cast<u64>(NameTextOf(R<u32>(R<u64>(e) + 0xc))))));
                W<u32>(cur + 4ull * (w + 1), R<u32>(e + 0x18));
                u32 j = 0;
                for (; j < R<u32>(e + 0x18); ++j) {
                    W<u32>(cur + 4ull * (w + 2 + j), R<u32>(R<u64>(e + 0x10) + 4ull * j));
                }
                w += j + 2;
            }
            SpinUnlock(s + 0x1b4);
            const u64 r = record(i);
            W<u32>(r, 2);
            W<u32>(r + 4, w * 4);
            W<u32>(r + 8, static_cast<u32>(cur) - static_cast<u32>(buffer));
            cur += 4ull * w;
        }
    }
    return cur;
}
float FurPow(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(0x024bf558))(x, Gf(0x024ee1e4));
}
/// A colour from three bytes and a strength, linearised (x^(1/2.2)... as the engine's powf) into a material vector.
void FurColor(u64 dst, u64 f, u32 bytes, u32 strength) {
    const float k = Gf(0x024ee1e0) * R<float>(f + strength);
    const float c2 = k * static_cast<float>(R<u8>(f + bytes + 2));
    const float c1 = static_cast<float>(R<u8>(f + bytes + 1)) * k;
    const float c0 = static_cast<float>(R<u8>(f + bytes)) * k;
    const float p2 = FurPow(c2);
    const float p1 = FurPow(c1);
    const float p0 = FurPow(c0);
    W<float>(dst, p2);
    W<float>(dst + 4, p1);
    W<float>(dst + 8, p0);
    W<u32>(dst + 0xc, 0);
}
} // namespace

u64 FurBody();
u64 PS4_SYSV_ABI FurControlTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("fur")) {
        return 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const u64 r = FurBody();
    fur_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    return r;
}
u64 FurBody() {
    fur_runs.fetch_add(1, std::memory_order_relaxed);
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } furs{0, 0, 0, ThreadAllocatorIndex(), 0};
    CallA(0x01d897c0, R<u64>(Global(0x06844270)), reinterpret_cast<u64>(&furs));
    const s32 n = static_cast<s32>(furs.count);
    for (s32 fi = 0; fi < n; ++fi) {
        const u64 f = R<u64>(furs.data + 8ull * fi);
        const u64 body = R<u64>(f + 0x28);
        if (body == 0 || (R<u8>(body + 0x24) & 1) == 0) {
            continue;
        }
        fur_parts.fetch_add(1, std::memory_order_relaxed);
        const u32 saved = R<u32>(f + 0x54);
        W<u32>(f + 0x54, 0);
        // 1. whose fur (Trico "Condor" or the bird "Arico"), once
        if ((R<u32>(f + 0x50) & 0x38) == 0) {
            W<u32>(f + 0x50, R<u32>(f + 0x50) | 0x20);
            const u32 condor = InternCreate(Global(0x025a5c7b), 6);
            const u64 c = NamedOfClass(condor, 0x069a1f80);
            NameUnref(condor);
            if (c != 0 && FurUnder(body, c)) {
                W<u32>(f + 0x50, (R<u32>(f + 0x50) & 0xffff3fd7u) | 0xc008);
            }
            const u32 arico = InternCreate(Global(0x025866b7), 5);
            const u64 b = NamedOfClass(arico, 0x069a1f80);
            NameUnref(arico);
            if (b != 0 && FurUnder(body, b)) {
                W<u32>(f + 0x50, (R<u32>(f + 0x50) & ~0x30u) | 0x10);
            }
        }
        // 2. the six fur slots and which of them show (+ 0x58 picks a mask)
        if (R<u32>(f + 0x68) == 0) {
            FurSlots(f, body);
        }
        if (R<u32>(f + 0x68) != 0) {
            const s32 pick = R<s32>(f + 0x58);
            W<s32>(f + 0x5c, pick);
            const u64 mask = static_cast<u64>(static_cast<s64>(pick)) <= 5 ? R<u64>(Global(0x025af440) + 8ull * static_cast<u32>(pick)) : 0;
            for (u32 j = 0; j < 6; ++j) {
                if (const u64 s = R<u64>(R<u64>(f + 0x60) + 8ull * j); s != 0) {
                    W<u32>(s + 0x24, ((mask >> j) & 1) != 0 ? R<u32>(s + 0x24) & ~0x200u : R<u32>(s + 0x24) | 0x200);
                }
            }
        }
        // 3. owner parts: wind (+ 0x1b0), the shape component and its two weights, the skin set
        if (R<u64>(f + 0x1b0) == 0) {
            WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
            CallA(0x015b05f0, body, f + 0x1b0);
            WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
        }
        if (const u64 x = R<u64>(f + 0x1b0); x != 0) {
            W<u32>(x + 0x1a8, R<u32>(f + 0x154));
        }
        if (const u64 g = R<u64>(f + 0x190); g != 0) {
            if ((R<u8>(f + 0x50) & 4) == 0) {
                for (u32 k = 0; k < R<u32>(g + 0x5a0); ++k) {
                    W<float>(f + 0x78 + 4ull * k, R<float>(R<u64>(f + 0xd0) + 4ull * k) * R<float>(R<u64>(g + 0x598) + 4ull * k));
                }
                W<u64>(f + 0x120, R<u64>(g + 0x5b0));
            }
        } else {
            u32 next = 0;
            u64 c = NextComponent(body, 0x068445e8, next);
            if (c == 0) {
                if (const u64 p = R<u64>(body + 0x38); p != 0) {
                    next = 0;
                    c = NextComponent(p, 0x068445e8, next);
                }
            }
            SwapRef(f + 0x190, c);
            if (R<u64>(f + 0x198) == 0) {
                const u64 parent = R<u64>(body + 0x38);
                WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
                CallA(0x015b0900, parent, Global(0x015b07d0), f + 0x198);
                WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
            }
            if (R<u64>(f + 0x1a0) == 0) {
                const u64 parent = R<u64>(body + 0x38);
                WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
                CallA(0x015b0900, parent, Global(0x015b0a20), f + 0x1a0);
                WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
            }
            if (R<u64>(f + 0x198) != 0 && R<u64>(f + 0x1a0) != 0) {
                W<u32>(f + 0x120, R<u32>(R<u64>(f + 0x198) + 0x100));
                W<u32>(f + 0x124, R<u32>(R<u64>(f + 0x1a0) + 0x100));
            }
        }
        if (R<u32>(f + 0x180) != 0) {
            const bool alt = R<u32>(f + 0x15c) == 0xe664a436u;
            const u64 s1 = Global(alt ? 0x025af494 : 0x025af47c), s2 = Global(alt ? 0x025af488 : 0x025af470);
            const auto param = [&](u32 j) { return R<u64>(R<u64>(R<u64>(f + 0x178) + 8ull * j) + 0x30); };
            for (u32 k = 0; k < R<u32>(f + 0x180); ++k) {
                W<u32>(param(k) + 0x3c, R<u32>(f + 0x11c));
            }
            for (u32 k = 0; k < 3; ++k) {
                if (const u32 j = R<u32>(s2 + 4 * k); j < R<u32>(f + 0x180)) {
                    W<float>(param(j) + 0x3c, R<float>(f + 0x11c) * R<float>(f + 0x120));
                }
                if (const u32 j = R<u32>(s1 + 4 * k); j < R<u32>(f + 0x180)) {
                    W<float>(param(j) + 0x3c, R<float>(f + 0x11c) * R<float>(f + 0x124));
                }
            }
        }
        if (const u64 q = R<u64>(f + 0x50); (static_cast<u32>(q) & 0x10000) != 0) {
            W<u32>(f + 0x50, static_cast<u32>(q) & 0xfff9ffffu);
            W<u32>(f + 0x54, static_cast<u32>(q >> 32) | 0x10000);
        }
        if ((saved & 0x10000) != 0) {
            u32 flag = 0x40000;
            if (const u64 s = R<u64>(f + 0x1a8); s != 0) {
                CallA(0x0199dbd0, s + 0x1a0);
                float total = 0.f, set = 0.f;
                for (u32 k = 0, cnt = R<u32>(s + 0x1a8); k < cnt; ++k) {
                    const u64 e = R<u64>(s + 0x1a0) + 0x20ull * k;
                    const u64 bits = R<u64>(e + 0x10);
                    if (bits == 0 || std::strstr(NameTextOf(R<u32>(R<u64>(e) + 0xc)), "_skin_#") == nullptr) {
                        continue;
                    }
                    const u32 m = R<u32>(e + 0x18);
                    total = static_cast<float>(static_cast<s64>(m)) + total;
                    for (u32 j = 0; j < m; ++j) {
                        if (R<u32>(bits + 4ull * j) != 0) {
                            set = set + Gf(0x024ee1d8);
                        }
                    }
                }
                SpinUnlock(s + 0x1b4);
                flag = set / total >= Gf(0x024ee1dc) ? 0x20000 : 0x40000;
            }
            W<u32>(f + 0x50, R<u32>(f + 0x50) | flag);
        }
        if (const u64 s = R<u64>(f + 0x1a8); s != 0) {
            W<u64>(s + 0x254, R<u64>(f + 0x14c));
            if ((R<u32>(f + 0x50) & 0x12000) != 0) {
                W<u32>(s + 0x1b8, R<u32>(s + 0x1b8) | 4);
            }
        } else {
            u32 next = 0;
            SwapRef(f + 0x1a8, NextComponent(body, 0x06888b40, next));
        }
        if (R<u32>(f + 0x168) == 0) {
            CallA(0x015b0b50, f + 0x160, R<u64>(f + 0x28));
            if (R<u32>(f + 0x168) >= 2) {
                for (u32 k = 1; k < R<u32>(f + 0x168); ++k) {
                    const u64 s = R<u64>(R<u64>(f + 0x160) + 8ull * k);
                    W<u32>(s + 0x24, R<u32>(s + 0x24) | 0x200);
                }
            }
        }
        if (R<u32>(f + 0x180) == 0) {
            FurParams(f);
        }
        // 4. Trico's fur buffers to the GPU side (timers + 0x1d0 / + 0x1d4 / + 0x1d8)
        if ((R<u8>(f + 0x50) & 8) != 0) {
            const u64 fx = R<u64>(R<u64>(Global(0x06832568)) + 0x108);
            const u64 timers = R<u64>(f + 0x1d0);
            u32 left = 0;
            if (static_cast<u32>(timers) != 0) {
                left = static_cast<u32>(timers) - 1;
                W<u32>(f + 0x1d0, left);
            }
            if (R<u32>(fx + 0x5c) != 0) {
                W<u32>(f + 0x50, R<u32>(f + 0x50) | 0x4000);
                left = 5;
                W<u32>(f + 0x1d0, 5);
            }
            u32 wait = static_cast<u32>(timers >> 32);
            if (R<u32>(fx + 0x58) != 0) {
                if (left == 0) {
                    W<u32>(f + 0x50, R<u32>(f + 0x50) | 0x1000);
                }
                W<u32>(fx + 0x58, 0);
                wait = R<u32>(f + 0x1d4);
            }
            if (static_cast<s32>(wait) > 0) {
                W<u32>(f + 0x1d4, wait - 1);
                if (wait - 1 == 0) {
                    const u64 w = R<u64>(R<u64>(Global(0x06832568)) + 0x108);
                    const u64 buffer = R<u64>(w + 0x48);
                    if (static_cast<u32>(FurRecords(f, 0, 1, buffer, false)) != static_cast<u32>(buffer)) {
                        SpinLock(w + 0x24);
                        CallA(0x024bf4a8, R<u64>(w + 0x40) + 0x52000, R<u64>(w + 0x48), u64{0x20000});
                        CallA(0x01e20300, R<u64>(R<u64>(Global(App)) + 0xf50), R<u64>(w + 0x40));
                        SpinUnlock(w + 0x24);
                    }
                }
            }
            if ((R<u32>(f + 0x50) & 0x1000) != 0) {
                W<u32>(f + 0x1d4, 3);
            }
            if (const s32 t = R<s32>(f + 0x1d8); t > 0) {
                W<s32>(f + 0x1d8, t - 1);
                if (t - 1 == 0) {
                    const u64 w = R<u64>(R<u64>(Global(0x06832568)) + 0x108);
                    const u64 buffer = R<u64>(w + 0x50);
                    if (static_cast<u32>(FurRecords(f, 1, 0, buffer, true)) != static_cast<u32>(buffer)) {
                        CallA(0x01acb3e0, w);
                    }
                }
            }
            const u32 fl = R<u32>(f + 0x50);
            if ((fl & 0x2000) != 0) {
                W<u32>(f + 0x1d8, 3);
            }
            if ((fl & 0x4000) != 0 && static_cast<u32>(CallA(0x015b0f70, f, u64{0})) != 0) {
                W<u32>(fx + 0x5c, 0);
            }
            if (static_cast<s16>(R<u16>(f + 0x50)) < 0 && static_cast<u32>(CallA(0x015b0f70, f, u64{1})) != 0) {
                W<u8>(f + 0x51, R<u8>(f + 0x51) & 0x7f);
            }
        }
        if (R<u32>(f + 0x40) == 0) {
            continue; // issue 66: no parts yet: the engine leaves this control alone (015afe16), its one-time commands stay set
        }
        // 5. every fur part's material: flags, colours (powf 1/2.2), fur shape, wind, weights (+ 0x78, 24 of them), damping
        for (u32 pi = 0; pi < R<u32>(f + 0x40); ++pi) {
            const u64 c = R<u64>(R<u64>(f + 0x38) + 8ull * pi);
            if (const u64 mat = R<u64>(c + 0xa0); mat != 0) {
                u32 fl = R<u32>(f + 0x50);
                u32 mf = R<u32>(mat + 0x40);
                if ((fl & 0x1000) != 0) {
                    mf |= 0x20000000;
                    W<u32>(mat + 0x40, mf);
                    fl = R<u32>(f + 0x50);
                }
                if ((fl & 0x2000) != 0) {
                    mf |= 0x2000000;
                    W<u32>(mat + 0x40, mf);
                    fl = R<u32>(f + 0x50);
                }
                mf = (fl & 2) != 0 ? (mf | 0x10) : (mf & ~0x10u);
                W<u32>(mat + 0x40, mf);
                fl = R<u32>(f + 0x50);
                if ((fl & 0x100) != 0) {
                    mf |= 0x10000000;
                    W<u32>(mat + 0x40, mf);
                    fl = R<u32>(f + 0x50);
                }
                const bool still = (fl & 0x800) != 0;
                const float sway = still ? 0.f : R<float>(f + 0x10c);
                const float wave = still ? 0.f : R<float>(f + 0xf8);
                FurColor(mat + 0x3c0, f, 0xe8, 0xec);
                FurColor(mat + 0x3d0, f, 0xf0, 0xf4);
                W<float>(mat + 0x44c, wave);
                FurColor(mat + 0x3a0, f, 0xfc, 0x100);
                FurColor(mat + 0x3b0, f, 0x104, 0x108);
                W<float>(mat + 0x450, sway);
                W<float>(mat + 0x2ec, Gf(0x024ee1d8) / R<float>(f + 0x110));
                W<u32>(mat + 0x3e0, R<u32>(f + 0x158));
                W<u32>(mat + 0x3e4, 0);
                W<u64>(mat + 0x3e8, 0);
                W<float>(mat + 0x2d8, Gf(0x024ee1e8) * R<float>(f + 0x114));
                W<float>(mat + 0x2dc, Gf(0x024ee1e8) * R<float>(f + 0x118));
                const float s = Gf(0x024ee1e0) * R<float>(f + 0x150);
                W<float>(mat + 0x300, s * static_cast<float>(R<u8>(f + 0x14e)));
                W<float>(mat + 0x304, s * static_cast<float>(R<u8>(f + 0x14d)));
                W<float>(mat + 0x308, s * static_cast<float>(R<u8>(f + 0x14c)));
                W<float>(mat + 0x30c, Gf(0x024ee1e0) * static_cast<float>(R<u8>(f + 0x14f)));
                W<u32>(mat + 0x310, R<u32>(f + 0x138));
                W<float>(mat + 0x314, static_cast<float>(R<s32>(f + 0x13c)));
                W<u32>(mat + 0x318, 0);
                W<float>(mat + 0x31c, 1.f);
                std::memcpy(reinterpret_cast<void*>(mat + 0x320), reinterpret_cast<const void*>(f + 0x128), 16);
                W<u32>(mat + 0x330, R<u32>(f + 0x144));
                W<u32>(mat + 0x334, R<u32>(f + 0x148));
                W<u32>(mat + 0x338, R<u32>(f + 0x140));
                W<u32>(mat + 0x33c, 0);
                float energy = 0.f;
                for (u32 k = 0; k < 0x18; k += 4) {
                    const float x0 = R<float>(f + 0x78 + 4ull * k);
                    const float x1 = k + 1 <= 0x14 ? R<float>(f + 0x7c + 4ull * k) : 0.f;
                    const float x2 = k + 2 <= 0x14 ? R<float>(f + 0x80 + 4ull * k) : 0.f;
                    const float x3 = k + 3 <= 0x14 ? R<float>(f + 0x84 + 4ull * k) : 0.f;
                    W<float>(mat + 0x340 + 4ull * k, x0);
                    W<float>(mat + 0x344 + 4ull * k, x1);
                    W<float>(mat + 0x348 + 4ull * k, x2);
                    W<float>(mat + 0x34c + 4ull * k, x3);
                    const float l0 = x3 * x3, l1 = x0 * x0, l2 = x1 * x1, l3 = x2 * x2;
                    energy = ((l0 + l2) + (l1 + l3)) + energy;
                }
                const float damp = energy > 0.f ? Gf(0x024ee1d8) : Gf(0x024ee1ec) * R<float>(mat + 0x440);
                W<float>(mat + 0x440, damp);
                W<float>(mat + 0x39c, damp);
            }
            W<u32>(c + 0x38, (R<u32>(c + 0x38) & ~1u) | (R<u32>(f + 0x50) & 1));
        }
        // 6. fur strands moving up while still pushed down flip back
        for (u32 pi = 0; pi < R<u32>(f + 0x180); ++pi) {
            const u64 x = R<u64>(R<u64>(R<u64>(f + 0x178) + 8ull * pi) + 0x28);
            for (u32 k = 0, cnt = R<u32>(x + 0x30); k != cnt; ++k) {
                const u64 v = R<u64>(R<u64>(x + 0x28) + 8ull * k);
                const float v60 = R<float>(v + 0x60), v50 = R<float>(v + 0x50);
                if (!(0.f >= v60) && v50 > 0.f) {
                    W<float>(v + 0x50, -v60);
                    W<float>(R<u64>(R<u64>(R<u64>(R<u64>(R<u64>(f + 0x178) + 8ull * pi) + 0x28) + 0x28) + 8ull * k) + 0x60, -v50);
                }
            }
        }
        W<u32>(f + 0x50, R<u32>(f + 0x50) & 0xfffe8c7fu);
    }
    FreeBlock(furs.data);
    return 1ull << 63;
}

namespace {
std::atomic<u64> sp_runs{0}, sp_idle{0}, sp_engine{0}, sp_skin{0};
std::atomic<u64> sp_messages{0}, sp_active{0}, sp_glyphs{0};
} // namespace

namespace {
std::atomic<u64> ov_runs{0}, ov_engine{0}, ov_fades{0}, ov_spinners{0};
using UiFill = void(PS4_SYSV_ABI*)(u64, u32, u64, u32, float, float, float, float, float, float, float, float);
/// 0x01cec3c0: a 2D textured quad (x, y, w, h, u0, v0, u1, v1) on the UI list [069a1608] with an ARGB colour (texture 0 = plain colour).
void OvFill(u32 color, u64 texture, float x, float y, float w, float h, float u0, float v0, float u1, float v1) {
    reinterpret_cast<UiFill>(Global(0x01cec3c0))(R<u64>(Global(0x069a1608)), color, texture, 0, x, y, w, h, u0, v0, u1, v1);
}
u32 TexW(u64 t) {
    const u64 d = R<u64>(t + 0x68);
    return d != 0 ? R<u32>(d + 0x10) : R<u32>(t + 0x84);
}
u32 TexH(u64 t) {
    const u64 d = R<u64>(t + 0x68);
    return d != 0 ? R<u32>(d + 0x14) : R<u32>(t + 0x88);
}
float FloorF(float x) {
    return std::floor(x); // roundss mode 9
}
/// The loading spinner: frame strip + 0x10 (frames = width / height), frame from the fraction of time t, 64 x 64 at screen centre - 128.
void OvSpinner(u64 o, float t) {
    ov_spinners.fetch_add(1, std::memory_order_relaxed);
    const u64 tex = R<u64>(o + 0x10);
    const u32 frames = TexW(tex) / TexH(tex);
    const u64 app = R<u64>(Global(App));
    const float n = static_cast<float>(static_cast<s64>(frames));
    const float step = Gf(0x024eb1d4) / n;
    const float whole = static_cast<float>(static_cast<u32>(static_cast<s64>(t)));
    const float u0 = FloorF((t - whole) * n) * step;
    const u64 screen = R<u64>(app + 0x1d8);
    const float x = FloorF(static_cast<float>(static_cast<u32>(screen)) + Gf(0x024eb1f4));
    const float y = FloorF(static_cast<float>(static_cast<u32>(screen >> 32)) + Gf(0x024eb1f4));
    OvFill(0xffffffffu, tex, x, y, Gf(0x024eb1f8), Gf(0x024eb1f8), u0, 0.f, u0 + step, Gf(0x024eb1d4));
}
void OvBlack() {
    OvFill(0xff000000u, 0, 0.f, 0.f, Gf(0x024eb234), Gf(0x024eb234), 0.f, 0.f, Gf(0x024eb1d4), Gf(0x024eb1d4));
}
/// State 1: the fade list (+ 0x18, 0x28-byte entries: delay, fade in, hold, fade out, wait, texture + 0x18, step + 0x20; index + 0x30,
/// clock + 0xf8). Each entry: black screen, its picture centred at screen height / 1080 scale with the fade alpha; past the last entry the
/// list is freed and the spinner shows.
void OvFadeList(u64 o) {
    const u64 cc = R<u64>(o + 0x20);
    const s32 index = R<s32>(o + 0x30);
    if (static_cast<u32>(index) >= static_cast<u32>(cc)) {
        u64 q = cc;
        for (u32 i = 0; i < static_cast<u32>(q); ++i) {
            const u64 at = R<u64>(o + 0x18) + 0x28ull * i + 0x18;
            if (const u64 tex = R<u64>(at); tex != 0) {
                W<u64>(at, 0);
                Release(tex);
            }
            q = R<u64>(o + 0x20);
        }
        W<u32>(o + 0x20, 0);
        if ((q >> 32) != 0) {
            W<u32>(o + 0x24, 0);
            const u64 data = R<u64>(o + 0x18);
            u64 fresh;
            if (data != 0) {
                const u64 owner = AllocatorAt(R<u16>(data - 0xe));
                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, 0x28))(owner, data, 0, 8, 1);
            } else {
                const u64 owner = AllocatorAt(R<u32>(o + 0x28));
                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, 0x20))(owner, 0, 8, 1);
            }
            W<u64>(o + 0x18, fresh);
        }
        W<u32>(o + 0xf8, 0);
        const float t = R<float>(R<u64>(Global(App)) + 0x18c);
        OvBlack();
        OvSpinner(o, t);
        return;
    }
    ov_fades.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(App));
    const u64 e = R<u64>(o + 0x18) + 0x28ull * static_cast<u64>(static_cast<s64>(index));
    const float dt = R<float>(app + 0x194);
    const float one = Gf(0x024eb1d4);
    float alpha = 0.f;
    const auto clock = [&] { return R<float>(o + 0xf8); };
    for (;;) {
        const s32 s = R<s32>(e + 0x20);
        if (s == 0) {
            W<u32>(o + 0xf8, 0);
            W<s32>(e + 0x20, R<s32>(e + 0x20) + 1);
            continue;
        }
        if (s == 1) {
            if (clock() >= R<float>(e)) {
                W<s32>(e + 0x20, 100);
                W<float>(o + 0xf8, clock() - R<float>(e));
                continue;
            }
            break;
        }
        if (s == 100) {
            W<s32>(e + 0x20, 101);
            continue;
        }
        if (s == 101) {
            if (clock() >= R<float>(e + 4)) {
                W<float>(o + 0xf8, clock() - R<float>(e + 4));
                W<s32>(e + 0x20, 200);
                alpha = one;
                continue;
            }
            alpha = clock() / R<float>(e + 4);
            break;
        }
        if (s == 200) {
            if (clock() >= R<float>(e + 8)) {
                W<float>(o + 0xf8, clock() - R<float>(e + 8));
                W<s32>(e + 0x20, 300);
                alpha = one;
                continue;
            }
            alpha = one;
            break;
        }
        if (s == 300) {
            if (clock() >= R<float>(e + 0xc)) {
                W<s32>(e + 0x20, 400);
                alpha = 0.f;
                W<float>(o + 0xf8, clock() - R<float>(e + 0xc));
                continue;
            }
            alpha = (R<float>(e + 0xc) - clock()) / R<float>(e + 0xc);
            break;
        }
        if (s == 400 && clock() >= R<float>(e + 0x10)) {
            W<s32>(o + 0x30, R<s32>(o + 0x30) + 1);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(app, 0x68))(app, 0x65, e + 0xc, e + 0x20);
        }
        break;
    }
    OvBlack();
    if (const u64 tex = R<u64>(e + 0x18); tex != 0) {
        const u64 g = R<u64>(Global(App));
        const float sw = static_cast<float>(R<u32>(g + 0x1d8));
        const float sh = static_cast<float>(R<u32>(g + 0x1dc));
        const float scale = sh * Gf(0x024eb1e4);
        const float w = static_cast<float>(TexW(tex)) * scale;
        const float x = FloorF((sw - w) * Gf(0x024eb210));
        const float h = static_cast<float>(TexH(tex)) * scale;
        const float y = FloorF((sh - h) * Gf(0x024eb210));
        const u32 color = (static_cast<u32>(static_cast<s32>(alpha * Gf(0x024eb1f0))) << 24) | 0xffffffu;
        OvFill(color, tex, x, y, w, h, 0.f, 0.f, one, one);
    }
    W<float>(o + 0xf8, dt + R<float>(o + 0xf8));
}
} // namespace

namespace {
std::atomic<u64> ov_loads{0}, ov_pictures{0};
u64 UiList() {
    const u64 a = R<u64>(Global(App));
    return R<u64>(a + 0x78 + 8ull * R<u32>(a + 0x90));
}
/// 0x01d2fd30: the UI list's material for the next quads (one texture twice, no parameters).
void UiMaterial(u64 tex) {
    alignas(16) u32 zero[4] = {};
    alignas(16) float a[4] = {}, b[4] = {};
    CallA(0x01d2fd30, UiList(), reinterpret_cast<u64>(zero), tex, tex, reinterpret_cast<u64>(a), reinterpret_cast<u64>(b), 0.f);
}
/// 0x01d30100: an axis-aligned quad (x, y, w, h, u0, v0, u1, v1) with an ARGB colour.
void UiQuad(u32 color, float x, float y, float w, float h, float u0, float v0, float u1, float v1) {
    CallA(0x01d30100, x, y, w, h, u0, v0, u1, v1, UiList(), u64{color});
}
/// 0x01d302d0: a quad from four corners (8 floats) with two parameters and an ARGB colour.
void UiCorners(float p, float q, const float* corners, u32 color) {
    CallA(0x01d302d0, p, q, UiList(), reinterpret_cast<u64>(corners), u64{color});
}
u32 Alpha(float a) {
    return (static_cast<u32>(static_cast<s32>(a * Gf(0x024eb1f0))) << 24) | 0xffffffu;
}
/// Five random picture parameters (+ 0xdc..+ 0xec = 1 - rand / 2^30) and the picture's time (+ 0xc4 = 1.5 - rand / 2^29.4...).
void OvRands(u64 o) {
    for (const u32 at : {0xdcu, 0xe0u, 0xe4u, 0xe8u, 0xecu}) {
        const float r = static_cast<float>(static_cast<s32>(CallA(0x024bda48)));
        W<float>(o + at, Gf(0x024eb1d4) - r * Gf(0x024eb228));
    }
    const float r = static_cast<float>(static_cast<s32>(CallA(0x024bda48)));
    W<float>(o + 0xc4, r * Gf(0x024eb22c) + Gf(0x024eb1fc));
}
u64 OvLoad(u64 name_at) {
    u64 out = 0;
    CallA(0x01e1f190, R<u64>(R<u64>(Global(App)) + 0x38), reinterpret_cast<u64>(&out), name_at, u64{0});
    return out;
}
/// The next picture (+ 0x80 name list [index]) is requested from the resource loader (its + 0xf8 queue, callback 0x0127f0d0).
void OvRequest(u64 o, s32 index) {
    const u64 rm = R<u64>(R<u64>(Global(App)) + 0x38);
    const u64 at = R<u64>(o + 0x80) + 4ull * static_cast<u64>(static_cast<s64>(index));
    W<u32>(rm + 0x100, 1);
    CallA(0x01f80b30, R<u64>(rm + 0xf8), at, Global(0x0127f0d0), o + 0x80, u64{1}, u64{0});
}
/// The picture now shown (+ 0xb8) becomes the one fading out (+ 0xb0), with its parameters (+ 0xdc.. -> + 0xc8.., + 0xc4 -> + 0xc0).
void OvShift(u64 o) {
    SwapRef(o + 0xb0, R<u64>(o + 0xb8));
    SwapRef(o + 0xb8, 0);
    std::memcpy(reinterpret_cast<void*>(o + 0xc8), reinterpret_cast<const void*>(o + 0xdc), 0x14);
    W<u32>(o + 0xc0, R<u32>(o + 0xc4));
}
/// The picture's quad from 0x0127f180 (origin, two edges for time t and its parameters), scaled from 1920 x 1080 to the screen:
/// corners origin, + edge a, + a + b, + b.
void OvQuad(u64 tex, float t, u64 params, float sx, float sy, float* p, float* a, float* b, float* corners) {
    p[0] = 0.f;
    p[1] = 0.f;
    a[0] = static_cast<float>(TexW(tex));
    a[1] = 0.f;
    b[0] = 0.f;
    b[1] = static_cast<float>(TexH(tex));
    CallA(0x0127f180, t, reinterpret_cast<u64>(p), reinterpret_cast<u64>(a), reinterpret_cast<u64>(b), params);
    const float ax = a[0] + p[0], ay = a[1] + p[1];
    corners[0] = p[0] * sx;
    corners[1] = p[1] * sy;
    corners[2] = ax * sx;
    corners[3] = ay * sy;
    corners[4] = (ax + b[0]) * sx;
    corners[5] = (ay + b[1]) * sy;
    corners[6] = (b[0] + p[0]) * sx;
    corners[7] = (b[1] + p[1]) * sy;
}
/// State 2: the loading screen. Pictures game/textures/ui/loading/loading_01..65 in a shuffled list (+ 0x80), shown one after another:
/// sub-state + 0x9c 0 start, 100 first fade, 200 show (+ 0xf0 clock), 201 cross-fade to the next, 300-303 the end fades (+ 0x101 set);
/// the old picture (+ 0xb0) and the new one (+ 0xb8) are drawn as moving quads with mirrored edge strips, under the hole mask (+ 0xa0).
/// The engine shows a picture for 2.5 to 5.5 s and looks at the end flag (+ 0x101, set by the script once everything is loaded) only after that; the end fades take 5.5 s more. On the PS4
/// the disk was slower than the show, here a Continue waited about 8 s with everything loaded. TLG_FAST_LOADING (default on, =0 the engine's times): from the end flag on the picture stops
/// waiting and the screen's clock runs EndSpeed times as fast.
bool FastLoadingOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_FAST_LOADING"); return e == nullptr || e[0] != '0'; }();
    return on;
}
void OvLoading(u64 o) {
    constexpr float EndSpeed = 4.0f;
    ov_loads.fetch_add(1, std::memory_order_relaxed);
    if (R<u8>(o + 0x100) != 0) {
        CallA(0x01279e90, o + 0x80);
        W<u8>(o + 0x100, 0);
    }
    u32 names[65];
    for (u32 k = 0; k < 65; ++k) {
        names[k] = InternCreate(Global(0x0253efc7 + 0x24ull * k), 0x23);
    }
    const u64 app = R<u64>(Global(App));
    const bool end_asked = R<u8>(o + 0x101) != 0 && FastLoadingOn();
    const float dt = end_asked ? R<float>(app + 0x194) * EndSpeed : R<float>(app + 0x194);
    const float back2 = Gf(0x024eb208) - dt;
    const float back4 = Gf(0x024eb1c8) - dt;
    const float one = Gf(0x024eb1d4);
    u32 top_color = 0xffffffffu;
    float new_t = 0.f, black = 0.f, full = one, old_t = 0.f, edge = 0.f;
    u64 list_at = o + 0x80;
    s32 s = R<s32>(o + 0x9c);
    bool draw = true;
    for (;;) {
        if (s <= 200) {
            if (s == 0) {
                for (u32 k = 0; k < 65; ++k) {
                    CallA(0x0127f000, o + 0x80, reinterpret_cast<u64>(&names[k]));
                }
                CallA(0x0127ec10, reinterpret_cast<u64>(&list_at), u64{1});
                const u64 rm = R<u64>(R<u64>(Global(App)) + 0x38);
                u32 mask = InternCreate(Global(0x0253f8eb), 0x24);
                u64 out = 0;
                CallA(0x01e1f190, rm, reinterpret_cast<u64>(&out), reinterpret_cast<u64>(&mask), u64{0});
                NameUnref(mask);
                SwapRef(o + 0xa0, out);
                SwapRef(o + 0xb0, 0);
                SwapRef(o + 0xb8, OvLoad(R<u64>(o + 0x80)));
                OvRands(o);
                W<u32>(o + 0xf0, 0);
                W<u64>(o + 0x98, 0x6400000001ull);
                s = 100;
                continue;
            }
            if (s == 100) {
                const float x = dt + R<float>(o + 0xf0);
                W<float>(o + 0xf0, x);
                if (x >= Gf(0x024eb20c)) {
                    OvShift(o);
                    OvRequest(o, R<s32>(o + 0x98));
                    W<float>(o + 0xf0, back2 + R<float>(o + 0xf0));
                    s = 200;
                    W<s32>(o + 0x9c, 200);
                    continue;
                }
                new_t = x * Gf(0x024eb21c);
                old_t = 0.f;
                edge = one;
                full = one;
                break;
            }
            if (s == 200) {
                const float x = dt + R<float>(o + 0xf0);
                W<float>(o + 0xf0, x);
                if (end_asked && x < Gf(0x024eb224) - R<float>(o + 0xc0)) {
                    W<float>(o + 0xc0, Gf(0x024eb224) - x); // the picture's time is up now: state 301 moves it on from where it is
                }
                if (!end_asked && !(x >= Gf(0x024eb224) - R<float>(o + 0xc0))) {
                    old_t = (x + Gf(0x024eb20c)) * Gf(0x024eb21c);
                    edge = 0.f;
                    break;
                }
                if (R<u8>(o + 0x101) != 0) {
                    s = 300;
                    W<s32>(o + 0x9c, 300);
                    continue;
                }
                SwapRef(o + 0xb8, OvLoad(R<u64>(o + 0x80) + 4ull * static_cast<u64>(static_cast<s64>(R<s32>(o + 0x98)))));
                OvRands(o);
                const u64 q = R<u64>(o + 0x98);
                W<u32>(o + 0x98, static_cast<u32>(q) + 1);
                W<float>(o + 0xf0, (back4 + R<float>(o + 0xc0)) + R<float>(o + 0xf0));
                s = static_cast<s32>(q >> 32) + 1;
                W<s32>(o + 0x9c, s);
                continue;
            }
            old_t = 0.f;
            edge = 0.f;
            break;
        }
        if (static_cast<u32>(s - 300) <= 3) {
            if (s == 300) {
                SwapRef(o + 0xb8, R<u64>(o + 0xb0));
                SwapRef(o + 0xb0, 0);
                std::memcpy(reinterpret_cast<void*>(o + 0xdc), reinterpret_cast<const void*>(o + 0xc8), 0x14);
                W<u32>(o + 0xc4, R<u32>(o + 0xc0));
                W<u32>(o + 0xf0, 0);
                s = R<s32>(o + 0x9c) + 1;
                W<s32>(o + 0x9c, s);
                continue;
            }
            if (s == 301) {
                const float was = R<float>(o + 0xf0);
                const float x = was + dt;
                W<float>(o + 0xf0, x);
                if (x >= Gf(0x024eb20c)) {
                    W<float>(o + 0xf0, was + Gf(0x024eb208));
                    SwapRef(o + 0xb8, 0);
                    full = 0.f;
                    black = one;
                    s = R<s32>(o + 0x9c) + 1;
                    W<s32>(o + 0x9c, s);
                    continue;
                }
                const float left = Gf(0x024eb20c) - x;
                edge = left * Gf(0x024eb210);
                new_t = ((x + Gf(0x024eb218)) - R<float>(o + 0xc4)) * Gf(0x024eb21c);
                top_color = (static_cast<u32>(static_cast<s32>(left * Gf(0x024eb220))) << 24) | 0xffffffu;
                old_t = 0.f;
                full = 0.f;
                black = one;
                break;
            }
            if (s == 302) {
                const float was = R<float>(o + 0xf0);
                const float x = was + dt;
                W<float>(o + 0xf0, x);
                if (x >= Gf(0x024eb1fc)) {
                    W<float>(o + 0xf0, was + Gf(0x024eb214));
                    s = 0x12f;
                    W<s32>(o + 0x9c, 0x12f);
                    continue;
                }
                top_color = 0xffffffu;
                new_t = 0.f;
                old_t = 0.f;
                edge = 0.f;
                full = 0.f;
                black = one;
                break;
            }
            const float x = dt + R<float>(o + 0xf0);
            W<float>(o + 0xf0, x);
            if (x >= Gf(0x024eb20c)) {
                CallA(0x01279e90, o + 0x80);
                W<u32>(o + 0xfc, 0);
                W<u32>(o + 0xf8, 0);
                W<u16>(o + 0x100, 1);
                draw = false;
                break;
            }
            top_color = 0xffffffu;
            black = (Gf(0x024eb20c) - x) * Gf(0x024eb210);
            new_t = 0.f;
            old_t = 0.f;
            edge = 0.f;
            full = 0.f;
            break;
        }
        if (s == 0xc9) {
            const float x = dt + R<float>(o + 0xf0);
            W<float>(o + 0xf0, x);
            if (x >= Gf(0x024eb20c)) {
                OvShift(o);
                u32 index = R<u32>(o + 0x98);
                if (index >= R<u32>(o + 0x88) - 1) {
                    CallA(0x0127ec10, reinterpret_cast<u64>(&list_at), u64{0});
                    index = 0;
                    W<u32>(o + 0x98, 0);
                }
                ++index;
                W<u32>(o + 0x98, index);
                OvRequest(o, static_cast<s32>(index));
                W<float>(o + 0xf0, back2 + R<float>(o + 0xf0));
                s = 200;
                W<s32>(o + 0x9c, 200);
                continue;
            }
            edge = x * Gf(0x024eb210);
            new_t = x * Gf(0x024eb21c);
            old_t = ((x + Gf(0x024eb218)) - R<float>(o + 0xc0)) * Gf(0x024eb21c);
            break;
        }
        old_t = 0.f;
        edge = 0.f;
        break;
    }
    if (draw) {
        ov_pictures.fetch_add(1, std::memory_order_relaxed);
        const u64 dim = R<u64>(R<u64>(R<u64>(Global(App)) + 0xe8) + 0x40);
        const float sw = static_cast<float>(static_cast<u32>(dim));
        const float sh = static_cast<float>(static_cast<u32>(dim >> 32));
        if (black > 0.f) {
            const u32 id = InternCreate(Global(0x02597198), 0xe); // "_black_texture"
            const u64 tex = NamedOfClass(id, 0x069f2db8);
            NameUnref(id);
            if (tex != 0) {
                UiMaterial(tex);
                UiQuad(Alpha(black), 0.f, 0.f, sw, sh, 0.f, 0.f, 0.f, 0.f);
            }
        }
        const float sx = sw * Gf(0x024eb1e0);
        const float sy = sh * Gf(0x024eb1e4);
        if (R<u64>(o + 0xb0) != 0 || R<u64>(o + 0xb8) != 0) {
            const u64 t = R<u64>(o + 0xb0) != 0 ? R<u64>(o + 0xb0) : R<u64>(o + 0xb8);
            UiMaterial(t);
            UiQuad(Alpha(full), 0.f, 0.f, sw, sh, 0.f, 0.f, 0.f, 0.f);
            if (const u64 old = R<u64>(o + 0xb0); old != 0) {
                float p[2], a[2], b[2];
                alignas(32) float c[8];
                OvQuad(old, old_t, o + 0xc8, sx, sy, p, a, b, c);
                UiMaterial(old);
                UiQuad(0xffffffffu, 0.f, 0.f, Gf(0x024eb230), Gf(0x024eb1dc), 0.f, 0.f, 0.f, 0.f);
                UiCorners(one, one, c, 0xffffffffu);
            }
        }
        if (const u64 fresh = R<u64>(o + 0xb8); fresh != 0) {
            float p[2], a[2], b[2];
            alignas(32) float c[8];
            OvQuad(fresh, new_t, o + 0xdc, sx, sy, p, a, b, c);
            const float a0 = a[0], a1 = a[1], b0 = b[0], b1 = b[1], p0 = p[0], p1 = p[1];
            const float sa0 = a0 * sx, sa1 = a1 * sy, sb0 = b0 * sx, sb1 = b1 * sy;
            const float sa0x2 = sa0 + sa0, sa1x2 = sa1 + sa1;
            const float c0x = c[0], c0y = c[1];
            alignas(32) float e1[8], e2[8], e3[8], e4[8];
            e1[0] = (-sa0 - sb0) + c0x;
            e1[1] = (-sa1 - sb1) + c0y;
            e1[2] = (sa0x2 - sb0) + c0x;
            e1[3] = (sa1x2 - sb1) + c0y;
            e1[4] = c0x + sa0x2;
            e1[5] = c0y + sa1x2;
            e1[6] = sx * (p0 - a0);
            e1[7] = sy * (p1 - a1);
            e2[0] = sx * ((b0 - a0) + p0);
            e2[1] = sy * ((b1 - a1) + p1);
            const float wide0 = sx * (b0 + a0), wide1 = sy * (b1 + a1);
            e2[2] = (sb0 + sa0x2) + c0x;
            e2[3] = (sb1 + sa1x2) + c0y;
            e2[4] = (wide0 + wide0) + c0x;
            e2[5] = (wide1 + wide1) + c0y;
            e2[6] = ((sb0 + sb0) - sa0) + c0x;
            e2[7] = ((sb1 + sb1) - sa1) + c0y;
            e3[0] = c0x - sa0;
            e3[1] = c0y - sa1;
            e3[2] = c0x;
            e3[3] = c0y;
            e3[4] = sb0 + c0x;
            e3[5] = sb1 + c0y;
            e3[6] = sx * (b0 - a0) + c0x;
            e3[7] = sy * (b1 - a1) + c0y;
            e4[0] = sa0 + c0x;
            e4[1] = sa1 + c0y;
            e4[2] = c0x + sa0x2;
            e4[3] = c0y + sa1x2;
            e4[4] = c0x + (sb0 + sa0x2);
            e4[5] = c0y + (sb1 + sa1x2);
            e4[6] = c0x + wide0;
            e4[7] = c0y + wide1;
            UiMaterial(fresh);
            const u32 color = Alpha(edge);
            UiCorners(one, one, c, color);
            UiCorners(0.f, 0.f, e1, color);
            UiCorners(0.f, 0.f, e2, color);
            UiCorners(0.f, 0.f, e3, color);
            UiCorners(0.f, 0.f, e4, color);
        }
        if (const u64 mask = R<u64>(o + 0xa0); mask != 0) {
            UiMaterial(mask);
            UiQuad(top_color, 0.f, 0.f, sw, sh, 0.f, 0.f, one, one);
        }
    }
    for (u32 k = 65; k-- > 0;) {
        NameUnref(names[k]);
    }
}

std::atomic<u64> ov_titles{0}, ov_rolls{0};
/// A picture by name (interned, created) requested from the resource loader and held in `slot` (as the engine does: the request's object swapped in).
void OvPicture(u64 slot, u64 text, u32 length) {
    u32 name = InternCreate(Global(text), length);
    const u64 out = OvLoad(reinterpret_cast<u64>(&name));
    NameUnref(name);
    SwapRef(slot, out);
}
/// The state's end: the picture (+ 0x38) dropped, state 0, clock 0, start flag set (+ 0x100 = 1, + 0x101 = 0).
void OvEndPicture(u64 o) {
    SwapRef(o + 0x38, 0);
    W<u32>(o + 0xfc, 0);
    W<u32>(o + 0xf8, 0);
    W<u16>(o + 0x100, 1);
}
/// States 3 (title logo game/textures/ui/title_logo/title, full screen) and 4 (ending call SYS_ENDING_ENDCALL_1, centred): one picture faded
/// in, held and faded out on the clock + 0xf8, then the state ends. Times: state 3 from the game parameters ([06832568] + 0xd0 -> + 0x238:
/// + 0x78 in, + 0x7c hold, + 0x80 out, step app + 0x19c); state 4 fixed 1.5 / 9.5 / 11 s (fade 2/3 per second, step app + 0x194).
/// + 0x101 set (skip) ends it at once.
void OvTimedPicture(u64 o, u32 state) {
    ov_titles.fetch_add(1, std::memory_order_relaxed);
    if (R<u8>(o + 0x100) != 0) {
        W<u8>(o + 0x100, 0);
        state == 3 ? OvPicture(o + 0x38, 0x0253f910, 0x21) : OvPicture(o + 0x38, 0x0253f932, 0x2e);
        W<u32>(o + 0xf8, 0);
    }
    if (R<u8>(o + 0x101) != 0) {
        OvEndPicture(o);
        return;
    }
    const float one = Gf(0x024eb1d4);
    const u64 app = R<u64>(Global(App));
    const u32 step_at = state == 3 ? 0x19c : 0x194;
    const float t = R<float>(o + 0xf8);
    float in = 0.f, hold = 0.f, out = 0.f, alpha = one;
    bool linear_in = false;
    if (state == 3) {
        const u64 p = R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0xd0) + 0x238);
        in = R<float>(p + 0x78);
        hold = in + R<float>(p + 0x7c);
        out = R<float>(p + 0x80);
    } else {
        in = Gf(0x024eb1fc);
        hold = Gf(0x024eb200);
        out = Gf(0x024eb204);
    }
    if (in <= t) {
        if (hold <= t) {
            const bool past_out = state == 3 ? hold + out <= t : out <= t;
            if (past_out) {
                OvEndPicture(o);
                W<u32>(o + 0xf8, R<u32>(app + step_at));
                return;
            }
            alpha = state == 3 ? (hold - t) / out + one : (hold - t) * Gf(0x024eb1d0) + one;
            linear_in = true;
        } else {
            W<float>(o + 0xf8, t + R<float>(app + step_at));
        }
    } else {
        alpha = state == 3 ? t / in : t * Gf(0x024eb1d0);
        linear_in = true;
    }
    if (linear_in) {
        W<float>(o + 0xf8, t + R<float>(app + step_at));
        if (alpha == 0.f) {
            return;
        }
    }
    const u64 screen = R<u64>(R<u64>(app + 0xe8) + 0x40);
    const float sx = static_cast<float>(static_cast<u32>(screen)) * Gf(0x024eb1e0);
    const float sy = static_cast<float>(static_cast<u32>(screen >> 32)) * Gf(0x024eb1e4);
    UiMaterial(R<u64>(o + 0x38));
    const u64 tex = R<u64>(o + 0x38);
    const u32 w = TexW(tex), h = TexH(tex);
    float x = 0.f, y = 0.f;
    if (state == 4) {
        x = (Gf(0x024eb1e8) - static_cast<float>(w >> 1)) * sx;
        y = (Gf(0x024eb1ec) - static_cast<float>(h >> 1)) * sy;
    }
    UiQuad(Alpha(alpha), x, y, static_cast<float>(w) * sx, static_cast<float>(h) * sy, 0.f, 0.f, one, one);
}
/// A name looked up (not created) and its reference dropped again: the id, to compare with a held name.
u32 OvNameId(u64 text, u32 length) {
    const u32 id = InternFixed(Global(text), length);
    NameUnref(id);
    return id;
}
/// The staff roll's end: its slots dropped (0x01280180 on + 0x40), state 0, clock 0, start flag set.
void OvEndRoll(u64 o) {
    CallA(0x01280180, o + 0x40);
    W<u32>(o + 0xfc, 0);
    W<u32>(o + 0xf8, 0);
    W<u16>(o + 0x100, 1);
}
/// States 5 / 6: the staff roll (game/objects/ui/credit_ed/StaffrollParam, _FLY for 6, held at the game parameters + 0x70: page names + 0x28,
/// count + 0x30, height + 0x40, duration + 0x44). Pages of 4096 lines scroll up at height / (duration - 4) over the movie frame (+ 0x40):
/// page + 0x48 at + 0x64, the next (+ 0x50) loaded below it when the page's bottom is on screen and the one after queued (0x01280420); a 4 s
/// start wait (+ 0x6c); the scrolled distance + 0x68 against the end + 0x70; the script's events (+ 0x74: bgFadeOut starts the black fade
/// over 1.5 s, bgClear drops the frame, + 0x7c); the spinner when loading; done at full black past the height, or on skip (+ 0x101).
void OvStaffRoll(u64 o, u32 state) {
    ov_rolls.fetch_add(1, std::memory_order_relaxed);
    const float one = Gf(0x024eb1d4);
    const u64 param_slot = R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0xd0) + 0x238) + 0x70;
    if (R<u8>(o + 0x100) != 0) {
        u32 name = InternFixed(Global(state == 6 ? 0x0253f961 : 0x0253f98e), state == 6 ? 0x2c : 0x28);
        const u64 out = OvLoad(reinterpret_cast<u64>(&name));
        NameUnref(name);
        SwapRef(param_slot, out);
    }
    const u64 param = R<u64>(R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0xd0) + 0x238) + 0x70);
    const u32 count = R<u32>(param + 0x30);
    const float duration = R<float>(param + 0x44);
    float dt = 0.f;
    if (R<s32>(R<u64>(Global(App)) + 0x1bc) == 0) {
        dt = R<float>(R<u64>(Global(App)) + 0x19c);
    }
    const float height = static_cast<float>(R<s32>(param + 0x40) + 0x438);
    if (R<u8>(o + 0x100) != 0) {
        W<u8>(o + 0x100, 0);
        CallA(0x01280180, o + 0x40);
        SwapRef(o + 0x48, OvLoad(R<u64>(param + 0x28)));
        OvPicture(o + 0x40, 0x0253f9b7, 0x2f);
        W<u32>(o + 0x64, 0x44870000u); // 1080
        W<u32>(o + 0x6c, 0x40800000u); // 4 s
        W<float>(o + 0x70, height);
        if (1 < R<s32>(param + 0x30)) {
            const u64 rm = R<u64>(R<u64>(Global(App)) + 0x38);
            W<u32>(rm + 0x100, 1);
            CallA(0x01f80b30, R<u64>(rm + 0xf8), R<u64>(param + 0x28) + 4, Global(0x01280420), o + 0x40, u64{1}, u64{0});
        }
    }
    if (R<u32>(o + 0x78) == 0) {
        const u32 fade_out = OvNameId(0x0253ee5d, 9);
        if (R<u32>(o + 0x74) == fade_out) {
            W<u32>(o + 0x70, R<u32>(o + 0x68));
            W<u32>(o + 0x78, 1);
        }
        const u32 clear = OvNameId(0x0253ee67, 7);
        if (R<u32>(o + 0x74) == clear) {
            W<u32>(o + 0x7c, 1);
            NameDrop(o + 0x74);
            W<u32>(o + 0x78, 0);
        }
    }
    const float span = duration + Gf(0x024eb1c8);
    float fade = 0.f;
    bool waiting = false;
    if (!(0.f >= R<float>(o + 0x6c))) {
        const float left = R<float>(o + 0x6c) - dt;
        W<float>(o + 0x6c, left);
        if (left > 0.f) {
            waiting = true;
        } else if (left >= 0.f) {
            dt = 0.f;
        } else {
            W<u32>(o + 0x6c, 0);
            dt = Gf(0x024eb1cc);
        }
    }
    const float rate = height / span;
    if (R<float>(o + 0x68) > R<float>(o + 0x70)) {
        fade = ((R<float>(o + 0x68) - R<float>(o + 0x70)) / rate) * Gf(0x024eb1d0);
        if (fade > one) {
            const u32 fade_out = OvNameId(0x0253ee5d, 9);
            fade = one;
            if (R<u32>(o + 0x74) == fade_out) {
                NameDrop(o + 0x74);
                W<u32>(o + 0x78, 0);
            }
        }
    }
    const float page_y = R<float>(o + 0x64) + Gf(0x024eb1d8);
    if (0.f >= page_y) {
        SwapRef(o + 0x48, R<u64>(o + 0x50));
        SwapRef(o + 0x50, 0);
        W<s32>(o + 0x60, R<s32>(o + 0x60) + 1);
        W<float>(o + 0x64, R<float>(o + 0x64) + Gf(0x024eb1d8));
        if (R<u64>(o + 0x48) == 0) {
            OvEndRoll(o);
        }
    } else if (page_y <= Gf(0x024eb1dc) && R<u64>(o + 0x50) == 0 && static_cast<u32>(R<s32>(o + 0x60) + 1) < count) {
        const u32 next = static_cast<u32>(R<s32>(o + 0x60) + 1);
        SwapRef(o + 0x50, OvLoad(R<u64>(param + 0x28) + 4ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(next)))));
        const s64 after = static_cast<s64>(R<s32>(o + 0x60)) + 2;
        if (static_cast<s32>(after) < R<s32>(param + 0x30)) {
            const u64 rm = R<u64>(R<u64>(Global(App)) + 0x38);
            W<u32>(rm + 0x100, 1);
            CallA(0x01f80b30, R<u64>(rm + 0xf8), R<u64>(param + 0x28) + 4ull * static_cast<u64>(after), Global(0x01280420), o + 0x40, u64{1}, u64{0});
        }
    }
    const u64 screen = R<u64>(R<u64>(R<u64>(Global(App)) + 0xe8) + 0x40);
    const float sw = static_cast<float>(static_cast<u32>(screen)), sh = static_cast<float>(static_cast<u32>(screen >> 32));
    const float sx = sw * Gf(0x024eb1e0), sy = sh * Gf(0x024eb1e4);
    if (R<u32>(o + 0x7c) == 0) {
        if (const u64 frame = R<u64>(o + 0x40); frame != 0) {
            UiMaterial(frame);
            const u64 t = R<u64>(o + 0x40);
            const u32 w = TexW(t), h = TexH(t);
            UiQuad(0xffffffffu, (Gf(0x024eb1e8) - static_cast<float>(w >> 1)) * sx, (Gf(0x024eb1ec) - static_cast<float>(h >> 1)) * sy,
                   static_cast<float>(w) * sx, static_cast<float>(h) * sy, 0.f, 0.f, one, one);
        }
        if (0.f < fade) {
            const u32 black = InternCreate(Global(0x02597198), 0xe);
            const u64 tex = NamedOfClass(black, 0x069f2db8);
            NameUnref(black);
            if (tex != 0) {
                UiMaterial(tex);
                UiQuad(Alpha(fade), 0.f, 0.f, sw, sh, 0.f, 0.f, 0.f, 0.f);
            }
        }
    }
    if (const u64 page = R<u64>(o + 0x48); page != 0) {
        UiMaterial(page);
        const u64 t = R<u64>(o + 0x48);
        const u32 w = TexW(t), h = TexH(t);
        const float e = one / static_cast<float>(h * 2);
        UiQuad(0xffffffffu, (Gf(0x024eb1e8) - static_cast<float>(w >> 1)) * sx, sy * R<float>(o + 0x64), static_cast<float>(w) * sx,
               static_cast<float>(h) * sy, 0.f, e, one, one - e);
    }
    if (const u64 next = R<u64>(o + 0x50); next != 0) {
        UiMaterial(next);
        const u64 t = R<u64>(o + 0x50);
        const u32 w = TexW(t), h = TexH(t);
        const u32 page_h = TexH(R<u64>(o + 0x48));
        UiQuad(0xffffffffu, (Gf(0x024eb1e8) - static_cast<float>(w >> 1)) * sx, (R<float>(o + 0x64) + Gf(0x024eb1d8)) * sy,
               static_cast<float>(w) * sx, static_cast<float>(h) * sy, 0.f, one / static_cast<float>(h * 2), one,
               one - one / static_cast<float>(page_h * 2));
    }
    if (!waiting) {
        const float d = rate * dt;
        W<float>(o + 0x64, R<float>(o + 0x64) - d);
        W<float>(o + 0x68, d + R<float>(o + 0x68));
    }
    const u64 app = R<u64>(Global(App));
    if (R<s32>(app + 0x20) != 0) {
        OvSpinner(o, R<float>(app + 0x18c));
    }
    if ((fade == one && height < R<float>(o + 0x68)) || R<u8>(o + 0x101) != 0) {
        OvEndRoll(o);
    }
}
} // namespace

// ---- A17 rest part 2: SpellSystem_Tick 0x01af8f20 (converted from its asm) ----
namespace {
/// The engine's console command (0x418 bytes, vtable 0x026d1298 over the event 0x026cfa80: names + 0xc kind [069a25f8], + 0x10 / + 0x14 name 0,
/// text + 0x18, 0x400 bytes) posted to the event system (app + 0xd0, 0x01d2c2b0), made with the first allocator as the thread's; the stack copy
/// the engine builds first takes and drops its own name references (name 0's count only grows, as in the engine).
void SpPostCommand(const char* text) {
    const u32 kind = R<u32>(Global(0x069a25f8));
    NameRefRaw(kind); // the stack event's names: kind, 0, 0
    NameRefRaw(0);
    NameRefRaw(0);
    char buffer[0x400] = {};
    std::strncpy(buffer, text, 0x3ff);
    buffer[0x3ff] = 0;
    const u64 app = R<u64>(Global(App));
    const u64 queue = R<u64>(app + 0xd0);
    const u64 tcb = GuestTcb();
    const u64 first = R<u64>(Global(0x069ac2c0));
    u64 saved = R<u64>(tcb - 0x40);
    if (saved == 0) {
        W<u64>(tcb - 0x40, first);
        saved = first;
    }
    W<u64>(tcb - 0x40, first);
    const u64 command = CallA(0x024bd918, u64{0x418});
    W<u32>(command + 8, 0);
    NameRefRaw(kind);
    W<u32>(command + 0xc, kind);
    NameRefRaw(0);
    W<u32>(command + 0x10, 0);
    NameRefRaw(0);
    W<u32>(command + 0x14, 0);
    W<u64>(command, Global(0x026d1298));
    std::memcpy(reinterpret_cast<void*>(command + 0x18), buffer, 0x400);
    CallA(0x01d2c2b0, queue, command);
    if (const u32 refs = R<u32>(command + 8); refs == 0 || refs == 0xdeadc0deu) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(command, 8))(command);
    }
    W<u64>(tcb - 0x40, saved);
    NameUnref(0); // (skips 0, as the engine does)
    NameUnref(0);
    NameUnref(kind);
}
/// A name looked up from C text (create 0), 0 for an empty text: a counted reference the caller drops.
u32 SpLookup(const char* text) {
    if (text[0] == 0) {
        return 0;
    }
    const u64 hash = CallA(0x01e45080, reinterpret_cast<u64>(text));
    return static_cast<u32>(CallA(0x01e45240, reinterpret_cast<u64>(text), hash & 0xffffffffu, u64{std::strlen(text)}, u64{0}));
}
/// A function static name interned with create 1 (guard byte, slot), as SpellSystem_Tick's SpellChant / BoyCarry.
u32 SpStaticCreate(u64 guard, u64 slot, u64 text, u32 length) {
    if (R<u8>(Global(guard)) == 0 && static_cast<u32>(CallA(0x024bd958, Global(guard))) != 0) {
        const u64 hash = CallA(0x01e45080, Global(text));
        W<u32>(Global(slot), static_cast<u32>(CallA(0x01e45240, Global(text), hash & 0xffffffffu, u64{length}, u64{1})));
        CallA(0x024bd8c8, Global(0x012086b0), Global(slot), Global(0x027040d0));
        CallA(0x024bd8e8, Global(guard));
    }
    return R<u32>(Global(slot));
}
/// One pointer taken out of an engine array (data + 0, count + 8): the first match swapped with the last (none found: only the count drops).
void SpArrayRemove(u64 array_at, u64 value) {
    u32 count = R<u32>(array_at + 8);
    u32 found = 0xffffffffu;
    for (u32 k = 0; k < count; ++k) {
        if (R<u64>(R<u64>(array_at) + 8ull * k) == value) {
            found = k;
            break;
        }
    }
    if (count - 1 > found) {
        W<u64>(R<u64>(array_at) + 8ull * found, R<u64>(R<u64>(array_at) + 8ull * (count - 1)));
        count = R<u32>(array_at + 8);
    }
    W<u32>(array_at + 8, count - 1);
}
/// A glyph's frame in the glyph sheet: table 0x025b0330 [glyph + 0x130] (6 bytes per glyph) at `column`: 4 bits u, 4 bits v, cell
/// [0689e358] x [0689e35c]; + 0x204 the frame, + 0x1e0..+ 0x1ec its rectangle, + 0x1f1 `flag`.
void SpGlyphFrame(u64 g, u64 column, u8 flag) {
    const u16 frame = R<u16>(Global(0x025b0330) + 6ll * static_cast<s64>(R<s32>(g + 0x130)) + column);
    W<u16>(g + 0x204, frame);
    const float cu = R<float>(Global(0x0689e358)), cv = R<float>(Global(0x0689e35c));
    const float u = static_cast<float>(static_cast<s32>(frame & 0xf)) * cu;
    W<float>(g + 0x1e0, u);
    W<float>(g + 0x1e8, u + R<float>(Global(0x0689e358)));
    const float v = static_cast<float>(static_cast<s32>(static_cast<u8>(frame) >> 4)) * cv;
    W<float>(g + 0x1e4, v);
    W<float>(g + 0x1ec, v + R<float>(Global(0x0689e35c)));
    W<u8>(g + 0x1f1, flag);
}
/// The glyph's animation (+ 0x1f0 on, + 0x1f4 kind, + 0x1f8 rate, + 0x1fc step 1/15, + 0x200 clock).
void SpGlyphAnim(u64 g, u32 kind, u32 rate_bits) {
    W<u8>(g + 0x1f0, 1);
    W<u32>(g + 0x1f4, kind);
    W<u32>(g + 0x1f8, rate_bits);
    W<u32>(g + 0x1fc, 0x3d888889u);
    W<u32>(g + 0x200, 0);
}
/// A glyph's 8 linked effects released (+ 0x220 + 0x48 k kind 2: 0x01c20b30 on + 0x230 / + 0x238, then on + 0x128 / k, counter [0689e200]
/// up, 0x01c20d50 on + 0x128 with it).
void SpGlyphUnlink(u64 g) {
    for (u32 k = 0; k < 8; ++k) {
        const u64 e = g + 0x220 + 0x48ull * k;
        if (R<u32>(e) != 2) {
            continue;
        }
        CallA(0x01c20b30, R<u64>(e + 0x10), u64{R<u32>(e + 0x18)});
        CallA(0x01c20b30, g + 0x128, u64{k});
        const u32 n = R<u32>(Global(0x0689e200)) + 1;
        W<u32>(Global(0x0689e200), n);
        CallA(0x01c20d50, g + 0x128, u64{n});
    }
}
/// The screen cell of a glyph (+ 0x10 x, + 0x14 y): 4 columns of 480, 4 rows of 270 (row 3 below 1080, row 0 above -270), row * 4 + column.
s32 SpCell(u64 g) {
    const s32 y = static_cast<s32>(R<float>(g + 0x14));
    const s32 x = static_cast<s32>(R<float>(g + 0x10));
    s32 column = 0;
    if (x >= -0x1df) {
        column = x > 0x77f ? 3 : x / 480;
    }
    s32 row = (y / 270) * 4;
    if (y > 0x437) {
        row = 0xc;
    }
    if (y < -0x10d) {
        row = 0;
    }
    return row + column;
}
} // namespace

namespace {
/// Message 0x0689d4d0 (a chant): the boy's voice emitter ([06890e40] + 0x30 -> + 0x58, of the class [06886930]) gets a fresh play record
/// (0xb0 bytes, + 0x58 = -1, + 0x98 the thread allocator's index): its parts (+ 0x28 / count + 0x30) play first (vtable + 0x28 with the
/// app's frame number + 0x1a8 and the record's first word), then the emitter itself unless flags + 0x24 bit 0 (or bit 1 when some part
/// is idle, + 0x48 == 0, and some is not); 0x012a37d0 ends the record.
void SpChantVoice() {
    const u64 owner = R<u64>(R<u64>(Global(0x06890e40)) + 0x30);
    const u64 e = R<u64>(owner + 0x58);
    if (e == 0) {
        return;
    }
    const u64 wanted = R<u64>(Global(0x06886930));
    bool hit = false;
    for (u64 cls = R<u64>(e + 0x18); cls != 0; cls = R<u64>(cls)) {
        if (cls == wanted) {
            hit = true;
            break;
        }
    }
    if (!hit) {
        return;
    }
    alignas(16) u8 record[0xb0] = {};
    const u64 rec = reinterpret_cast<u64>(record);
    W<u32>(rec + 0x58, 0xffffffffu);
    const u64 alloc = R<u64>(GuestTcb() - 0x40);
    W<u32>(rec + 0x98, alloc != 0 ? R<u32>(alloc + 0x18) : 0u);
    const u32 parts = R<u32>(e + 0x30);
    bool call_self = true;
    if (parts != 0) {
        bool any_idle = false, any_busy = false;
        for (u32 k = 0; k < parts; ++k) {
            const u64 part = R<u64>(R<u64>(e + 0x28) + 8ull * k);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(part, 0x28))(part, u64{R<u32>(R<u64>(Global(App)) + 0x1a8)}, R<u64>(rec));
            if (R<u32>(R<u64>(R<u64>(e + 0x28) + 8ull * k) + 0x48) != 0) {
                any_busy = true;
            } else {
                any_idle = true;
            }
        }
        call_self = any_busy && !(any_idle && (R<u32>(e + 0x24) & 2) != 0);
    }
    if (call_self && (R<u32>(e + 0x24) & 1) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(e, 0x28))(e, rec);
    }
    CallA(0x012a37d0, rec);
}
/// The spell's parameter set by name (the list [06890e40] + 0x38, count + 0x40; none = 0) becomes the current one (+ 0x48ea8): its
/// values copied into the spell (+ 0xbc, + 0xb4, + 0xe0 count clamped 0..200, + 0xc0 = 0, + 0xec / + 0xf0 / + 0xf8 range, + 0xb8 = 0,
/// + 0xc4, + 0xc8, + 0xcc) and the Lua side told (SpellSystem.ChangeParam with the set).
void SpChangeParam(u64 s, u32 id) {
    const u64 list = R<u64>(Global(0x06890e40));
    u64 found = 0;
    for (u32 k = 0, n = R<u32>(list + 0x40); k < n; ++k) {
        const u64 p = R<u64>(R<u64>(list + 0x38) + 8ull * k);
        if (R<u32>(p + 0xc) == id) {
            found = p;
            break;
        }
    }
    SwapRef(s + 0x48ea8, found);
    const u64 p = R<u64>(s + 0x48ea8);
    W<u32>(s + 0xbc, R<u32>(p + 0x30));
    W<u32>(s + 0xb4, R<u32>(p + 0x28));
    s32 count = R<s32>(p + 0x2c);
    count = count >= 0xc9 ? 0xc8 : count;
    count = count < 0 ? 0 : count;
    W<s32>(s + 0xe0, count);
    W<u32>(s + 0xc0, 0);
    const float lo = R<float>(p + 0x68), hi = R<float>(p + 0x6c);
    W<float>(s + 0xec, lo);
    W<float>(s + 0xf0, hi);
    W<float>(s + 0xf8, hi - lo);
    W<u32>(s + 0xb8, 0);
    W<u32>(s + 0xc4, R<u32>(p + 0x40));
    W<u32>(s + 0xc8, R<u32>(p + 0x38));
    W<u32>(s + 0xcc, R<u32>(p + 0x3c));
    struct Arg {
        u32 type, pad;
        u64 value;
    } arg{1, 0, found};
    CallA(0x01ad4610, Global(0x0258e3e2), u64{1}, reinterpret_cast<u64>(&arg), u64{0});
}
/// SpellSystem.SetNextName (Lua) with the text; on success the next spell's name (+ 0x48ea0) becomes it.
void SpSetNextName(u64 s, const char* text) {
    struct Arg {
        u32 type, pad;
        u64 value;
    } arg{2, 0, reinterpret_cast<u64>(text)};
    if (static_cast<u32>(CallA(0x01ad4610, Global(0x0258e3fa), u64{1}, reinterpret_cast<u64>(&arg), u64{0})) == 0) {
        return;
    }
    const u32 id = SpLookup(text);
    if (R<u32>(s + 0x48ea0) != id) {
        NameRefRaw(id);
        NameDrop(s + 0x48ea0);
        W<u32>(s + 0x48ea0, id);
    }
    NameUnref(id);
}
u32 SpIndexArg(u64 msg) {
    return static_cast<u32>(CallA(0x024bd968, R<u64>(Global(NameTableAt) + 0x20ull * R<u32>(msg + 0x14)), u64{0}, u64{10})) & 0x1f;
}
/// The spell task's messages (+ 0x250 queue, 0x013c8d70): chant, carry, ready, and the boy-skin value commands.
void SpMessages(u64 s, u32 chant, u32 carry) {
    u64 msg = 0;
    if (static_cast<u32>(CallA(0x013c8d70, R<u64>(s + 0x250), reinterpret_cast<u64>(&msg))) != 0) {
        do {
            sp_messages.fetch_add(1, std::memory_order_relaxed);
            const u32 kind = R<u32>(msg + 0xc);
            TLG_C_PATH("a17_spell_message", "spell {:#x} message kind {:#x}", s, kind);
            if (kind == R<u32>(Global(0x0689d4d0))) { // a chant
                SpChantVoice();
                const float wait = R<float>(s + 0x110);
                if (wait == 0.f || std::isnan(wait)) {
                    if (R<u32>(s + 0xa4) == 0) {
                        char text[0x1000];
                        std::snprintf(text, sizeof(text), "SpellSystem:Start('%s')\n", NameTextOf(chant));
                        SpPostCommand(text);
                    } else {
                        u64 at = R<u64>(R<u64>(Global(0x06890e40)) + 0x38);
                        while (R<u32>(R<u64>(at) + 0xc) != chant) {
                            at += 8;
                        }
                        W<float>(s + 0xbc, R<float>(s + 0xbc) + R<float>(R<u64>(at) + 0x30));
                    }
                }
            } else if (kind == R<u32>(Global(0x0689d4c8))) { // carry: "BoyCarry" + the message's name
                if (const u64 p = R<u64>(s + 0x48ea8); p != 0 && R<s32>(p + 0x64) < 0) {
                    break;
                }
                char text[0x1000];
                std::snprintf(text, sizeof(text), "%s%s", NameTextOf(carry), NameTextOf(R<u32>(msg + 0x14)));
                const u32 state = R<u32>(s + 0xa4);
                if (state - 1 < 2) {
                    // playing: nothing
                } else if (state == 3) {
                    const u32 id = SpLookup(text);
                    if (R<u32>(R<u64>(s + 0x48ea8) + 0xc) != id) {
                        SpChangeParam(s, id);
                    }
                    NameUnref(id);
                } else if (state == 0) {
                    char start[0x1000];
                    std::snprintf(start, sizeof(start), "SpellSystem:Start('%s')\n", text);
                    SpPostCommand(start);
                } else if (text[0] != 0) {
                    const u32 id = SpLookup(text);
                    const u32 next = R<u32>(s + 0x48ea0);
                    NameUnref(id);
                    if (next != id) {
                        SpSetNextName(s, text);
                    }
                } else if (R<u32>(s + 0x48ea0) != 0) {
                    SpSetNextName(s, text);
                }
            } else if (kind == R<u32>(Global(0x0689d4cc))) { // ready: a playing spell ends
                if (R<u32>(s + 0xb0) == 1 && (R<u32>(s + 0xa4) | 2) == 3) {
                    W<u64>(s + 0xa4, 4);
                }
            } else if (kind == R<u32>(Global(0x0689d4d4))) {
                const u64 skin = R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0x108) + 0x38);
                W<float>(skin + 0x50, Gf(0x024f056c) + R<float>(skin + 0x50));
            } else if (kind == R<u32>(Global(0x0689d4d8))) {
                const u32 k = SpIndexArg(msg);
                const u64 skin = R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0x108) + 0x38);
                W<u32>(R<u64>(skin + 0x38) + 4ull * k, R<u32>(skin + 0x50));
            } else if (kind == R<u32>(Global(0x0689d4dc))) {
                const u32 k = SpIndexArg(msg);
                const u64 skin = R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0x108) + 0x38);
                W<u32>(s + 0x48ea4, R<u32>(R<u64>(skin + 0x38) + 4ull * k));
            } else if (kind == R<u32>(Global(0x0689d4e0))) {
                W<u32>(s + 0x48ea4, 0xbf800000u);
            }
        } while (static_cast<u32>(CallA(0x013c8d70, R<u64>(s + 0x250), reinterpret_cast<u64>(&msg))) != 0);
    }
    if (const u64 m = msg; m != 0) {
        msg = 0;
        Release(m);
    }
}
} // namespace

namespace {
/// One glyph removed from its screen cell at `index`: the cell's array closes the gap (memmove), the glyph goes back to the free list
/// (+ 0x118) after its effects are released.
void SpGlyphFree(u64 s, u64 cell, u32 index, u64 g) {
    const u64 data = R<u64>(cell);
    CallA(0x024bf538, data + 8ull * index, data + 8ull * index + 8, u64{(R<u32>(cell + 8) - index) * 8u - 8u});
    W<u32>(cell + 8, R<u32>(cell + 8) - 1);
    W<u32>(g, 0);
    if (R<u8>(g + 0x206) != 0) {
        SpGlyphUnlink(g);
    }
    W<u32>(g + 0x208, 0);
    W<u8>(g + 0x206, 0);
    W<s32>(g + 0x130, -1);
    ArrayPush8(s + 0x118, g);
}
/// The glyphs of every screen cell step (states 1 wait, 2 shown, 3 fading, 4 dying) and are re-filed by position.
void SpGlyphsStep(u64 s, float dt) {
    for (u64 cell = s + 0x130; cell != s + 0x250; cell += 0x18) {
        s32 n = R<s32>(cell + 8);
        if (n <= 0) {
            continue;
        }
        for (s32 i = 0; i < n;) {
            const u64 g = R<u64>(R<u64>(cell) + 8ull * static_cast<u32>(i));
            sp_glyphs.fetch_add(1, std::memory_order_relaxed);
            bool step_anim = false; // 0x01c2d9a0 (the glyph's animation) before the re-filing
            bool freed = false;
            switch (R<u32>(g)) {
            case 1: {
                const float t = R<float>(g + 0xc) - dt;
                W<float>(g + 0xc, t);
                if (t > 0.f) {
                    if (R<u8>(g + 0x1f0) == 0) {
                        SpGlyphAnim(g, 1, 0x3f800000u);
                        SpGlyphFrame(g, 2, 1);
                    }
                } else {
                    W<u32>(g + 0x208, (R<s32>(g + 0x130) != 1 ? 1u : 0u) + 3u);
                    W<u8>(g + 0x206, 1);
                    W<u32>(g, 2);
                    if (R<u32>(g + 0x1f4) != 1) {
                        SpGlyphAnim(g, 1, 0x3f800000u);
                        SpGlyphFrame(g, 2, 1);
                    }
                }
                step_anim = true;
                break;
            }
            case 2: {
                CallA(0x01c2d9a0, dt, g);
                const float t = R<float>(g + 8) - dt;
                W<float>(g + 8, t);
                if (t > Gf(0x024f0598)) {
                    break;
                }
                const u64 fx = R<u64>(Global(0x06890e38));
                W<s32>(fx + 0x44, R<s32>(fx + 0x44) - 1);
                if (const s32 c = R<s32>(g + 0x594); c >= 0) {
                    SpArrayRemove(fx + 0x1c0 + 0x18ull * static_cast<u64>(c), g);
                    W<s32>(g + 0x594, -1);
                }
                W<u32>(g, 4);
                if (R<u8>(g + 0x206) != 0) {
                    SpGlyphUnlink(g);
                }
                W<u32>(g + 0x208, 0);
                W<u8>(g + 0x206, 0);
                SpGlyphAnim(g, 2, 0x40000000u);
                SpGlyphFrame(g, 4, 0);
                break;
            }
            case 3:
                if (R<u8>(g + 0x1f0) != 0) {
                    step_anim = true;
                } else {
                    SpGlyphFree(s, cell, static_cast<u32>(i), g);
                    freed = true;
                }
                break;
            case 4: {
                const float a = Gf(0x024f0570) + R<float>(g + 0x580);
                W<float>(g + 0x580, a);
                if (a > 0.f) {
                    step_anim = true;
                } else {
                    SpGlyphFree(s, cell, static_cast<u32>(i), g);
                    freed = true;
                }
                break;
            }
            default:
                break;
            }
            if (freed) {
                --n; // the same index holds the next glyph now
                if (i < n) {
                    continue;
                }
                break;
            }
            if (step_anim) {
                CallA(0x01c2d9a0, dt, g);
            }
            if (const s32 c = R<s32>(g + 0x594); c >= 0) {
                const s32 to = SpCell(g);
                if (to != c) {
                    SpArrayRemove(s + 0x258 + 0x18ull * static_cast<u64>(c), g);
                    ArrayPush8(s + 0x258 + 0x18ull * static_cast<u64>(to), g);
                    W<s32>(g + 0x594, to);
                }
            }
            ++i;
        }
    }
}
} // namespace

namespace {
/// The spell's speed kind steps (+ 0xb8 through the table 0x025af9a0) until one with a duration (+ 0xc4) other than 0: kind 0 duration
/// + 0x40 rates + 0x38 -> + 0x3c, kind 1 + 0x44 + 0x3c -> + 0x3c, kind 2 + 0x48 + 0x3c -> + 0x38, kind 3 + 0x4c + 0x38 -> + 0x38 (rates into
/// + 0xc8 / + 0xcc).
void SpNextSpeed(u64 s, float duration) {
    u32 kind = R<u32>(s + 0xb8);
    do {
        kind = R<u32>(Global(0x025af9a0) + 4ull * kind);
        W<u32>(s + 0xb8, kind);
        if (kind <= 3) {
            const u64 p = R<u64>(s + 0x48ea8);
            static constexpr u32 dur[4] = {0x40, 0x44, 0x48, 0x4c}, from[4] = {0x38, 0x3c, 0x3c, 0x38}, to[4] = {0x3c, 0x3c, 0x38, 0x38};
            duration = R<float>(p + dur[kind]);
            W<float>(s + 0xc4, duration);
            W<u32>(s + 0xc8, R<u32>(p + from[kind]));
            W<u32>(s + 0xcc, R<u32>(p + to[kind]));
        }
    } while (duration == 0.f || std::isnan(duration));
}
u8 SpByte255(float x) {
    return static_cast<u8>(static_cast<s32>(x * Gf(0x024f0574)));
}
/// The first glyph of a screen cell that 0x01c2e090 takes (it starts its fade): the spell's glyph count (+ 0xdc) drops and it leaves its
/// position cell.
bool SpTakeGlyph(u64 s, u64 g) {
    if (static_cast<u8>(CallA(0x01c2e090, g)) == 0) {
        return false;
    }
    W<s32>(s + 0xdc, R<s32>(s + 0xdc) - 1);
    if (const s32 c = R<s32>(g + 0x594); c >= 0) {
        SpArrayRemove(s + 0x258 + 0x18ull * static_cast<u64>(c), g);
        W<s32>(g + 0x594, -1);
    }
    return true;
}
/// Up to `limit` glyphs of cell k taken (limit counts down from the parameter's + 0x34 - 1, at least one left).
s32 SpTakeFromCell(u64 s, u32 k, s32 limit) {
    s32 taken = 0;
    const u64 cell = s + 0x130 + 0x18ull * k;
    const u32 n = R<u32>(cell + 8);
    if (limit < 2 || n == 0) {
        return 0;
    }
    --limit;
    for (u32 i = 0; i < n; ++i) {
        if (SpTakeGlyph(s, R<u64>(R<u64>(cell) + 8ull * i))) {
            ++taken;
            if (limit < 2) {
                break;
            }
            --limit;
        }
    }
    return taken;
}
/// The state machine step (+ 0xa4: 1 opening, 2 opening fade, 3 playing, 4 ending, 5 closing, 6 / 7 the dark dome, 8 its fade).
void SpStates(u64 s, float dt, s32 dc0) {
    const u64 fx = s + 0x98;
    const u64 p = R<u64>(s + 0x48ea8);
    s32 removed = 0; // edx / [rsp + 0x140] for 0x01c1d610
    switch (R<u32>(s + 0xa4)) {
    case 1: { // opening: the brightness (+ 0xf4) from + 0xf0 to 1 over the parameter's + 0x70
        const float t = R<float>(s + 0xa8) - dt;
        W<float>(s + 0xa8, t);
        float b = R<float>(s + 0xf0);
        if (t > 0.f) {
            b = ((Gf(0x024f056c) - b) * t) / R<float>(p + 0x70) + b;
            W<float>(s + 0xf4, b);
        } else {
            W<float>(s + 0xf4, b);
            W<u64>(s + 0xa4, 3);
            if (!(0.f < R<float>(s + 0x48e9c))) {
                CallA(0x01c1d420, fx);
                b = R<float>(s + 0xf4);
            }
            W<u32>(s + 0xbc, 0x3f800000u);
        }
        W<float>(R<u64>(s + 0x48e88) + 0x28, b);
        CallA(0x01c1d610, dt, fx, u64{static_cast<u32>(dc0)}, u64{0});
        return;
    }
    case 2: { // opening (fade): + 0x48e93 alpha from + 0xa8 / + 0x70
        TLG_C_PATH("a17_spell_state2", "spell {:#x} state 2", s);
        const float t = R<float>(s + 0xa8) - dt;
        W<float>(s + 0xa8, t);
        if (t > 0.f) {
            W<u8>(s + 0x48e93, SpByte255(t / R<float>(p + 0x70)));
        } else {
            W<u8>(s + 0x48e93, 0);
            W<u64>(s + 0xa4, 3);
            if (!(0.f < R<float>(s + 0x48e9c))) {
                CallA(0x01c1d420, fx);
            }
            W<u32>(s + 0xbc, 0x3f800000u);
        }
        CallA(0x01c1d610, dt, fx, u64{static_cast<u32>(dc0)}, u64{0});
        return;
    }
    case 3: { // playing: glyphs taken by the active cells (app + 0xe7c mask over the table 0x025b0300), the speed (+ 0xbc) runs
        W<float>(s + 0xa8, dt + R<float>(s + 0xa8));
        if (const float w = R<float>(s + 0x48e9c); !(0.f >= w)) {
            const float left = w - dt;
            W<float>(s + 0x48e9c, left);
            if (!(left > 0.f)) {
                CallA(0x01c1d420, fx);
            }
        }
        const u32 mask = R<u32>(R<u64>(Global(App)) + 0xe7c);
        s32 cells = 0;
        for (u32 k = 0; k < 12; ++k) {
            if ((R<u32>(Global(0x025b0300) + 4ull * k) & mask) == 0) {
                continue;
            }
            removed += SpTakeFromCell(s, k, R<s32>(R<u64>(s + 0x48ea8) + 0x34));
            ++cells;
        }
        if (cells > 0) {
            if (cells < R<s32>(s + 0xdc)) {
                // one glyph per active cell, from cells drawn at random by their glyph counts (prefix sums, rand() % total)
                u32 sums[12];
                u32 run = 0;
                for (u32 k = 0; k < 12; ++k) {
                    run += R<u32>(s + 0x138 + 0x18ull * k);
                    sums[k] = run;
                }
                u32 total = run;
                for (s32 j = 0; j < cells; ++j) {
                    const u32 r = static_cast<u32>(CallA(0x024bda48)) % total;
                    u32 k = 0;
                    while (k < 12 && !(r < sums[k])) {
                        ++k;
                    }
                    if (k == 12) {
                        continue;
                    }
                    const u64 cell = s + 0x130 + 0x18ull * k;
                    s32 got = 0;
                    for (u32 i = 0, n = R<u32>(cell + 8); i < n; ++i) {
                        if (SpTakeGlyph(s, R<u64>(R<u64>(cell) + 8ull * i))) {
                            got = 1;
                            if (j < cells - 1) {
                                --total;
                                for (u32 m = k; m < 12; ++m) {
                                    --sums[m];
                                }
                            }
                            break;
                        }
                    }
                    removed += got;
                }
            } else {
                // every cell: its glyphs taken (all but... the count's own limit), until the spell has none left
                for (u32 k = 0; k < 12; ++k) {
                    const u64 cell = s + 0x130 + 0x18ull * k;
                    s32 n = R<s32>(cell + 8);
                    if (n <= 0) {
                        continue;
                    }
                    s32 got = 0;
                    const u32 count = static_cast<u32>(n);
                    for (u32 i = 0; i < count; ++i) {
                        if (SpTakeGlyph(s, R<u64>(R<u64>(cell) + 8ull * i))) {
                            ++got;
                            if (n < 2) {
                                break;
                            }
                            --n;
                        }
                    }
                    removed += got;
                    if (R<s32>(s + 0xdc) <= 0) {
                        break;
                    }
                }
            }
        }
        if (R<s32>(s + 0xdc) == 0 && !(R<s32>(R<u64>(s + 0x48ea8) + 0x64) < 0)) {
            CallA(0x01c1d610, dt, fx, u64{static_cast<u32>(dc0)}, u64{static_cast<u32>(removed)});
            CallA(0x01c1c270, fx);
            W<u64>(s + 0xa4, 4);
            return;
        }
        const float t = dt + R<float>(s + 0xc0);
        W<float>(s + 0xc0, t);
        const float duration = R<float>(s + 0xc4);
        const float bc = R<float>(s + 0xbc);
        const float f = t / duration;
        if ((R<u32>(s + 0xb8) | 2) == 2) {
            if (!(f > Gf(0x024f056c))) {
                const float c8 = R<float>(s + 0xc8);
                W<float>(s + 0xbc, ((R<float>(s + 0xcc) - c8) * f + c8) * dt + bc);
            } else {
                W<float>(s + 0xbc, bc + dt * R<float>(s + 0xcc));
                W<float>(s + 0xc0, t - duration);
                SpNextSpeed(s, duration);
            }
        } else {
            W<float>(s + 0xbc, bc + dt * R<float>(s + 0xcc));
            if (f > Gf(0x024f056c)) {
                W<float>(s + 0xc0, t - duration);
                SpNextSpeed(s, duration);
            }
        }
        CallA(0x01c1d610, dt, fx, u64{static_cast<u32>(dc0)}, u64{static_cast<u32>(removed)});
        return;
    }
    case 4: { // ending: one glyph per cell taken until all 200 are back in the free list, then 5 (or 6 / 7 for the dome kinds)
        TLG_C_PATH("a17_spell_state4", "spell {:#x} state 4", s);
        for (u64 cell = s + 0x130; cell != s + 0x250; cell += 0x18) {
            for (u32 i = 0, n = R<u32>(cell + 8); i < n; ++i) {
                if (SpTakeGlyph(s, R<u64>(R<u64>(cell) + 8ull * i))) {
                    break;
                }
            }
        }
        W<u32>(s + 0xbc, 0);
        CallA(0x01c1d610, dt, fx, u64{static_cast<u32>(dc0)}, u64{0});
        // the world's tint back to 1 ([06832568] + 0x144) and the app's (+ 0x1b8) from the first of + 0x140 / + 0x148 / + 0x14c that is not 1
        const u64 g = R<u64>(Global(0x06832568));
        W<u32>(g + 0x144, 0x3f800000u);
        const float one = Gf(0x024f056c);
        const auto same = [one](float v) { return v == one || std::isnan(v); }; // ucomiss + jne: unordered counts as equal
        float v = R<float>(g + 0x140);
        if (same(v)) {
            v = R<float>(g + 0x148);
            if (same(v)) {
                v = R<float>(g + 0x14c);
                if (same(v)) {
                    v = one;
                }
            }
        }
        W<float>(R<u64>(Global(App)) + 0x1b8, v);
        if (R<u32>(s + 0x120) != 200) { // glyphs still out (the free list holds all 200 when done)
            return;
        }
        const u32 b0 = R<u32>(s + 0xb0);
        if ((b0 & ~1u) == 2) {
            W<u32>(s + 0xa4, (b0 != 2 ? 1u : 0u) | 6u);
            W<u32>(s + 0xa8, R<u32>(R<u64>(s + 0x48ea8) + 0x74));
            W<u32>(s + 0x48e90, 0xffffffffu);
            W<u32>(s + 0x48e94, 0x3f800000u);
            W<u8>(s + 0x48e93, 0);
        } else {
            W<u32>(s + 0xa4, 5);
            W<u32>(s + 0xa8, R<u32>(R<u64>(s + 0x48ea8) + 0x74));
        }
        CallA(0x01ad4610, Global(0x0258e412), u64{0}, u64{0}, u64{0}); // the Lua side told the spell ends
        return;
    }
    case 5: { // closing: brightness back from + 0xf0 to 1 over + 0x74
        TLG_C_PATH("a17_spell_state5", "spell {:#x} state 5", s);
        const float t = R<float>(s + 0xa8) - dt;
        W<float>(s + 0xa8, t);
        if (t > 0.f) {
            const float one = Gf(0x024f056c);
            const float b = ((R<float>(s + 0xf0) - one) * t) / R<float>(p + 0x74) + one;
            W<float>(s + 0xf4, b);
            W<float>(R<u64>(s + 0x48e88) + 0x28, b);
        } else {
            W<u32>(s + 0xa4, 9);
            W<u32>(s + 0xa8, 0);
            W<u16>(s + 0xa1, 0x100);
            W<u32>(s + 0x110, R<u32>(p + 0x90));
            W<u32>(R<u64>(s + 0x48e88) + 0x28, 0x3f800000u);
            W<u8>(s + 0x48e93, 0);
        }
        return;
    }
    case 6:
    case 7: {
        TLG_C_PATH("a17_spell_state6_7", "spell {:#x} state {}", s, R<u32>(s + 0xa4));
        const float t = R<float>(s + 0xa8) - dt;
        W<float>(s + 0xa8, t);
        if (t > 0.f) {
            float x = t / R<float>(p + 0x74);
            if (R<u32>(s + 0xa4) != 6) {
                W<u8>(s + 0x48e93, SpByte255(Gf(0x024f056c) - x));
            } else {
                const float y = Gf(0x024f0580) - R<float>(s + 0xfc);
                const float r = y + y * (x * Gf(0x024f0578) + Gf(0x024f057c));
                W<float>(s + 0x104, 0.f > r ? 0.f : r);
            }
        } else {
            const u32 hold = R<u32>(p + 0x78);
            W<u32>(s + 0x110, R<u32>(p + 0x90));
            CallA(0x01c1bfa0, fx);
            W<u32>(s + 0xa4, 8);
            W<u8>(s + 0xa0, 1);
            W<u32>(s + 0x10c, hold);
            W<u32>(s + 0xa8, hold);
            W<u8>(s + 0xa1, 0);
            W<u8>(s + 0x48e93, 0xff);
        }
        return;
    }
    case 8: {
        TLG_C_PATH("a17_spell_state8", "spell {:#x} state 8", s);
        const float t = R<float>(s + 0xa8) - dt;
        W<float>(s + 0xa8, t);
        if (t > 0.f) {
            W<u8>(s + 0x48e93, SpByte255(t / R<float>(s + 0x10c)));
        } else {
            W<u32>(s + 0xa4, 9);
            W<u32>(s + 0xa8, 0);
            W<u8>(s + 0xa2, 1);
            W<u8>(s + 0x48e93, 0);
        }
        return;
    }
    default:
        return;
    }
}
} // namespace

namespace {
/// A glyph's 9 corner points (x, y pairs): point i = (X1 b_i + X0 a_i + X2, Y1 b_i + Y0 a_i + Y2) over the glyph's screen frame
/// (X0, Y0 + 0x1b4 / + 0x1b8, X1, Y1 + 0x1c0 / + 0x1c4, X2, Y2 + 0x1cc / + 0x1d0) and the shape table a_i, b_i ([0689d5b0] + 8 i); points
/// 1..8 move by their effect offset (ox, oy) times the glyph style's scale ([0689dc00] + 0x40 style + 8 (i - 1)) times the screen scale.
/// Clamped (a glyph whose centre + 0x134 / + 0x138 is off the inner screen box): points 1..8 kept in [0689d560] .. [0689d56c].
void SpPoints(u64 g, float sx, float sy, const float* ox, const float* oy, bool clamp, float* out) {
    const float x0 = R<float>(g + 0x1b4), y0 = R<float>(g + 0x1b8), x1 = R<float>(g + 0x1c0), y1 = R<float>(g + 0x1c4);
    const float x2 = R<float>(g + 0x1cc), y2 = R<float>(g + 0x1d0);
    const u64 style = Global(0x0689dc00) + 0x40ull * R<u32>(g + 0x504);
    const float lo_x = R<float>(Global(0x0689d560)), lo_y = R<float>(Global(0x0689d564));
    const float hi_x = R<float>(Global(0x0689d568)), hi_y = R<float>(Global(0x0689d56c));
    for (u32 i = 0; i < 9; ++i) {
        const float a = R<float>(Global(0x0689d5b0) + 8ull * i), b = R<float>(Global(0x0689d5b4) + 8ull * i);
        float x = x1 * b + x0 * a + x2;
        float y = y1 * b + y0 * a + y2;
        if (i != 0) {
            x = x + R<float>(style + 8ull * (i - 1)) * ox[i - 1] * sx;
            y = y + R<float>(style + 8ull * (i - 1) + 4) * oy[i - 1] * sy;
            if (clamp) {
                x = lo_x <= x ? (x < hi_x ? x : hi_x) : lo_x;
                y = lo_y <= y ? (y < hi_y ? y : hi_y) : lo_y;
            }
        }
        out[2 * i] = x;
        out[2 * i + 1] = y;
    }
}
/// Whether the glyph's centre (+ 0x134, + 0x138) is off the box [0689d550] .. [0689d55c] (unordered counts as off, as the engine's jb).
bool SpOffBox(u64 g) {
    const float x = R<float>(g + 0x134), y = R<float>(g + 0x138);
    return !(x >= R<float>(Global(0x0689d550))) || x > R<float>(Global(0x0689d558)) || R<float>(Global(0x0689d554)) > y ||
           y > R<float>(Global(0x0689d55c));
}
/// The spell's picture: the background (SpellBackground material on + 0x48e80, the frame's time + 0x108, brightness + 0x104, dark or
/// tinted), every glyph (9-point quads, 0x01d303f0, or with effect weights 0x01d30540), and in states 2 / 7 / 8 a full-screen colour.
void SpDraw(u64 s) {
    const u64 app = R<u64>(Global(App));
    const u64 screen = R<u64>(R<u64>(app + 0xe8) + 0x40);
    const float scr_w = static_cast<float>(static_cast<u32>(screen)), scr_h = static_cast<float>(static_cast<u32>(screen >> 32));
    const float sx = scr_w * Gf(0x024f0584), sy = scr_h * Gf(0x024f0588);
    W<float>(Global(0x0689d560), sx * R<float>(Global(0x0689d540)));
    W<float>(Global(0x0689d564), sy * R<float>(Global(0x0689d544)));
    W<float>(Global(0x0689d568), sx * R<float>(Global(0x0689d548)));
    W<float>(Global(0x0689d56c), sy * R<float>(Global(0x0689d54c)));
    const u64 param = R<u64>(R<u64>(Global(0x06890e40)) + 0x30);
    const u64 list = UiList();
    const u8 tinted = R<u8>(s + 0xa3);
    u32 name = InternCreate(Global(0x025908ce), 0xf); // "SpellBackground"
    const float aspect = (scr_w / scr_h) * Gf(0x024f058c);
    const float time = R<float>(s + 0x108) * Gf(0x024f0590);
    alignas(16) float a[4] = {R<float>(s + 0x104), time, -0.3f, 0.5f};
    W<u32>(reinterpret_cast<u64>(a) + 8, 0xbe99999au);
    W<u32>(reinterpret_cast<u64>(a) + 12, 0x3f000000u);
    alignas(16) u32 b[4] = {};
    if (tinted != 0) {
        b[0] = 0x3f800000u;
        b[1] = R<u32>(param + 0x30);
    } else {
        b[0] = R<u32>(param + 0x30);
        b[1] = 0x3f800000u;
    }
    alignas(16) u32 name_slot[4] = {name, 0, 0, 0};
    CallA(0x01d2fd30, list, reinterpret_cast<u64>(name_slot), R<u64>(s + 0x48e80), u64{0}, reinterpret_cast<u64>(a), reinterpret_cast<u64>(b), time);
    NameUnref(name);
    const float half = Gf(0x024f058c);
    UiQuad(tinted != 0 ? 0xff636961u : 0xff000000u, 0.f, 0.f, scr_w, scr_h, half - aspect, 0.f, aspect + half, Gf(0x024f056c));
    UiMaterial(R<u64>(Global(0x0689d368)));
    if (const u64 d = R<u64>(UiList() + 0x18); d != 0) {
        W<u32>(d + 0x84, 1);
    }
    const float fade = Gf(0x024f056c) - R<float>(param + 0x30);
    for (u64 cell = s + 0x130; cell != s + 0x250; cell += 0x18) {
        for (u32 i = 0, n = R<u32>(cell + 8); i < n; ++i) {
            const u64 g = R<u64>(R<u64>(cell) + 8ull * i);
            W<float>(g + 0x1b4, sx * R<float>(g + 0x190));
            W<float>(g + 0x1b8, sy * R<float>(g + 0x194));
            W<u32>(g + 0x1bc, 0);
            W<float>(g + 0x1c0, sx * R<float>(g + 0x19c));
            W<float>(g + 0x1c4, sy * R<float>(g + 0x1a0));
            W<u32>(g + 0x1c8, 0);
            W<float>(g + 0x1cc, sx * R<float>(g + 0x1a8));
            W<float>(g + 0x1d0, sy * R<float>(g + 0x1ac));
            W<u32>(g + 0x1d4, 0x3f800000u);
            float ox[8], oy[8];
            for (u32 k = 0; k < 8; ++k) {
                ox[k] = R<float>(g + 0x258 + 0x48ull * k);
                oy[k] = R<float>(g + 0x25c + 0x48ull * k);
            }
            const u32 color = R<u32>(g + 0x1d8);
            const float u0 = R<float>(g + 0x1e0), v0 = R<float>(g + 0x1e4), u1 = R<float>(g + 0x1e8), v1 = R<float>(g + 0x1ec);
            alignas(16) float pts[18];
            const s32 effects = R<s32>(g + 0x20c);
            if (effects > 0 && R<u32>(g + 0x130) != 0) {
                alignas(16) float weights[9] = {};
                for (s32 j = 0; j < effects; ++j) {
                    const s32 idx = R<s32>(R<u64>(g + 0x510 + 8ull * static_cast<u32>(j)) + 4);
                    weights[idx + 1] = 30.f;
                    weights[R<s32>(Global(0x025b03e8) + 8ll * idx)] = 30.f;
                    weights[R<s32>(Global(0x025b03ec) + 8ll * idx)] = 30.f;
                }
                SpPoints(g, sx, sy, ox, oy, SpOffBox(g), pts);
                CallA(0x01d30540, u0, v0, u1, v1, UiList(), reinterpret_cast<u64>(pts), u64{color}, reinterpret_cast<u64>(weights));
                continue;
            }
            if (effects > 0) {
                // kind 0 with effects: an active even slot (kind + 0x220 + 0x90 k == 2) pulls its two neighbours' offsets by 0.3 of its own
                const float c = R<float>(Global(0x0251e3e0)); // 0.3 (both lanes)
                if (R<u32>(g + 0x220) == 2) {
                    ox[1] = ox[1] + ox[0] * c, oy[1] = oy[1] + oy[0] * R<float>(Global(0x0251e3e4));
                    ox[7] = ox[7] + ox[0] * c, oy[7] = oy[7] + oy[0] * R<float>(Global(0x0251e3e4));
                }
                if (R<u32>(g + 0x2b0) == 2) {
                    ox[1] = ox[1] + ox[2] * c, oy[1] = oy[1] + oy[2] * R<float>(Global(0x0251e3e4));
                    ox[3] = ox[3] + ox[2] * c, oy[3] = oy[3] + oy[2] * R<float>(Global(0x0251e3e4));
                }
                if (R<u32>(g + 0x340) == 2) {
                    const float k = Gf(0x024f0594);
                    ox[3] = ox[3] + k * ox[4], oy[3] = oy[3] + k * oy[4];
                    ox[5] = ox[5] + k * ox[4], oy[5] = oy[5] + k * oy[4];
                }
                if (R<u32>(g + 0x3d0) == 2) {
                    ox[5] = ox[5] + ox[6] * c, oy[5] = oy[5] + oy[6] * R<float>(Global(0x0251e3e4));
                    ox[7] = ox[7] + ox[6] * c, oy[7] = oy[7] + oy[6] * R<float>(Global(0x0251e3e4));
                }
            }
            SpPoints(g, sx, sy, ox, oy, SpOffBox(g), pts);
            const u32 alpha = static_cast<u32>(static_cast<s32>(static_cast<float>(static_cast<s32>(color >> 24)) * fade));
            CallA(0x01d303f0, u0, v0, u1, v1, UiList(), reinterpret_cast<u64>(pts), u64{(color & 0xffffffu) | (alpha << 24)});
        }
    }
    if (const u32 st = R<u32>(s + 0xa4); st < 9 && ((0x184u >> st) & 1) != 0) {
        const u64 tex = R<u64>(R<u64>(app + 0x38) + 0x30);
        UiMaterial(tex);
        UiQuad(R<u32>(s + 0x48e90), 0.f, 0.f, scr_w, scr_h, 0.f, 0.f, Gf(0x024f056c), Gf(0x024f056c));
    }
}
} // namespace

/// SpellSystem_Tick (0x01af8f20), whole body ours (A17 rest part 2): the wait (+ 0x110), the messages (chant, carry, ready, skin values),
/// and while a spell is on (+ 0xa0): the glyphs' step, the state machine and the picture; then the boy's skin material.
u64 PS4_SYSV_ABI SpellTick(u64 s, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("spell")) {
        return 0;
    }
    sp_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(R<u64>(R<u64>(Global(0x06832568)) + 0x100) + 0x30) == 0) {
        return 1ull << 63;
    }
    const float left = R<float>(s + 0x110) - R<float>(R<u64>(Global(App)) + 0x19c);
    W<float>(s + 0x110, left > 0.f ? left : 0.f);
    const u32 chant = SpStaticCreate(0x0689d520, 0x0689d528, 0x0258e3b5, 10); // "SpellChant"
    const u32 carry = SpStaticCreate(0x0689d530, 0x0689d538, 0x0258e3c0, 8);  // "BoyCarry"
    SpMessages(s, chant, carry);
    if (R<u8>(s + 0xa0) != 0) {
        sp_active.fetch_add(1, std::memory_order_relaxed);
        const float dt = R<float>(R<u64>(Global(App)) + 0x198);
        if (!(dt == 0.f || std::isnan(dt))) { // (ucomiss + je: unordered skips too)
            const s32 dc0 = R<s32>(s + 0xdc);
            W<float>(s + 0x108, dt + R<float>(s + 0x108));
            W<u32>(s + 0x48e74, 0);
            W<u32>(s + 0x48dd0, 0);
            SpGlyphsStep(s, dt);
            SpStates(s, dt, dc0);
        }
        SpDraw(s);
    } else {
        sp_idle.fetch_add(1, std::memory_order_relaxed);
    }
    // the boy's skin material (game/materials/SM_boya_skin_04): its + 0xb4 from + 0x48ea4, or from the effect world when negative
    if (const u64 mat = NamedOfClass(StaticName(0x06890e48, 0x06890e50, 0x02584fe7, 0x1e), 0x069a3a28); mat != 0) {
        sp_skin.fetch_add(1, std::memory_order_relaxed);
        float x = R<float>(s + 0x48ea4);
        if (0.f > x) {
            x = R<float>(R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0x108) + 0x38) + 0x50);
        }
        W<float>(mat + 0xb4, x);
    }
    return 1ull << 63;
}

/// OverlayScreenTick (0x0127a200), every state ours: 0 (nothing), 1 (fade list), 2 (loading screen), 3 (title logo), 4 (ending call), 5 / 6
/// (staff roll), 7 (spinner). States 3-6 are converted from the engine's code and not yet seen running (no test scene reaches them).
u64 PS4_SYSV_ABI OverlayTick(u64 o, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("overlay")) {
        return 0;
    }
    const u32 state = R<u32>(o + 0xfc);
    ov_runs.fetch_add(1, std::memory_order_relaxed);
    if (state == 4) {
        TLG_C_PATH("a17_overlay_state4", "overlay {:#x} state 4", o);
    }
    if (state == 3 || state == 4) {
        OvTimedPicture(o, state);
    } else if (state == 5 || state == 6) {
        OvStaffRoll(o, state);
    } else if (state == 1) {
        OvFadeList(o);
    } else if (state == 2) {
        OvLoading(o);
    } else if (state == 7) {
        OvSpinner(o, R<float>(R<u64>(Global(App)) + 0x18c));
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> fdc_runs{0}, fdc_steps{0};
/// The body's first component whose class chain reaches [068445e8] (read lock + 0x30 taken with rsi = 0), as 0x013d9f70 / 0x013da030 do.
u64 ShapeOf(u64 body) {
    const u64 wanted = R<u64>(Global(0x068445e8));
    CallA(0x0120d030, body + 0x30, u64{0});
    u64 shape = 0;
    for (u32 k = 0, n = R<u32>(body + 0x60); k < n; ++k) {
        const u64 c = R<u64>(R<u64>(body + 0x58) + 8ull * k);
        if (c == 0) {
            continue;
        }
        u64 cls = R<u64>(c + 0x18);
        bool hit = cls == wanted;
        while (!hit && cls != 0) {
            cls = R<u64>(cls);
            hit = cls == wanted;
        }
        if (hit) {
            shape = c;
            break;
        }
    }
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(body + 0x30)).fetch_sub(1);
    return shape;
}
/// One colour channel: (a + 0.5) + (b - a) * k, 0 when negative, else min(255) truncated.
u64 FadeChannel(u8 a, u8 b, float k) {
    const float fa = static_cast<float>(a);
    const float v = (fa + Gf(0x024ec06c)) + (static_cast<float>(b) - fa) * k;
    if (!(v >= 0.f)) {
        return 0;
    }
    const float m = v < Gf(0x024ec070) ? v : Gf(0x024ec070);
    return static_cast<u8>(static_cast<s32>(m));
}
/// ARGB from + c0 / + c1 and a float from + f0 / + f1, both blended by k: the 8 bytes written at the target's + 0x98.
u64 FadePack(u64 o, u32 c0, u32 c1, u32 f0, u32 f1, float k) {
    const float lo = R<float>(o + f0);
    const float v = (R<float>(o + f1) - lo) * k + lo;
    return FadeChannel(R<u8>(o + c0), R<u8>(o + c1), k) | FadeChannel(R<u8>(o + c0 + 1), R<u8>(o + c1 + 1), k) << 8 |
           FadeChannel(R<u8>(o + c0 + 2), R<u8>(o + c1 + 2), k) << 16 | FadeChannel(R<u8>(o + c0 + 3), R<u8>(o + c1 + 3), k) << 24 |
           u64{std::bit_cast<u32>(v)} << 32;
}
} // namespace
u64 PS4_SYSV_ABI FadeCallback(u64 o, u64 arg, u64, u64, u64, u64, u64, u64) {
    if (Off("fadecb")) {
        return 0;
    }
    fdc_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(o + 0x30) == 0) {
        return (1ull << 63) | 1;
    }
    const float dt = R<float>(arg);
    if (static_cast<u32>(CallA(0x013d9260, o)) == 0) {
        return (1ull << 63) | 1;
    }
    fdc_steps.fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(o + 0x38) != 0) {
        const u64 body = R<u64>(o + 0x28);
        const u64 shape = body != 0 ? ShapeOf(body) : 0;
        CallA(0x013d72e0, dt, R<u64>(o + 0x38), shape);
    }
    if (const u64 x = R<u64>(o + 0x40); x != 0) {
        CallA(0x013ddb90, dt, x);
    }
    const float f50 = R<float>(o + 0x50);
    const float time = f50 > Gf(0x024ec064) ? f50 : Gf(0x024ec064);
    W<float>(o + 0x50, time);
    float k = R<float>(o + 0x4c);
    const u32 mode = R<u32>(o + 0x48);
    bool step = false;
    if (mode == 0 && k > 0.f) {
        k = k - dt / time;
        step = true;
    } else if (mode == 1 && !(k >= Gf(0x024ec068))) {
        k = k + dt / time;
        step = true;
    }
    if (step) {
        W<float>(o + 0x4c, k);
        const float upper = k < Gf(0x024ec068) || k != k ? k : 1.f;
        k = k >= 0.f ? upper : 0.f;
        W<float>(o + 0x4c, k);
    }
    const u64 second = FadePack(o, 0x5c, 0x6c, 0x60, 0x70, k);
    if (const u64 t = R<u64>(o + 0x78); t != 0) {
        W<u64>(t + 0x98, FadePack(o, 0x54, 0x64, 0x58, 0x68, k));
    }
    if (const u64 t = R<u64>(o + 0x80); t != 0) {
        W<u64>(t + 0x98, second);
    }
    return (1ull << 63) | 1;
}

namespace {
std::atomic<u64> shc_runs{0}, shc_calls{0};
} // namespace
u64 PS4_SYSV_ABI ShapeCallback(u64 o, u64 arg, u64, u64, u64, u64, u64, u64) {
    if (Off("shapecb")) {
        return 0;
    }
    shc_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(o + 0x30) != 0) {
        const float v = R<float>(arg);
        if (static_cast<u32>(CallA(0x013d9260, o)) != 0 && R<u64>(o + 0x38) != 0) {
            const u64 body = R<u64>(o + 0x28);
            const u64 shape = body != 0 ? ShapeOf(body) : 0;
            shc_calls.fetch_add(1, std::memory_order_relaxed);
            CallA(0x013d8650, v, R<u64>(o + 0x38), shape);
        }
    }
    return (1ull << 63) | 1;
}

namespace {
std::atomic<u64> afx_runs{0}, afx_emitters{0}, afx_bursts{0}, afx_spawns{0};
/// The class chain of `o` (+ 0x18, parent at + 0) reaches the class in `class_global` (read now).
bool ChainHas(u64 o, u64 class_global) {
    const u64 wanted = R<u64>(Global(class_global));
    for (u64 c = R<u64>(o + 0x18);;) {
        if (c == wanted) {
            return true;
        }
        c = R<u64>(c);
        if (c == wanted) {
            return true;
        }
        if (c == 0) {
            return false;
        }
    }
}
/// Posts the Lua call object (vtable 026cfa80, 0x18 bytes: refs + 8, names + 0xc / + 0x10 / + 0x14) to the script queue [App + 0xd0], with
/// the thread allocator set to allocator 0 around the allocation, as the engine does.
/// `a_held`: the caller holds one more reference of `a` (an interned name), dropped here.
void PostLuaCall(u32 a, u32 b, u32 c, bool a_held = true) {
    const u64 queue = R<u64>(R<u64>(Global(App)) + 0xd0);
    const u64 names = Global(NameTableAt);
    const auto ref = [&](u32 id) { std::atomic_ref<s32>(*reinterpret_cast<s32*>(names + 0x20ull * id + 0x10)).fetch_add(1); };
    ref(a);
    ref(b);
    ref(c);
    const u64 tls = GuestTcb() - 0x40;
    const u64 zero = R<u64>(Global(0x069ac2c0));
    u64 saved = R<u64>(tls);
    if (saved == 0) {
        W<u64>(tls, zero);
        saved = zero;
    }
    W<u64>(tls, zero);
    const u64 call = CallA(0x024bd918, u64{0x18});
    W<u32>(call + 8, 0);
    W<u64>(call, Global(0x026cfa80));
    ref(a);
    W<u32>(call + 0xc, a);
    ref(b);
    W<u32>(call + 0x10, b);
    ref(c);
    W<u32>(call + 0x14, c);
    CallA(0x01d2c2b0, queue, call);
    if (const u32 refs = R<u32>(call + 8); refs == 0 || refs == 0xdeadc0deu) {
        VcallVoid(call, 0x8);
    }
    W<u64>(tls, saved);
    NameUnref(c);
    NameUnref(b);
    NameUnref(a);
    if (a_held) {
        NameUnref(a);
    }
}
} // namespace
/// Callback 0x018a4d30 (rdi = area effect owner, rsi = &dt): one message from + 0x240 picks a source (class [06885aa0]) and a scale object
/// (class [06883b28]); every emitter (+ 0x40, class [06883b20]) runs its cooldown, its spawn rate and, when a source is set, a new burst
/// (count and gap from the source's band); each spawn takes a random point on the emitter's quadric patch, makes a world object facing the
/// patch normal and hands it to the emitter's target (+ 0x268) and Lua AreaFx.fire. Returns 1.
u64 PS4_SYSV_ABI AreaFxEmitters(u64 o, u64 arg, u64, u64, u64, u64, u64, u64) {
    if (Off("areafx")) {
        return 0;
    }
    afx_runs.fetch_add(1, std::memory_order_relaxed);
    if ((R<u8>(o + 0x24) & 1) == 0) {
        return (1ull << 63) | 1;
    }
    const float dt = R<float>(arg);
    u64 msg = 0, source = 0, scale = 0;
    if (const u64 q = R<u64>(o + 0x240); q != 0 && static_cast<u32>(CallA(0x013c8d70, q, reinterpret_cast<u64>(&msg))) != 0) {
        source = NamedOfClass(R<u32>(msg + 0x14), 0x06885aa0);
        scale = NamedOfClass(R<u32>(msg + 0x10), 0x06883b28);
    }
    const u32 n = R<u32>(o + 0x48);
    const auto rnd = [] { return static_cast<float>(static_cast<s32>(CallA(0x024bda48))); };
    for (u32 i = 0; i != n; ++i) {
        const u64 e = R<u64>(R<u64>(o + 0x40) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
        if (e == 0 || !ChainHas(e, 0x06883b20) || (R<u8>(e + 0x264) & 2) != 0 || R<u64>(e + 0x268) == 0) {
            continue;
        }
        afx_emitters.fetch_add(1, std::memory_order_relaxed);
        if (const u32 f = R<u32>(e + 0x20); (f & 0x20) != 0) {
            W<u32>(e + 0x25c, R<u32>(e + 0x254));
            W<u32>(e + 0x20, f & ~0x20u);
        }
        const u32 count = R<u32>(e + 0x48);
        const u64 limit = R<u64>(e + 0x310);
        float cool;
        if (count < static_cast<u32>(limit)) {
            cool = R<float>(e + 0x240);
        } else {
            W<u32>(e + 0x240, static_cast<u32>(limit >> 32));
            cool = R<float>(e + 0x240);
        }
        if (cool > 0.f) {
            const float left = cool - dt;
            W<float>(e + 0x240, 0.f > left ? 0.f : left);
            continue;
        }
        if (const float rate = R<float>(e + 0x25c); !(0.f >= rate)) {
            const float v = rate * dt + R<float>(e + 0x260);
            const s64 whole = static_cast<s64>(v);
            W<u32>(e + 0x244, R<u32>(e + 0x244) + static_cast<u32>(whole));
            W<float>(e + 0x260, v - static_cast<float>(static_cast<u32>(whole)));
            const float drop = R<float>(e + 0x258);
            W<float>(e + 0x25c, rate - (0.f > drop ? 0.f : drop) * dt);
        }
        bool burst = source != 0;
        if (burst && R<u32>(e + 0x31c) != 0) {
            const u64 id = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(source, 0x80))(source);
            burst = R<u32>(id) == R<u32>(e + 0x31c);
        }
        if (burst) {
            afx_bursts.fetch_add(1, std::memory_order_relaxed);
            const u64 level = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(source, 0xa8))(source);
            const float s = R<float>(scale + 0x238) * R<float>(level);
            u32 band = static_cast<u32>(static_cast<s64>(s * Gf(0x024ef798)));
            if (band >= 3) {
                band = 3;
            }
            const float lo = R<float>(e + 0x280 + 4ull * band);
            const float span = R<float>(e + 0x270 + 4ull * band) - lo;
            const float r1 = rnd();
            W<u32>(e + 0x244, static_cast<u32>(static_cast<s64>((lo + Gf(0x024ef7a0)) + (Gf(0x024ef79c) * r1) * span)));
            const float glo = R<float>(e + 0x2a0 + 4ull * band);
            const float gspan = R<float>(e + 0x290 + 4ull * band) - glo;
            const float r2 = rnd();
            W<float>(e + 0x248, (r2 * Gf(0x024ef79c)) * gspan + glo);
            W<u32>(e + 0x24c, band);
            W<float>(e + 0x250, s);
        }
        if (R<u32>(e + 0x244) == 0) {
            continue;
        }
        if (const float gap = R<float>(e + 0x248); !(0.f >= gap)) {
            W<float>(e + 0x248, gap - dt);
            continue;
        }
        W<u32>(e + 0x244, R<u32>(e + 0x244) - 1);
        {
            const u32 b = R<u32>(e + 0x24c);
            const float hi = R<float>(e + 0x2b0 + 4ull * b), lo = R<float>(e + 0x2c0 + 4ull * b);
            const float r = rnd();
            W<float>(e + 0x248, ((hi - lo) * Gf(0x024ef79c)) * r + lo);
        }
        if (count >= static_cast<u32>(limit)) {
            continue;
        }
        if ((rnd() * Gf(0x024ef7a4) + Gf(0x024ef7a8)) > R<float>(e + 0x318)) {
            continue;
        }
        afx_spawns.fetch_add(1, std::memory_order_relaxed);
        // a random point on the patch: x, z in [-0.5, 0.5] scaled + offset, y from the quadric, then the emitter's matrix (+ 0x70..)
        const float u = Gf(0x024ef7a0) - rnd() * Gf(0x024ef79c);
        const float w = Gf(0x024ef7a0) - rnd() * Gf(0x024ef79c);
        const float z = w * R<float>(e + 0x308) + R<float>(e + 0x2fc);
        const float x = u * R<float>(e + 0x300) + R<float>(e + 0x2ec);
        const float z2 = z * z, x2 = x * x;
        const float y = ((x2 * R<float>(e + 0x2e0) + R<float>(e + 0x2e8)) * x) +
                        ((x2 * R<float>(e + 0x2e4) + z2 * R<float>(e + 0x2f4)) + ((z2 * R<float>(e + 0x2f0) + R<float>(e + 0x2f8)) * z));
        alignas(16) float pos[4];
        pos[0] = (y * R<float>(e + 0x80) + (x * R<float>(e + 0x70) + z * R<float>(e + 0x90))) + R<float>(e + 0xa0);
        pos[1] = (y * R<float>(e + 0x84) + (x * R<float>(e + 0x74) + z * R<float>(e + 0x94))) + R<float>(e + 0xa4);
        pos[2] = (y * R<float>(e + 0x88) + (x * R<float>(e + 0x78) + z * R<float>(e + 0x98))) + R<float>(e + 0xa8);
        pos[3] = 1.f;
        const float t = R<float>(e + 0x2dc);
        const float nx = (R<float>(e + 0x2d0) - R<float>(e + 0x80)) * t + R<float>(e + 0x80);
        const float ny = (R<float>(e + 0x2d4) - R<float>(e + 0x84)) * t + R<float>(e + 0x84);
        const float nz = (R<float>(e + 0x2d8) - R<float>(e + 0x88)) * t + R<float>(e + 0x88);
        const u32 w8c = R<u32>(e + 0x8c);
        const float sq = (nx * nx + nz * nz) + ny * ny;
        float inv = 0.f;
        if (sq + Gf(0x024ef7ac) > 0.f) {
            const float y0 = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
            inv = ((y0 * y0) * sq + Gf(0x024ef7b4)) * (y0 * Gf(0x024ef7b0));
        }
        const float dx = inv * nx, dy = inv * ny, dz = inv * nz;
        u32 key = 0;
        const u64 obj = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(0x069a1f80)), reinterpret_cast<u64>(&key), u64{0});
        W<u8>(obj + 0x16, R<u8>(obj + 0x16) | 1);
        CallA(0x01d1b720, obj, e, u64{0});
        alignas(16) float facing[8] = {};
        CallA(0x01272270, R<float>(Global(0x06883bd0)), R<float>(Global(0x06883bd4)), R<float>(Global(0x06883bd8)), dx, dy, dz,
              reinterpret_cast<u64>(facing));
        CallA(0x01d1e460, obj, reinterpret_cast<u64>(facing), reinterpret_cast<u64>(pos));
        VcallVoid(obj, 0x38);
        W<u8>(obj + 0x24, R<u8>(obj + 0x24) | 0x40);
        // the spawn message (0xb0 bytes, as the engine's listeners read it)
        alignas(32) u8 m[0xb0] = {};
        const u64 mm = reinterpret_cast<u64>(m);
        W<u32>(mm + 0x58, 0xffffffffu);
        W<u32>(mm + 0x98, ThreadAllocatorIndex());
        SwapRef(mm, obj);
        SwapRef(mm + 8, 0);
        std::memcpy(m + 0x10, pos, 16);
        W<float>(mm + 0x20, dx);
        W<float>(mm + 0x24, dy);
        W<float>(mm + 0x28, dz);
        W<u32>(mm + 0x2c, w8c);
        W<u32>(mm + 0x30, R<u32>(e + 0x250));
        SwapRef(mm + 0x40, obj);
        SwapRef(mm + 0x48, obj);
        W<u64>(mm + 0x70, R<u64>(e + 0x320));
        W<u64>(mm + 0x78, R<u64>(e + 0x328));
        W<u32>(mm + 0x80, R<u32>(e + 0x330));
        const u64 target = R<u64>(e + 0x268);
        const u32 listeners = R<u32>(target + 0x30);
        bool deliver = true;
        if (listeners != 0) {
            bool any_set = false, any_clear = false;
            for (u32 k = 0; k != listeners; ++k) {
                const u64 l = R<u64>(R<u64>(target + 0x28) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k))));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64)>(Vcall(l, 0x28))(l, R<u32>(R<u64>(Global(App)) + 0x1a8), R<u64>(mm));
                if (R<u32>(R<u64>(R<u64>(target + 0x28) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k)))) + 0x48) != 0) {
                    any_set = true;
                } else {
                    any_clear = true;
                }
            }
            deliver = any_set && !(any_clear && (R<u32>(target + 0x24) & 2) != 0);
        }
        if (deliver && (R<u32>(target + 0x24) & 1) == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(target, 0x28))(target, mm);
        }
        if (const u64 owner = R<u64>(e + 0x38); owner != 0) {
            const u32 fire = InternFixed(Global(0x02577542), 0xb); // "AreaFx.fire"
            PostLuaCall(fire, R<u32>(e + 0xc), R<u32>(R<u64>(e + 0x38) + 0x210));
        }
        CallA(0x012a37d0, mm);
    }
    if (const u32 mode = R<u32>(o + 0x238); mode == 1 || mode == 2) {
        u32 key = 0;
        const u64 x = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(mode == 1 ? 0x06883b20 : 0x06883b28)), reinterpret_cast<u64>(&key),
                            u64{0});
        CallA(0x01d1b720, x, o, u64{0});
        W<u32>(o + 0x238, 0);
    }
    if (n != R<u32>(o + 0x23c)) {
        CallA(0x018a40d0, o);
    }
    if (msg != 0) {
        const u64 m = msg;
        msg = 0;
        Release(m);
    }
    return (1ull << 63) | 1;
}

namespace {
std::atomic<u64> pr_hits[4]{};
template <int I>
u64 PS4_SYSV_ABI CountProbe(u64, u64, u64, u64, u64, u64, u64, u64) {
    pr_hits[I].fetch_add(1, std::memory_order_relaxed);
    return 0;
}
} // namespace
namespace {
std::atomic<u64> sw_runs{0}, sw_steps{0}, sw_syncs{0}, sw_hits{0}, sw_inverses{0};
float Rsqrt(float x) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
}
/// sqrt as the engine writes it: 0 when sq == 0, else ((y*y)*sq - 3) * ((y*-0.5)*sq) with y = rsqrtss(sq)
float SwLen(float sq) {
    const float y = Rsqrt(sq);
    const float a = (y * y) * sq + Gf(0x024f1d3c);
    const float b = (y * Gf(0x024f1d40)) * sq;
    return sq == 0.f ? 0.f : a * b;
}
/// 1/sqrt by one Newton step: ((y*y)*sq - 3) * (y*-0.5)
float SwInv(float sq) {
    const float y = Rsqrt(sq);
    return ((y * y) * sq + Gf(0x024f1d3c)) * (y * Gf(0x024f1d40));
}
/// ucomiss + jne / je: "differs" only when ordered and not equal
bool Differs(float a, float b) {
    return a < b || a > b;
}
float Neg(float x) {
    return std::bit_cast<float>(std::bit_cast<u32>(x) ^ 0x80000000u);
}
/// A function-local static name of the engine (__cxa_guard): made with the engine's guard calls when still unset.
u32 StaticName(u64 guard, u64 var, u64 text, u32 length) {
    if (R<u8>(Global(guard)) == 0 && static_cast<u32>(CallA(0x024bd958, Global(guard))) != 0) {
        const u32 id = InternFixed(Global(text), length);
        W<u32>(Global(var), id);
        CallA(0x024bd8c8, Global(0x012086b0), Global(var), Global(0x027040d0));
        CallA(0x024bd8e8, Global(guard));
    }
    return R<u32>(Global(var));
}
/// The world's object lock (App + 0x108): + 0x23c read count unless this thread owns it (+ 0x248).
void WorldObjectEnter(bool enter) {
    const u64 w = R<u64>(R<u64>(Global(App)) + 0x108);
    if (CallA(PthreadSelf) != R<u64>(w + 0x248)) {
        if (enter) {
            CallA(0x0120d030, w + 0x23c);
        } else {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(w + 0x23c)).fetch_sub(1);
        }
    }
}
} // namespace

static u64 SwingBody(u64 o, float dt);
/// Callback 0x01e68040 (rdi = swing, xmm0 = dt): a hanging object (chain, rope, bell) swung by its holder's motion, wind and gravity.
u64 PS4_SYSV_ABI SwingTick(u64 o, u64, u64, u64, u64, u64, u64, u64 caller_rsp) {
    if (Off("swing")) {
        return 0;
    }
    // the swing hit Lua names are function statics: the first use is left to the engine
    sw_runs.fetch_add(1, std::memory_order_relaxed);
    return SwingBody(o, R<float>(caller_rsp - 224)); // xmm0 saved by the call stub
}
static u64 SwingBody(u64 o, float dt) {
    const u64 L = R<u64>(o + 0x170);
    if (L == 0) {
        return 1ull << 63;
    }
    const u64 body = R<u64>(o + 0x28);
    float w300;
    // 1. first frame (+ 0xfc == -1, NaN counts as equal): the body's pose is taken as the rest pose
    if (!Differs(Gf(0x024f1d24), R<float>(o + 0xfc))) {
        std::memcpy(reinterpret_cast<void*>(o + 0x190), reinterpret_cast<const void*>(body + 0xf0), 16);
        std::memcpy(reinterpret_cast<void*>(o + 0x180), reinterpret_cast<const void*>(body + 0x110), 16);
        std::memcpy(reinterpret_cast<void*>(o + 0x1b0), reinterpret_cast<const void*>(body + 0x140), 16);
        W<u32>(o + 0x110, 0);
        W<u32>(o + 0x114, 0);
        std::memset(reinterpret_cast<void*>(o + 0xf0), 0, 16);
        std::memcpy(reinterpret_cast<void*>(o + 0x100), reinterpret_cast<const void*>(Global(0x02528700)), 16);
        W<float>(o + 0x118, 1.f);
        W<float>(o + 0x11c, 1.f);
        std::memcpy(reinterpret_cast<void*>(o + 0x120), reinterpret_cast<const void*>(o + 0x190), 16);
        std::memcpy(reinterpret_cast<void*>(o + 0x130), reinterpret_cast<const void*>(body + 0x70), 0x40);
        w300 = 0.f;
        if ((R<u32>(o + 0x178) & 4) != 0) {
            W<u8>(o + 0x36, R<u8>(o + 0x36) | 1);
            W<u32>(o + 0x1a0, 0);
            W<u32>(o + 0x1c0, 0x3dcccccdu);
            W<u32>(o + 0x94, 0x3f000000u);
        }
    } else {
        w300 = R<float>(o + 0xfc);
    }
    const u32 flags = R<u32>(o + 0x178);
    u64 M = body;
    if ((flags & 2) != 0) {
        M = R<u64>(body + 0x38);
        if (M == 0) {
            M = body;
        }
    }
    if (!(dt > 0.f) || (flags & 1) != 0) {
        // 2. paused: the body is put back on the stored pose
        sw_syncs.fetch_add(1, std::memory_order_relaxed);
        if (Differs(R<float>(body + 0xf0), R<float>(o + 0x190)) || Differs(R<float>(body + 0xf4), R<float>(o + 0x194)) ||
            Differs(R<float>(body + 0xf8), R<float>(o + 0x198))) {
            std::memcpy(reinterpret_cast<void*>(body + 0xf0), reinterpret_cast<const void*>(o + 0x190), 16);
            W<u8>(body + 0x20, R<u8>(body + 0x20) | 1);
        }
        if (Differs(R<float>(body + 0x110), R<float>(o + 0x180)) || Differs(R<float>(body + 0x114), R<float>(o + 0x184)) ||
            Differs(R<float>(body + 0x118), R<float>(o + 0x188)) || Differs(R<float>(body + 0x11c), R<float>(o + 0x18c))) {
            std::memcpy(reinterpret_cast<void*>(body + 0x110), reinterpret_cast<const void*>(o + 0x180), 16);
            W<u8>(body + 0x20, R<u8>(body + 0x20) | 1);
        }
    } else {
        sw_steps.fetch_add(1, std::memory_order_relaxed);
        // 3. state in
        float s2f0 = R<float>(o + 0xf8);
        const float wind = R<u64>(o + 0xe8) != 0 ? R<float>(R<u64>(o + 0xe8)) : 0.f;
        const float L40 = R<float>(L + 0x40);
        const u32 keep10c = R<u32>(o + 0x10c), keep11c = R<u32>(o + 0x11c);
        const float o110 = R<float>(o + 0x110), o114 = R<float>(o + 0x114), o118 = R<float>(o + 0x118);
        const float o100 = R<float>(o + 0x100), o104 = R<float>(o + 0x104), o108 = R<float>(o + 0x108);
        const float prev0 = R<float>(o + 0x120), prev1 = R<float>(o + 0x124), prev2 = R<float>(o + 0x128);
        s32 seg = static_cast<s32>(R<float>(o + 0xf0));
        const float pos40 = R<float>(o + 0xf4);
        CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
        WorldObjectEnter(true);
        CallA(0x01d1b320, body);
        WorldObjectEnter(false);
        {
            const u64 w = R<u64>(R<u64>(Global(App)) + 0x108);
            if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(w + 0x240)).fetch_sub(1) == 1) {
                W<u64>(w + 0x248, 0);
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(w + 0x23c)).exchange(0);
            }
        }
        const float gust = wind * Gf(0x024f1d28);
        {
            const u64 ct = R<u64>(Global(ClassTable));
            W<s32>(ct + 0x201038, R<s32>(ct + 0x201038) - 1);
            if (R<s32>(ct + 0x201038) == 0) {
                W<u64>(ct + 0x201030, 0);
                CallA(0x024bdbb8, ct + 0x201028);
            }
        }
        // 4. the holder's matrix (rows a, b, c, t; a / c swapped by flag 2) and its inverse by cofactors
        const auto row = [&](u32 at, float* r) { std::memcpy(r, reinterpret_cast<const void*>(M + at), 16); };
        float a[4], b[4], c[4], t[4];
        const bool f2 = (R<u8>(o + 0x178) & 2) != 0;
        row(f2 ? 0x70 : 0x90, a);
        row(0x80, b);
        row(f2 ? 0x90 : 0x70, c);
        row(0xa0, t);
        const float k0 = c[3] * a[2] - c[2] * a[3], k1 = c[3] * b[2] - c[2] * b[3];
        const float p0 = a[2] * t[3] - a[3] * t[2], p1 = b[2] * t[3] - b[3] * t[2];
        const float q0 = a[2] * b[3] - a[3] * b[2], q1 = c[2] * t[3] - c[3] * t[2];
        const float r0 = (q0 * t[1] - p0 * b[1]) + a[1] * p1;
        const float r1 = (q1 * b[1] - p1 * c[1]) + t[1] * k1;
        const float r2 = (k0 * t[1] - p0 * c[1]) + q1 * a[1];
        const float r3 = (k1 * a[1] + q0 * c[1]) - k0 * b[1];
        const float e0 = r0 * c[0] + r1 * a[0], e1 = r2 * b[0] + r3 * t[0];
        const float det = e0 - e1;
        const float absdet = 0.f < det ? det : e1 - e0;
        const float mn = gust < Gf(0x024f1d2c) ? gust : Gf(0x024f1d2c);
        const float W8 = gust < Gf(0x024f1d68) ? 0.f : mn;
        float P0, P1, A, B0, B1, C, D, E0, E1;
        if (!(absdet <= Gf(0x024f1d30))) {
            sw_inverses.fetch_add(1, std::memory_order_relaxed);
            const float inv = Gf(0x024f1d2c) / det, ninv = Gf(0x024f1d34) - inv;
            const float u0 = a[0] * t[1] - a[1] * t[0], u1 = c[1] * b[0] - c[0] * b[1];
            const float v0 = c[1] * a[0] - c[0] * a[1], v1 = t[1] * b[0] - t[0] * b[1];
            const float w0 = c[0] * t[1] - c[1] * t[0], w1 = a[0] * b[1] - a[1] * b[0];
            P0 = inv * r0;
            P1 = inv * r1;
            A = ninv * r2;
            C = ((q1 * b[0] - c[0] * p1) + t[0] * k1) * ninv;
            B0 = inv * ((t[0] * k0 + q1 * a[0]) - p0 * c[0]);
            B1 = ((q0 * t[0] + a[0] * p1) - p0 * b[0]) * ninv;
            D = inv * ((t[3] * u1 - v1 * c[3]) + w0 * b[3]);
            E0 = ((w0 * a[3] + v0 * t[3]) - u0 * c[3]) * ninv;
            E1 = ((w1 * t[3] + v1 * a[3]) - u0 * b[3]) * inv;
        } else {
            P0 = Gf(0x069f35e8);
            P1 = Gf(0x069f35e0);
            A = Gf(0x069f35e4);
            C = Gf(0x069f35f0);
            B0 = Gf(0x069f35f4);
            B1 = Gf(0x069f35f8);
            D = Gf(0x069f3600);
            E0 = Gf(0x069f3604);
            E1 = Gf(0x069f3608);
        }
        // 5. Lua Swing.Hit.enter / leave when the hit bit (+ 0x9c bit 3) changed
        if ((R<u8>(o + 0x36) & 2) != 0) {
            if (((R<u32>(o + 0x1a4) ^ R<u32>(o + 0x9c)) & 8) != 0) {
                sw_hits.fetch_add(1, std::memory_order_relaxed);
                const u32 name = (R<u32>(o + 0x9c) & 8) != 0 ? StaticName(0x069f38e8, 0x069f38f0, 0x02598ca3, 0xf)
                                                              : StaticName(0x069f38f8, 0x069f3900, 0x02598cb3, 0xf);
                PostLuaCall(name, R<u32>(o + 0xc), 0, false);
            }
            W<u32>(o + 0x1a4, R<u32>(o + 0x9c));
        }
        // 6. the stored rows g, h, j (+ 0x130..) in the holder's frame
        float g[4], h[4], j[4];
        std::memcpy(g, reinterpret_cast<const void*>(o + 0x130), 16);
        std::memcpy(h, reinterpret_cast<const void*>(o + 0x140), 16);
        std::memcpy(j, reinterpret_cast<const void*>(o + 0x150), 16);
        const float s_h = h[1] * B0 + (h[0] * A + h[2] * E0);
        const float hv0 = h[0] * P0 + (h[1] * B1 + h[2] * E1);
        const float hv1 = h[0] * P1 + (h[1] * C + h[2] * D);
        const float s_j = j[0] * P1 + (j[1] * C + j[2] * D);
        const float jv0 = j[0] * A + (j[1] * B0 + j[2] * E0);
        const float jv1 = j[0] * P0 + (j[1] * B1 + j[2] * E1);
        W<u8>(o + 0x36, R<u8>(o + 0x36) | 4);
        const float om = Gf(0x024f1d2c) - W8;
        const float o80 = R<float>(o + 0x80);
        const float x2 = (o80 * R<float>(o + 0x60)) * om, x4 = (o80 * R<float>(o + 0x64)) * om, x1 = (o80 * R<float>(o + 0x68)) * om;
        const float gx = (x4 * B0 + x2 * A) + x1 * E0;
        const float gy = (x4 * B1 + x2 * P0) + x1 * E1;
        const float gz = (x4 * C + x2 * P1) + x1 * D;
        const float d0 = t[0] - prev0, d1 = t[1] - prev1, d2 = t[2] - prev2;
        const float dz = P1 * d0 + (C * d1 + D * d2);
        const float dx = A * d0 + (B0 * d1 + E0 * d2);
        const float dy = P0 * d0 + (B1 * d1 + E1 * d2);
        const float f1a0 = (0.f < W8 ? W8 : Gf(0x024f1d2c)) * R<float>(o + 0x1a0);
        const float ddx = dx * f1a0, ddy = dy * f1a0, ddz = f1a0 * dz;
        // 7. the push along the holder's limits (L + 0x5c..0x70)
        float fx = 0.f, fy = 0.f, fz = 0.f;
        const float leng = SwLen(gz * gz + (gx * gx + gy * gy));
        if (leng > 0.f) {
            const float inv = Gf(0x024f1d2c) / leng;
            const float mg0 = Neg(g[0]), mg1 = Neg(g[1]), mg2 = Neg(g[2]);
            const float gyy = (mg0 * P0) + ((mg1 * B1) + (mg2 * E1));
            const float gxx = (B0 * mg1) + ((mg0 * A) + (E0 * mg2));
            const float gzz = (mg0 * P1) + ((C * mg1) + (mg2 * D));
            const float nz = inv * gz, nx = inv * gx, ny = inv * gy;
            const float dotg = (nx * gxx + nz * gzz) + ny * gyy;
            const float kg = 0.f < dotg ? R<float>(L + 0x68) : Neg(R<float>(L + 0x5c));
            const float doth = (nx * s_h + nz * hv1) + ny * hv0;
            const float kh = 0.f < doth ? R<float>(L + 0x6c) : Neg(R<float>(L + 0x60));
            const float dotj = (nx * jv0 + nz * s_j) + ny * jv1;
            const float kj = 0.f < dotj ? R<float>(L + 0x70) : Neg(R<float>(L + 0x64));
            const float F = (kh * doth + kg * dotg) + kj * dotj;
            fx = F * gx;
            fy = F * gy;
            fz = F * gz;
        }
        const float lenF = SwLen(fz * fz + (fy * fy + fx * fx));
        // 8. the swing segment (L + 0x28 table: + 0x7c threshold, + 0x80 time) and its position
        const u64 arr = R<u64>(L + 0x28);
        const auto entry = [&](s32 k) { return R<u64>(arr + 8ull * static_cast<u64>(static_cast<s64>(k))); };
        bool check_down = seg > 0;
        if (!check_down) {
            const u64 e = entry(seg + 1);
            if (lenF >= R<float>(e + 0x7c)) {
                w300 = R<float>(e + 0x80);
                s2f0 = 0.f;
                if (seg >= 0) {
                    seg = 1;
                    check_down = true;
                } else {
                    ++seg;
                }
            }
        }
        if (check_down) {
            const u64 e = entry(seg - 1);
            if (!(lenF > R<float>(e + 0x7c))) {
                w300 = R<float>(e + 0x80);
                --seg;
                s2f0 = 0.f;
            }
        }
        const float fi = static_cast<float>(seg);
        float pos;
        if (w300 > 0.f && !(s2f0 > w300)) {
            const float r = s2f0 / w300;
            s2f0 = s2f0 + dt;
            pos = ((r * dt) * (fi - pos40)) + pos40;
        } else {
            pos = fi;
        }
        const float B98_0 = B0 * Gf(0x02528710), B98_1 = B1 * Gf(0x02528714), C98 = C * Gf(0x024f1d38);
        const s32 n = static_cast<s32>(pos);
        const float frac = n <= 1 ? pos - static_cast<float>(n) : 0.f;
        const float om2 = Gf(0x024f1d2c) - frac;
        const u64 ea = entry(n % 2), eb = entry((n + 1) % 2);
        const auto part_a = [&](u32 at) { return om2 * R<float>(ea + at); };
        const auto part_b = [&](u32 at) { return frac * R<float>(eb + at); };
        const auto lerp = [&](u32 at) { return part_b(at) + part_a(at); };
        const float l38 = lerp(0x38), l40 = lerp(0x40), l44 = lerp(0x44), l48 = lerp(0x48), l50 = lerp(0x50);
        const float c38 = (l38 * om) + W8 * Gf(0x024f1d44);
        const float c40 = (l40 * om) + W8 * Gf(0x024f1d44);
        const float l48W = l48 * W8;
        // 9. velocities: vx / va (o + 0x104 / 0x108 / 0x100) about h, wx / wy / wz (o + 0x114 / 0x118 / 0x110) about j
        const float vx = ((o104 - ddx) + ((c40 * c38) + fx) * dt) * l44;
        const float va0 = l44 * ((o108 - ddy) + dt * fy);
        const float va1 = l44 * ((o100 - ddz) + dt * fz);
        const float dot = (va0 * hv0 + va1 * hv1) + vx * s_h;
        float vx2 = vx - dot * s_h, va0b = va0 - dot * hv0, va1b = va1 - dot * hv1;
        const float px = vx2 * dt + s_h * L40;
        const float pa0 = dt * va0b + hv0 * L40, pa1 = dt * va1b + hv1 * L40;
        const float wx = ((o114 - ddx) + dt * (l48W * B98_0 + fx)) * l44;
        const float wy = ((o118 - ddy) + dt * (l48W * B98_1 + (c38 + fy))) * l44;
        const float wz = ((o110 - ddz) + (l48W * C98 + fz) * dt) * l44;
        const float dotw = (wx * jv0 + wz * s_j) + wy * jv1;
        float wz2 = wz - dotw * s_j;
        float wx2 = wx - dotw * jv0;
        const float wy2 = wy - dotw * jv1;
        const float qz = wz2 * dt + s_j * L40, qx = dt * wx2 + jv0 * L40, qy = dt * wy2 + jv1 * L40;
        const float iq = SwInv((qx * qx + qz * qz) + qy * qy);
        const float nqz = iq * qz, nqx = iq * qx, nqy = iq * qy;
        const float ec0 = nqx * pa0 - nqy * px, ec1 = nqy * pa1 - nqz * pa0, ec2 = nqz * px - nqx * pa1;
        const float ie = SwInv(ec1 * ec1 + (ec0 * ec0 + ec2 * ec2));
        const float ne2 = ie * ec2, ne0 = ie * ec0, ne1 = ie * ec1;
        const float m170 = ne1 * nqy - ne2 * nqx;
        const float m160 = ne2 * nqz - ne0 * nqy;
        const float m358 = ne0 * nqx - ne1 * nqz;
        // 10. angles, the segment limits (+ 0x50..0x68) and the bounce (+ 0x70)
        float pitch;
        float yawr, rollr;
        if (m358 > Gf(0x024f1d48)) {
            if (!(m358 >= Gf(0x024f1d50))) {
                const float as = reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(0x024bda88))(ne1 * nqz - ne0 * nqx);
                yawr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(0x024bda18))(Neg(ne2), nqy);
                rollr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(0x024bda18))(m170, m160);
                pitch = as * Gf(0x024f1d58);
            } else {
                yawr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(0x024bda18))(Neg(ne2), nqy);
                rollr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(0x024bda18))(m170, m160);
                pitch = Gf(0x024f1d54);
            }
        } else {
            yawr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(0x024bda18))(Neg(ne2), nqy);
            rollr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(0x024bda18))(m170, m160);
            pitch = Gf(0x024f1d4c);
        }
        const float l54 = lerp(0x54), l70 = lerp(0x70);
        float yaw = Gf(0x024f1d58) * yawr;
        if (l50 > pitch) {
            pitch = l50;
            wx2 = Neg(l70 * wx2);
        } else if (const float l60 = lerp(0x60); !(l60 >= pitch)) {
            pitch = l60;
            wx2 = Neg(l70 * wx2);
        }
        const float l58 = lerp(0x58);
        float roll = rollr * Gf(0x024f1d58);
        if (l54 > yaw) {
            yaw = l54;
            wz2 = Neg(l70 * wz2);
        } else if (const float l64 = lerp(0x64); !(l64 >= yaw)) {
            yaw = l64;
            wz2 = Neg(l70 * wz2);
        }
        bool bounce = false;
        if (l58 > roll) {
            roll = l58;
            bounce = true;
        } else if (const float l68 = lerp(0x68); !(l68 >= roll)) {
            roll = l68;
            bounce = true;
        }
        if (bounce) {
            const float k = Neg(l70);
            va1b = va1b * k;
            vx2 = vx2 * k;
            va0b = va0b * k;
        }
        const auto fsin = [](float x, u32 cosine) {
            return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(0x024bda08))(x, cosine, 0);
        };
        const float pr = pitch * Gf(0x024f1d5c), yr = yaw * Gf(0x024f1d5c), rr = roll * Gf(0x024f1d5c);
        const float sp = fsin(pr, 0), cp = fsin(pr, 1), sy = fsin(yr, 0), cy = fsin(yr, 1), sr = fsin(rr, 0), cr = fsin(rr, 1);
        const float R00 = cr * cy + sr * (sy * sp);
        const float R01 = cr * (sy * sp) - sr * cy;
        const float R02 = sy * cp;
        const float X3 = sr * (cy * sp) - cr * sy;
        const float X4 = cr * (cy * sp) + sr * sy;
        const float crcp = cr * cp, srcp = sr * cp, cycp = cy * cp, nsp = Neg(sp);
        alignas(16) float rows[16];
        for (u32 k = 0; k < 4; ++k) {
            rows[k] = (R01 * b[k] + R00 * a[k]) + R02 * c[k];
            rows[4 + k] = crcp * b[k] + (srcp * a[k] + c[k] * nsp);
            rows[8 + k] = (X4 * b[k] + X3 * a[k]) + (cycp * c[k] + 0.f * t[k]);
            rows[12 + k] = t[k];
        }
        // 11. state out
        W<float>(o + 0x100, va1b);
        W<float>(o + 0x104, vx2);
        W<float>(o + 0x108, va0b);
        W<u32>(o + 0x10c, keep10c);
        W<float>(o + 0x110, wz2);
        W<float>(o + 0x114, wx2);
        W<float>(o + 0x118, wy2);
        W<u32>(o + 0x11c, keep11c);
        std::memcpy(reinterpret_cast<void*>(o + 0x120), t, 16);
        W<float>(o + 0xf0, fi);
        W<float>(o + 0xf4, pos);
        W<float>(o + 0xf8, s2f0);
        W<float>(o + 0xfc, w300);
        std::memcpy(reinterpret_cast<void*>(o + 0x130), rows, 64);
        // 12. the body's rotation: the rows' quaternion blended into + 0x1b0 by + 0x1c0
        alignas(16) float mat[16];
        if ((R<u8>(o + 0x178) & 2) != 0) {
            std::memcpy(mat, rows, 64);
        } else {
            std::memcpy(mat, rows + 8, 16);
            std::memcpy(mat + 4, rows + 4, 16);
            std::memcpy(mat + 8, rows, 16);
            std::memcpy(mat + 12, rows + 12, 16);
        }
        alignas(16) float q[4], place[4];
        CallA(0x012705b0, reinterpret_cast<u64>(q), reinterpret_cast<u64>(mat));
        std::memcpy(place, t, 16);
        float Q0[4];
        std::memcpy(Q0, reinterpret_cast<const void*>(o + 0x1b0), 16);
        const float alpha = R<float>(o + 0x1c0);
        const float qdot = (Q0[1] * q[1] + Q0[0] * q[0]) + (Q0[2] * q[2] + Q0[3] * q[3]);
        if (!(qdot >= 0.f)) {
            for (float& x : q) {
                x = Neg(x);
            }
        }
        const float ad = std::bit_cast<float>(std::bit_cast<u32>(qdot) & 0x7fffffffu);
        float out[4];
        if (!(ad >= Gf(0x024f1d60))) {
            const float lim = ad < Gf(0x024f1d2c) ? ad : Gf(0x024f1d2c);
            const float x = ad < Gf(0x024f1d24) ? Gf(0x024f1d24) : lim;
            const float th = reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(0x024bda68))(x);
            const float is = SwInv(Gf(0x024f1d2c) - ad * ad);
            const float w0 = fsin(th * (Gf(0x024f1d2c) - alpha), 0) * is;
            const float w1 = fsin(th * alpha, 0) * is;
            for (u32 k = 0; k < 4; ++k) {
                out[k] = w0 * Q0[k] + w1 * q[k];
            }
        } else {
            const float d2 = (q[2] * Q0[2] + q[3] * Q0[3]) + (q[1] * Q0[1] + q[0] * Q0[0]);
            if (!(d2 >= 0.f)) {
                for (float& x : q) {
                    x = Neg(x);
                }
            }
            for (u32 k = 0; k < 4; ++k) {
                out[k] = (q[k] - Q0[k]) * alpha + Q0[k];
            }
            const float s = (out[1] * out[1] + out[0] * out[0]) + (out[2] * out[2] + out[3] * out[3]);
            if (s > Gf(0x024f1d64)) {
                const float inv = SwInv(s);
                for (float& x : out) {
                    x = inv * x;
                }
            } else {
                std::memcpy(out, reinterpret_cast<const void*>(Global(0x069f3610)), 16);
            }
        }
        std::memcpy(reinterpret_cast<void*>(o + 0x1b0), out, 16);
        if ((R<u8>(o + 0x178) & 2) == 0) {
            CallA(0x01d1d830, body, reinterpret_cast<u64>(place));
        }
        CallA(0x01d1dc90, body, o + 0x1b0);
        std::memcpy(reinterpret_cast<void*>(o + 0x190), reinterpret_cast<const void*>(body + 0xf0), 16);
        std::memcpy(reinterpret_cast<void*>(o + 0x180), reinterpret_cast<const void*>(body + 0x110), 16);
    }
    // 13. the body's transform is rebuilt and published under the world object lock
    WorldObjectEnter(true);
    CallA(0x01d1c3b0, body);
    WorldObjectEnter(false);
    WorldObjectEnter(true);
    CallA(0x01d1c410, body, u64{0});
    WorldObjectEnter(false);
    return 1ull << 63;
}

namespace {
std::atomic<u64> mk_runs{0}, mk_idle{0}, mk_lists{0}, mk_sends{0}, mk_engine{0};
/// The body's write lock (+ 0x22c): 0 -> 0x10000 (the engine waits 100 us PS4 timer steps between tries; ours backs off).
void BodyLock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    u32 tries = 0;
    for (;;) {
        u32 free = 0;
        if (lock.compare_exchange_strong(free, 0x10000u)) {
            return;
        }
        Backoff(tries);
    }
}
/// One pending-name list (data + at, count + at + 8) from index `start`: each name goes through 0x01959a20; kept names move to the done
/// list `done`, the others are dropped and closed up.
void MarkerList(u64 o, u32 at, u64 done, u32 start, u64 c, u64 d) {
    for (u32 i = start; i < R<u32>(o + at + 8);) {
        const u64 slot = R<u64>(o + at) + 4ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)));
        if (static_cast<u32>(CallA(0x01959a20, o, o + 0x70, slot, c, d)) == 0) {
            const u64 data = R<u64>(o + at);
            NameDrop(data + 4ull * i);
            const u64 now = R<u64>(o + at);
            std::memmove(reinterpret_cast<void*>(now + 4ull * i), reinterpret_cast<const void*>(now + 4ull * i + 4),
                         static_cast<u32>((R<u32>(o + at + 8) - i) * 4 - 4));
            W<u32>(o + at + 8, R<u32>(o + at + 8) - 1);
            continue;
        }
        CallA(0x0127f000, o + done, R<u64>(o + at) + 4ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
        ++i;
    }
}
} // namespace
/// Callback 0x01953380 (rdi = breakable marker): under the body's write lock (+ 0x28 + 0x22c), the per-frame part of the breakable / partial
/// object marker: the gate (world + 0x80 + 0x1c8), the delay count (+ 0x50), the pending-name lists (+ 0xd8 / + 0xf0 / + 0x108) and the
/// two marker sends (+ 0x70 + 0xa0 / + 0xb8, 0x01958bd0). Set-up, tear-down and state changes are handed back to the engine before any write.
u64 PS4_SYSV_ABI MarkerTick(u64 o, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("marker")) {
        return 0;
    }
    mk_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 body = R<u64>(o + 0x28);
    if (body != 0) {
        BodyLock(body + 0x22c);
    }
    const auto done = [&] {
        if (body != 0) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(body + 0x22c)).exchange(0);
        }
        return 1ull << 63;
    };
    const auto engine = [&] {
        mk_engine.fetch_add(1, std::memory_order_relaxed);
        if (body != 0) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(body + 0x22c)).exchange(0);
        }
        return u64{0};
    };
    if (R<s32>(o + 0x64) == 0) {
        return done();
    }
    // set-up and tear-down states (0x01950500 / 0x019509a0 would work): the engine
    if (R<s32>(o + 0x48) != 0 || R<u32>(o + 0x94) == 0 || R<u64>(o + 0x98) == 0 || R<s32>(o + 0x4c) == 0) {
        return engine();
    }
    if (R<u32>(o + 0x7c) == 0) {
        const u64 set = R<u64>(o + 0x98);
        const u32 n = R<u32>(set + 0x48);
        for (u32 i = 0; i < n; ++i) {
            const u64 part = R<u64>(R<u64>(set + 0x40) + 8ull * i);
            if (R<s32>(part + 0x28) != 0 || R<s32>(part + 0x38) == 0) {
                return engine(); // a part to switch to
            }
        }
    }
    if (R<s32>(o + 0x60) == 0) {
        mk_idle.fetch_add(1, std::memory_order_relaxed);
        return done();
    }
    if (const u64 g = R<u64>(R<u64>(Global(0x06832568)) + 0x80); g != 0) {
        const u64 x = R<u64>(g + 0x1c8);
        if (x == 0) {
            return done();
        }
        if (R<s32>(x + 0x3c) == 1 || static_cast<u32>(R<s32>(x + 0x30) - 1) <= 1) {
            W<s32>(x + 0x64, 5);
            return done();
        }
        if (R<s32>(x + 0x64) != 0) {
            return done();
        }
    }
    const s32 delay = R<s32>(o + 0x50);
    if (delay > 0) {
        W<s32>(o + 0x50, delay - 1);
        return done();
    }
    if (delay == 0 && R<s32>(o + 0x5c) != 0) {
        return engine();
    }
    const u64 b = R<u64>(o + 0x28);
    if (b == 0 || (R<u8>(b + 0x24) & 1) == 0) {
        return done();
    }
    if (R<s32>(o + 0x50) == 0 && (R<s32>(o + 0x58) == 0 || R<u32>(o + 0x7c) != R<u32>(o + 0x78))) {
        return engine();
    }
    if (R<u64>(o + 0x70) == 0) {
        return done();
    }
    mk_lists.fetch_add(1, std::memory_order_relaxed);
    MarkerList(o, 0xd8, 0x120, R<u32>(o + 0x128), 0, 0);
    MarkerList(o, 0xf0, 0x138, R<u32>(o + 0x140), 0, 1);
    MarkerList(o, 0x108, 0x150, R<u32>(o + 0x158), 1, 0);
    if (0.f < R<float>(R<u64>(Global(App)) + 0x19c)) {
        for (const u32 at : {0xa0u, 0xb8u}) {
            const u64 h = R<u64>(R<u64>(o + 0x70) + at);
            if (h == 0) {
                continue;
            }
            mk_sends.fetch_add(1, std::memory_order_relaxed);
            const u64 text = R<u64>(Global(NameTableAt) + 0x20ull * R<u32>(o + 0xc));
            AddRef(h);
            u64 holder = h;
            CallA(0x01958bd0, text, u64{0}, reinterpret_cast<u64>(&holder), u64{0});
            holder = 0;
            Release(h);
        }
    }
    return done();
}
namespace {
// ---- "no soldier sees the boy any more", said again (fork issue 87)
// The soldiers' manager (SoldierManager_UpdateGroupState, 0x0150a920, once a step) tells the boy with one message when a soldier has found him and one when none sees him any more,
// each only when its own flag changes. The boy's script (ai2/player/playereventhandler.lua, NotifyToPlayer) sets findBySoldier from them, and with it he stands in his emergency
// pose (B_stand_emergency). One "lost" that does not arrive leaves him like that until the next soldiers have come and gone. While the manager's flags are off the two "off"
// messages are said again once a second: the handler only sets the same words to the same values. Not while he is out of the world: his handler keeps 64 messages then, no more.
std::atomic<u64> c_boy_said_again{0};
bool InTheWorld(u64 entity) { // as the manager itself asks: up from the entity's link to the root of the world
    const u64 root = R<u64>(Global(0x069a1f80));
    if (root == 0 || !IsHeapPointer(entity)) {
        return false;
    }
    u64 link = R<u64>(entity + 0x18);
    for (u32 i = 0; link != 0 && i < 64; ++i) {
        if (link == root) {
            return true;
        }
        link = R<u64>(link);
    }
    return false;
}
u64 PS4_SYSV_ABI SoldierGroupState(u64 manager, u64 spell, u64 other, u64 out_hit, u64 out_exit) {
    static const u64 original = GuestHooks::OriginalEntry("SoldierGroupState");
    const u64 result = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(original)(manager, spell, other, out_hit, out_exit);
    static const bool on = [] { const char* e = std::getenv("TLG_BOY_LOST_AGAIN"); return e == nullptr || e[0] != '0'; }();
    static float said = 0.0f; // (one thread: the scripts' tick)
    const float now = R<float>(manager + 0x44);
    if (!on || (now >= said && now - said < 1.0f)) {
        return result;
    }
    said = now;
    const u64 boy = R<u64>(manager + 8);
    if (!IsHeapPointer(boy) || !InTheWorld(R<u64>(boy + 0x28))) {
        return result;
    }
    const auto say = [](u64 what) { // Core_Event_PostNamedMessage(to the boy, from the soldiers, what)
        reinterpret_cast<void(PS4_SYSV_ABI*)(u32, u64, u64)>(Global(0x01508fa0))(R<u32>(Global(0x0683fcb0)), Global(0x0683fc88), Global(what));
        c_boy_said_again.fetch_add(1, std::memory_order_relaxed);
    };
    if (R<u8>(manager + 0x138) == 0) {
        say(0x0683ffac); // "lost"
    }
    if (R<u8>(manager + 0x139) == 0) {
        say(0x0683ffbc); // "lost all soldier"
    }
    return result;
}
} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n.starts_with("probe_count_")) {
        static constexpr u64 (PS4_SYSV_ABI* kProbes[4])(u64, u64, u64, u64, u64, u64, u64, u64) = {CountProbe<0>, CountProbe<1>, CountProbe<2>, CountProbe<3>};
        return reinterpret_cast<u64>(kProbes[(n.back() - '0') & 3]);
    }
    if (n == "systems_soldier_group") {
        return reinterpret_cast<u64>(&SoldierGroupState);
    }
    if (n == "systems_marker") {
        return reinterpret_cast<u64>(&MarkerTick);
    }
    if (n == "systems_swing") {
        return reinterpret_cast<u64>(&SwingTick);
    }
    if (n == "systems_areafx") {
        return reinterpret_cast<u64>(&AreaFxEmitters);
    }
    if (n == "systems_fade_cb") {
        return reinterpret_cast<u64>(&FadeCallback);
    }
    if (n == "systems_shape_cb") {
        return reinterpret_cast<u64>(&ShapeCallback);
    }
    if (n == "systems_spell") {
        return reinterpret_cast<u64>(&SpellTick);
    }
    if (n == "systems_overlay") {
        return reinterpret_cast<u64>(&OverlayTick);
    }
    if (n == "systems_fur") {
        return reinterpret_cast<u64>(&FurControlTick);
    }
    if (n == "systems_guide") {
        return reinterpret_cast<u64>(&GuideSystemTick);
    }
    if (n == "systems_environment") {
        return reinterpret_cast<u64>(&EnvironmentMgrTick);
    }
    if (n == "systems_navipoint") {
        return reinterpret_cast<u64>(&SmallAnimalNaviPointTick);
    }
    if (n == "systems_demo") {
        return reinterpret_cast<u64>(&DemoManagerTick);
    }
    if (n == "systems_birdhead") {
        return reinterpret_cast<u64>(&BirdHeadPostAnimTick);
    }
    if (n == "systems_missions") {
        return reinterpret_cast<u64>(&MissionCommandsTick);
    }
    if (n == "systems_menu") {
        return reinterpret_cast<u64>(&MenuManagerTick);
    }
    if (n == "systems_animal_precompute") {
        return reinterpret_cast<u64>(&SmallAnimalPreComputeTick);
    }
    if (n == "systems_mission_break") {
        return reinterpret_cast<u64>(&MissionCommandsBreakTick);
    }
    if (n == "systems_limiter") {
        return reinterpret_cast<u64>(&FramerateLimitterTick);
    }
    if (n == "systems_cond_eval") {
        return reinterpret_cast<u64>(&CondEvalTick);
    }
    if (n == "systems_timer") {
        return reinterpret_cast<u64>(&TimerExtTick);
    }
    if (n == "systems_subtitle") {
        return reinterpret_cast<u64>(&SubtitleTick);
    }
    if (n == "systems_animal_prepare") {
        return reinterpret_cast<u64>(&SmallAnimalPrepareTick);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"cond_eval", {{"runs", cond_runs.load()}, {"objects", cond_objects.load()}, {"dropped", cond_dropped.load()}}},
            {"timer", {{"runs", timer_runs.load()}, {"objects", timer_objects.load()}}},
            {"subtitle", {{"runs", subtitle_runs.load()}}},
            {"animal_prepare",
             {{"runs", animal_runs.load()}, {"animals", animal_count.load()}, {"hidden", animal_hidden.load()},
              {"refreshes", animal_refreshes.load()}}},
            {"limiter", {{"runs", limiter_runs.load()}, {"switches", limiter_switches.load()}}},
            {"sr2_edge", {{"enabled", sr2_enabled}, {"adds", sr2_adds.load()}, {"refused", sr2_refused.load()}, {"missing_task", sr2_missing.load()}}},
            {"boy_lost_said_again", c_boy_said_again.load()},
            {"mission_break", {{"runs", break_runs.load()}, {"commands", break_commands.load()}, {"dropped", break_dropped.load()}}},
            {"animal_precompute",
             {{"runs", pre_runs.load()}, {"spawned", pre_spawned.load()}, {"flocks", pre_flocks.load()}, {"simple", pre_simple.load()},
              {"instanced", pre_instanced.load()}}},
            {"menu", {{"runs", menu_runs.load()}, {"debug_frames_to_engine", menu_debug_frames.load()}, {"paints", menu_paints.load()},
                      {"tables_read", Paint().ok}}},
            {"missions",
             {{"runs", mc_runs.load()}, {"commands", mc_commands.load()}, {"links", mc_links.load()}, {"blends", mc_blends.load()},
              {"blend_ends", mc_blend_ends.load()}, {"steps", mc_ticks.load()}}},
            {"birdhead",
             {{"runs", bh_runs.load()}, {"heads", bh_heads.load()}, {"cells", bh_cells.load()}, {"grids_made", bh_grids.load()},
              {"probes", bh_probes.load()}, {"stamps", bh_stamps.load()}}},
            {"demo",
             {{"runs", dm_runs.load()}, {"idle", dm_idle.load()}, {"demos", dm_demos.load()}, {"links", dm_links.load()},
              {"unlinks", dm_unlinks.load()}, {"missing_names", dm_missing_names.load()}, {"switches", dm_switches.load()}}},
            {"navipoint",
             {{"runs", nv_runs.load()}, {"requests", nv_requests.load()}, {"no_id", nv_no_id.load()}, {"curve", nv_curve.load()}, {"nodes_seen", nv_nodes.load()}, {"found", nv_found.load()}, {"steps", nv_steps.load()},
              {"boxes", nv_boxes.load()}, {"child", nv_child.load()}}},
            {"environment",
             {{"runs", env_runs.load()}, {"enters", env_enters.load()}, {"leaves", env_leaves.load()}, {"blends", env_blends.load()},
              {"settled", env_settled.load()}}},
            {"guide",
             {{"runs", gd_runs.load()}, {"guides", gd_guides.load()}, {"removed", gd_removed.load()}, {"switches", gd_switches.load()},
              {"panels", gd_panels.load()}, {"icons", gd_icons.load()}, {"total_us", gd_ns.load() / 1000}}},
            {"shape_cb", {{"runs", shc_runs.load()}, {"calls", shc_calls.load()}}},
            {"fade_cb", {{"runs", fdc_runs.load()}, {"steps", fdc_steps.load()}}},
            {"areafx", {{"runs", afx_runs.load()}, {"emitters", afx_emitters.load()}, {"bursts", afx_bursts.load()}, {"spawns", afx_spawns.load()}}},
            {"marker", {{"runs", mk_runs.load()}, {"idle", mk_idle.load()}, {"lists", mk_lists.load()}, {"sends", mk_sends.load()}, {"engine", mk_engine.load()}}},
            {"swing", {{"runs", sw_runs.load()}, {"steps", sw_steps.load()}, {"syncs", sw_syncs.load()}, {"hits", sw_hits.load()}, {"inverses", sw_inverses.load()}}},
            {"probe_counts", {pr_hits[0].load(), pr_hits[1].load(), pr_hits[2].load(), pr_hits[3].load()}},
            {"spell", {{"runs", sp_runs.load()}, {"idle", sp_idle.load()}, {"active", sp_active.load()}, {"messages", sp_messages.load()}, {"glyphs", sp_glyphs.load()}, {"skin", sp_skin.load()}}},
            {"overlay", {{"runs", ov_runs.load()}, {"engine", ov_engine.load()}, {"fades", ov_fades.load()}, {"spinners", ov_spinners.load()}, {"loads", ov_loads.load()}, {"pictures", ov_pictures.load()}, {"titles", ov_titles.load()}, {"rolls", ov_rolls.load()}}},
            {"fur", {{"runs", fur_runs.load()}, {"parts", fur_parts.load()}, {"setups", fur_setups.load()}, {"records", fur_records.load()}, {"us_per_run", fur_runs.load() ? fur_ns.load() / 1000 / fur_runs.load() : 0}}}};
}

} // namespace Core::NativeSystems
