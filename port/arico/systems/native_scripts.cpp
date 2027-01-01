// SPDX-License-Identifier: GPL-2.0-or-later
// See native_scripts.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"
#include "arico/systems/new_engine/ai_work.h"
#include "arico/diag/trims.h"
#include <xmmintrin.h>

#include <algorithm>
#include <bit>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "arico/binding/class_registry.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_state.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/script.h"
#include "arico/binding/script_stack.h"
#include "arico/diag/switch_reader.h"
#include "arico/binding/game_image.h"
#include "arico/binding/system_functions.h"
#include "arico/systems/native_scripts.h"

#pragma clang fp contract(off)

namespace Core::NativeScripts {
using namespace Core::Binding;
namespace {

using NativeGuest::CallA;
using NativeGuest::DropScriptValue;
using NativeGuest::Global;
using NativeGuest::GuestTcb;
using NativeGuest::R;
using NativeGuest::ScriptStackBase;
using NativeGuest::ScriptTop;
using NativeGuest::SetScriptTop;
using NativeGuest::ThreadDestroys;
using NativeGuest::ThreadLoads;
using NativeGuest::ValueAbove;
using NativeGuest::ValueBelow;
using NativeGuest::ValueContent;
using NativeGuest::W;
enum GcWhat : u32 { GcStop = 0, GcRestart = 1, GcCount = 3, GcStep = 5 };

constexpr u32 LuaNumber = 3;

std::atomic<u64> tick_runs{0}, tick_called{0}, tick_missing{0}, tick_errors{0};
std::atomic<u64> gc_runs{0}, gc_steps{0}, gc_cycles{0}, gc_timeouts{0};
std::atomic<u64> gc_scale_milli{0}, gc_budget_ns{0}; ///< sums: the frame-time budget scale (x1000) and the budget given (ns)
std::atomic<s64> gc_last_run_ns{0};

u64 Call0(u64 address) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(address))();
}
void Mutex(u64 address, u64 mutex) {
    reinterpret_cast<s32(PS4_SYSV_ABI*)(u64)>(Global(address))(mutex);
}
s32 Gc(u64 state, u32 what, s32 data) {
    return reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u32, s32)>(Global(At::LuaGc))(state, what, data);
}

/// The script manager (`*(App) + 0x40`): a mutex (+ 8) taken once per thread, owner + 0x10, depth + 0x18, the VM holder + 0x20 (its Lua state at + 8).
struct ScriptLock {
    u64 manager;
    explicit ScriptLock(u64 m) : manager(m) {
        const u64 self = Call0(At::ThreadSelf);
        if (R<u64>(manager + offsetof(ScriptManager, lock_owner)) != self) {
            Mutex(At::MutexLock, manager + offsetof(ScriptManager, mutex));
            W<u64>(manager + offsetof(ScriptManager, lock_owner), self);
        }
        W<u32>(manager + offsetof(ScriptManager, lock_depth), R<u32>(manager + offsetof(ScriptManager, lock_depth)) + 1);
    }
    ~ScriptLock() {
        W<u32>(manager + offsetof(ScriptManager, lock_depth), R<u32>(manager + offsetof(ScriptManager, lock_depth)) - 1);
        if (R<u32>(manager + offsetof(ScriptManager, lock_depth)) == 0) {
            W<u64>(manager + offsetof(ScriptManager, lock_owner), 0);
            Mutex(At::MutexUnlock, manager + offsetof(ScriptManager, mutex));
        }
    }
    u64 State() const {
        const u64 holder = R<u64>(manager + offsetof(ScriptManager, vm_holder));
        return holder != 0 ? R<u64>(holder + offsetof(VmHolder, state)) : 0;
    }
};

/// The engine's float -> u64 conversion (cvttss2si, values from 2^63 up through the subtract and the top bit).
u64 FloatToU64(float v) {
    const float two63 = R<float>(Global(At::TwoTo63));
    if (v >= two63) {
        return static_cast<u64>(_mm_cvttss_si64(_mm_set_ss(v - two63))) ^ 0x8000000000000000ull;
    }
    return static_cast<u64>(_mm_cvttss_si64(_mm_set_ss(v)));
}
/// The game's Lua state (a 5.1 with the value's type word first): stack top + 0x48, stack base + 0x50, globals value + 0x70 (type) / + 0x78; a stack slot is
/// {u32 type, u64 value at + 8}, 16 bytes.
void PushNumberBits(u64 state, u32 bits) {
    const u64 top = ScriptTop(state);
    W<u32>(top + offsetof(ScriptValue, value), bits);
    W<u32>(top, LuaNumber);
    SetScriptTop(state, ValueAbove(top));
}
void Pop(u64 state) {
    DropScriptValue(state);
}
} // namespace

