// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A14: see native_ai.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include "native/native_intrin.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_test_delay.h"
#include "native/native_c_path.h"
#include "native/native_ai.h"
#include "native/native_camera.h"
#include "native/native_draw.h"
#include "native/native_hooks.h"

namespace Core::NativeAi {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
u64 ToGhidra(u64 runtime) {
    const u64 base = NativeDraw::ImageBase();
    return runtime >= base && runtime < base + 0x6000000 ? runtime - base + 0x1000000 : 0;
}
bool CensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_TASK_RUN_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

constexpr u64 NameTable = 0x02716230;

extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

std::mutex census_mutex;
struct TaskSeen {
    std::string name;
    u64 vtable = 0, count = 0;
};
std::map<u64, TaskSeen> census; // run function (ghidra) -> name, vtable, runs
std::atomic<u64> census_calls{0}, census_no_task{0};
thread_local u64 t_task_run = 0, t_task = 0;
} // namespace

u64 TakeTaskRun(std::string* name) {
    const u64 run = t_task_run, task = t_task;
    t_task_run = 0, t_task = 0;
    if (run != 0 && name != nullptr) {
        if (const u32 id = R<u32>(task + 0x10); id != 0 && id < 0x100000) {
            if (const u64 text = R<u64>(Global(NameTable) + 0x20ull * id); text != 0) {
                *name = std::string(reinterpret_cast<const char*>(text), strnlen(reinterpret_cast<const char*>(text), 96));
            }
        }
    }
    return run;
}

u64 PS4_SYSV_ABI TaskRunCensus(GuestHooks::MidContext* c) {
    census_calls.fetch_add(1, std::memory_order_relaxed);
    if (Core::TestDelay::JobTimesOn() && c->rdi != 0) { // job CPU census: which task this run step runs
        t_task = c->rdi;
        t_task_run = ToGhidra(R<u64>(R<u64>(c->rdi) + 0x28));
    }
    if (!CensusOn()) {
        return 0;
    }
    const u64 task = c->rdi; // the current task (TCB - 0x18), loaded by the engine just before
    if (task == 0) {
        census_no_task.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 vtable = R<u64>(task);
    const u64 run = ToGhidra(R<u64>(vtable + 0x28));
    std::scoped_lock lock{census_mutex};
    TaskSeen& seen = census[run];
    if (seen.count++ == 0) {
        seen.vtable = ToGhidra(vtable);
        if (const u32 id = R<u32>(task + 0x10); id != 0 && id < 0x100000) {
            if (const u64 text = R<u64>(Global(NameTable) + 0x20ull * id); text != 0) {
                seen.name = std::string(reinterpret_cast<const char*>(text), strnlen(reinterpret_cast<const char*>(text), 96));
            }
        }
    }
    return 0;
}


namespace {
constexpr u64 App = 0x069a1b40, JobSystem = 0x069f2b40;
constexpr u64 LuaCallNamed = 0x01ad4610, NewJobGroup = 0x01e45da0, NewJob = 0x01e462c0, SubmitJob = 0x01e46050, ReleaseGroup = 0x01e4bd50,
              FreeJob = 0x01e4baf0;
constexpr u64 TypeAiCharacter = 0x06891fa0, TypeAiSimple = 0x06834c10, TypeCondor = 0x06835828, MinStep = 0x024eb374;
constexpr u64 PrepareTickName = 0x02544671, EnemyTickName = 0x025400f0;
constexpr u64 ManagerJob = 0x01296620, ManagerJobVtable = 0x026d1220, EntityJob = 0x01296710, EntityJobVtable = 0x026d1240;

std::atomic<u64> condor_runs{0}, condor_char{0}, condor_simple{0}, condor_lua{0}, jobs_runs{0}, jobs_started{0};

template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
template <class... A>
u64 CallG(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_AI"); return e != nullptr && e[0] == '1'; }();
    return on;
}
/// Is the engine object of the class whose type record is at the global `type` (its type chain from + 0x18)?
bool IsA(u64 object, u64 type) {
    const u64 wanted = R<u64>(Global(type));
    for (u64 t = R<u64>(object + 0x18); t != 0; t = R<u64>(t)) {
        if (t == wanted) {
            return true;
        }
    }
    return false;
}
/// An AI manager's entity (+ 0x28 array, count + 0x30) that takes part this tick: enabled (+ 0x30), its info (+ 0x28) not switched off (+ 0x24 bit 7),
/// and when it is a "needs a body" kind (+ 0x24 bit 6) one that has one (+ 0x48).
bool Active(u64 entity) {
    if (R<u32>(entity + 0x30) == 0) {
        return false;
    }
    const u64 info = R<u64>(entity + 0x28);
    const u32 flags = R<u32>(info + 0x24);
    if (static_cast<s8>(flags) < 0) {
        return false;
    }
    return (flags & 0x40) == 0 || R<u32>(info + 0x48) != 0;
}
/// One argument of the engine's named Lua call (0x01ad4610): {type, value}; 1 an engine object, 4 a number (float bits).
struct LuaArg {
    u32 type, unused;
    u64 value;
};
void CallLua(u64 name, LuaArg* args, u64 count) {
    u32 result = 0;
    CallG(LuaCallNamed, Global(name), count, reinterpret_cast<u64>(args), reinterpret_cast<u64>(&result));
}

struct JobDescriptor {
    u64 callback;
    u32 kind, unused;
    u64 signal, sync;
    u32 mask;
};
u64 GroupEntry(u64 handle) {
    if (handle == 0) {
        return 0;
    }
    const u64 table = R<u64>(R<u64>(Global(JobSystem)) + 0xa0);
    const u64 entry = table + 0x28ull * static_cast<s32>(static_cast<u32>(handle));
    return R<u32>(entry + 0x1c) == static_cast<u32>(handle >> 32) ? entry : 0;
}
u64 SignalOf(u64 group) {
    const u64 entry = GroupEntry(group);
    if (entry != 0) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(entry + 0x18)).fetch_add(1);
    }
    return entry;
}
u64 StartJob(const JobDescriptor& desc, u64 vtable, u64 object, u32 step) {
    JobDescriptor d = desc;
    const u64 job = CallG(NewJob, reinterpret_cast<u64>(&d));
    W<u64>(job + 0x38, 0);
    W<u64>(job + 0x30, Global(vtable));
    W<u64>(job + 0x40, object);
    W<u32>(job + 0x48, step);
    const u64 counter = R<u64>(job + 0x10);
    W<u64>(job + 0x38, counter != 0 ? (u64{R<u32>(counter + 0x1c)} << 32) | R<u32>(counter + 0x20) : 0);
    return job;
}
void DropJob(u64 job) {
    if (job == 0 || std::atomic_ref<u32>(*reinterpret_cast<u32*>(job + 0x28)).fetch_sub(1) != 1) {
        return;
    }
    const u64 system = R<u64>(Global(JobSystem));
    if ((R<u8>(system + 0x100) & 1) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Virtual(system, 0x70))(system, job);
    } else {
        CallG(FreeJob, system, job, u32{0xffffffffu});
    }
}
void Release(u64 signal) {
    if (signal != 0) {
        CallG(ReleaseGroup, R<u64>(Global(JobSystem)), signal);
    }
}
} // namespace

