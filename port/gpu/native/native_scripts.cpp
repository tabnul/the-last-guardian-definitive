// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A13: see native_scripts.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include "native/new_engine/ai_work.h"
#include "native/trims.h"
#include "native/native_intrin.h"
#include <xmmintrin.h>

#include <algorithm>
#include <bit>
#include <atomic>
#include <chrono>
#include <thread>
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
std::atomic<u64> gc_scale_milli{0}, gc_budget_ns{0}; ///< sums: the frame-time budget scale (x1000) and the budget given (ns)
std::atomic<s64> gc_last_run_ns{0};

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

std::atomic<s64> gc_heap_kb{0}, gc_heap_max_kb{0};

u64 PS4_SYSV_ABI ScriptGc(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    ScriptLock lock{R<u64>(R<u64>(Global(App)) + 0x40)};
    const s32 heap_kb = Gc(lock.State(), GcCount, 0);
    W<s32>(Global(GcHeapKb), heap_kb);
    if (NewEngine::AiWork::GcRests(heap_kb)) {
        gc_last_run_ns.store(0, std::memory_order_relaxed); // (the first run after a rest has the time of one frame at 30, not of the whole rest)
        gc_heap_kb.store(heap_kb, std::memory_order_relaxed);
        return 1;
    }
    Gc(lock.State(), GcRestart, 1);
    const u64 start = Call0(ReadTsc);
    float seconds = (static_cast<float>(heap_kb) * R<float>(Global(GcBudgetPerKb))) / R<float>(Global(TscRate));
    // The budget by frame time (default since 2026-12-02; LEGACY(TLG_LEGACY_GC_BUDGET) = the engine's per-frame budget): the engine sizes the budget for 30 frames a
    // second (50 ns per heap KB); at N frames a second it collects N/30 times as long each second (Unlocked: ~2.1 ms every frame). Scaled by the real time since the
    // last run, from the unpatched constant, so the collection costs per second what it does at 30 (the 120 mode's gc_budget_120 patch gives the same at 120 and is
    // not applied twice). A long frame never gets more than the engine's own budget.
    static const bool legacy_budget = [] { const char* e = std::getenv("TLG_LEGACY_GC_BUDGET"); return e != nullptr && e[0] == '1'; }();
    if (!legacy_budget) {
        const s64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const s64 prev = gc_last_run_ns.exchange(now, std::memory_order_relaxed);
        const float frame_s = prev != 0 ? static_cast<float>(now - prev) * 1e-9f : 1.0f / 30.0f;
        const float scale = std::clamp(frame_s * 30.0f, 0.05f, 1.0f);
        constexpr float BudgetPerKbAt30 = std::bit_cast<float>(0x3356bf95u); // the game's constant at 0x024f17e0 unpatched (5e-8 s per KB)
        seconds = (static_cast<float>(heap_kb) * BudgetPerKbAt30 * scale) / R<float>(Global(TscRate));
        gc_scale_milli.fetch_add(static_cast<u64>(scale * 1000.0f), std::memory_order_relaxed);
        gc_budget_ns.fetch_add(static_cast<u64>(static_cast<float>(heap_kb) * BudgetPerKbAt30 * scale * 1e9f), std::memory_order_relaxed);
    }
    // bound test only (TLG_TEST_GC_SCALE=<factor>, 2026-12-01): the per-frame budget scaled; heap size reported (gc.heap_kb) to see it stays flat
    static const float scale = [] { const char* e = std::getenv("TLG_TEST_GC_SCALE"); return e != nullptr ? static_cast<float>(std::atof(e)) : 1.0f; }();
    seconds *= scale;
    gc_heap_kb.store(heap_kb, std::memory_order_relaxed);
    if (heap_kb > gc_heap_max_kb.load(std::memory_order_relaxed)) {
        gc_heap_max_kb.store(heap_kb, std::memory_order_relaxed);
    }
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
    NewEngine::AiWork::GcRan(finished, finished ? Gc(lock.State(), GcCount, 0) : 0);
    gc_runs.fetch_add(1, std::memory_order_relaxed);
    (finished ? gc_cycles : gc_timeouts).fetch_add(1, std::memory_order_relaxed);
    return 1;
}