u64 PS4_SYSV_ABI LuaTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A13b: the global Lua function `Tick` called with the frame's scaled step (App + 0x19c) and its real step (App + 0x194); an error is printed
    // as "LUAERR"; a missing `Tick` is popped. The pause flag (App + 0x50 -> + 0x100 bit 3) is mirrored into manager + 0x7128 for the call.
    const u64 app = R<u64>(Global(At::App));
    const u64 manager = R<u64>(app + offsetof(GameApp, script_manager));
    ScriptLock lock{manager};
    if ((R<u8>(R<u64>(app + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, mode_bits)) & 8) != 0) {
        W<u32>(manager + offsetof(ScriptManager, paused), 1);
    }
    const u64 state = lock.State();
    const u32 globals_type = R<u32>(state + offsetof(ScriptVm, globals_type));
    const u64 globals = R<u64>(state + offsetof(ScriptVm, globals));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::LuaPushString))(state, Global(At::TickName), 4);
    {
        const u64 top = ScriptTop(state);
        struct Value {
            u32 type;
            u64 value;
        };
        using GetTable = Value(PS4_SYSV_ABI*)(u64, u32, u64, u32, u64);
        const Value v = reinterpret_cast<GetTable>(Global(At::LuaGetTable))(state, globals_type, globals, R<u32>(ValueBelow(top)), R<u64>(ValueContent(ValueBelow(top))));
        W<u32>(ValueBelow(top), v.type);
        W<u64>(ValueContent(ValueBelow(top)), v.value);
        SetScriptTop(state, top);
    }
    const u64 vm = lock.State();
    const u64 slot = ValueBelow(ScriptTop(vm));
    const bool is_function = slot >= ScriptStackBase(vm) && (R<u32>(slot) & 0xf) - 9 <= 1;
    if (!is_function) {
        Pop(vm);
        tick_missing.fetch_add(1, std::memory_order_relaxed);
    } else {
        PushNumberBits(lock.State(), R<u32>(app + offsetof(GameApp, scaled_step)));
        PushNumberBits(lock.State(), R<u32>(app + offsetof(GameApp, real_step)));
        const s32 status = reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, s32, s32, s32)>(Global(At::LuaPcall))(lock.State(), 2, -1, 0);
        tick_called.fetch_add(1, std::memory_order_relaxed);
        if (status != 0) {
            const u64 s = lock.State();
            const u64 top = ScriptTop(s);
            u64 message = 0;
            if (ValueBelow(top) >= ScriptStackBase(s)) {
                message = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::LuaToString))(s, ValueBelow(top), 0);
            }
            DropScriptValue(s);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, ...)>(Global(At::PrintLog))(s, Global(At::ErrorFormat), message != 0 ? message : Global(At::UnknownError));
            tick_errors.fetch_add(1, std::memory_order_relaxed);
        }
    }
    W<u32>(manager + offsetof(ScriptManager, paused), 0);
    tick_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

std::atomic<s64> gc_heap_kb{0}, gc_heap_max_kb{0};

