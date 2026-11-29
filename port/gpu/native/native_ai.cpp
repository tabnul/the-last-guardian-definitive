// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A14: see native_ai.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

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

#include "native/native_ai.h"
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
} // namespace

u64 PS4_SYSV_ABI TaskRunCensus(GuestHooks::MidContext* c) {
    census_calls.fetch_add(1, std::memory_order_relaxed);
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

u64 FindHandler(const char* name) {
    const std::string_view n{name};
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
            {"census_on", CensusOn()}, {"calls", census_calls.load()}, {"no_task", census_no_task.load()}, {"task_runs", tasks}};
}

} // namespace Core::NativeAi