namespace {
constexpr u64 VmTickStep = 0x01edd700, ScriptStepA = 0x01d52f90, ScriptStepB = 0x01d53420, LuaRawGetI = 0x01ea1f50, PushObject = 0x01d519c0,
              LuaUnref = 0x01e9b7f0, OperatorDelete = 0x024bd8a8, NameHash = 0x01e45080, NameIntern = 0x01e45240, NameFree = 0x01e45a60,
              ConsoleRun = 0x01e1f190, NextMessage = 0x013c8d70, LuaLoadBuffer = 0x01e7e2a0, DeferredDelete = 0x01cd54c0;
constexpr u64 NameTable = 0x02716230, MsgReceive = 0x069a2600, MsgLoad = 0x069a25f8, MsgSelect = 0x069a25d8, MsgUnselect = 0x069a25dc;
constexpr u64 ReceiveName = 0x02593af9, SelectName = 0x02593b01, UnselectName = 0x02593b0a, ExitFormat = 0x02592788;
constexpr u64 DebugRecordVtable = 0x026d0f88, DebugFlag = 0x069af510;

std::atomic<u64> mgr_runs{0}, mgr_timers{0}, mgr_commands{0}, mgr_messages{0}, mgr_errors{0}, mgr_debug{0}, mgr_engine{0};

extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}
template <class... A>
u64 CallG(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
u64 Vm(u64 manager) {
    const u64 holder = R<u64>(manager + 0x20);
    return holder != 0 ? R<u64>(holder + 8) : 0;
}
/// The game's 32-bit counted object released (a destroyed one, 0xdeadc0de, left as it is).
void ReleaseRef32(u64 object) {
    if (R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(object) + 0x10))(object);
    } else {
        CallG(DeferredDelete, object);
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
    const u32 globals_type = R<u32>(state + 0x70);
    const u64 globals = R<u64>(state + 0x78);
    CallG(LuaPushString, state, name, u64{length});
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
    const u64 slot = top - 0x10;
    return slot >= R<u64>(state + 0x50) && (R<u32>(slot) & 0xf) - 9 <= 1;
}
/// A failed protected call: the message (tostring of the top slot when there is one) popped and printed as LUAERR.
void PrintLuaError(u64 state) {
    const u64 top = R<u64>(state + 0x48);
    u64 message = 0;
    if (top - 0x10 >= R<u64>(state + 0x50)) {
        message = CallG(LuaToString, state, top - 0x10, u64{0});
    }
    W<u64>(state + 0x48, R<u64>(state + 0x48) - 0x10);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, ...)>(Global(ErrorPrint))(state, Global(ErrorFormat), message != 0 ? message : Global(UnknownError));
    mgr_errors.fetch_add(1, std::memory_order_relaxed);
}
s32 Pcall(u64 state, s32 args) {
    return static_cast<s32>(CallG(LuaPcall, state, args, s32{-1}, s32{0}));
}
/// The engine's interned name `id`: its string (+ 0) and length (+ 0x14) in the name table (0x20 bytes an entry).
void PushName(u64 state, u32 id) {
    const u64 entry = Global(NameTable) + 0x20ull * id;
    CallG(LuaPushString, state, R<u64>(entry), u64{R<u16>(entry + 0x14)});
}