u64 PS4_SYSV_ABI ScriptGc(u64, u64, u64, u64, u64, u64, u64, u64) {
    ScriptLock lock{R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager))};
    const s32 heap_kb = Gc(lock.State(), GcCount, 0);
    W<s32>(Global(At::GcHeapKb), heap_kb);
    if (NewEngine::AiWork::GcRests(heap_kb)) {
        gc_last_run_ns.store(0, std::memory_order_relaxed); // (the first run after a rest has the time of one frame at 30, not of the whole rest)
        gc_heap_kb.store(heap_kb, std::memory_order_relaxed);
        return 1;
    }
    Gc(lock.State(), GcRestart, 1);
    const u64 start = Call0(At::ReadTsc);
    // The budget by frame time (since 2026-12-02): the engine sizes the budget for 30 frames a
    // second (50 ns per heap KB); at N frames a second it collects N/30 times as long each second (Unlocked: ~2.1 ms every frame). Scaled by the real time since the
    // last run, from the unpatched constant, so the collection costs per second what it does at 30 (the 120 mode's gc_budget_120 patch gives the same at 120 and is
    // not applied twice). A long frame never gets more than the engine's own budget.
    const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const s64 prev = gc_last_run_ns.exchange(now, std::memory_order_relaxed);
    const float frame_s = prev != 0 ? static_cast<float>(now - prev) * 1e-9f : 1.0f / 30.0f;
    const float frame_scale = std::clamp(frame_s * 30.0f, 0.05f, 1.0f);
    constexpr float BudgetPerKbAt30 = std::bit_cast<float>(0x3356bf95u); // the game's constant unpatched (5e-8 s per KB)
    float seconds = (static_cast<float>(heap_kb) * BudgetPerKbAt30 * frame_scale) / R<float>(Global(At::TscRate));
    gc_scale_milli.fetch_add(static_cast<u64>(frame_scale * 1000.0f), std::memory_order_relaxed);
    gc_budget_ns.fetch_add(static_cast<u64>(static_cast<float>(heap_kb) * BudgetPerKbAt30 * frame_scale * 1e9f), std::memory_order_relaxed);
    // bound test only (TLG_TEST_GC_SCALE=<factor>, 2026-12-01): the per-frame budget scaled; heap size reported (gc.heap_kb) to see it stays flat
    static const float scale = Core::Diag::IsSet("TLG_TEST_GC_SCALE") ? static_cast<float>(Core::Diag::Float("TLG_TEST_GC_SCALE", 0.0)) : 1.0f;
    seconds *= scale;
    gc_heap_kb.store(heap_kb, std::memory_order_relaxed);
    if (heap_kb > gc_heap_max_kb.load(std::memory_order_relaxed)) {
        gc_heap_max_kb.store(heap_kb, std::memory_order_relaxed);
    }
    const u64 deadline = FloatToU64(seconds) + start;
    bool finished = false;
    for (;;) {
        if (Call0(At::ReadTsc) >= deadline) {
            break;
        }
        gc_steps.fetch_add(1, std::memory_order_relaxed);
        if (Gc(lock.State(), GcStep, R<s32>(Global(At::GcHeapKb)) / 16) == 1) { // the engine's signed divide (rounds toward zero), from the global as it does
            finished = true;
            break;
        }
    }
    Gc(lock.State(), GcStop, 1);
    NewEngine::AiWork::GcRan(finished, finished ? Gc(lock.State(), GcCount, 0) : 0);
    gc_runs.fetch_add(1, std::memory_order_relaxed);
    (finished ? gc_cycles : gc_timeouts).fetch_add(1, std::memory_order_relaxed);
    return 1;
}