u64 PS4_SYSV_ABI CondorTick(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    // A14a (0x01295ff0, an Ai2 task's step on the AI manager *(0x06832568) + 0x38): each active entity, when the step is above the minimum: a character
    // entity's update (slot + 0xa0), a simple one's (slot + 0x98); a Condor (Trico) entity also gets Lua `Ai2.Condor.PrepareTickPermanent(info, entity, dt)`;
    // then Lua `Ai2.CondorUtils.EnemyCondorTick(dt)`.
    if (LegacyOn()) {
        return 0;
    }
    const u32 step_bits = R<u32>(R<u64>(Global(App)) + 0x19c);
    float step;
    std::memcpy(&step, &step_bits, 4);
    const u32 count = R<u32>(manager + 0x30);
    const float minimum = R<float>(Global(MinStep));
    using Update = void(PS4_SYSV_ABI*)(float, u64);
    for (u32 i = 0; i < count; ++i) {
        const u64 entity = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
        if (!Active(entity)) {
            continue;
        }
        if (IsA(entity, TypeAiCharacter)) {
            if (step > minimum) {
                reinterpret_cast<Update>(Virtual(entity, 0xa0))(step, entity);
                condor_char.fetch_add(1, std::memory_order_relaxed);
            }
            if (IsA(entity, TypeCondor)) {
                LuaArg args[3] = {{1, 0, R<u64>(entity + 0x28)}, {1, 0, entity}, {4, 0, step_bits}};
                CallLua(PrepareTickName, args, 3);
                condor_lua.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (IsA(entity, TypeAiSimple)) {
            if (step > minimum) {
                reinterpret_cast<Update>(Virtual(entity, 0x98))(step, entity);
                condor_simple.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    LuaArg tick[1] = {{4, 0, step_bits}};
    CallLua(EnemyTickName, tick, 1);
    condor_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI EntityJobs(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    // A14b (0x01296260, an Ai2 task's step): with a positive step, a child job for the manager (callback 0x01296620) signalling a new group, then one job
    // per active character entity that has work (+ 0x440), callback 0x01296710 with its sync word + 0x448, each submitted to the group of the job before it
    // (the first to the manager's group), so the entities run one after the other.
    if (LegacyOn()) {
        return 0;
    }
    const u32 step_bits = R<u32>(R<u64>(Global(App)) + 0x19c);
    float step;
    std::memcpy(&step, &step_bits, 4);
    if (0.0f >= step) { // the engine's test: NaN still runs
        jobs_runs.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    u64 group = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(NewJobGroup))();
    JobDescriptor first{};
    first.callback = Global(ManagerJob);
    first.signal = SignalOf(group);
    const u64 manager_job = StartJob(first, ManagerJobVtable, manager, step_bits);
    const u32 count = R<u32>(manager + 0x30);
    for (u32 i = 0; i < count; ++i) {
        const u64 entity = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
        if (!Active(entity) || !IsA(entity, TypeAiCharacter) || R<u32>(entity + 0x440) == 0) {
            continue;
        }
        const u64 next = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(NewJobGroup))();
        JobDescriptor desc{};
        desc.callback = Global(EntityJob);
        desc.signal = SignalOf(next);
        desc.sync = entity + 0x448;
        desc.mask = 0xffffffffu;
        u64 job = StartJob(desc, EntityJobVtable, entity, step_bits);
        CallG(SubmitJob, group, reinterpret_cast<u64>(&job));
        DropJob(job);
        Release(desc.signal);
        group = next;
        jobs_started.fetch_add(1, std::memory_order_relaxed);
    }
    DropJob(manager_job);
    Release(first.signal);
    jobs_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}


namespace {
std::atomic<u64> probe_runs{0}, probe_updates{0}, probe_grids{0}, probe_cells{0}, probe_queued{0};

/// The engine's fast 1 / sqrt: the hardware estimate with one Newton step, ((r * r) * v + K380) * (r * K37c), 0 unless v + K378 > 0. Kept as separate
/// statements so the compiler keeps the engine's order.
float InvLength(float v) {
    const float k378 = R<float>(Global(0x024eb378)), k37c = R<float>(Global(0x024eb37c)), k380 = R<float>(Global(0x024eb380));
    const float test = v + k378;
    if (!(test > 0.0f)) {
        return 0.0f;
    }
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(v)));
    const float half = r * k37c;
    float t = r * r;
    t = t * v;
    t = t + k380;
    return t * half;
}
/// Drops the probe result object a grid cell holds (+ 0xa8): taken atomically, its count (+ 8) released; the last release deletes it (slot + 0x10 on a
/// thread marked + TCB - 0x48 bit 0, after marking it dead, else 0x01cd54c0).
void DropProbeResult(u64 tcb, u64 slot) {
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(0);
    if (old == 0 || R<u32>(old + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> count(*reinterpret_cast<u32*>(old + 8));
    if (count.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(tcb - 0x48) & 1) == 1) {
        count.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(old, 0x10))(old);
    } else {
        CallG(0x01cd54c0, old);
    }
}
bool ProbeVerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_PROBE_VERIFY"); return e != nullptr && e[0] == '1'; }();
    return on;
}
// TLG_VKB_PROBE_VERIFY=1: our layout is worked out without writing, the engine runs the tick, and the next tick compares the cells' segments.
std::mutex verify_lock;
std::map<u64, std::array<u32, 8>> verify_expected;
std::atomic<u64> verify_same{0}, verify_differ{0};
std::string verify_first;
void CheckExpected() {
    std::scoped_lock lock(verify_lock);
    for (const auto& [segment, want] : verify_expected) {
        bool same = true;
        for (u32 k = 0; k < 8; ++k) {
            same = same && R<u32>(segment + 4ull * k) == want[k];
        }
        (same ? verify_same : verify_differ).fetch_add(1);
        if (!same && verify_first.empty()) {
            verify_first = "want";
            for (u32 k = 0; k < 8; ++k) {
                verify_first += fmt::format(" {:08x}", want[k]);
            }
            verify_first += " got";
            for (u32 k = 0; k < 8; ++k) {
                verify_first += fmt::format(" {:08x}", R<u32>(segment + 4ull * k));
            }
        }
    }
    verify_expected.clear();
}
} // namespace

u64 PS4_SYSV_ABI ProbeGrids(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    // A14c (0x01296750, an Ai2 task's step): each active entity's slot + 0x60 with the step; then every probe grid of the world list *(0x06834230) that
    // is idle (+ 0x6c = 1, + 0x70 = 0) and complete (+ 0x80 cells = columns + 0x64 x rows + 0x68): the grid's plane from its direction (+ 0x50, + 0x58)
    // and the world axes (0x068342d0..d8); up to + 0x90 cells a tick that are new (state 0: laid out on the plane around + 0x40..0x4c, spacing + 0x60)
    // or to redo (state 2: in place) get a vertical segment (half height + 0x9c / + 0xa0), their old result dropped, the state stepped, and a ray
    // probe queued in the physics command buffer (app + 0xb0: + 0x388, used / size + 0x390, lock + 0x348).
    const bool dry = ProbeVerifyOn();
    if (dry) {
        CheckExpected();
    }
    if (LegacyOn()) {
        return 0;
    }
    const float step = R<float>(R<u64>(Global(App)) + 0x19c);
    if (!dry && !(0.0f >= step)) {
        const u32 count = R<u32>(manager + 0x30);
        for (u32 i = 0; i < count; ++i) {
            const u64 entity = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
            if (Active(entity)) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Virtual(entity, 0x60))(step, entity);
                probe_updates.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const u64 tcb = __readgsqword(runtime_thread_tcb_offset());
    struct {
        u64 items;
        u32 count, capacity, allocator, zero;
    } list{};
    if (const u64 owner = R<u64>(tcb - 0x40); owner != 0) {
        list.allocator = R<u32>(owner + 0x18);
    }
    CallG(0x01d897c0, R<u64>(Global(0x06834230)), reinterpret_cast<u64>(&list));
    const float axis_x = R<float>(Global(0x068342d0)), axis_y = R<float>(Global(0x068342d4)), axis_z = R<float>(Global(0x068342d8));
    for (u32 g = 0; g < list.count; ++g) {
        const u64 grid = R<u64>(list.items + 8ull * static_cast<s32>(g));
        if (R<u32>(grid + 0x6c) != 1 || R<u32>(grid + 0x70) != 0) {
            continue;
        }
        const u32 columns = R<u32>(grid + 0x64), rows = R<u32>(grid + 0x68), cells = rows * columns;
        if (R<u32>(grid + 0x80) != cells) {
            continue;
        }
        probe_grids.fetch_add(1, std::memory_order_relaxed);
        const float dx = R<float>(grid + 0x50), dz = R<float>(grid + 0x58);
        float len = dx * dx;
        float zz = dz * dz;
        len = zz + len;
        const float inv = InvLength(len);
        const float zn = inv * dz, xn = inv * dx;
        const float ay_z = axis_y * zn, ay_x = axis_y * xn;
        float side = zn * axis_x;
        const float xd = xn * axis_z;
        side = side - xd;
        float len2 = ay_x * ay_x;
        const float a2 = ay_z * ay_z;
        len2 = len2 + a2;
        const float s2 = side * side;
        len2 = len2 + s2;
        const float inv2 = InvLength(len2);
        if (cells == 0) {
            continue;
        }
        const float across_x = inv2 * ay_z, across_y = inv2 * side, across_z = inv2 * ay_x;
        const float base_x = R<float>(grid + 0x40), base_y = R<float>(grid + 0x44), base_z = R<float>(grid + 0x48);
        const u32 base_w = R<u32>(grid + 0x4c);
        const float spacing = R<float>(grid + 0x60);
        const float half_columns = static_cast<float>(static_cast<s32>(columns >> 1)) * spacing;
        const float half_rows = static_cast<float>(static_cast<s32>(rows >> 1)) * spacing;
        u32 done = 0;
        u32 tag = R<u32>(grid + 0x94);
        for (u32 i = 0; i < cells; ++i) {
            const u64 cell = R<u64>(grid + 0x78) + 0xd0ull * static_cast<s32>(i);
            const u32 state = R<u32>(cell + 0xc0);
            float x, y, z, half;
            u32 w, probe_tag;
            if (state == 0) {
                probe_tag = tag;
                const float cell_spacing = R<float>(grid + 0x60);
                const u32 row_of = rows != 0 ? i / R<u32>(grid + 0x68) : 0, column_of = i % R<u32>(grid + 0x68);
                float a = static_cast<float>(static_cast<s64>(row_of)) * cell_spacing;
                a = half_columns - a;
                const float along_x = a * xn, along_z = a * zn;
                const float c = cell_spacing * static_cast<float>(static_cast<s64>(column_of));
                float b = half_rows - c;
                b = b * across_x;
                const float bb = c - half_rows;
                x = b + base_x;
                x = x + along_x;
                y = bb * across_y;
                float zt = bb * across_z;
                zt = zt + base_z;
                y = y + base_y;
                z = zt + along_z;
                w = base_w;
                half = R<float>(grid + 0x9c);
            } else if (state == 2) {
                probe_tag = R<u32>(grid + 0x98);
                x = R<float>(cell);
                y = R<float>(cell + 4);
                z = R<float>(cell + 8);
                w = R<u32>(cell + 0xc);
                half = R<float>(grid + 0xa0);
            } else {
                continue;
            }
            if (dry) {
                std::array<u32, 8> want{};
                const float top = half + y, bottom = y - half;
                std::memcpy(&want[0], &x, 4);
                std::memcpy(&want[1], &top, 4);
                std::memcpy(&want[2], &z, 4);
                want[3] = w;
                std::memcpy(&want[4], &x, 4);
                std::memcpy(&want[5], &bottom, 4);
                std::memcpy(&want[6], &z, 4);
                want[7] = w;
                {
                    std::scoped_lock lock(verify_lock);
                    verify_expected[cell + 0x10] = want;
                }
                ++done;
                const u64 limits = R<u64>(grid + 0x90);
                if (done >= static_cast<u32>(limits)) {
                    break;
                }
                tag = static_cast<u32>(limits >> 32);
                continue;
            }
            W<float>(cell, x);
            W<float>(cell + 4, y);
            W<float>(cell + 8, z);
            W<u32>(cell + 0xc, w);
            const u64 c2 = R<u64>(grid + 0x78) + 0xd0ull * static_cast<s32>(i);
            W<u32>(c2 + 0x40, 0xbf800000u); // no hit yet (-1)
            DropProbeResult(tcb, c2 + 0xa8);
            W<u64>(c2 + 0x90, 0);
            W<u32>(c2 + 0x44, 0xffffffffu);
            W<u64>(c2 + 0xb0, 0);
            u64 c3 = R<u64>(grid + 0x78) + 0xd0ull * static_cast<s32>(i);
            W<u32>(c3 + 0x10, R<u32>(c3));
            W<float>(c3 + 0x14, half + R<float>(c3 + 4));
            W<u64>(c3 + 0x18, R<u64>(c3 + 8));
            c3 = R<u64>(grid + 0x78) + 0xd0ull * static_cast<s32>(i);
            W<u32>(c3 + 0x20, R<u32>(c3));
            W<float>(c3 + 0x24, R<float>(c3 + 4) - half);
            W<u64>(c3 + 0x28, R<u64>(c3 + 8));
            c3 = R<u64>(grid + 0x78) + 0xd0ull * static_cast<s32>(i);
            W<u32>(c3 + 0xc0, R<u32>(c3 + 0xc0) + 1);
            const u64 segment = R<u64>(grid + 0x78) + 0xd0ull * static_cast<s32>(i) + 0x10;
            // the physics command buffer, under its recursive lock (mutex + 0x348, owner + 0x350, depth + 0x358)
            const u64 physics = R<u64>(R<u64>(Global(App)) + 0xb0);
            const u64 self = CallG(0x024bdbd8);
            if (R<u64>(physics + 0x350) != self) {
                CallG(0x024bdbf8, physics + 0x348);
                W<u64>(physics + 0x350, self);
            }
            W<s32>(physics + 0x358, R<s32>(physics + 0x358) + 1);
            const u64 used_size = R<u64>(physics + 0x390);
            const u32 used = static_cast<u32>(used_size), next = used + 0x30;
            if (next < static_cast<u32>(used_size >> 32)) {
                const u64 record = R<u64>(physics + 0x388) + used;
                W<u64>(record + 8, 0x300000000dull); // command 13 (ray probe), 0x30 bytes
                W<u64>(record, Global(0x026d0f88));
                W<u64>(record + 0x10, segment);
                W<u32>(record + 0x18, 1);
                W<u32>(record + 0x1c, 0);
                W<u32>(record + 0x20, 8);
                W<u32>(record + 0x24, probe_tag);
                W<u32>(record + 0x28, 0);
                W<u32>(physics + 0x390, next);
                probe_queued.fetch_add(1, std::memory_order_relaxed);
            }
            W<s32>(physics + 0x358, R<s32>(physics + 0x358) - 1);
            if (R<s32>(physics + 0x358) == 0) {
                W<u64>(physics + 0x350, 0);
                CallG(0x024bdbb8, physics + 0x348);
            }
            probe_cells.fetch_add(1, std::memory_order_relaxed);
            ++done;
            const u64 limits = R<u64>(grid + 0x90);
            if (done >= static_cast<u32>(limits)) {
                break;
            }
            tag = static_cast<u32>(limits >> 32);
        }
    }
    if (list.items != 0) { // the list's storage back to its allocator (header 0x10 before: kind 10 = allocator index in bits 16+), else free
        const u32 header = R<u32>(list.items - 0x10);
        const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
        if (allocator != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Virtual(allocator, 0x30))(allocator, list.items, 1);
        } else {
            W<u8>(list.items - 0x10, static_cast<u8>(header) | 0x80);
            CallG(0x024bdc08, list.items - 0x10);
        }
    }
    probe_runs.fetch_add(1, std::memory_order_relaxed);
    return dry ? 0 : 1; // verifying: the engine does the tick
}


namespace {
std::atomic<u64> manager_runs{0}, manager_added{0}, manager_removed{0}, manager_released{0}, manager_updates{0}, manager_jobs{0};

/// The engine's short sleep while a spin lock is held elsewhere: a 100 us one-shot timer on the thread's sleep queue (TCB - 0x28), waited 1 us.
void Nap(u64 tcb) {
    struct {
        s64 sec, nsec;
    } when{0, 100000};
    u32 timeout = 1;
    const u64 queue = R<u64>(tcb - 0x28);
    if (static_cast<s32>(CallG(0x024bd928, queue, u64{0}, reinterpret_cast<u64>(&when), u64{0})) == 0) {
        alignas(16) u8 event[64] = {};
        u32 got = 0;
        if (static_cast<s32>(CallG(0x024bd8b8, queue, reinterpret_cast<u64>(event), u64{1}, reinterpret_cast<u64>(&got),
                                   reinterpret_cast<u64>(&timeout))) != 0) {
            CallG(0x024bd898, queue, u64{0});
        }
    } else {
        CallG(0x024bd908, u64{1});
    }
}
/// An entity's links in the manager's lists: next + 0x38, the address that points at it + 0x40.
void Unlink(u64 node) {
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
void LinkFront(u64 head, u64 node) {
    u64 first = 0;
    if (const u64 old = R<u64>(head); old != 0) {
        W<u64>(old + 0x40, node + 0x38);
        first = R<u64>(head);
    }
    W<u64>(node + 0x38, first);
    W<u64>(node + 0x40, head);
    W<u64>(head, node);
}
/// Appends to the manager's entity array (+ 0x28, count + 0x30, capacity + 0x34, allocator index + 0x38), growing it by half (at most 0x80000) as the
/// engine's array does.
void Push(u64 manager, u64 node) {
    const u64 count_capacity = R<u64>(manager + 0x30);
    const u32 old = static_cast<u32>(count_capacity), count = old + 1;
    W<u32>(manager + 0x30, count);
    u64 items;
    if (count > static_cast<u32>(count_capacity >> 32)) {
        u32 capacity = (count >> 1) + 1;
        if (capacity >= 0x80000) {
            capacity = 0x80000;
        }
        capacity += count;
        if (capacity >= 0x1fffffff) {
            capacity = 0x1fffffff;
        }
        W<u32>(manager + 0x34, capacity);
        const u64 bytes = capacity << 3;
        if (const u64 storage = R<u64>(manager + 0x28); storage != 0) {
            const u32 header = R<u32>(storage - 0x10);
            const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Virtual(allocator, 0x28))(allocator, storage, bytes, 8, 1);
        } else {
            const u64 allocator = R<u64>(Global(0x069ac2c0) + 8ull * R<u32>(manager + 0x38));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x20))(allocator, bytes, 8, 1);
        }
        W<u64>(manager + 0x28, items);
    } else {
        items = R<u64>(manager + 0x28);
    }
    W<u64>(items + 8ull * old, node);
}
u64 AiWorld() {
    return R<u64>(R<u64>(Global(0x06832568)) + 0x38);
}
/// Adds an entity to the live list (+ 0x20) and array, and tells the AI world (0x01290c80).
void AddLive(u64 manager, u64 node) {
    LinkFront(manager + 0x20, node);
    Push(manager, node);
    CallG(0x01290c80, AiWorld(), node);
    manager_added.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI ManagerTick(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    // A14d (0x01294860, an Ai2 task's step): the manager's bookkeeping, then the characters. 0x01290420 on the array first; the parked list (+ 0x18): an
    // entity only the manager holds (count + 8 = 1) is released, others go live; under the spin lock + 0x44 the new list (+ 0x10): held only by the
    // manager -> parked, else live; then live entities held only by the manager leave the array (swap with the last) for the parked list, the AI world
    // told (0x01290550); + 0x40 = the live count; lock + 0x3c freed. With a positive step: 0x014ff0c0 (+ 0x900), each active character's update
    // (slot + 0x98), and a child job for each (0x01295090, vtable 026d1200).
    if (LegacyOn()) {
        return 0;
    }
    const u64 tcb = __readgsqword(runtime_thread_tcb_offset());
    CallG(0x01290420, manager + 0x28);
    for (u64 node = R<u64>(manager + 0x18); node != 0;) {
        const u64 next = R<u64>(node + 0x38);
        Unlink(node);
        if (R<u32>(node + 8) != 1) {
            AddLive(manager, node);
        } else {
            std::atomic_ref<u32> count(*reinterpret_cast<u32*>(node + 8));
            if (count.fetch_sub(1) == 1) {
                if ((R<u8>(tcb - 0x48) & 1) == 1) {
                    count.store(0xdeadc0deu);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(node, 0x10))(node);
                } else {
                    CallG(0x01cd54c0, node);
                }
            }
            manager_released.fetch_add(1, std::memory_order_relaxed);
        }
        node = next;
    }
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(manager + 0x44));
    for (u32 free = 0; !lock.compare_exchange_strong(free, 1); free = 0) {
        Nap(tcb);
    }
    for (u64 node = R<u64>(manager + 0x10); node != 0;) {
        const u64 next = R<u64>(node + 0x38);
        Unlink(node);
        if (R<u32>(node + 8) == 1) {
            LinkFront(manager + 0x18, node);
        } else {
            AddLive(manager, node);
        }
        node = next;
    }
    {
        u32 held = 1;
        lock.compare_exchange_strong(held, 0);
    }
    u32 limit = R<u32>(manager + 0x30);
    for (u32 i = 0; i < limit; ++i) {
        const u64 node = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
        if (R<u32>(node + 8) != 1) {
            continue;
        }
        Unlink(node);
        LinkFront(manager + 0x18, node);
        const u32 count = R<u32>(manager + 0x30);
        if (count - 1 > i) {
            const u64 items = R<u64>(manager + 0x28);
            W<u64>(items + 8ull * i, R<u64>(items + 8ull * (count - 1)));
        }
        W<u32>(manager + 0x30, R<u32>(manager + 0x30) - 1);
        CallG(0x01290550, AiWorld(), node);
        manager_removed.fetch_add(1, std::memory_order_relaxed);
        --limit;
        --i;
    }
    W<u32>(manager + 0x40, R<u32>(manager + 0x30));
    {
        u32 held = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(manager + 0x3c)).compare_exchange_strong(held, 0);
    }
    const u32 step_bits = R<u32>(R<u64>(Global(App)) + 0x19c);
    float step;
    std::memcpy(&step, &step_bits, 4);
    if (!(0.0f >= step)) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Global(0x014ff0c0))(step, R<u64>(manager + 0x900));
        const u32 count = R<u32>(manager + 0x30);
        for (u32 i = 0; i < count; ++i) {
            const u64 entity = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
            if (Active(entity) && IsA(entity, TypeAiCharacter)) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Virtual(entity, 0x98))(step, entity);
                manager_updates.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const u32 count2 = R<u32>(manager + 0x30);
        for (u32 i = 0; i < count2; ++i) {
            const u64 entity = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
            if (Active(entity) && IsA(entity, TypeAiCharacter)) {
                JobDescriptor desc{};
                desc.callback = Global(0x01295090);
                DropJob(StartJob(desc, 0x026d1200, entity, step_bits));
                manager_jobs.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    manager_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}


// ---- A14 rest: the Ai2 prepare step 0x012950d0 (task Ai2PrepareTick) ----
namespace {
constexpr u64 ContactTable = 0x068927e0; // 5 entries {u32 kind, u32 chain id}
constexpr u64 ContactThresholds = 0x025afb00, CallKindTable = 0x025384a0, CondorName = 0x025a5c7b;
constexpr u64 TypeNamed = 0x069a1f80, TypeContact = 0x0683dba8, TypeChainBody = 0x069af960, TypeHolder = 0x069b02d0, TypePrepared = 0x0683db00;

std::atomic<u64> prep_runs{0}, prep_iterations{0}, prep_present{0}, prep_push{0}, prep_call{0}, prep_updates{0}, prep_grids{0}, prep_hits{0},
    prep_redo{0}, prep_done{0}, prep_grids_done{0};

bool PrepareLegacy() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_AI_PREPARE"); return e != nullptr && e[0] == '1'; }();
    return on || LegacyOn();
}
bool PrepareVerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_AI_PREPARE_VERIFY"); return e != nullptr && e[0] == '1'; }();
    return on;
}

