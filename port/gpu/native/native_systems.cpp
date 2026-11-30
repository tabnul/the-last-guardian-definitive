// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17h: game systems and UI tasks done by our code. Written from the engine's code read in Ghidra (asm and
// decompile side by side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_SYSTEMS=1, per part with TLG_SYSTEMS_OFF=cond,timer,
// subtitle,animal.

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_systems.h"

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

/// An engine pointer array (data + 0, count + 8, capacity + 0xc, allocator + 0x10) emptied: every entry released (the count read again
/// each step), then, when it had room, shrunk to nothing by its allocator.
void ReleaseAllAndShrink(u64 a) {
    for (u32 i = 0; i < R<u32>(a + 8); ++i) {
        const u64 slot = R<u64>(a) + 8ull * i;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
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
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, 0x20))(owner, 0, 8, 1);
    } else {
        const u32 header = R<u32>(data - 0x10);
        const u64 owner = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, 0x28))(owner, data, 0, 8, 1);
    }
    W<u64>(a, fresh);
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

u64 FindHandler(const char* name) {
    const std::string_view n{name};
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
            {"mission_break", {{"runs", break_runs.load()}, {"commands", break_commands.load()}, {"dropped", break_dropped.load()}}}};
}

} // namespace Core::NativeSystems