namespace {

std::atomic<u64> mgr_runs{0}, mgr_timers{0}, mgr_commands{0}, mgr_messages{0}, mgr_errors{0}, mgr_debug{0}, mgr_engine{0};

u64 Vm(u64 manager) {
    const u64 holder = R<u64>(manager + offsetof(ScriptManager, vm_holder));
    return holder != 0 ? R<u64>(holder + offsetof(VmHolder, state)) : 0;
}
/// The game's 32-bit counted object released (a destroyed one, 0xdeadc0de, left as it is).
void ReleaseRef32(u64 object) {
    if (R<u32>(object + offsetof(SceneNode, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(SceneNode, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(NativeGuest::Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        CallA(At::DeferredDelete, object);
    }
}
void SpinLock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    Core::Trims::LockWait wait{Core::Trims::Place::Scripts};
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        wait.Step();
    }
}
void SpinUnlock(u64 word) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(held, 0);
}
/// The global `name` of `state` looked up into the top slot (the globals read before the key is pushed, as the engine); true when it is a function.
bool LookupGlobal(u64 state, u64 name, u32 length) {
    const u32 globals_type = R<u32>(state + offsetof(ScriptVm, globals_type));
    const u64 globals = R<u64>(state + offsetof(ScriptVm, globals));
    CallA(At::LuaPushString, state, name, u64{length});
    const u64 top = ScriptTop(state);
    struct Value {
        u32 type;
        u64 value;
    };
    using GetTable = Value(PS4_SYSV_ABI*)(u64, u32, u64, u32, u64);
    const Value v = reinterpret_cast<GetTable>(Global(At::LuaGetTable))(state, globals_type, globals, R<u32>(ValueBelow(top)), R<u64>(ValueContent(ValueBelow(top))));
    W<u32>(ValueBelow(top), v.type);
    W<u64>(ValueContent(ValueBelow(top)), v.value);
    SetScriptTop(state, top);
    const u64 slot = ValueBelow(top);
    return slot >= ScriptStackBase(state) && (R<u32>(slot) & 0xf) - 9 <= 1;
}
/// A failed protected call: the message (tostring of the top slot when there is one) popped and printed as LUAERR.
void PrintLuaError(u64 state) {
    const u64 top = ScriptTop(state);
    u64 message = 0;
    if (ValueBelow(top) >= ScriptStackBase(state)) {
        message = CallA(At::LuaToString, state, ValueBelow(top), u64{0});
    }
    DropScriptValue(state);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, ...)>(Global(At::PrintLog))(state, Global(At::ErrorFormat), message != 0 ? message : Global(At::UnknownError));
    mgr_errors.fetch_add(1, std::memory_order_relaxed);
}
s32 Pcall(u64 state, s32 args) {
    return static_cast<s32>(CallA(At::LuaPcall, state, args, s32{-1}, s32{0}));
}
/// The engine's interned name `id`: its string (+ 0) and length (+ 0x14) in the name table (0x20 bytes an entry).
void PushName(u64 state, u32 id) {
    const u64 entry = Global(At::NameTable) + sizeof(NameEntry) * id;
    CallA(At::LuaPushString, state, R<u64>(entry), u64{R<u16>(entry + offsetof(NameEntry, length))});
}

/// The VM's tick (HavokScript `hks_tick`, inlined in the run): the profiler's counters (global state + 0x4a8 ..) paused around it, the debug hook called.
void VmTick(u64 state) {
    const u64 g = R<u64>(state + offsetof(ScriptVm, globals_record));
    const u32 saved_status = R<u32>(state + offsetof(ScriptVm, status));
    const u64 saved_depth = R<u64>(g + offsetof(ScriptGlobals, profile_depth));
    const u64 now = __rdtsc();
    const s64 a8 = R<s64>(g + offsetof(ScriptGlobals, profile_level)), b0 = R<s64>(g + offsetof(ScriptGlobals, profile_depth));
    const u64 delta = now - R<u64>(g + offsetof(ScriptGlobals, profile_since));
    W<u64>(g + offsetof(ScriptGlobals, level_time), R<u64>(g + offsetof(ScriptGlobals, level_time)) + (delta & static_cast<u64>(a8 >> 63)));
    W<u64>(g + offsetof(ScriptGlobals, depth_time), R<u64>(g + offsetof(ScriptGlobals, depth_time)) + (delta & static_cast<u64>(b0 >> 63)));
    const u64 counts = R<u64>(g + offsetof(ScriptGlobals, level_count));
    W<u32>(g + offsetof(ScriptGlobals, level_count), static_cast<u32>(counts) + static_cast<u32>((a8 >> 63) & 1));
    W<u32>(g + offsetof(ScriptGlobals, depth_count), static_cast<u32>(counts >> 32) + static_cast<u32>((b0 >> 63) & 1));
    W<s64>(g + offsetof(ScriptGlobals, profile_level), a8 - 1);
    W<u64>(g + offsetof(ScriptGlobals, profile_depth), 0);
    W<u64>(g + offsetof(ScriptGlobals, profile_since), now);
    W<u32>(state + offsetof(ScriptVm, status), 0);
    CallA(At::VmTickStep, state);
    if (const u64 hook = R<u64>(R<u64>(state + offsetof(ScriptVm, globals_record)) + offsetof(ScriptGlobals, debug_hook)); hook != 0 && R<u32>(hook + offsetof(DebugHook, busy)) == 0) {
        W<u64>(hook + offsetof(DebugHook, state), state);
        W<u32>(hook + offsetof(DebugHook, busy), 1);
        const u64 target = R<u64>(hook + offsetof(DebugHook, target));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(NativeGuest::Vcall(target, offsetof(DebugTargetFunctions, told)))(target, hook);
        W<u32>(hook + offsetof(DebugHook, busy), R<u32>(hook + offsetof(DebugHook, busy)) - 1);
        W<u64>(hook + offsetof(DebugHook, state), 0);
    }
    if (R<u32>(state + offsetof(ScriptVm, status)) != 0xfffffe0cu) {
        const u64 later = __rdtsc();
        W<u64>(g + offsetof(ScriptGlobals, level_time), R<u64>(g + offsetof(ScriptGlobals, level_time)) - R<u64>(g + offsetof(ScriptGlobals, profile_since)) + later);
        W<u32>(g + offsetof(ScriptGlobals, level_count), R<u32>(g + offsetof(ScriptGlobals, level_count)) + 1);
        W<u64>(g + offsetof(ScriptGlobals, profile_level), R<u64>(g + offsetof(ScriptGlobals, profile_level)) + 1);
        W<u64>(g + offsetof(ScriptGlobals, profile_depth), saved_depth);
        W<u64>(g + offsetof(ScriptGlobals, profile_since), later);
        W<u32>(state + offsetof(ScriptVm, status), saved_status);
    }
}

/// Timed script callbacks (+ 0x70f0 array, count + 0x70f8): each ready one ({s32 value, u32 registry ref, object, u32 ready}) is called with its object
/// and value, then removed (last moved into its place), its ref and object dropped, the entry deleted; the same index is looked at again.
void RunTimers(u64 manager) {
    if (R<u32>(manager + offsetof(ScriptManager, timers.count)) == 0) {
        return;
    }
    u32 i = 0;
    do {
        for (;;) {
            const u64 entry = R<u64>(R<u64>(manager + offsetof(ScriptManager, timers)) + 8ull * static_cast<s64>(static_cast<s32>(i)));
            if (R<u32>(entry + offsetof(TimedCallback, ready)) == 0) {
                break;
            }
            const u64 state = Vm(manager);
            const u64 top = ScriptTop(state);
            CallA(At::LuaRawGetI, state, R<u64>(state + offsetof(ScriptVm, globals_record)) + offsetof(ScriptGlobals, registry), R<u32>(entry + offsetof(TimedCallback, registry_ref)), top);
            SetScriptTop(state, ValueAbove(top));
            CallA(At::PushObject, Vm(manager), R<u64>(entry + offsetof(TimedCallback, object)));
            const u64 vm = Vm(manager);
            const u64 slot = ScriptTop(vm);
            W<float>(slot + offsetof(ScriptValue, value), static_cast<float>(R<s32>(entry)));
            W<u32>(slot, LuaNumber);
            SetScriptTop(vm, ValueAbove(slot));
            if (Pcall(Vm(manager), 2) != 0) {
                PrintLuaError(Vm(manager));
            }
            u32 count = R<u32>(manager + offsetof(ScriptManager, timers.count));
            if (count - 1 > i) {
                W<u64>(R<u64>(manager + offsetof(ScriptManager, timers)) + 8ull * i, R<u64>(R<u64>(manager + offsetof(ScriptManager, timers)) + 8ull * (count - 1)));
                count = R<u32>(manager + offsetof(ScriptManager, timers.count));
            }
            W<u32>(manager + offsetof(ScriptManager, timers.count), count - 1);
            CallA(At::LuaUnref, Vm(manager), R<u32>(entry + offsetof(TimedCallback, registry_ref)));
            if (const u64 object = R<u64>(entry + offsetof(TimedCallback, object)); object != 0) {
                W<u64>(entry + offsetof(TimedCallback, object), 0);
                ReleaseRef32(object);
            }
            CallA(At::Delete, entry);
            mgr_timers.fetch_add(1, std::memory_order_relaxed);
            if (i >= R<u32>(manager + offsetof(ScriptManager, timers.count))) {
                return;
            }
        }
        ++i;
    } while (i < R<u32>(manager + offsetof(ScriptManager, timers.count)));
}

/// The console command ring (16 entries of 0x104 bytes at + 0x38: a name, then an exit code at + 0x100; read + 0x1078, write + 0x107c, lock + 0x1080):
/// each command run by the console (App + 0x38); a failed one with an exit code requests the exit.
void RunCommands(u64 manager) {
    for (;;) {
        SpinLock(manager + offsetof(ScriptManager, commands_lock));
        const u32 read = R<u32>(manager + offsetof(ScriptManager, commands_read));
        if (read == R<u32>(manager + offsetof(ScriptManager, commands_written))) {
            SpinUnlock(manager + offsetof(ScriptManager, commands_lock));
            return;
        }
        alignas(8) char command[0x104];
        std::memcpy(command, reinterpret_cast<const void*>(manager + offsetof(ScriptManager, commands[0]) + sizeof(ScriptCommand) * (read & 0xf)), sizeof(command));
        W<u32>(manager + offsetof(ScriptManager, commands_read), read + 1);
        SpinUnlock(manager + offsetof(ScriptManager, commands_lock));
        const u64 console = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager));
        u32 id = 0;
        if (command[0] != '\0') {
            const u32 hash = static_cast<u32>(CallA(At::NameHash, reinterpret_cast<u64>(command)));
            id = static_cast<u32>(CallA(At::NameId, reinterpret_cast<u64>(command), hash, static_cast<u64>(std::strlen(command)), u32{0}));
        }
        const s32 ran = static_cast<s32>(CallA(At::RequestResource, console, u64{0}, reinterpret_cast<u64>(&id), u64{0}));
        if (id != 0) {
            if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_sub(1) == 1) {
                CallA(At::NameFree, id);
            }
            id = 0;
        }
        mgr_commands.fetch_add(1, std::memory_order_relaxed);
        s32 code;
        std::memcpy(&code, command + offsetof(ScriptCommand, exit_code), 4);
        if (ran == 0 && code != 0) {
            const u64 app = R<u64>(Global(At::App));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, s32, ...)>(Global(At::PrintLog))(0, Global(At::ExitFormat), code);
            W<u32>(app + offsetof(GameApp, exit_wanted), 1);
            if (R<u32>(app + offsetof(GameApp, exit_code)) == 0) {
                W<s32>(app + offsetof(GameApp, exit_code), code);
            }
        }
    }
}