/// The engine's reader count on an object (0x0120d030 takes it, a locked decrement gives it back).
void ReadEnter(u64 word) {
    CallG(0x0120d030, word);
}
void ReadLeave(u64 word) {
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).fetch_sub(1);
}
/// The first component (list + 0x58, count + 0x60) of an object whose class is `type`, under the object's reader count (+ 0x30).
u64 FindComponent(u64 object, u64 type) {
    ReadEnter(object + 0x30);
    u64 found = 0;
    const u32 count = R<u32>(object + 0x60);
    const u64 items = R<u64>(object + 0x58);
    for (u32 i = 0; i < count; ++i) {
        const u64 c = R<u64>(items + 8ull * static_cast<s32>(i));
        if (c != 0 && IsA(c, type)) {
            found = c;
            break;
        }
    }
    ReadLeave(object + 0x30);
    return found;
}
/// The world object registry (app + 0x108): read entry unless this thread is its writer (+ 0x248), count + 0x23c.
bool RegistryEnter() {
    const u64 registry = R<u64>(R<u64>(Global(App)) + 0x108);
    if (CallG(0x024bdbd8) == R<u64>(registry + 0x248)) {
        return false;
    }
    ReadEnter(registry + 0x23c);
    return true;
}
void RegistryLeave() {
    const u64 registry = R<u64>(R<u64>(Global(App)) + 0x108);
    if (CallG(0x024bdbd8) != R<u64>(registry + 0x248)) {
        ReadLeave(registry + 0x23c);
    }
}
/// A name table object (0x02716230, 0x20 an entry, object + 0x18) that may be used from this thread (flags + 0x16 bit 2, or the thread marked TCB - 0x38
/// bit 0) and is of the class `type`; else 0.
u64 NamedObject(u32 id, u64 type, u64 tcb) {
    const u64 object = R<u64>(Global(NameTable) + 0x20ull * id + 0x18);
    if (object == 0 || ((R<u16>(object + 0x16) & 4) == 0 && (R<u8>(tcb - 0x38) & 1) == 0)) {
        return 0;
    }
    return IsA(object, type) ? object : 0;
}
/// Does the u32 list (items, count) hold `key`? The engine skips only when it is found at a non-negative index.
bool ListHas(u64 items, u32 count, u32 key) {
    for (u32 i = 0; i < count; ++i) {
        if (R<u32>(items + 4ull * i) == key) {
            return static_cast<s32>(i) >= 0;
        }
    }
    return false;
}
bool AnyOf(u64 table, u32 words, u32 value) {
    for (u32 i = 0; i < words; ++i) {
        if (R<u32>(Global(table) + 4ull * i) == value) {
            return true;
        }
    }
    return false;
}
/// The engine's vector length: x*x + y*y + z*z, the hardware 1/sqrt estimate r, ((r*r)*v + K364) * ((r*K368)*v), 0 when v equals K370 (0).
float EngineLength(u64 v) {
    const float x = R<float>(v), y = R<float>(v + 4), z = R<float>(v + 8);
    float xx = x * x;
    const float yy = y * y;
    xx = yy + xx;
    const float zz = z * z;
    const float s = xx + zz;
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(s)));
    float a = r * r;
    float b = r * R<float>(Global(0x024eb368));
    a = a * s;
    a = a + R<float>(Global(0x024eb364));
    b = b * s;
    const float out = a * b;
    return s == R<float>(Global(0x024eb370)) ? 0.0f : out;
}