/// The VM's tick (HavokScript `hks_tick`, inlined in the run): the profiler's counters (global state + 0x4a8 ..) paused around it, the debug hook called.
void VmTick(u64 state) {
    const u64 g = R<u64>(state + 0x10);
    const u32 saved_status = R<u32>(state + 0xc4);
    const u64 saved_depth = R<u64>(g + 0x4b0);
    const u64 now = __rdtsc();
    const s64 a8 = R<s64>(g + 0x4a8), b0 = R<s64>(g + 0x4b0);
    const u64 delta = now - R<u64>(g + 0x4b8);
    W<u64>(g + 0x4c0, R<u64>(g + 0x4c0) + (delta & static_cast<u64>(a8 >> 63)));
    W<u64>(g + 0x4c8, R<u64>(g + 0x4c8) + (delta & static_cast<u64>(b0 >> 63)));
    const u64 counts = R<u64>(g + 0x4e8);
    W<u32>(g + 0x4e8, static_cast<u32>(counts) + static_cast<u32>((a8 >> 63) & 1));
    W<u32>(g + 0x4ec, static_cast<u32>(counts >> 32) + static_cast<u32>((b0 >> 63) & 1));
    W<s64>(g + 0x4a8, a8 - 1);
    W<u64>(g + 0x4b0, 0);
    W<u64>(g + 0x4b8, now);
    W<u32>(state + 0xc4, 0);
    CallG(VmTickStep, state);
    if (const u64 hook = R<u64>(R<u64>(state + 0x10) + 0x498); hook != 0 && R<u32>(hook + 0x20) == 0) {
        W<u64>(hook + 8, state);
        W<u32>(hook + 0x20, 1);
        const u64 target = R<u64>(hook + 0x18);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(R<u64>(R<u64>(target) + 0x18))(target, hook);
        W<u32>(hook + 0x20, R<u32>(hook + 0x20) - 1);
        W<u64>(hook + 8, 0);
    }
    if (R<u32>(state + 0xc4) != 0xfffffe0cu) {
        const u64 later = __rdtsc();
        W<u64>(g + 0x4c0, R<u64>(g + 0x4c0) - R<u64>(g + 0x4b8) + later);
        W<u32>(g + 0x4e8, R<u32>(g + 0x4e8) + 1);
        W<u64>(g + 0x4a8, R<u64>(g + 0x4a8) + 1);
        W<u64>(g + 0x4b0, saved_depth);
        W<u64>(g + 0x4b8, later);
        W<u32>(state + 0xc4, saved_status);
    }
}

/// Timed script callbacks (+ 0x70f0 array, count + 0x70f8): each ready one ({s32 value, u32 registry ref, object, u32 ready}) is called with its object
/// and value, then removed (last moved into its place), its ref and object dropped, the entry deleted; the same index is looked at again.
void RunTimers(u64 manager) {
    if (R<u32>(manager + 0x70f8) == 0) {
        return;
    }
    u32 i = 0;
    do {
        for (;;) {
            const u64 entry = R<u64>(R<u64>(manager + 0x70f0) + 8ull * static_cast<s64>(static_cast<s32>(i)));
            if (R<u32>(entry + 0x10) == 0) {
                break;
            }
            const u64 state = Vm(manager);
            const u64 top = R<u64>(state + 0x48);
            CallG(LuaRawGetI, state, R<u64>(state + 0x10) + 0x1c8, R<u32>(entry + 4), top);
            W<u64>(state + 0x48, top + 0x10);
            CallG(PushObject, Vm(manager), R<u64>(entry + 8));
            const u64 vm = Vm(manager);
            const u64 slot = R<u64>(vm + 0x48);
            W<float>(slot + 8, static_cast<float>(R<s32>(entry)));
            W<u32>(slot, LuaNumber);
            W<u64>(vm + 0x48, slot + 0x10);
            if (Pcall(Vm(manager), 2) != 0) {
                PrintLuaError(Vm(manager));
            }
            u32 count = R<u32>(manager + 0x70f8);
            if (count - 1 > i) {
                W<u64>(R<u64>(manager + 0x70f0) + 8ull * i, R<u64>(R<u64>(manager + 0x70f0) + 8ull * (count - 1)));
                count = R<u32>(manager + 0x70f8);
            }
            W<u32>(manager + 0x70f8, count - 1);
            CallG(LuaUnref, Vm(manager), R<u32>(entry + 4));
            if (const u64 object = R<u64>(entry + 8); object != 0) {
                W<u64>(entry + 8, 0);
                ReleaseRef32(object);
            }
            CallG(OperatorDelete, entry);
            mgr_timers.fetch_add(1, std::memory_order_relaxed);
            if (i >= R<u32>(manager + 0x70f8)) {
                return;
            }
        }
        ++i;
    } while (i < R<u32>(manager + 0x70f8));
}