bool NameSelectable(u32 id, u64* entry_out) {
    if (id == 0) {
        return false;
    }
    const u64 entry = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, object));
    *entry_out = entry;
    return entry != 0 && ((R<u8>(entry + offsetof(SceneNode, state_bits)) & 4) != 0 || ThreadLoads());
}
/// `onSelect` / `onUnselect` with the selected object's name.
void CallWithName(u64 manager, u64 state, u64 name, u32 length, u64 entry) {
    if (!LookupGlobal(state, name, length)) {
        DropScriptValue(Vm(manager));
        return;
    }
    PushName(state, R<u32>(entry + offsetof(SceneNode, name)));
    if (Pcall(Vm(manager), 1) != 0) {
        PrintLuaError(Vm(manager));
    }
}

/// The script message queue (+ 0x10a0): Receive(value, name), a chunk loaded and run, onSelect(name) / onUnselect(name or nothing).
void RunMessages(u64 manager) {
    const u64 state = Vm(manager);
    if (R<u64>(manager + offsetof(ScriptManager, message_queue)) == 0) {
        return;
    }
    u64 message = 0;
    while (static_cast<s32>(CallA(At::PopEvent, R<u64>(manager + offsetof(ScriptManager, message_queue)), reinterpret_cast<u64>(&message))) != 0) {
        mgr_messages.fetch_add(1, std::memory_order_relaxed);
        const u32 kind = R<u32>(message + offsetof(ScriptMessage, name));
        if (kind == R<u32>(Global(At::MsgReceive))) {
            if (!LookupGlobal(state, Global(At::ReceiveName), 7)) {
                DropScriptValue(Vm(manager));
                continue;
            }
            const u64 top = ScriptTop(state);
            W<float>(top + offsetof(ScriptValue, value), static_cast<float>(static_cast<u64>(R<u32>(message + offsetof(ScriptMessage, value)))));
            W<u32>(top, LuaNumber);
            SetScriptTop(state, ValueAbove(top));
            PushName(state, R<u32>(message + offsetof(ScriptMessage, argument_name)));
            if (Pcall(state, 2) != 0) {
                PrintLuaError(state);
            }
        } else if (kind == R<u32>(Global(At::MsgLoad))) {
            const s32 loaded = static_cast<s32>(CallA(At::LuaLoadBuffer, state, R<u64>(state + offsetof(ScriptVm, globals_record)) + offsetof(ScriptGlobals, chunk_settings), message + offsetof(ScriptLoadMessage, chunk)));
            if (loaded != 0 || Pcall(state, 0) != 0) {
                PrintLuaError(state);
            }
        } else if (kind == R<u32>(Global(At::MsgSelect))) {
            u64 entry = 0;
            if (NameSelectable(R<u32>(message + offsetof(ScriptMessage, object_name)), &entry)) {
                CallWithName(manager, state, Global(At::SelectName), 8, entry);
            } else {
                const bool found = LookupGlobal(state, Global(At::UnselectName), 10);
                const u64 vm = Vm(manager);
                if (!found) {
                    DropScriptValue(vm);
                } else if (Pcall(vm, 0) != 0) {
                    PrintLuaError(Vm(manager));
                }
            }
        } else if (kind == R<u32>(Global(At::MsgUnselect))) {
            u64 entry = 0;
            if (NameSelectable(R<u32>(message + offsetof(ScriptMessage, object_name)), &entry)) {
                CallWithName(manager, state, Global(At::UnselectName), 10, entry);
            }
        }
    }
    if (message != 0) {
        ReleaseRef32(message);
    }
}