/// One decision of the contact step: nothing, a marker 0xc pushed on the contact component's list (+ 0x400), or the component told about the chain
/// body (0x014b8a40 on its holder + 0x28 and the body's offset + 0x130, then 0x014b9110 with the kind the table 0x025384a0 gives).
struct Action {
    u32 kind = 0; // 0 none, 1 push, 2 call
    u64 component = 0, body = 0;
    u32 contact = 0;
};

/// The step's work for one (entity, name k): the first of the 5 contact kinds that matches the entity's kind (+ 0x28c) and that the context's contact
/// array (+ 0x20, count + 0x28, lock + 0x34) does not already hold for the entity's link (+ 0x38 -> + 0x38, id + 0xc) is followed: the named object's
/// contact component, its filters, the "Condor" chain body found by id, its distance against the kind's threshold, then the holder's chain lookup.
Action Decide(u64 context, u64 entity, s64 k, u64 tcb) {
    TLG_C_PATH("a14_contact_decision", "contact decision entity {:#x} name {}", entity, k);
    Action none;
    for (u32 c = 0; c < 5; ++c) {
        if (R<u32>(entity + 0x28c) != R<u32>(Global(ContactTable) + 8ull * c)) {
            continue;
        }
        const u64 link = R<u64>(entity + 0x38);
        const u64 peer = link != 0 ? R<u64>(link + 0x38) : 0;
        if (peer != 0) {
            CallG(0x01b3bc00, context + 0x20);
            bool present = false;
            const s64 count = R<s32>(context + 0x28);
            if (count > 0) {
                const u64 items = R<u64>(context + 0x20);
                const u32 key = R<u32>(peer + 0xc), id = R<u32>(Global(ContactTable) + 8ull * c + 4);
                for (s64 j = count + 1; j > 1; --j) {
                    if (R<u32>(items + 8 * j - 0x10) == key && R<u32>(items + 8 * j - 0xc) == id) {
                        present = true;
                        break;
                    }
                }
            }
            u32 held = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(context + 0x34)).compare_exchange_strong(held, 0);
            if (present) {
                prep_present.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        // the first matching kind not yet in contact decides this name
        if (R<u64>(Global(TypeNamed)) == 0) {
            return none;
        }
        const u32 name = R<u32>(R<u64>(entity + 0x250) + 4 * k - 4);
        const u64 named = NamedObject(name, TypeNamed, tcb);
        if (named == 0) {
            return none;
        }
        const u64 component = FindComponent(named, TypeContact);
        if (component == 0) {
            return none;
        }
        const u64 info = R<u64>(component + 0x340);
        const u32 kind = R<u32>(info + 0x24);
        if (AnyOf(0x0683de80, 18, kind)) {
            return none;
        }
        const u32 key = R<u32>(Global(0x0683ddcc));
        if (ListHas(R<u64>(info + 0x70), R<u32>(info + 0x78), key) || ListHas(R<u64>(info + 0x88), R<u32>(info + 0x90), key) ||
            ListHas(R<u64>(info + 0x28), R<u32>(info + 0x30), key)) {
            return none;
        }
        if (R<u8>(component + 0x9dc) != 0 || R<u8>(component + 0x484) != 0 || AnyOf(0x0683e0b0, 12, kind)) {
            return none;
        }
        const u64 text = Global(CondorName);
        const u32 hash = static_cast<u32>(CallG(0x01e45080, text));
        const u32 condor_id = static_cast<u32>(CallG(0x01e45240, text, u64{hash}, u64{6}, u64{1}));
        const u64 condor = NamedObject(condor_id, TypeNamed, tcb);
        if (condor_id != 0 &&
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(NameTable) + 0x20ull * condor_id + 0x10)).fetch_sub(1) == 1) {
            CallG(0x01e45a60, u64{condor_id});
        }
        const bool entered = RegistryEnter();
        const u64 chain = CallG(0x0150bfc0, Global(ContactTable) + 8ull * c + 4, condor);
        if (entered) {
            RegistryLeave();
        }
        if (chain == 0) {
            return none;
        }
        const u64 body = FindComponent(chain, TypeChainBody);
        if (body == 0) {
            return none;
        }
        if (!(EngineLength(body + 0x130) > R<float>(Global(ContactThresholds) + 4ull * c))) {
            return none;
        }
        Action act{2, component, body, c};
        const u64 holder = R<u64>(component + 0x28);
        if (holder == 0) {
            return act;
        }
        const bool held_registry = RegistryEnter();
        u64 match = 0;
        const u32 groups = R<u32>(holder + 0x48);
        for (u32 g = 0; g < groups && match == 0; ++g) {
            const u64 group = R<u64>(R<u64>(holder + 0x40) + 8ull * g);
            const u32 members = R<u32>(group + 0x48);
            for (u32 m = 0; m < members; ++m) {
                const u64 member = R<u64>(R<u64>(group + 0x40) + 8ull * m);
                if (member != 0 && IsA(member, TypeHolder)) {
                    match = member;
                    break;
                }
            }
        }
        if (held_registry) {
            RegistryLeave();
        }
        if (match == 0) {
            return act;
        }
        const u32 want = R<u32>(Global(0x0689274c));
        for (u64 node = R<u64>(match + 0x4b8 + 8ull * (want & 0x3f)); node != 0; node = R<u64>(node + 0x10)) {
            if (R<u32>(node) != want || R<u32>(node + 4) != want) {
                continue;
            }
            const s64 index = R<s32>(node + 8);
            if (index < 0) {
                break;
            }
            const u64 target = R<u64>(R<u64>(match + 0x240) + 8 * index);
            if (target == 0) {
                break;
            }
            const u64 target_body = FindComponent(target, TypeChainBody);
            if (target_body != 0 && R<u32>(target_body + 0xac) == 3) {
                act.kind = 1;
            }
            break;
        }
        return act;
    }
    return none;
}

