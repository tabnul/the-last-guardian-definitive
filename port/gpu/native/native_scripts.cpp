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

constexpr u64 LuaPushString = 0x01d505e0, LuaGetTable = 0x01ebb360, LuaPcall = 0x01e9aa50, LuaToString = 0x01e75cd0, ErrorPrint = 0x01d4cc10;
constexpr u64 TickName = 0x02593b15, UnknownError = 0x025937b4, ErrorFormat = 0x025937c6;
constexpr u32 LuaNumber = 3;

std::atomic<u64> tick_runs{0}, tick_called{0}, tick_missing{0}, tick_errors{0};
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
/// The game's Lua state (a 5.1 with the value's type word first): stack top + 0x48, stack base + 0x50, globals value + 0x70 (type) / + 0x78; a stack slot is
/// {u32 type, u64 value at + 8}, 16 bytes.
void PushNumberBits(u64 state, u32 bits) {
    const u64 top = R<u64>(state + 0x48);
    W<u32>(top + 8, bits);
    W<u32>(top, LuaNumber);
    W<u64>(state + 0x48, top + 0x10);
}
void Pop(u64 state) {
    W<u64>(state + 0x48, R<u64>(state + 0x48) - 0x10);
}
} // namespace

u64 PS4_SYSV_ABI LuaTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A13b (0x01d12590): the global Lua function `Tick` called with the frame's scaled step (App + 0x19c) and its real step (App + 0x194); an error is printed
    // as "LUAERR"; a missing `Tick` is popped. The pause flag (App + 0x50 -> + 0x100 bit 3) is mirrored into manager + 0x7128 for the call.
    if (LegacyOn()) {
        return 0;
    }
    const u64 app = R<u64>(Global(App));
    const u64 manager = R<u64>(app + 0x40);
    ScriptLock lock{manager};
    if ((R<u8>(R<u64>(app + 0x50) + 0x100) & 8) != 0) {
        W<u32>(manager + 0x7128, 1);
    }
    const u64 state = lock.State();
    const u32 globals_type = R<u32>(state + 0x70);
    const u64 globals = R<u64>(state + 0x78);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(LuaPushString))(state, Global(TickName), 4);
    {
        const u64 top = R<u64>(state + 0x48);
        struct Value {
            u32 type;
            u64 value;
        };
        using GetTable = Value(PS4_SYSV_ABI*)(u64, u32, u64, u32, u64);
        const Value v = reinterpret_cast<GetTable>(Global(LuaGetTable))(state, globals_type, globals, R<u32>(top - 0x10), R<u64>(top - 8));
        W<u32>(top - 0x10, v.type);
        W<u64>(top - 8, v.value);
        W<u64>(state + 0x48, top);
    }
    const u64 vm = lock.State();
    const u64 slot = R<u64>(vm + 0x48) - 0x10;
    const bool is_function = slot >= R<u64>(vm + 0x50) && (R<u32>(slot) & 0xf) - 9 <= 1;
    if (!is_function) {
        Pop(vm);
        tick_missing.fetch_add(1, std::memory_order_relaxed);
    } else {
        PushNumberBits(lock.State(), R<u32>(app + 0x19c));
        PushNumberBits(lock.State(), R<u32>(app + 0x194));
        const s32 status = reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, s32, s32, s32)>(Global(LuaPcall))(lock.State(), 2, -1, 0);
        tick_called.fetch_add(1, std::memory_order_relaxed);
        if (status != 0) {
            const u64 s = lock.State();
            const u64 top = R<u64>(s + 0x48);
            u64 message = 0;
            if (top - 0x10 >= R<u64>(s + 0x50)) {
                message = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(LuaToString))(s, top - 0x10, 0);
            }
            W<u64>(s + 0x48, R<u64>(s + 0x48) - 0x10);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, ...)>(Global(ErrorPrint))(s, Global(ErrorFormat), message != 0 ? message : Global(UnknownError));
            tick_errors.fetch_add(1, std::memory_order_relaxed);
        }
    }
    W<u32>(manager + 0x7128, 0);
    tick_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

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
    if (n == "script_lua_tick") {
        return reinterpret_cast<u64>(&LuaTick);
    }
    if (n == "script_gc") {
        return reinterpret_cast<u64>(&ScriptGc);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"lua_tick", {{"runs", tick_runs.load()}, {"called", tick_called.load()}, {"missing", tick_missing.load()}, {"errors", tick_errors.load()}}},
            {"gc", {{"runs", gc_runs.load()}, {"steps", gc_steps.load()}, {"cycles_finished", gc_cycles.load()}, {"budget_spent", gc_timeouts.load()}}}};
}

} // namespace Core::NativeScripts