/// The script debug buffer (+ 0x68b0 size, + 0x68b4 which half of + 0x10b0): handed to the debug channel (App + 0x108) as a 0x30-byte record in the
/// device's ring (App + 0xb0: + 0x388, lock + 0x348); the halves swap.
void SubmitDebug(u64 manager) {
    const u64 pending = R<u64>(manager + offsetof(ScriptManager, debug_size));
    const u32 size = static_cast<u32>(pending);
    if (size == 0) {
        return;
    }
    const u64 app = R<u64>(Global(At::App));
    u32 half;
    if (R<u64>(app + offsetof(GameApp, world)) == 0) {
        half = static_cast<u32>(pending >> 32);
    } else {
        const u32 kind = (R<u8>(Global(At::DebugFlag)) & 1) != 0 ? 0xc7001bu : 0x5bu;
        const u32 current = R<u32>(manager + offsetof(ScriptManager, debug_half));
        const u64 device = R<u64>(app + offsetof(GameApp, physics_manager));
        const u64 self = Call0(At::ThreadSelf);
        if (R<u64>(device + offsetof(PhysicsManager, command_lock.holder)) != self) {
            Mutex(At::MutexLock, device + offsetof(PhysicsManager, command_lock));
            W<u64>(device + offsetof(PhysicsManager, command_lock.holder), self);
        }
        W<u32>(device + offsetof(PhysicsManager, command_lock.depth), R<u32>(device + offsetof(PhysicsManager, command_lock.depth)) + 1);
        const u64 ring = R<u64>(device + offsetof(PhysicsManager, command_bytes));
        const u32 used = static_cast<u32>(ring), next = used + static_cast<u32>(sizeof(DebugRecord));
        if (next < static_cast<u32>(ring >> 32)) {
            const u64 record = R<u64>(device + offsetof(PhysicsManager, command_data)) + used;
            W<u64>(record + offsetof(DebugRecord, record_kind), 0x300000000dull);
            W<u64>(record, Global(At::DebugRecordFunctions));
            W<u64>(record + offsetof(DebugRecord, data), manager + offsetof(ScriptManager, debug_buffers[0]) + sizeof(DebugBuffer) * current);
            W<u32>(record + offsetof(DebugRecord, data_size), size);
            W<u32>(record + offsetof(DebugRecord, cleared_a), 0);
            W<u32>(record + offsetof(DebugRecord, entry_bytes), 8);
            W<u32>(record + offsetof(DebugRecord, kind), kind);
            W<u32>(record + offsetof(DebugRecord, cleared_b), 0);
            W<u32>(device + offsetof(PhysicsManager, command_bytes), next);
        }
        W<u32>(device + offsetof(PhysicsManager, command_lock.depth), R<u32>(device + offsetof(PhysicsManager, command_lock.depth)) - 1);
        if (R<u32>(device + offsetof(PhysicsManager, command_lock.depth)) == 0) {
            W<u64>(device + offsetof(PhysicsManager, command_lock.holder), 0);
            Mutex(At::MutexUnlock, device + offsetof(PhysicsManager, command_lock));
        }
        half = R<u32>(manager + offsetof(ScriptManager, debug_half));
        mgr_debug.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(manager + offsetof(ScriptManager, debug_size), 0);
    W<u32>(manager + offsetof(ScriptManager, debug_half), half ^ 1);
}
} // namespace