void Apply(const Action& a) {
    if (a.kind == 1) { // marker 0xc on the component's u32 list (+ 0x400, count + 0x408, capacity + 0x40c, allocator index + 0x410)
        const u64 comp = a.component;
        const u64 count_capacity = R<u64>(comp + 0x408);
        const u32 old = static_cast<u32>(count_capacity), count = old + 1;
        W<u32>(comp + 0x408, count);
        u64 items;
        if (count > static_cast<u32>(count_capacity >> 32)) {
            u32 capacity = (count >> 1) + 1;
            if (capacity >= 0x100000) {
                capacity = 0x100000;
            }
            capacity += count;
            if (capacity >= 0x1fffffff) {
                capacity = 0x1fffffff;
            }
            W<u32>(comp + 0x40c, capacity);
            const u64 bytes = static_cast<u32>(capacity << 2);
            if (const u64 storage = R<u64>(comp + 0x400); storage != 0) {
                const u32 header = R<u32>(storage - 0x10);
                const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Virtual(allocator, 0x28))(allocator, storage, bytes, 4, 1);
            } else {
                const u64 allocator = R<u64>(Global(0x069ac2c0) + 8ull * R<u32>(comp + 0x410));
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x20))(allocator, bytes, 4, 1);
            }
            W<u64>(comp + 0x400, items);
        } else {
            items = R<u64>(comp + 0x400);
        }
        W<u32>(items + 4ull * old, 0xcu);
        prep_push.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a14_contact_marker_push", "contact marker 0xc pushed");
    } else if (a.kind == 2) {
        const u32 slot = static_cast<u32>(CallG(0x014b8a40, R<u64>(a.component + 0x28), a.body + 0x130));
        CallG(0x014b9110, a.component, u64{R<u32>(Global(CallKindTable) + 4ull * slot)});
        prep_call.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a14_contact_chain_call", "contact chain body call");
    }
}

/// The probe results of one grid's cells (0xd0 bytes each at `cells`): a hit (state 3) moves the cell to the hit point on its segment (top + 0x10,
/// bottom + 0x20, fraction + 0x40 in [0, 1], result object + 0xa8 with + 0x30 set) and is done (4); a queued cell (1) notes the hit (+ 0xc4), moves
/// the same way when hit, and goes to redo (2) or done (4). When the last cell is done, the grid's state (+ 0x6c, + 0x70) becomes 0, 1.
void ApplyCells(u64 cells, u32 count, u64 grid_state) {
    const float one = R<float>(Global(0x024eb36c));
    for (u32 i = 0; i < count; ++i) {
        const u64 c = cells + 0xd0ull * static_cast<s32>(i);
        const s32 state = R<s32>(c + 0xc0);
        if (state != 3 && state != 1) {
            continue;
        }
        const float h = R<float>(c + 0x40);
        bool hit = false;
        if (!(0.0f > h) && !(h > one)) {
            const u64 result = R<u64>(c + 0xa8);
            hit = result != 0 && R<u32>(result + 0x30) != 0;
        }
        if (state == 1) {
            W<u32>(c + 0xc4, hit ? 1u : 0u);
            hit = R<u32>(c + 0xc4) == 1;
        }
        if (hit) {
            const float ax = R<float>(c + 0x10), ay = R<float>(c + 0x14), az = R<float>(c + 0x18);
            const u32 w = R<u32>(c + 0x1c);
            float x = R<float>(c + 0x20) - ax;
            x = x * h;
            x = x + ax;
            float y = R<float>(c + 0x24) - ay;
            y = y * h;
            y = y + ay;
            float z = R<float>(c + 0x28) - az;
            z = z * h;
            z = z + az;
            W<float>(c, x);
            W<float>(c + 4, y);
            W<float>(c + 8, z);
            W<u32>(c + 0xc, w);
        }
        if (state == 3) {
            W<u32>(c + 0xc0, 4);
            prep_done.fetch_add(1, std::memory_order_relaxed);
        } else {
            const bool redo = R<u32>(c + 0xc4) == 1;
            W<u32>(c + 0xc0, redo ? 2u : 4u);
            (redo ? prep_redo : prep_done).fetch_add(1, std::memory_order_relaxed);
            prep_hits.fetch_add(redo ? 1 : 0, std::memory_order_relaxed);
        }
    }
    // the engine reads the last cell even when there is none (index -1)
    if (R<u32>(cells + 0xd0ll * static_cast<s32>(count - 1) + 0xc0) == 4) {
        W<u64>(grid_state, 0x100000000ull);
        prep_grids_done.fetch_add(1, std::memory_order_relaxed);
    }
}
bool GridReady(u64 grid) {
    return R<u32>(grid + 0x6c) == 1 && R<u32>(grid + 0x70) == 0 && R<u32>(grid + 0x80) == R<u32>(grid + 0x64) * R<u32>(grid + 0x68);
}