/// The console command ring (16 entries of 0x104 bytes at + 0x38: a name, then an exit code at + 0x100; read + 0x1078, write + 0x107c, lock + 0x1080):
/// each command run by the console (App + 0x38); a failed one with an exit code requests the exit.
void RunCommands(u64 manager) {
    for (;;) {
        SpinLock(manager + 0x1080);
        const u32 read = R<u32>(manager + 0x1078);
        if (read == R<u32>(manager + 0x107c)) {
            SpinUnlock(manager + 0x1080);
            return;
        }
        alignas(8) char command[0x104];
        std::memcpy(command, reinterpret_cast<const void*>(manager + 0x38 + 0x104ull * (read & 0xf)), sizeof(command));
        W<u32>(manager + 0x1078, read + 1);
        SpinUnlock(manager + 0x1080);
        const u64 console = R<u64>(R<u64>(Global(App)) + 0x38);
        u32 id = 0;
        if (command[0] != '\0') {
            const u32 hash = static_cast<u32>(CallG(NameHash, reinterpret_cast<u64>(command)));
            id = static_cast<u32>(CallG(NameIntern, reinterpret_cast<u64>(command), hash, static_cast<u64>(std::strlen(command)), u32{0}));
        }
        const s32 ran = static_cast<s32>(CallG(ConsoleRun, console, u64{0}, reinterpret_cast<u64>(&id), u64{0}));
        if (id != 0) {
            if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(NameTable) + 0x20ull * id + 0x10)).fetch_sub(1) == 1) {
                CallG(NameFree, id);
            }
            id = 0;
        }
        mgr_commands.fetch_add(1, std::memory_order_relaxed);
        s32 code;
        std::memcpy(&code, command + 0x100, 4);
        if (ran == 0 && code != 0) {
            const u64 app = R<u64>(Global(App));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, s32, ...)>(Global(ErrorPrint))(0, Global(ExitFormat), code);
            W<u32>(app + 0x1f8, 1);
            if (R<u32>(app + 0x1fc) == 0) {
                W<s32>(app + 0x1fc, code);
            }
        }
    }
}

bool NameSelectable(u32 id, u64* entry_out) {
    if (id == 0) {
        return false;
    }
    const u64 entry = R<u64>(Global(NameTable) + 0x20ull * id + 0x18);
    *entry_out = entry;
    return entry != 0 && ((R<u8>(entry + 0x16) & 4) != 0 || (R<u8>(GuestTcb() - 0x38) & 1) == 1);
}
/// `onSelect` / `onUnselect` with the selected object's name.
void CallWithName(u64 manager, u64 state, u64 name, u32 length, u64 entry) {
    if (!LookupGlobal(state, name, length)) {
        W<u64>(Vm(manager) + 0x48, R<u64>(Vm(manager) + 0x48) - 0x10);
        return;
    }
    PushName(state, R<u32>(entry + 0xc));
    if (Pcall(Vm(manager), 1) != 0) {
        PrintLuaError(Vm(manager));
    }
}