u64 PS4_SYSV_ABI ScriptManagerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A13c (`Task:ScriptMgr`'s run), under the script manager's lock: the VM tick, the two script steps, timed callbacks, console commands,
    // script messages, the debug buffer. Without a VM the engine runs (its assertion).
    const u64 manager = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager));
    if (Vm(manager) == 0) {
        mgr_engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    ScriptLock lock{manager};
    VmTick(Vm(manager));
    CallA(At::ScriptStepA, Vm(manager));
    CallA(At::ScriptStepB, Vm(manager));
    RunTimers(manager);
    RunCommands(manager);
    RunMessages(manager);
    SubmitDebug(manager);
    mgr_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

namespace {
std::atomic<u64> behind_runs{0}, behind_messages{0}, behind_handled{0};
} // namespace

u64 PS4_SYSV_ABI BehindPhysicsTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A13d (`BehindPhysicsScriptTickTask`'s run): the behind-physics message list drained under the script manager's lock (each message of its
    // kind to the handler registered for its key: (value + 0x20, message, + 0x2c, + 0x30, + 0x34)), the last message released, then the Lua function
    // `behindPhysicsTick` called through the engine's named-call helper with the scaled and the real step (two number arguments).
    if (R<u64>(Global(At::BehindQueue)) != 0) {
        u64 message = 0;
        {
            ScriptLock lock{R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager))};
            while (static_cast<s32>(CallA(At::PopEvent, R<u64>(Global(At::BehindQueue)), reinterpret_cast<u64>(&message))) != 0) {
                behind_messages.fetch_add(1, std::memory_order_relaxed);
                if (R<u32>(message + offsetof(BehindPhysicsMessage, name)) != R<u32>(Global(At::BehindMessageKind))) {
                    continue;
                }
                const u32 key = R<u32>(message + offsetof(BehindPhysicsMessage, key));
                for (u64 node = R<u64>(R<u64>(Global(At::EventRegistry)) + offsetof(EventHub, handler_chains) + 8ull * (key & 0xf)); node != 0; node = R<u64>(node + offsetof(EventHandlerNode, next))) {
                    if (R<u32>(node) != key) {
                        continue;
                    }
                    if (const u64 handler = R<u64>(node + offsetof(EventHandlerNode, function)); handler != 0) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(handler)(R<u64>(message + offsetof(BehindPhysicsMessage, handler_value)), message, message + offsetof(BehindPhysicsMessage, arguments), message + offsetof(BehindPhysicsMessage, arguments[1]),
                                                                                               message + offsetof(BehindPhysicsMessage, arguments[2]));
                        behind_handled.fetch_add(1, std::memory_order_relaxed);
                    }
                    break;
                }
            }
        } // the lock is left before the message is released, as the engine does
        if (message != 0) {
            ReleaseRef32(message);
        }
    }
    struct Argument {
        u32 type, unused;
        u64 value;
    };
    const u64 app = R<u64>(Global(At::App));
    Argument args[2] = {{4, 0, R<u32>(app + offsetof(GameApp, scaled_step))}, {4, 0, R<u32>(app + offsetof(GameApp, real_step))}}; // 4: a number (float bits)
    CallA(At::LuaCallNamed, Global(At::BehindTickName), u64{2}, reinterpret_cast<u64>(args), u64{0});
    behind_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "script_behind_physics") {
        return reinterpret_cast<u64>(&BehindPhysicsTick);
    }
    if (n == "script_manager") {
        return reinterpret_cast<u64>(&ScriptManagerTick);
    }
    if (n == "script_lua_tick") {
        return reinterpret_cast<u64>(&LuaTick);
    }
    if (n == "script_gc") {
        return reinterpret_cast<u64>(&ScriptGc);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", true},
            {"manager", {{"runs", mgr_runs.load()}, {"engine", mgr_engine.load()}, {"timers", mgr_timers.load()}, {"commands", mgr_commands.load()},
                         {"messages", mgr_messages.load()}, {"lua_errors", mgr_errors.load()}, {"debug_records", mgr_debug.load()}}},
            {"behind_physics", {{"runs", behind_runs.load()}, {"messages", behind_messages.load()}, {"handled", behind_handled.load()}}},
            {"lua_tick", {{"runs", tick_runs.load()}, {"called", tick_called.load()}, {"missing", tick_missing.load()}, {"errors", tick_errors.load()}}},
            {"gc", {{"runs", gc_runs.load()}, {"steps", gc_steps.load()}, {"cycles_finished", gc_cycles.load()}, {"budget_spent", gc_timeouts.load()}, {"scale_milli_sum", gc_scale_milli.load()}, {"budget_ns_sum", gc_budget_ns.load()},
                    {"heap_kb", gc_heap_kb.load()}, {"heap_max_kb", gc_heap_max_kb.load()}}}};
}

} // namespace Core::NativeScripts
