// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A13: see native_scripts.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <xmmintrin.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_scripts.h"

#pragma clang fp contract(off)

namespace Core::NativeScripts {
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
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_SCRIPTS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

constexpr u64 App = 0x069a1b40;
constexpr u64 PthreadSelf = 0x024bdbd8, MutexLock = 0x024bdbf8, MutexUnlock = 0x024bdbb8, ReadTsc = 0x024bef68;
constexpr u64 LuaGc = 0x01ebde90;
constexpr u64 GcHeapKb = 0x069a3974, GcBudgetPerKb = 0x024f17e0, TwoTo63 = 0x024f17e4, TscRate = 0x069afc80;
enum GcWhat : u32 { GcStop = 0, GcRestart = 1, GcCount = 3, GcStep = 5 };

std::atomic<u64> gc_runs{0}, gc_steps{0}, gc_cycles{0}, gc_timeouts{0};

u64 Call0(u64 ghidra) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(ghidra))();
}
void Mutex(u64 ghidra, u64 mutex) {
    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(ghidra))(mutex);
}
s32 Gc(u64 state, u32 what, s32 data) {
    return reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u32, s32)>(Global(LuaGc))(state, what, data);
}

/// The script manager (`*(App) + 0x40`): a mutex (+ 8) taken once per thread, owner + 0x10, depth + 0x18, the VM holder + 0x20 (its Lua state at + 8).
struct ScriptLock {
    u64 manager;
    explicit ScriptLock(u64 m) : manager(m) {
        const u64 self = Call0(PthreadSelf);
        if (R<u64>(manager + 0x10) != self) {
            Mutex(MutexLock, manager + 8);
            W<u64>(manager + 0x10, self);
        }
        W<u32>(manager + 0x18, R<u32>(manager + 0x18) + 1);
    }
    ~ScriptLock() {
        W<u32>(manager + 0x18, R<u32>(manager + 0x18) - 1);
        if (R<u32>(manager + 0x18) == 0) {
            W<u64>(manager + 0x10, 0);
            Mutex(MutexUnlock, manager + 8);
        }
    }
    u64 State() const {
        const u64 holder = R<u64>(manager + 0x20);
        return holder != 0 ? R<u64>(holder + 8) : 0;
    }
};

/// The engine's float -> u64 conversion (cvttss2si, values from 2^63 up through the subtract and the top bit).
u64 FloatToU64(float v) {
    const float two63 = R<float>(Global(TwoTo63));
    if (v >= two63) {
        return static_cast<u64>(_mm_cvttss_si64(_mm_set_ss(v - two63))) ^ 0x8000000000000000ull;
    }
    return static_cast<u64>(_mm_cvttss_si64(_mm_set_ss(v)));
}
} // namespace

u64 PS4_SYSV_ABI ScriptGc(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    ScriptLock lock{R<u64>(R<u64>(Global(App)) + 0x40)};
    const s32 heap_kb = Gc(lock.State(), GcCount, 0);
    W<s32>(Global(GcHeapKb), heap_kb);
    Gc(lock.State(), GcRestart, 1);
    const u64 start = Call0(ReadTsc);
    const float seconds = (static_cast<float>(heap_kb) * R<float>(Global(GcBudgetPerKb))) / R<float>(Global(TscRate));
    const u64 deadline = FloatToU64(seconds) + start;
    bool finished = false;
    for (;;) {
        if (Call0(ReadTsc) >= deadline) {
            break;
        }
        gc_steps.fetch_add(1, std::memory_order_relaxed);
        if (Gc(lock.State(), GcStep, R<s32>(Global(GcHeapKb)) / 16) == 1) { // the engine's signed divide (rounds toward zero), from the global as it does
            finished = true;
            break;
        }
    }
    Gc(lock.State(), GcStop, 1);
    gc_runs.fetch_add(1, std::memory_order_relaxed);
    (finished ? gc_cycles : gc_timeouts).fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "script_gc") {
        return reinterpret_cast<u64>(&ScriptGc);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"gc", {{"runs", gc_runs.load()}, {"steps", gc_steps.load()}, {"cycles_finished", gc_cycles.load()}, {"budget_spent", gc_timeouts.load()}}}};
}

} // namespace Core::NativeScripts