/// The script message queue (+ 0x10a0): Receive(value, name), a chunk loaded and run, onSelect(name) / onUnselect(name or nothing).
void RunMessages(u64 manager) {
    const u64 state = Vm(manager);
    if (R<u64>(manager + 0x10a0) == 0) {
        return;
    }
    u64 message = 0;
    while (static_cast<s32>(CallG(NextMessage, R<u64>(manager + 0x10a0), reinterpret_cast<u64>(&message))) != 0) {
        mgr_messages.fetch_add(1, std::memory_order_relaxed);
        const u32 kind = R<u32>(message + 0xc);
        if (kind == R<u32>(Global(MsgReceive))) {
            if (!LookupGlobal(state, Global(ReceiveName), 7)) {
                W<u64>(Vm(manager) + 0x48, R<u64>(Vm(manager) + 0x48) - 0x10);
                continue;
            }
            const u64 top = R<u64>(state + 0x48);
            W<float>(top + 8, static_cast<float>(static_cast<u64>(R<u32>(message + 0x18))));
            W<u32>(top, LuaNumber);
            W<u64>(state + 0x48, top + 0x10);
            PushName(state, R<u32>(message + 0x14));
            if (Pcall(state, 2) != 0) {
                PrintLuaError(state);
            }
        } else if (kind == R<u32>(Global(MsgLoad))) {
            const s32 loaded = static_cast<s32>(CallG(LuaLoadBuffer, state, R<u64>(state + 0x10) + 0x558, message + 0x18));
            if (loaded != 0 || Pcall(state, 0) != 0) {
                PrintLuaError(state);
            }
        } else if (kind == R<u32>(Global(MsgSelect))) {
            u64 entry = 0;
            if (NameSelectable(R<u32>(message + 0x10), &entry)) {
                CallWithName(manager, state, Global(SelectName), 8, entry);
            } else {
                const bool found = LookupGlobal(state, Global(UnselectName), 10);
                const u64 vm = Vm(manager);
                if (!found) {
                    W<u64>(vm + 0x48, R<u64>(vm + 0x48) - 0x10);
                } else if (Pcall(vm, 0) != 0) {
                    PrintLuaError(Vm(manager));
                }
            }
        } else if (kind == R<u32>(Global(MsgUnselect))) {
            u64 entry = 0;
            if (NameSelectable(R<u32>(message + 0x10), &entry)) {
                CallWithName(manager, state, Global(UnselectName), 10, entry);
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
    const u64 pending = R<u64>(manager + 0x68b0);
    const u32 size = static_cast<u32>(pending);
    if (size == 0) {
        return;
    }
    const u64 app = R<u64>(Global(App));
    u32 half;
    if (R<u64>(app + 0x108) == 0) {
        half = static_cast<u32>(pending >> 32);
    } else {
        const u32 kind = (R<u8>(Global(DebugFlag)) & 1) != 0 ? 0xc7001bu : 0x5bu;
        const u32 current = R<u32>(manager + 0x68b4);
        const u64 device = R<u64>(app + 0xb0);
        const u64 self = Call0(PthreadSelf);
        if (R<u64>(device + 0x350) != self) {
            Mutex(MutexLock, device + 0x348);
            W<u64>(device + 0x350, self);
        }
        W<u32>(device + 0x358, R<u32>(device + 0x358) + 1);
        const u64 ring = R<u64>(device + 0x390);
        const u32 used = static_cast<u32>(ring), next = used + 0x30;
        if (next < static_cast<u32>(ring >> 32)) {
            const u64 record = R<u64>(device + 0x388) + used;
            W<u64>(record + 8, 0x300000000dull);
            W<u64>(record, Global(DebugRecordVtable));
            W<u64>(record + 0x10, manager + 0x10b0 + 0x2c00ull * current);
            W<u32>(record + 0x18, size);
            W<u32>(record + 0x1c, 0);
            W<u32>(record + 0x20, 8);
            W<u32>(record + 0x24, kind);
            W<u32>(record + 0x28, 0);
            W<u32>(device + 0x390, next);
        }
        W<u32>(device + 0x358, R<u32>(device + 0x358) - 1);
        if (R<u32>(device + 0x358) == 0) {
            W<u64>(device + 0x350, 0);
            Mutex(MutexUnlock, device + 0x348);
        }
        half = R<u32>(manager + 0x68b4);
        mgr_debug.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(manager + 0x68b0, 0);
    W<u32>(manager + 0x68b4, half ^ 1);
}
} // namespace

u64 PS4_SYSV_ABI ScriptManagerTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A13c (0x01d114f0, `Task:ScriptMgr`'s run), under the script manager's lock: the VM tick, the two script steps, timed callbacks, console commands,
    // script messages, the debug buffer. Without a VM the engine runs (its assertion).
    if (LegacyOn()) {
        return 0;
    }
    const u64 manager = R<u64>(R<u64>(Global(App)) + 0x40);
    if (Vm(manager) == 0) {
        mgr_engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    ScriptLock lock{manager};
    VmTick(Vm(manager));
    CallG(ScriptStepA, Vm(manager));
    CallG(ScriptStepB, Vm(manager));
    RunTimers(manager);
    RunCommands(manager);
    RunMessages(manager);
    SubmitDebug(manager);
    mgr_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}


namespace {
constexpr u64 BehindQueue = 0x068906d0, BehindMessageKind = 0x069a25fc, BehindHandlers = 0x069a25d0, LuaCallNamed = 0x01ad4610,
              BehindTickName = 0x02584731;
std::atomic<u64> behind_runs{0}, behind_messages{0}, behind_handled{0};
} // namespace

u64 PS4_SYSV_ABI BehindPhysicsTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A13d (0x01252cf0, `BehindPhysicsScriptTickTask`'s run): the behind-physics message list drained under the script manager's lock (each message of its
    // kind to the handler registered for its key: (value + 0x20, message, + 0x2c, + 0x30, + 0x34)), the last message released, then the Lua function
    // `behindPhysicsTick` called through the engine's named-call helper with the scaled and the real step (two number arguments).
    if (LegacyOn()) {
        return 0;
    }
    if (R<u64>(Global(BehindQueue)) != 0) {
        u64 message = 0;
        {
            ScriptLock lock{R<u64>(R<u64>(Global(App)) + 0x40)};
            while (static_cast<s32>(CallG(NextMessage, R<u64>(Global(BehindQueue)), reinterpret_cast<u64>(&message))) != 0) {
                behind_messages.fetch_add(1, std::memory_order_relaxed);
                if (R<u32>(message + 0xc) != R<u32>(Global(BehindMessageKind))) {
                    continue;
                }
                const u32 key = R<u32>(message + 0x28);
                for (u64 node = R<u64>(R<u64>(Global(BehindHandlers)) + 0x870 + 8ull * (key & 0xf)); node != 0; node = R<u64>(node + 0x10)) {
                    if (R<u32>(node) != key) {
                        continue;
                    }
                    if (const u64 handler = R<u64>(node + 8); handler != 0) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(handler)(R<u64>(message + 0x20), message, message + 0x2c, message + 0x30,
                                                                                               message + 0x34);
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
    const u64 app = R<u64>(Global(App));
    Argument args[2] = {{4, 0, R<u32>(app + 0x19c)}, {4, 0, R<u32>(app + 0x194)}}; // 4: a number (float bits)
    CallG(LuaCallNamed, Global(BehindTickName), u64{2}, reinterpret_cast<u64>(args), u64{0});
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
    return {{"enabled", !LegacyOn()},
            {"manager", {{"runs", mgr_runs.load()}, {"engine", mgr_engine.load()}, {"timers", mgr_timers.load()}, {"commands", mgr_commands.load()},
                         {"messages", mgr_messages.load()}, {"lua_errors", mgr_errors.load()}, {"debug_records", mgr_debug.load()}}},
            {"behind_physics", {{"runs", behind_runs.load()}, {"messages", behind_messages.load()}, {"handled", behind_handled.load()}}},
            {"lua_tick", {{"runs", tick_runs.load()}, {"called", tick_called.load()}, {"missing", tick_missing.load()}, {"errors", tick_errors.load()}}},
            {"gc", {{"runs", gc_runs.load()}, {"steps", gc_steps.load()}, {"cycles_finished", gc_cycles.load()}, {"budget_spent", gc_timeouts.load()}, {"scale_milli_sum", gc_scale_milli.load()}, {"budget_ns_sum", gc_budget_ns.load()},
                    {"heap_kb", gc_heap_kb.load()}, {"heap_max_kb", gc_heap_max_kb.load()}}}};
}

} // namespace Core::NativeScripts