// TLG_VKB_AI_PREPARE_VERIFY=1: the engine runs the step; mid hooks inside it compare, on the same state, our decision per (entity, name) with the
// engine's action, and our cell results (worked out on copies) with the cells the engine leaves.
struct GridExpect {
    u64 grid;
    u64 state;
    std::vector<u8> cells;
};
thread_local bool verifying = false;
thread_local Action predicted, actual;
thread_local bool have_prediction = false;
thread_local std::vector<GridExpect> expected_grids;
std::atomic<u64> seen_grids{0}, seen_entities{0}, seen_names{0};
std::atomic<u64> pv_contact_same{0}, pv_contact_differ{0}, pv_contact_actions{0}, pv_cells_same{0}, pv_cells_differ{0}, pv_grids_same{0},
    pv_grids_differ{0};
std::mutex pv_lock;
std::string pv_first;
void PvNote(const std::string& text) {
    std::scoped_lock lock(pv_lock);
    if (pv_first.empty()) {
        pv_first = text;
    }
}
} // namespace

u64 PS4_SYSV_ABI PrepareTick(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest (0x012950d0, task Ai2PrepareTick, on the AI manager): with a positive step (NaN too): 0x014603e0 (+ 0x8c0); the contact context
    // (+ 0x908): ten contact kinds reset on its sink (+ 0x38, 0x01b3aa50), then under its lock (+ 0x54) each entity (+ 0x40, count + 0x48, last
    // first) and each of its names (+ 0x250, count + 0x258, last first) gets the contact decision; then 0x014ffc50 (+ 0x900) and each active
    // prepared entity's slot + 0x50. Always: the probe results of the ready probe grids applied to their cells.
    if (PrepareLegacy()) {
        return 0;
    }
    if (PrepareVerifyOn()) {
        verifying = true;
        const u64 context = R<u64>(manager + 0x908); // census: the contact entities and names the engine is about to walk
        const s64 entities = context != 0 ? R<s32>(context + 0x48) : 0;
        seen_entities.fetch_add(entities > 0 ? static_cast<u64>(entities) : 0, std::memory_order_relaxed);
        for (s64 e = 1; e <= entities; ++e) {
            if (const u64 entity = R<u64>(R<u64>(context + 0x40) + 8 * e - 8); entity != 0) {
                seen_names.fetch_add(static_cast<u64>(std::max<s32>(0, R<s32>(entity + 0x258))), std::memory_order_relaxed);
            }
        }
        return 0;
    }
    const u64 tcb = GuestTcb();
    const u32 step_bits = R<u32>(R<u64>(Global(App)) + 0x19c);
    float step;
    std::memcpy(&step, &step_bits, 4);
    if (!(0.0f >= step)) {
        CallG(0x014603e0, R<u64>(manager + 0x8c0));
        const u64 context = R<u64>(manager + 0x908);
        const u64 sink = R<u64>(context + 0x38);
        for (const u64 kind : {0x06892794ull, 0x06892798ull, 0x068927a0ull, 0x068927a4ull, 0x068927a8ull, 0x068927acull, 0x068927b0ull,
                               0x068927b4ull, 0x068927b8ull, 0x068927bcull}) {
            CallG(0x01b3aa50, sink, u64{R<u32>(Global(kind))});
        }
        CallG(0x0132bb80, context + 0x40);
        const s64 entities = R<s32>(context + 0x48);
        for (s64 e = entities; e >= 1; --e) {
            const u64 entity = R<u64>(R<u64>(context + 0x40) + 8 * e - 8);
            if (entity == 0) {
                continue;
            }
            const s64 names = R<s32>(entity + 0x258);
            for (s64 k = names; k >= 1; --k) {
                prep_iterations.fetch_add(1, std::memory_order_relaxed);
                Apply(Decide(context, entity, k, tcb));
            }
        }
        {
            u32 held = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(context + 0x54)).compare_exchange_strong(held, 0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Global(0x014ffc50))(step, R<u64>(manager + 0x900));
        const u32 count = R<u32>(manager + 0x30);
        for (u32 i = 0; i < count; ++i) {
            const u64 entity = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
            if (Active(entity) && IsA(entity, TypePrepared)) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Virtual(entity, 0x50))(step, entity);
                prep_updates.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    struct {
        u64 items;
        u32 count, capacity, allocator, zero;
    } list{};
    if (const u64 owner = R<u64>(tcb - 0x40); owner != 0) {
        list.allocator = R<u32>(owner + 0x18);
    }
    CallG(0x01d897c0, R<u64>(Global(0x06834230)), reinterpret_cast<u64>(&list));
    for (u32 g = 0; g < list.count; ++g) {
        const u64 grid = R<u64>(list.items + 8ull * static_cast<s32>(g));
        if (GridReady(grid)) {
            prep_grids.fetch_add(1, std::memory_order_relaxed);
            ApplyCells(R<u64>(grid + 0x78), R<u32>(grid + 0x64) * R<u32>(grid + 0x68), grid + 0x6c);
        }
    }
    if (list.items != 0) {
        const u32 header = R<u32>(list.items - 0x10);
        const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
        if (allocator != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Virtual(allocator, 0x30))(allocator, list.items, 1);
        } else {
            W<u8>(list.items - 0x10, static_cast<u8>(header) | 0x80);
            CallG(0x024bdc08, list.items - 0x10);
        }
    }
    prep_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

// Verify mid hooks inside the engine's 0x012950d0 (only act while verifying on this thread).
u64 PS4_SYSV_ABI PrepareVerifyName(GuestHooks::MidContext* c) { // 0x01295280: r12 the entity, rax the name index k, rbp - 0x70 the context
    if (!verifying) {
        return 0;
    }
    predicted = Decide(R<u64>(c->rbp - 0x70), c->r12, static_cast<s64>(c->rax), GuestTcb());
    actual = Action{};
    have_prediction = true;
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyPush(GuestHooks::MidContext* c) { // 0x01295ab6: r8 the contact component
    if (verifying) {
        actual = Action{1, c->r8, 0, 0};
    }
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyCall(GuestHooks::MidContext* c) { // 0x01295b53: r8 the component, rsi the chain body
    if (verifying) {
        actual = Action{2, c->r8, c->rsi, 0};
    }
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyNext(GuestHooks::MidContext*) { // 0x01295b90: the end of one (entity, name)
    if (!verifying || !have_prediction) {
        return 0;
    }
    have_prediction = false;
    const bool same = predicted.kind == actual.kind && predicted.component == actual.component && (actual.kind != 2 || predicted.body == actual.body);
    (same ? pv_contact_same : pv_contact_differ).fetch_add(1, std::memory_order_relaxed);
    pv_contact_actions.fetch_add(actual.kind != 0 ? 1 : 0, std::memory_order_relaxed);
    if (!same) {
        PvNote(fmt::format("contact ours {} {:#x} {:#x} (kind {}) engine {} {:#x} {:#x}", predicted.kind, predicted.component, predicted.body,
                           predicted.contact, actual.kind, actual.component, actual.body));
    }
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyCells(GuestHooks::MidContext* c) { // 0x01295cce: the grid list at rbp - 0x50 (items, count)
    if (!verifying) {
        return 0;
    }
    expected_grids.clear();
    const u64 items = R<u64>(c->rbp - 0x50);
    const u32 count = R<u32>(c->rbp - 0x48);
    seen_grids.fetch_add(count, std::memory_order_relaxed);
    for (u32 g = 0; g < count; ++g) {
        const u64 grid = R<u64>(items + 8ull * static_cast<s32>(g));
        if (!GridReady(grid)) {
            continue;
        }
        const u32 cells = R<u32>(grid + 0x64) * R<u32>(grid + 0x68);
        GridExpect ex{grid, R<u64>(grid + 0x6c), {}};
        if (cells == 0) { // only the engine's read before the array: worked out on the real memory, nothing written there
            ex.cells.clear();
        } else {
            ex.cells.resize(0xd0ull * cells);
            std::memcpy(ex.cells.data(), reinterpret_cast<const void*>(R<u64>(grid + 0x78)), ex.cells.size());
            u64 state = ex.state;
            ApplyCells(reinterpret_cast<u64>(ex.cells.data()), cells, reinterpret_cast<u64>(&state));
            ex.state = state;
        }
        expected_grids.push_back(std::move(ex));
    }
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyEnd(GuestHooks::MidContext*) { // 0x01295fc2: the step's end
    if (!verifying) {
        return 0;
    }
    verifying = false;
    for (const GridExpect& ex : expected_grids) {
        const u64 cells = R<u64>(ex.grid + 0x78);
        for (size_t i = 0; i < ex.cells.size() / 0xd0; ++i) {
            const u8* want = ex.cells.data() + 0xd0 * i;
            const u8* got = reinterpret_cast<const u8*>(cells + 0xd0 * i);
            const bool same = std::memcmp(want, got, 0x10) == 0 && std::memcmp(want + 0xc0, got + 0xc0, 8) == 0;
            (same ? pv_cells_same : pv_cells_differ).fetch_add(1, std::memory_order_relaxed);
            if (!same) {
                PvNote(fmt::format("cell {:#x}[{}] ours state {} x {:08x} engine state {} x {:08x}", ex.grid, i, R<u32>(reinterpret_cast<u64>(want) + 0xc0),
                                   R<u32>(reinterpret_cast<u64>(want)), R<u32>(reinterpret_cast<u64>(got) + 0xc0), R<u32>(reinterpret_cast<u64>(got))));
            }
        }
        if (!ex.cells.empty()) {
            const bool same = R<u64>(ex.grid + 0x6c) == ex.state;
            (same ? pv_grids_same : pv_grids_differ).fetch_add(1, std::memory_order_relaxed);
            if (!same) {
                PvNote(fmt::format("grid {:#x} state ours {:#x} engine {:#x}", ex.grid, ex.state, R<u64>(ex.grid + 0x6c)));
            }
        }
    }
    expected_grids.clear();
    prep_runs.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

// ---- A14 rest: the controller tasks (ControllerPrepareTick 0x01246ea0, ControllerTick 0x0176ecb0) ----
namespace {
std::atomic<u64> ctl_prepare_runs{0}, ctl_prepare_calls{0}, ctl_runs{0}, ctl_woken{0}, ctl_slept{0}, ctl_jobs{0};
std::atomic<u64> cv_same{0}, cv_differ{0}, cv_jobs_same{0}, cv_jobs_differ{0};
std::mutex cv_lock;
std::string cv_first;

bool ControllerLegacy() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_AI_CONTROLLER"); return e != nullptr && e[0] == '1'; }();
    return on || LegacyOn();
}
bool ControllerVerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_AI_CONTROLLER_VERIFY"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool Awake(u64 controller) {
    const u64 info = R<u64>(controller + 0x28);
    return info != 0 && (R<u8>(info + 0x24) & 1) != 0;
}

/// The controller set's two arrays: awake (+ 0x10, count + 0x18, capacity + 0x1c, allocator index + 0x20; a controller's place + 0x3c) and asleep
/// (+ 0x28, count + 0x30, capacity + 0x34, allocator index + 0x38; place + 0x40). The real one keeps them in guest memory; the dry one in a model.
struct RealLists {
    u64 set;
    u64 Base(int list) const { return set + (list == 0 ? 0x10 : 0x28); }
    u32 Count(int list) const { return R<u32>(Base(list) + 8); }
    void SetCount(int list, u32 v) { W<u32>(Base(list) + 8, v); }
    u64 At(int list, u64 i) const { return R<u64>(R<u64>(Base(list)) + 8 * i); }
    void Set(int list, u64 i, u64 v) { W<u64>(R<u64>(Base(list)) + 8 * i, v); }
    s32 Place(u64 c, int list) const { return R<s32>(c + (list == 0 ? 0x3c : 0x40)); }
    void SetPlace(u64 c, int list, s32 v) { W<s32>(c + (list == 0 ? 0x3c : 0x40), v); }
    /// Appends (count + 1, the array grown by half, at most 0x80000 more, as the engine's arrays) and returns the old count.
    u32 Push(int list, u64 v) {
        const u64 base = Base(list);
        const u64 count_capacity = R<u64>(base + 8);
        const u32 old = static_cast<u32>(count_capacity), count = old + 1;
        W<u32>(base + 8, count);
        u64 items;
        if (count > static_cast<u32>(count_capacity >> 32)) {
            u32 capacity = (count >> 1) + 1;
            if (capacity >= 0x80000) {
                capacity = 0x80000;
            }
            capacity += count;
            if (capacity >= 0x1fffffff) {
                capacity = 0x1fffffff;
            }
            W<u32>(base + 0xc, capacity);
            const u64 bytes = static_cast<u32>(capacity << 3);
            if (const u64 storage = R<u64>(base); storage != 0) {
                // the awake array checks the block kind (10) for its allocator; the asleep one takes the index (header + 2) as it is
                u64 allocator;
                if (list == 0) {
                    const u32 header = R<u32>(storage - 0x10);
                    allocator = (header & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (header >> 16)) : 0;
                } else {
                    allocator = R<u64>(Global(0x069ac2c0) + 8ull * R<u16>(storage - 0xe));
                }
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Virtual(allocator, 0x28))(allocator, storage, bytes, 8, 1);
            } else {
                const u64 allocator = R<u64>(Global(0x069ac2c0) + 8ull * R<u32>(base + 0x10));
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x20))(allocator, bytes, 8, 1);
            }
            W<u64>(base, items);
        } else {
            items = R<u64>(base);
        }
        W<u64>(items + 8ull * old, v);
        return old;
    }
    void Job(u64 controller, u32 step_bits) {
        JobDescriptor desc{};
        desc.callback = Global(0x0176f070); // runs the controller's slot + 0x58 with the step
        DropJob(StartJob(desc, 0x026d7258, controller, step_bits));
        ctl_jobs.fetch_add(1, std::memory_order_relaxed);
    }
};
struct DryLists {
    std::vector<u64> list[2];
    std::map<u64, s32> place[2];
    std::vector<u64> jobs;
    u32 Count(int l) const { return static_cast<u32>(list[l].size()); }
    void SetCount(int l, u32 v) { list[l].resize(v); }
    u64 At(int l, u64 i) const { return list[l][i]; }
    void Set(int l, u64 i, u64 v) { list[l][i] = v; }
    s32 Place(u64 c, int l) const {
        const auto it = place[l].find(c);
        return it != place[l].end() ? it->second : R<s32>(c + (l == 0 ? 0x3c : 0x40));
    }
    void SetPlace(u64 c, int l, s32 v) { place[l][c] = v; }
    u32 Push(int l, u64 v) {
        list[l].push_back(v);
        return static_cast<u32>(list[l].size() - 1);
    }
    void Job(u64 controller, u32) { jobs.push_back(controller); }
};

/// Removes controller `c` from `list` by its place: the last one moves into its place (and is told), the count drops, its place becomes -1.
template <class L>
void RemoveAt(L& s, int list, u64 c) {
    const s32 place = s.Place(c, list);
    u32 count = s.Count(list);
    if (static_cast<s32>(count) >= 2 && static_cast<s32>(count) != place) {
        s.SetPlace(s.At(list, static_cast<u64>(static_cast<s64>(static_cast<s32>(count)) - 1)), list, place);
        count = s.Count(list);
    }
    if (count - 1 > static_cast<u32>(s.Place(c, list))) {
        s.Set(list, static_cast<u32>(s.Place(c, list)), s.At(list, count - 1));
        count = s.Count(list);
    }
    s.SetCount(list, count - 1);
    s.SetPlace(c, list, -1);
}

/// ControllerTick's body: asleep controllers that woke (info + 0x24 bit 0) move to the awake array; then each awake one gets a job, or goes back to
/// sleep. A moved controller's slot is looked at again (the last one took it).
template <class L>
void ControllerStep(L& s, u32 step_bits) {
    for (u32 i = 0; i < s.Count(1);) {
        const u64 c = s.At(1, i);
        if (!Awake(c)) {
            ++i;
            continue;
        }
        s.SetPlace(c, 0, static_cast<s32>(s.Push(0, c)));
        // the engine compares the count with the place before removing (the awake place was just written, the asleep one is read)
        const s32 place = s.Place(c, 1);
        u32 count = s.Count(1);
        if (static_cast<s32>(count) >= 2 && static_cast<s32>(count) != place) {
            s.SetPlace(s.At(1, static_cast<u64>(static_cast<s32>(count)) - 1), 1, place);
            count = s.Count(1);
        }
        const u32 at = static_cast<u32>(s.Place(c, 1));
        if (count - 1 > at) {
            s.Set(1, at, s.At(1, count - 1));
            count = s.Count(1);
        }
        s.SetCount(1, count - 1);
        s.SetPlace(c, 1, -1);
        ctl_woken.fetch_add(1, std::memory_order_relaxed);
    }
    for (u32 j = 0; j < s.Count(0);) {
        const u64 c = s.At(0, j);
        if (Awake(c)) {
            s.Job(c, step_bits);
            ++j;
            continue;
        }
        s.SetPlace(c, 1, static_cast<s32>(s.Push(1, c)));
        if (s.Place(c, 0) >= 0) {
            RemoveAt(s, 0, c);
        }
        ctl_slept.fetch_add(1, std::memory_order_relaxed);
    }
}

thread_local bool ctl_verifying = false;
thread_local DryLists ctl_expected;
thread_local std::vector<u64> ctl_engine_jobs;
thread_local u64 ctl_set = 0;
void CvNote(const std::string& text) {
    std::scoped_lock lock(cv_lock);
    if (cv_first.empty()) {
        cv_first = text;
    }
}
} // namespace

u64 PS4_SYSV_ABI ControllerPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest (0x01246ea0, task ControllerPrepareTick): each awake controller (set *(0x06832568) + 0x28: + 0x10, count + 0x18) gets its slot + 0x50.
    if (ControllerLegacy()) {
        return 0;
    }
    const u64 set = R<u64>(R<u64>(Global(0x06832568)) + 0x28);
    for (u32 i = 0; i < R<u32>(set + 0x18); ++i) {
        const u64 c = R<u64>(R<u64>(set + 0x10) + 8ull * static_cast<s32>(i));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(c, 0x50))(c);
        ctl_prepare_calls.fetch_add(1, std::memory_order_relaxed);
    }
    ctl_prepare_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI ControllerTick(u64 set, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest (0x0176ecb0, from task ControllerTick on the controller set): woken controllers to the awake array, sleeping ones back, and a job
    // (0x0176f070, vtable 026d7258: the controller's slot + 0x58 with the step) for each awake one.
    if (ControllerLegacy()) {
        return 0;
    }
    const u32 step_bits = R<u32>(R<u64>(Global(App)) + 0x19c);
    if (ControllerVerifyOn()) { // the dry model first, then the engine; its end compares (mid hooks)
        DryLists dry;
        for (int l = 0; l < 2; ++l) {
            const u64 base = set + (l == 0 ? 0x10 : 0x28);
            for (u32 i = 0; i < R<u32>(base + 8); ++i) {
                dry.list[l].push_back(R<u64>(R<u64>(base) + 8ull * i));
            }
        }
        ControllerStep(dry, step_bits);
        ctl_expected = std::move(dry);
        ctl_engine_jobs.clear();
        ctl_set = set;
        ctl_verifying = true;
        return 0;
    }
    RealLists real{set};
    ControllerStep(real, step_bits);
    ctl_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI ControllerVerifyJob(GuestHooks::MidContext* c) { // 0x0176efa0: r13 the awake controller getting a job
    if (ctl_verifying) {
        ctl_engine_jobs.push_back(c->r13);
    }
    return 0;
}
u64 PS4_SYSV_ABI ControllerVerifyEnd(GuestHooks::MidContext*) { // 0x0176f047: the engine's end
    if (!ctl_verifying) {
        return 0;
    }
    ctl_verifying = false;
    bool same = true;
    for (int l = 0; l < 2 && same; ++l) {
        const u64 base = ctl_set + (l == 0 ? 0x10 : 0x28);
        same = R<u32>(base + 8) == ctl_expected.Count(l);
        for (u32 i = 0; same && i < ctl_expected.Count(l); ++i) {
            same = R<u64>(R<u64>(base) + 8ull * i) == ctl_expected.At(l, i);
        }
        for (const auto& [controller, place] : ctl_expected.place[l]) {
            same = same && R<s32>(controller + (l == 0 ? 0x3c : 0x40)) == place;
        }
        if (!same) {
            CvNote(fmt::format("list {} engine count {} ours {}", l, R<u32>(base + 8), ctl_expected.Count(l)));
        }
    }
    (same ? cv_same : cv_differ).fetch_add(1, std::memory_order_relaxed);
    const bool jobs = ctl_engine_jobs == ctl_expected.jobs;
    (jobs ? cv_jobs_same : cv_jobs_differ).fetch_add(1, std::memory_order_relaxed);
    if (!jobs) {
        CvNote(fmt::format("jobs engine {} ours {}", ctl_engine_jobs.size(), ctl_expected.jobs.size()));
    }
    ctl_jobs.fetch_add(ctl_engine_jobs.size(), std::memory_order_relaxed);
    ctl_runs.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (const u64 camera = NativeCamera::FindHandler(name); camera != 0) { // A14 rest part 2 (native_camera.cpp)
        return camera;
    }
    if (n == "ai_controller_prepare") {
        return reinterpret_cast<u64>(&ControllerPrepareTick);
    }
    if (n == "ai_controller_tick") {
        return reinterpret_cast<u64>(&ControllerTick);
    }
    if (n == "ai_controller_verify_job") {
        return reinterpret_cast<u64>(&ControllerVerifyJob);
    }
    if (n == "ai_controller_verify_end") {
        return reinterpret_cast<u64>(&ControllerVerifyEnd);
    }
    if (n == "ai_prepare_tick") {
        return reinterpret_cast<u64>(&PrepareTick);
    }
    if (n == "ai_prepare_verify_name") {
        return reinterpret_cast<u64>(&PrepareVerifyName);
    }
    if (n == "ai_prepare_verify_push") {
        return reinterpret_cast<u64>(&PrepareVerifyPush);
    }
    if (n == "ai_prepare_verify_call") {
        return reinterpret_cast<u64>(&PrepareVerifyCall);
    }
    if (n == "ai_prepare_verify_next") {
        return reinterpret_cast<u64>(&PrepareVerifyNext);
    }
    if (n == "ai_prepare_verify_cells") {
        return reinterpret_cast<u64>(&PrepareVerifyCells);
    }
    if (n == "ai_prepare_verify_end") {
        return reinterpret_cast<u64>(&PrepareVerifyEnd);
    }
    if (n == "ai_condor_tick") {
        return reinterpret_cast<u64>(&CondorTick);
    }
    if (n == "ai_manager_tick") {
        return reinterpret_cast<u64>(&ManagerTick);
    }
    if (n == "ai_probe_grids") {
        return reinterpret_cast<u64>(&ProbeGrids);
    }
    if (n == "ai_entity_jobs") {
        return reinterpret_cast<u64>(&EntityJobs);
    }
    if (n == "task_run_census") {
        return reinterpret_cast<u64>(&TaskRunCensus);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json tasks = nlohmann::json::array();
    {
        std::scoped_lock lock{census_mutex};
        for (const auto& [run, seen] : census) {
            tasks.push_back({seen.name, fmt::format("{:#x}", run), fmt::format("{:#x}", seen.vtable), seen.count});
        }
    }
    return {{"enabled", !LegacyOn()},
            {"condor_tick", {{"runs", condor_runs.load()}, {"character_updates", condor_char.load()}, {"simple_updates", condor_simple.load()},
                             {"condor_lua", condor_lua.load()}}},
            {"entity_jobs", {{"runs", jobs_runs.load()}, {"jobs", jobs_started.load()}}},
            {"manager_tick", {{"runs", manager_runs.load()}, {"added", manager_added.load()}, {"removed", manager_removed.load()},
                              {"released", manager_released.load()}, {"updates", manager_updates.load()}, {"jobs", manager_jobs.load()}}},
            {"probe_grids", {{"runs", probe_runs.load()}, {"updates", probe_updates.load()}, {"grids", probe_grids.load()}, {"cells", probe_cells.load()},
                             {"queued", probe_queued.load()}, {"verify_same", verify_same.load()}, {"verify_differ", verify_differ.load()},
                             {"verify_first", [] { std::scoped_lock lock(verify_lock); return verify_first; }()}}},
            {"prepare_tick", {{"enabled", !PrepareLegacy()}, {"runs", prep_runs.load()}, {"iterations", prep_iterations.load()},
                              {"present", prep_present.load()}, {"push", prep_push.load()}, {"call", prep_call.load()}, {"updates", prep_updates.load()},
                              {"grids", prep_grids.load()}, {"redo", prep_redo.load()}, {"done", prep_done.load()}, {"grids_done", prep_grids_done.load()},
                              {"verify", PrepareVerifyOn()}, {"seen_grids", seen_grids.load()}, {"seen_entities", seen_entities.load()},
                              {"seen_names", seen_names.load()}, {"verify_contact_same", pv_contact_same.load()},
                              {"verify_contact_differ", pv_contact_differ.load()}, {"verify_contact_actions", pv_contact_actions.load()},
                              {"verify_cells_same", pv_cells_same.load()}, {"verify_cells_differ", pv_cells_differ.load()},
                              {"verify_grids_same", pv_grids_same.load()}, {"verify_grids_differ", pv_grids_differ.load()},
                              {"verify_first", [] { std::scoped_lock lock(pv_lock); return pv_first; }()}}},
            {"controller", {{"enabled", !ControllerLegacy()}, {"prepare_runs", ctl_prepare_runs.load()}, {"prepare_calls", ctl_prepare_calls.load()},
                            {"runs", ctl_runs.load()}, {"woken", ctl_woken.load()}, {"slept", ctl_slept.load()}, {"jobs", ctl_jobs.load()},
                            {"verify", ControllerVerifyOn()}, {"verify_same", cv_same.load()}, {"verify_differ", cv_differ.load()},
                            {"verify_jobs_same", cv_jobs_same.load()}, {"verify_jobs_differ", cv_jobs_differ.load()},
                            {"verify_first", [] { std::scoped_lock lock(cv_lock); return cv_first; }()}}},
            {"camera", NativeCamera::Report()},
            {"census_on", CensusOn()}, {"calls", census_calls.load()}, {"no_task", census_no_task.load()}, {"task_runs", tasks}};
}

} // namespace Core::NativeAi
