// SPDX-License-Identifier: GPL-2.0-or-later
// See native_ai.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/binding/native_guest.h"
#include "arico/binding/ai.h"
#include "arico/binding/allocator.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/job.h"
#include "arico/binding/physics_body.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/ray_probe.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/world.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_test_delay.h"
#include "arico/diag/native_c_path.h"
#include "arico/systems/native_ai.h"
#include "arico/systems/native_camera.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/system_places.h"

namespace Core::NativeAi {
using namespace Core::Binding;
namespace {

using NativeGuest::AllocatorAt;
using NativeGuest::AllocatorIndexOf;
using NativeGuest::AllocatorOf;
using NativeGuest::CallA;
using NativeGuest::FreeBlock;
using NativeGuest::Global;
using NativeGuest::GuestTcb;
using NativeGuest::R;
using NativeGuest::ThreadAllocatorPlace;
using NativeGuest::ThreadDestroys;
using NativeGuest::ThreadLoads;
using NativeGuest::ThreadSleepQueuePlace;
using NativeGuest::Vcall;
using NativeGuest::W;
u64 InGameProgram(u64 runtime) {
    return Binding::IsInGame(runtime) ? Binding::GameAddressOf(runtime) : 0;
}
bool CensusOn() {
    static const bool on = Core::Diag::On("TLG_VKB_TASK_RUN_CENSUS", false, Core::Diag::Off::NotOne);
    return on;
}

std::mutex census_mutex;
struct TaskSeen {
    std::string name;
    u64 vtable = 0, count = 0;
};
std::map<u64, TaskSeen> census; // run function (address in the game program) -> name, vtable, runs
std::atomic<u64> census_calls{0}, census_no_task{0};
thread_local u64 t_task_run = 0, t_task = 0;
} // namespace

u64 TakeTaskRun(std::string* name) {
    const u64 run = t_task_run, task = t_task;
    t_task_run = 0, t_task = 0;
    if (run != 0 && name != nullptr) {
        if (const u32 id = R<u32>(task + offsetof(TaskObject, name)); id != 0 && id < 0x100000) {
            if (const u64 text = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * id); text != 0) {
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
        t_task_run = InGameProgram(NativeGuest::Vcall(c->rdi, offsetof(TaskFunctions, run)));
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
    const u64 run = InGameProgram(NativeGuest::TableSlot(vtable, offsetof(TaskFunctions, run)));
    std::scoped_lock lock{census_mutex};
    TaskSeen& seen = census[run];
    if (seen.count++ == 0) {
        seen.vtable = InGameProgram(vtable);
        if (const u32 id = R<u32>(task + offsetof(TaskObject, name)); id != 0 && id < 0x100000) {
            if (const u64 text = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * id); text != 0) {
                seen.name = std::string(reinterpret_cast<const char*>(text), strnlen(reinterpret_cast<const char*>(text), 96));
            }
        }
    }
    return 0;
}

namespace {

std::atomic<u64> condor_runs{0}, condor_char{0}, condor_simple{0}, condor_lua{0}, jobs_runs{0}, jobs_started{0};

/// Is the engine object of the class whose type record is at the global `type` (its type chain from + 0x18)?
bool IsA(u64 object, u64 type) {
    const u64 wanted = R<u64>(Global(type));
    for (u64 t = R<u64>(object + offsetof(CountedObject, class_record)); t != 0; t = R<u64>(t)) {
        if (t == wanted) {
            return true;
        }
    }
    return false;
}
/// An AI manager's entity (+ 0x28 array, count + 0x30) that takes part this tick: enabled (+ 0x30), its info (+ 0x28) not switched off (+ 0x24 bit 7),
/// and when it is a "needs a body" kind (+ 0x24 bit 6) one that has one (+ 0x48).
bool Active(u64 entity) {
    if (R<u32>(entity + offsetof(AiEntity, enabled)) == 0) {
        return false;
    }
    const u64 info = R<u64>(entity + offsetof(AiEntity, node));
    const u32 flags = R<u32>(info + offsetof(SceneNode, state_flags));
    if (static_cast<s8>(flags) < 0) {
        return false;
    }
    return (flags & 0x40) == 0 || R<u32>(info + offsetof(SceneNode, children.count)) != 0;
}
/// One argument of the engine's named Lua call (LuaCallNamed): {type, value}; 1 an engine object, 4 a number (float bits).
struct LuaArg {
    u32 type, unused;
    u64 value;
};
void CallLua(u64 name, LuaArg* args, u64 count) {
    u32 result = 0;
    CallA(At::LuaCallNamed, Global(name), count, reinterpret_cast<u64>(args), reinterpret_cast<u64>(&result));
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
    const u64 table = R<u64>(R<u64>(Global(At::JobSystem)) + offsetof(JobPoolRecord, groups));
    const u64 entry = table + sizeof(JobGroup) * static_cast<s32>(static_cast<u32>(handle));
    return R<u32>(entry + offsetof(JobGroup, generation)) == static_cast<u32>(handle >> 32) ? entry : 0;
}
u64 SignalOf(u64 group) {
    const u64 entry = GroupEntry(group);
    if (entry != 0) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(entry + offsetof(JobGroup, waiting))).fetch_add(1);
    }
    return entry;
}
u64 StartJob(const JobDescriptor& desc, u64 vtable, u64 object, u32 step) {
    JobDescriptor d = desc;
    const u64 job = CallA(At::NewJob, reinterpret_cast<u64>(&d));
    W<u64>(job + offsetof(JobRecord, group_id), 0);
    W<u64>(job + offsetof(JobRecord, payload_functions), Global(vtable));
    W<u64>(job + offsetof(ObjectJob, object), object);
    W<u32>(job + offsetof(ObjectJob, step_time), step);
    const u64 counter = R<u64>(job + offsetof(JobRecord, group));
    W<u64>(job + offsetof(JobRecord, group_id), counter != 0 ? (u64{R<u32>(counter + offsetof(JobGroup, generation))} << 32) | R<u32>(counter + offsetof(JobGroup, index)) : 0);
    return job;
}
void DropJob(u64 job) {
    if (job == 0 || std::atomic_ref<u32>(*reinterpret_cast<u32*>(job + offsetof(JobRecord, references))).fetch_sub(1) != 1) {
        return;
    }
    const u64 system = R<u64>(Global(At::JobSystem));
    if ((R<u8>(system + offsetof(JobPoolRecord, run_at_once)) & 1) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(system, offsetof(JobPoolFunctions, submit)))(system, job);
    } else {
        CallA(At::RunJob, system, job, u32{0xffffffffu});
    }
}
void Release(u64 signal) {
    if (signal != 0) {
        CallA(At::ReleaseGroup, R<u64>(Global(At::JobSystem)), signal);
    }
}
} // namespace

u64 PS4_SYSV_ABI CondorTick(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    // A14a (an Ai2 task's step on the AI manager *(Game) + 0x38): each active entity, when the step is above the minimum: a character
    // entity's update (slot + 0xa0), a simple one's (slot + 0x98); a Condor (Trico) entity also gets Lua `Ai2.Condor.PrepareTickPermanent(info, entity, dt)`;
    // then Lua `Ai2.CondorUtils.EnemyCondorTick(dt)`.
    const u32 step_bits = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    float step;
    std::memcpy(&step, &step_bits, 4);
    const u32 count = R<u32>(manager + offsetof(AiManager, entities.count));
    const float minimum = R<float>(Global(At::AiMinStep));
    using Update = void(PS4_SYSV_ABI*)(float, u64);
    for (u32 i = 0; i < count; ++i) {
        const u64 entity = R<u64>(R<u64>(manager + offsetof(AiManager, entities.data)) + 8ull * static_cast<s32>(i));
        if (!Active(entity)) {
            continue;
        }
        if (IsA(entity, At::AiCharacterClass)) {
            if (step > minimum) {
                reinterpret_cast<Update>(Vcall(entity, offsetof(AiEntityFunctions, update_character)))(step, entity);
                condor_char.fetch_add(1, std::memory_order_relaxed);
            }
            if (IsA(entity, At::CondorClass)) {
                LuaArg args[3] = {{1, 0, R<u64>(entity + offsetof(AiEntity, node))}, {1, 0, entity}, {4, 0, step_bits}};
                CallLua(At::PrepareTickName, args, 3);
                condor_lua.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (IsA(entity, At::SimpleAiClass)) {
            if (step > minimum) {
                reinterpret_cast<Update>(Vcall(entity, offsetof(AiEntityFunctions, update)))(step, entity);
                condor_simple.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    LuaArg tick[1] = {{4, 0, step_bits}};
    CallLua(At::EnemyTickName, tick, 1);
    condor_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI EntityJobs(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    // A14b (an Ai2 task's step): with a positive step, a child job for the manager (callback ManagerJob) signalling a new group, then one job
    // per active character entity that has work (+ 0x440), callback EntityJob with its sync word + 0x448, each submitted to the group of the job before it
    // (the first to the manager's group), so the entities run one after the other.
    const u32 step_bits = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    float step;
    std::memcpy(&step, &step_bits, 4);
    if (0.0f >= step) { // the engine's test: NaN still runs
        jobs_runs.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    u64 group = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(At::NewJobGroup))();
    JobDescriptor first{};
    first.callback = Global(At::ManagerJob);
    first.signal = SignalOf(group);
    const u64 manager_job = StartJob(first, At::ManagerJobFunctions, manager, step_bits);
    const u32 count = R<u32>(manager + offsetof(AiManager, entities.count));
    for (u32 i = 0; i < count; ++i) {
        const u64 entity = R<u64>(R<u64>(manager + offsetof(AiManager, entities.data)) + 8ull * static_cast<s32>(i));
        if (!Active(entity) || !IsA(entity, At::AiCharacterClass) || R<u32>(entity + offsetof(AiEntity, has_work)) == 0) {
            continue;
        }
        const u64 next = reinterpret_cast<u64(PS4_SYSV_ABI*)()>(Global(At::NewJobGroup))();
        JobDescriptor desc{};
        desc.callback = Global(At::EntityJob);
        desc.signal = SignalOf(next);
        desc.sync = entity + offsetof(AiEntity, job_sync);
        desc.mask = 0xffffffffu;
        u64 job = StartJob(desc, At::EntityJobFunctions, entity, step_bits);
        CallA(At::SubmitJob, group, reinterpret_cast<u64>(&job));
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
    const float k378 = R<float>(Global(At::NumberMinus1EMinus10_3)), k37c = R<float>(Global(At::NumberMinus0_5_7)), k380 = R<float>(Global(At::NumberMinus3_7));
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
/// thread marked + TCB - 0x48 bit 0, after marking it dead, else DeferredDelete).
void DropProbeResult(u64 tcb, u64 slot) {
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(0);
    if (old == 0 || R<u32>(old + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> count(*reinterpret_cast<u32*>(old + offsetof(CountedObject, references)));
    if (count.fetch_sub(1) != 1) {
        return;
    }
    if (ThreadDestroys(tcb)) {
        count.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(old, offsetof(ObjectFunctions, destroy)))(old);
    } else {
        CallA(At::DeferredDelete, old);
    }
}
bool ProbeVerifyOn() {
    static const bool on = Core::Diag::On("TLG_VKB_PROBE_VERIFY", false, Core::Diag::Off::NotOne);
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
    // A14c (an Ai2 task's step): each active entity's slot + 0x60 with the step; then every probe grid of the world list *(ProbeGridClassRecord) that
    // is idle (+ 0x6c = 1, + 0x70 = 0) and complete (+ 0x80 cells = columns + 0x64 x rows + 0x68): the grid's plane from its direction (+ 0x50, + 0x58)
    // and the world axes (GridForwardX..d8); up to + 0x90 cells a tick that are new (state 0: laid out on the plane around + 0x40..0x4c, spacing + 0x60)
    // or to redo (state 2: in place) get a vertical segment (half height + 0x9c / + 0xa0), their old result dropped, the state stepped, and a ray
    // probe queued in the physics command buffer (app + 0xb0: + 0x388, used / size + 0x390, lock + 0x348).
    const bool dry = ProbeVerifyOn();
    if (dry) {
        CheckExpected();
    }
    const float step = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    if (!dry && !(0.0f >= step)) {
        const u32 count = R<u32>(manager + offsetof(AiManager, entities.count));
        for (u32 i = 0; i < count; ++i) {
            const u64 entity = R<u64>(R<u64>(manager + offsetof(AiManager, entities.data)) + 8ull * static_cast<s32>(i));
            if (Active(entity)) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Vcall(entity, offsetof(AiEntityFunctions, probe)))(step, entity);
                probe_updates.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const u64 tcb = GuestTcb();
    struct {
        u64 items;
        u32 count, capacity, allocator, zero;
    } list{};
    if (const u64 owner = R<u64>(ThreadAllocatorPlace(tcb)); owner != 0) {
        list.allocator = R<u32>(owner + offsetof(HeapAllocator, table_index));
    }
    CallA(At::LiveObjectsOfClass, R<u64>(Global(At::ProbeGridClassRecord)), reinterpret_cast<u64>(&list));
    const float axis_x = R<float>(Global(At::GridForwardX)), axis_y = R<float>(Global(At::GridForwardY)), axis_z = R<float>(Global(At::GridForwardZ));
    for (u32 g = 0; g < list.count; ++g) {
        const u64 grid = R<u64>(list.items + 8ull * static_cast<s32>(g));
        if (R<u32>(grid + offsetof(ProbeGrid, running)) != 1 || R<u32>(grid + offsetof(ProbeGrid, finished)) != 0) {
            continue;
        }
        const u32 columns = R<u32>(grid + offsetof(ProbeGrid, columns)), rows = R<u32>(grid + offsetof(ProbeGrid, rows)), cells = rows * columns;
        if (R<u32>(grid + offsetof(ProbeGrid, cells.count)) != cells) {
            continue;
        }
        probe_grids.fetch_add(1, std::memory_order_relaxed);
        const float dx = R<float>(grid + offsetof(ProbeGrid, direction)), dz = R<float>(grid + offsetof(ProbeGrid, direction[2]));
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
        const float base_x = R<float>(grid + offsetof(ProbeGrid, center)), base_y = R<float>(grid + offsetof(ProbeGrid, center[1])), base_z = R<float>(grid + offsetof(ProbeGrid, center[2]));
        const u32 base_w = R<u32>(grid + offsetof(ProbeGrid, center[3]));
        const float spacing = R<float>(grid + offsetof(ProbeGrid, spacing));
        const float half_columns = static_cast<float>(static_cast<s32>(columns >> 1)) * spacing;
        const float half_rows = static_cast<float>(static_cast<s32>(rows >> 1)) * spacing;
        u32 done = 0;
        u32 tag = R<u32>(grid + offsetof(ProbeGrid, probe_tag));
        for (u32 i = 0; i < cells; ++i) {
            const u64 cell = R<u64>(grid + offsetof(ProbeGrid, cells.data)) + sizeof(ProbeCell) * static_cast<s32>(i);
            const u32 state = R<u32>(cell + offsetof(ProbeCell, state));
            float x, y, z, half;
            u32 w, probe_tag;
            if (state == 0) {
                probe_tag = tag;
                const float cell_spacing = R<float>(grid + offsetof(ProbeGrid, spacing));
                const u32 row_of = rows != 0 ? i / R<u32>(grid + offsetof(ProbeGrid, rows)) : 0, column_of = i % R<u32>(grid + offsetof(ProbeGrid, rows));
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
                half = R<float>(grid + offsetof(ProbeGrid, half_height));
            } else if (state == 2) {
                probe_tag = R<u32>(grid + offsetof(ProbeGrid, redo_tag));
                x = R<float>(cell);
                y = R<float>(cell + offsetof(ProbeCell, position[1]));
                z = R<float>(cell + offsetof(ProbeCell, position[2]));
                w = R<u32>(cell + offsetof(ProbeCell, position[3]));
                half = R<float>(grid + offsetof(ProbeGrid, redo_half_height));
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
                    verify_expected[cell + offsetof(ProbeCell, probe)] = want;
                }
                ++done;
                const u64 limits = R<u64>(grid + offsetof(ProbeGrid, cells_per_tick));
                if (done >= static_cast<u32>(limits)) {
                    break;
                }
                tag = static_cast<u32>(limits >> 32);
                continue;
            }
            W<float>(cell, x);
            W<float>(cell + offsetof(ProbeCell, position[1]), y);
            W<float>(cell + offsetof(ProbeCell, position[2]), z);
            W<u32>(cell + offsetof(ProbeCell, position[3]), w);
            const u64 c2 = R<u64>(grid + offsetof(ProbeGrid, cells.data)) + sizeof(ProbeCell) * static_cast<s32>(i);
            W<u32>(c2 + offsetof(ProbeCell, probe.hit_fraction), 0xbf800000u); // no hit yet (-1)
            DropProbeResult(tcb, c2 + offsetof(ProbeCell, probe.result));
            W<u64>(c2 + offsetof(ProbeCell, probe.hit_words[0]), 0);
            W<u32>(c2 + offsetof(ProbeCell, probe.hit_triangle), 0xffffffffu);
            W<u64>(c2 + offsetof(ProbeCell, probe.asker), 0);
            u64 c3 = R<u64>(grid + offsetof(ProbeGrid, cells.data)) + sizeof(ProbeCell) * static_cast<s32>(i);
            W<u32>(c3 + offsetof(ProbeCell, probe.start), R<u32>(c3));
            W<float>(c3 + offsetof(ProbeCell, probe.start[1]), half + R<float>(c3 + offsetof(ProbeCell, position[1])));
            W<u64>(c3 + offsetof(ProbeCell, probe.start[2]), R<u64>(c3 + offsetof(ProbeCell, position[2])));
            c3 = R<u64>(grid + offsetof(ProbeGrid, cells.data)) + sizeof(ProbeCell) * static_cast<s32>(i);
            W<u32>(c3 + offsetof(ProbeCell, probe.end), R<u32>(c3));
            W<float>(c3 + offsetof(ProbeCell, probe.end[1]), R<float>(c3 + offsetof(ProbeCell, position[1])) - half);
            W<u64>(c3 + offsetof(ProbeCell, probe.end[2]), R<u64>(c3 + offsetof(ProbeCell, position[2])));
            c3 = R<u64>(grid + offsetof(ProbeGrid, cells.data)) + sizeof(ProbeCell) * static_cast<s32>(i);
            W<u32>(c3 + offsetof(ProbeCell, state), R<u32>(c3 + offsetof(ProbeCell, state)) + 1);
            const u64 segment = R<u64>(grid + offsetof(ProbeGrid, cells.data)) + sizeof(ProbeCell) * static_cast<s32>(i) + offsetof(ProbeCell, probe);
            // the physics command buffer, under its recursive lock (mutex + 0x348, owner + 0x350, depth + 0x358)
            const u64 physics = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
            const u64 self = CallA(At::ThreadSelf);
            if (R<u64>(physics + offsetof(PhysicsManager, command_lock.holder)) != self) {
                CallA(At::MutexLock, physics + offsetof(PhysicsManager, command_lock));
                W<u64>(physics + offsetof(PhysicsManager, command_lock.holder), self);
            }
            W<s32>(physics + offsetof(PhysicsManager, command_lock.depth), R<s32>(physics + offsetof(PhysicsManager, command_lock.depth)) + 1);
            const u64 used_size = R<u64>(physics + offsetof(PhysicsManager, command_bytes));
            const u32 used = static_cast<u32>(used_size), next = used + u32{sizeof(RayProbeCommand)};
            if (next < static_cast<u32>(used_size >> 32)) {
                const u64 record = R<u64>(physics + offsetof(PhysicsManager, command_data)) + used;
                W<u64>(record + offsetof(RayProbeCommand, kind), 0x300000000dull); // command 13 (ray probe), 0x30 bytes
                W<u64>(record, Global(At::DebugRecordFunctions));
                W<u64>(record + offsetof(RayProbeCommand, probes), segment);
                W<u32>(record + offsetof(RayProbeCommand, count), 1);
                W<u32>(record + offsetof(RayProbeCommand, settings), 0);
                W<u32>(record + offsetof(RayProbeCommand, settings[1]), 8);
                W<u32>(record + offsetof(RayProbeCommand, settings[2]), probe_tag);
                W<u32>(record + offsetof(RayProbeCommand, settings[3]), 0);
                W<u32>(physics + offsetof(PhysicsManager, command_bytes), next);
                probe_queued.fetch_add(1, std::memory_order_relaxed);
            }
            W<s32>(physics + offsetof(PhysicsManager, command_lock.depth), R<s32>(physics + offsetof(PhysicsManager, command_lock.depth)) - 1);
            if (R<s32>(physics + offsetof(PhysicsManager, command_lock.depth)) == 0) {
                W<u64>(physics + offsetof(PhysicsManager, command_lock.holder), 0);
                CallA(At::MutexUnlock, physics + offsetof(PhysicsManager, command_lock));
            }
            probe_cells.fetch_add(1, std::memory_order_relaxed);
            ++done;
            const u64 limits = R<u64>(grid + offsetof(ProbeGrid, cells_per_tick));
            if (done >= static_cast<u32>(limits)) {
                break;
            }
            tag = static_cast<u32>(limits >> 32);
        }
    }
    if (list.items != 0) { // the list's storage back to its allocator (header 0x10 before: kind 10 = allocator index in bits 16+), else free
        FreeBlock(list.items);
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
    const u64 queue = R<u64>(ThreadSleepQueuePlace(tcb));
    if (static_cast<s32>(CallA(At::AddTimerEvent, queue, u64{0}, reinterpret_cast<u64>(&when), u64{0})) == 0) {
        alignas(16) u8 event[64] = {};
        u32 got = 0;
        if (static_cast<s32>(CallA(At::WaitEqueue, queue, reinterpret_cast<u64>(event), u64{1}, reinterpret_cast<u64>(&got),
                                   reinterpret_cast<u64>(&timeout))) != 0) {
            CallA(At::DeleteTimerEvent, queue, u64{0});
        }
    } else {
        CallA(At::Usleep, u64{1});
    }
}
/// An entity's links in the manager's lists: next + 0x38, the address that points at it + 0x40.
void Unlink(u64 node) {
    const u64 next = R<u64>(node + offsetof(AiEntity, link.next));
    if (next != 0) {
        W<u64>(next + offsetof(AiEntity, link.previous_slot), R<u64>(node + offsetof(AiEntity, link.previous_slot)));
    }
    if (const u64 back = R<u64>(node + offsetof(AiEntity, link.previous_slot)); back != 0) {
        W<u64>(back, R<u64>(node + offsetof(AiEntity, link.next)));
    }
    W<u64>(node + offsetof(AiEntity, link.next), 0);
    W<u64>(node + offsetof(AiEntity, link.previous_slot), 0);
}
void LinkFront(u64 head, u64 node) {
    u64 first = 0;
    if (const u64 old = R<u64>(head); old != 0) {
        W<u64>(old + offsetof(AiEntity, link.previous_slot), node + offsetof(AiEntity, link));
        first = R<u64>(head);
    }
    W<u64>(node + offsetof(AiEntity, link.next), first);
    W<u64>(node + offsetof(AiEntity, link.previous_slot), head);
    W<u64>(head, node);
}
/// Appends to the manager's entity array (+ 0x28, count + 0x30, capacity + 0x34, allocator index + 0x38), growing it by half (at most 0x80000) as the
/// engine's array does.
void Push(u64 manager, u64 node) {
    const u64 count_capacity = R<u64>(manager + offsetof(AiManager, entities.count));
    const u32 old = static_cast<u32>(count_capacity), count = old + 1;
    W<u32>(manager + offsetof(AiManager, entities.count), count);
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
        W<u32>(manager + offsetof(AiManager, entities.capacity), capacity);
        const u64 bytes = capacity << 3;
        if (const u64 storage = R<u64>(manager + offsetof(AiManager, entities.data)); storage != 0) {
            const u64 allocator = AllocatorOf(storage);
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, storage, bytes, 8, 1);
        } else {
            const u64 allocator = AllocatorAt(R<u32>(manager + offsetof(AiManager, entities.allocator)));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, bytes, 8, 1);
        }
        W<u64>(manager + offsetof(AiManager, entities.data), items);
    } else {
        items = R<u64>(manager + offsetof(AiManager, entities.data));
    }
    W<u64>(items + 8ull * old, node);
}
u64 AiWorld() {
    return R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, ai_world));
}
/// Adds an entity to the live list (+ 0x20) and array, and tells the AI world (AiWorldAdd).
void AddLive(u64 manager, u64 node) {
    LinkFront(manager + offsetof(AiManager, live), node);
    Push(manager, node);
    CallA(At::AiWorldAdd, AiWorld(), node);
    manager_added.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI ManagerTick(u64 manager, u64, u64, u64, u64, u64, u64, u64) {
    // A14d (an Ai2 task's step): the manager's bookkeeping, then the characters. SettleAiEntities on the array first; the parked list (+ 0x18): an
    // entity only the manager holds (count + 8 = 1) is released, others go live; under the spin lock + 0x44 the new list (+ 0x10): held only by the
    // manager -> parked, else live; then live entities held only by the manager leave the array (swap with the last) for the parked list, the AI world
    // told (AiWorldRemove); + 0x40 = the live count; lock + 0x3c freed. With a positive step: AiPartStep (+ 0x900), each active character's update
    // (slot + 0x98), and a child job for each (CharacterStepJob, vtable SpreadCharacterJobFunctions).
    const u64 tcb = GuestTcb();
    CallA(At::SettleAiEntities, manager + offsetof(AiManager, entities));
    for (u64 node = R<u64>(manager + offsetof(AiManager, parked)); node != 0;) {
        const u64 next = R<u64>(node + offsetof(AiEntity, link.next));
        Unlink(node);
        if (R<u32>(node + offsetof(AiEntity, references)) != 1) {
            AddLive(manager, node);
        } else {
            std::atomic_ref<u32> count(*reinterpret_cast<u32*>(node + offsetof(AiEntity, references)));
            if (count.fetch_sub(1) == 1) {
                if (ThreadDestroys(tcb)) {
                    count.store(0xdeadc0deu);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(node, offsetof(ObjectFunctions, destroy)))(node);
                } else {
                    CallA(At::DeferredDelete, node);
                }
            }
            manager_released.fetch_add(1, std::memory_order_relaxed);
        }
        node = next;
    }
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(manager + offsetof(AiManager, file_lock)));
    for (u32 free = 0; !lock.compare_exchange_strong(free, 1); free = 0) {
        Nap(tcb);
    }
    for (u64 node = R<u64>(manager + offsetof(AiManager, to_file)); node != 0;) {
        const u64 next = R<u64>(node + offsetof(AiEntity, link.next));
        Unlink(node);
        if (R<u32>(node + offsetof(AiEntity, references)) == 1) {
            LinkFront(manager + offsetof(AiManager, parked), node);
        } else {
            AddLive(manager, node);
        }
        node = next;
    }
    {
        u32 held = 1;
        lock.compare_exchange_strong(held, 0);
    }
    u32 limit = R<u32>(manager + offsetof(AiManager, entities.count));
    for (u32 i = 0; i < limit; ++i) {
        const u64 node = R<u64>(R<u64>(manager + offsetof(AiManager, entities.data)) + 8ull * static_cast<s32>(i));
        if (R<u32>(node + offsetof(AiEntity, references)) != 1) {
            continue;
        }
        Unlink(node);
        LinkFront(manager + offsetof(AiManager, parked), node);
        const u32 count = R<u32>(manager + offsetof(AiManager, entities.count));
        if (count - 1 > i) {
            const u64 items = R<u64>(manager + offsetof(AiManager, entities.data));
            W<u64>(items + 8ull * i, R<u64>(items + 8ull * (count - 1)));
        }
        W<u32>(manager + offsetof(AiManager, entities.count), R<u32>(manager + offsetof(AiManager, entities.count)) - 1);
        CallA(At::AiWorldRemove, AiWorld(), node);
        manager_removed.fetch_add(1, std::memory_order_relaxed);
        --limit;
        --i;
    }
    W<u32>(manager + offsetof(AiManager, live_count), R<u32>(manager + offsetof(AiManager, entities.count)));
    {
        u32 held = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(manager + offsetof(AiManager, entities.lock))).compare_exchange_strong(held, 0);
    }
    const u32 step_bits = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    float step;
    std::memcpy(&step, &step_bits, 4);
    if (!(0.0f >= step)) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Global(At::AiPartStep))(step, R<u64>(manager + offsetof(AiManager, stepped_part)));
        const u32 count = R<u32>(manager + offsetof(AiManager, entities.count));
        for (u32 i = 0; i < count; ++i) {
            const u64 entity = R<u64>(R<u64>(manager + offsetof(AiManager, entities.data)) + 8ull * static_cast<s32>(i));
            if (Active(entity) && IsA(entity, At::AiCharacterClass)) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Vcall(entity, offsetof(AiEntityFunctions, update)))(step, entity);
                manager_updates.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const u32 count2 = R<u32>(manager + offsetof(AiManager, entities.count));
        for (u32 i = 0; i < count2; ++i) {
            const u64 entity = R<u64>(R<u64>(manager + offsetof(AiManager, entities.data)) + 8ull * static_cast<s32>(i));
            if (Active(entity) && IsA(entity, At::AiCharacterClass)) {
                JobDescriptor desc{};
                desc.callback = Global(At::CharacterStepJob);
                DropJob(StartJob(desc, At::SpreadCharacterJobFunctions, entity, step_bits));
                manager_jobs.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    manager_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

// ---- A14 rest: the Ai2 prepare step (task Ai2PrepareTick) ----
namespace {

std::atomic<u64> prep_runs{0}, prep_iterations{0}, prep_present{0}, prep_push{0}, prep_call{0}, prep_updates{0}, prep_grids{0}, prep_hits{0},
    prep_redo{0}, prep_done{0}, prep_grids_done{0};

bool PrepareVerifyOn() {
    static const bool on = Core::Diag::On("TLG_VKB_AI_PREPARE_VERIFY", false, Core::Diag::Off::NotOne);
    return on;
}

/// The engine's reader count on an object (ReaderLock takes it, a locked decrement gives it back).
void ReadEnter(u64 word) {
    CallA(At::ReaderLock, word);
}
void ReadLeave(u64 word) {
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).fetch_sub(1);
}
/// The first component (list + 0x58, count + 0x60) of an object whose class is `type`, under the object's reader count (+ 0x30).
u64 FindComponent(u64 object, u64 type) {
    ReadEnter(object + offsetof(SceneNode, component_lock));
    u64 found = 0;
    const u32 count = R<u32>(object + offsetof(SceneNode, components.count));
    const u64 items = R<u64>(object + offsetof(SceneNode, components.data));
    for (u32 i = 0; i < count; ++i) {
        const u64 c = R<u64>(items + 8ull * static_cast<s32>(i));
        if (c != 0 && IsA(c, type)) {
            found = c;
            break;
        }
    }
    ReadLeave(object + offsetof(SceneNode, component_lock));
    return found;
}
/// The world object registry (app + 0x108): read entry unless this thread is its writer (+ 0x248), count + 0x23c.
bool RegistryEnter() {
    const u64 registry = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    if (CallA(At::ThreadSelf) == R<u64>(registry + offsetof(World, writer_thread))) {
        return false;
    }
    ReadEnter(registry + offsetof(World, readers));
    return true;
}
void RegistryLeave() {
    const u64 registry = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    if (CallA(At::ThreadSelf) != R<u64>(registry + offsetof(World, writer_thread))) {
        ReadLeave(registry + offsetof(World, readers));
    }
}
/// A name table object (NameTable, 0x20 an entry, object + 0x18) that may be used from this thread (flags + 0x16 bit 2, or the thread marked TCB - 0x38
/// bit 0) and is of the class `type`; else 0.
u64 NamedObject(u32 id, u64 type, u64 tcb) {
    const u64 object = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, object));
    if (object == 0 || ((R<u16>(object + offsetof(CountedObject, state_bits)) & 4) == 0 && !ThreadLoads(tcb))) {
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
    const float x = R<float>(v), y = R<float>(ItemAt<float>(v, 1)), z = R<float>(ItemAt<float>(v, 2));
    float xx = x * x;
    const float yy = y * y;
    xx = yy + xx;
    const float zz = z * z;
    const float s = xx + zz;
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(s)));
    float a = r * r;
    float b = r * R<float>(Global(At::NumberMinus0_5_6));
    a = a * s;
    a = a + R<float>(Global(At::NumberMinus3_6));
    b = b * s;
    const float out = a * b;
    return s == R<float>(Global(At::Number0_3)) ? 0.0f : out;
}

/// One decision of the contact step: nothing, a marker 0xc pushed on the contact component's list (+ 0x400), or the component told about the chain
/// body (ContactSlotOf on its holder + 0x28 and the body's offset + 0x130, then ContactNotify with the kind the table CallKindTable gives).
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
        if (R<u32>(entity + offsetof(ContactNode, contact_kind)) != R<u32>(Global(At::ContactTable) + sizeof(ContactKind) * c)) {
            continue;
        }
        const u64 link = R<u64>(entity + offsetof(ContactNode, parent));
        const u64 peer = link != 0 ? R<u64>(link + offsetof(SceneNode, parent)) : 0;
        if (peer != 0) {
            CallA(At::ClearContacts, context + offsetof(ContactContext, contacts));
            bool present = false;
            const s64 count = R<s32>(context + offsetof(ContactContext, contacts.count));
            if (count > 0) {
                const u64 items = R<u64>(context + offsetof(ContactContext, contacts.data));
                const u32 key = R<u32>(peer + offsetof(SceneNode, name)), id = R<u32>(Global(At::ContactTable) + sizeof(ContactKind) * c + offsetof(ContactKind, chain_id));
                for (s64 j = count + 1; j > 1; --j) {
                    const u64 item = items + sizeof(ContactKind) * (j - 2);
                if (R<u32>(item + offsetof(ContactKind, kind)) == key && R<u32>(item + offsetof(ContactKind, chain_id)) == id) {
                        present = true;
                        break;
                    }
                }
            }
            u32 held = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(context + offsetof(ContactContext, contacts.lock))).compare_exchange_strong(held, 0);
            if (present) {
                prep_present.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        // the first matching kind not yet in contact decides this name
        if (R<u64>(Global(At::NamedClass)) == 0) {
            return none;
        }
        const u32 name = R<u32>(R<u64>(entity + offsetof(ContactNode, names.data)) + 4 * k - 4);
        const u64 named = NamedObject(name, At::NamedClass, tcb);
        if (named == 0) {
            return none;
        }
        const u64 component = FindComponent(named, At::ContactClass);
        if (component == 0) {
            return none;
        }
        const u64 info = R<u64>(component + offsetof(ContactComponent, settings));
        const u32 kind = R<u32>(info + offsetof(ContactSettings, kind));
        if (AnyOf(At::ExcludedContactKinds, 18, kind)) {
            return none;
        }
        const u32 key = R<u32>(Global(At::ExcludedContactKey));
        if (ListHas(R<u64>(info + offsetof(ContactSettings, second_keys.data)), R<u32>(info + offsetof(ContactSettings, second_keys.count)), key) || ListHas(R<u64>(info + offsetof(ContactSettings, third_keys.data)), R<u32>(info + offsetof(ContactSettings, third_keys.count)), key) ||
            ListHas(R<u64>(info + offsetof(ContactSettings, first_keys.data)), R<u32>(info + offsetof(ContactSettings, first_keys.count)), key)) {
            return none;
        }
        if (R<u8>(component + offsetof(ContactComponent, is_ignored)) != 0 || R<u8>(component + offsetof(ContactComponent, is_held)) != 0 || AnyOf(At::ExcludedHeldKinds, 12, kind)) {
            return none;
        }
        const u64 text = Global(At::CondorName);
        const u32 hash = static_cast<u32>(CallA(At::NameHash, text));
        const u32 condor_id = static_cast<u32>(CallA(At::NameId, text, u64{hash}, u64{6}, u64{1}));
        const u64 condor = NamedObject(condor_id, At::NamedClass, tcb);
        if (condor_id != 0 &&
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::NameTable) + sizeof(NameEntry) * condor_id + offsetof(NameEntry, references))).fetch_sub(1) == 1) {
            CallA(At::NameFree, u64{condor_id});
        }
        const bool entered = RegistryEnter();
        const u64 chain = CallA(At::FindNodeChain, Global(At::ContactTable) + sizeof(ContactKind) * c + offsetof(ContactKind, chain_id), condor);
        if (entered) {
            RegistryLeave();
        }
        if (chain == 0) {
            return none;
        }
        const u64 body = FindComponent(chain, At::ChainBodyClass);
        if (body == 0) {
            return none;
        }
        if (!(EngineLength(body + offsetof(RigidBody, linear_velocity)) > R<float>(Global(At::ContactThresholds) + 4ull * c))) {
            return none;
        }
        Action act{2, component, body, c};
        const u64 holder = R<u64>(component + offsetof(ContactComponent, node));
        if (holder == 0) {
            return act;
        }
        const bool held_registry = RegistryEnter();
        u64 match = 0;
        const u32 groups = R<u32>(holder + offsetof(SceneNode, children.count));
        for (u32 g = 0; g < groups && match == 0; ++g) {
            const u64 group = R<u64>(R<u64>(holder + offsetof(SceneNode, children.data)) + 8ull * g);
            const u32 members = R<u32>(group + offsetof(SceneNode, children.count));
            for (u32 m = 0; m < members; ++m) {
                const u64 member = R<u64>(R<u64>(group + offsetof(SceneNode, children.data)) + 8ull * m);
                if (member != 0 && IsA(member, At::HolderClass)) {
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
        const u32 want = R<u32>(Global(At::WantedContactName));
        for (u64 node = R<u64>(match + offsetof(ChainHolder, name_buckets) + 8ull * (want & 0x3f)); node != 0; node = R<u64>(node + offsetof(NameBucketEntry, next))) {
            if (R<u32>(node) != want || R<u32>(node + offsetof(NameBucketEntry, second_key)) != want) {
                continue;
            }
            const s64 index = R<s32>(node + offsetof(NameBucketEntry, index));
            if (index < 0) {
                break;
            }
            const u64 target = R<u64>(R<u64>(match + offsetof(ChainHolder, targets)) + 8 * index);
            if (target == 0) {
                break;
            }
            const u64 target_body = FindComponent(target, At::ChainBodyClass);
            if (target_body != 0 && R<u32>(target_body + offsetof(RigidBody, motion_kind)) == 3) {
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
        const u64 count_capacity = R<u64>(comp + offsetof(ContactComponent, markers.count));
        const u32 old = static_cast<u32>(count_capacity), count = old + 1;
        W<u32>(comp + offsetof(ContactComponent, markers.count), count);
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
            W<u32>(comp + offsetof(ContactComponent, markers.capacity), capacity);
            const u64 bytes = static_cast<u32>(capacity << 2);
            if (const u64 storage = R<u64>(comp + offsetof(ContactComponent, markers.data)); storage != 0) {
                const u64 allocator = AllocatorOf(storage);
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, storage, bytes, 4, 1);
            } else {
                const u64 allocator = AllocatorAt(R<u32>(comp + offsetof(ContactComponent, markers.allocator)));
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, bytes, 4, 1);
            }
            W<u64>(comp + offsetof(ContactComponent, markers.data), items);
        } else {
            items = R<u64>(comp + offsetof(ContactComponent, markers.data));
        }
        W<u32>(items + 4ull * old, 0xcu);
        prep_push.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a14_contact_marker_push", "contact marker 0xc pushed");
    } else if (a.kind == 2) {
        const u32 slot = static_cast<u32>(CallA(At::ContactSlotOf, R<u64>(a.component + offsetof(ContactComponent, node)), a.body + offsetof(RigidBody, linear_velocity)));
        CallA(At::ContactNotify, a.component, u64{R<u32>(Global(At::CallKindTable) + 4ull * slot)});
        prep_call.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a14_contact_chain_call", "contact chain body call");
    }
}

/// The probe results of one grid's cells (0xd0 bytes each at `cells`): a hit (state 3) moves the cell to the hit point on its segment (top + 0x10,
/// bottom + 0x20, fraction + 0x40 in [0, 1], result object + 0xa8 with + 0x30 set) and is done (4); a queued cell (1) notes the hit (+ 0xc4), moves
/// the same way when hit, and goes to redo (2) or done (4). When the last cell is done, the grid's state (+ 0x6c, + 0x70) becomes 0, 1.
void ApplyCells(u64 cells, u32 count, u64 grid_state) {
    const float one = R<float>(Global(At::Number1_7));
    for (u32 i = 0; i < count; ++i) {
        const u64 c = cells + sizeof(ProbeCell) * static_cast<s32>(i);
        const s32 state = R<s32>(c + offsetof(ProbeCell, state));
        if (state != 3 && state != 1) {
            continue;
        }
        const float h = R<float>(c + offsetof(ProbeCell, probe.hit_fraction));
        bool hit = false;
        if (!(0.0f > h) && !(h > one)) {
            const u64 result = R<u64>(c + offsetof(ProbeCell, probe.result));
            hit = result != 0 && R<u32>(result + offsetof(ProbeResult, has_hit)) != 0;
        }
        if (state == 1) {
            W<u32>(c + offsetof(ProbeCell, was_hit), hit ? 1u : 0u);
            hit = R<u32>(c + offsetof(ProbeCell, was_hit)) == 1;
        }
        if (hit) {
            const float ax = R<float>(c + offsetof(ProbeCell, probe.start)), ay = R<float>(c + offsetof(ProbeCell, probe.start[1])), az = R<float>(c + offsetof(ProbeCell, probe.start[2]));
            const u32 w = R<u32>(c + offsetof(ProbeCell, probe.start[3]));
            float x = R<float>(c + offsetof(ProbeCell, probe.end)) - ax;
            x = x * h;
            x = x + ax;
            float y = R<float>(c + offsetof(ProbeCell, probe.end[1])) - ay;
            y = y * h;
            y = y + ay;
            float z = R<float>(c + offsetof(ProbeCell, probe.end[2])) - az;
            z = z * h;
            z = z + az;
            W<float>(c, x);
            W<float>(c + offsetof(ProbeCell, position[1]), y);
            W<float>(c + offsetof(ProbeCell, position[2]), z);
            W<u32>(c + offsetof(ProbeCell, position[3]), w);
        }
        if (state == 3) {
            W<u32>(c + offsetof(ProbeCell, state), 4);
            prep_done.fetch_add(1, std::memory_order_relaxed);
        } else {
            const bool redo = R<u32>(c + offsetof(ProbeCell, was_hit)) == 1;
            W<u32>(c + offsetof(ProbeCell, state), redo ? 2u : 4u);
            (redo ? prep_redo : prep_done).fetch_add(1, std::memory_order_relaxed);
            prep_hits.fetch_add(redo ? 1 : 0, std::memory_order_relaxed);
        }
    }
    // the engine reads the last cell even when there is none (index -1)
    if (R<u32>(cells + static_cast<s64>(sizeof(ProbeCell)) * static_cast<s32>(count - 1) + offsetof(ProbeCell, state)) == 4) {
        W<u64>(grid_state, 0x100000000ull);
        prep_grids_done.fetch_add(1, std::memory_order_relaxed);
    }
}
bool GridReady(u64 grid) {
    return R<u32>(grid + offsetof(ProbeGrid, running)) == 1 && R<u32>(grid + offsetof(ProbeGrid, finished)) == 0 && R<u32>(grid + offsetof(ProbeGrid, cells.count)) == R<u32>(grid + offsetof(ProbeGrid, columns)) * R<u32>(grid + offsetof(ProbeGrid, rows));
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
    // A14 rest (task Ai2PrepareTick, on the AI manager): with a positive step (NaN too): StepContactGroups (+ 0x8c0); the contact context
    // (+ 0x908): ten contact kinds reset on its sink (+ 0x38, ResetContactKind), then under its lock (+ 0x54) each entity (+ 0x40, count + 0x48, last
    // first) and each of its names (+ 0x250, count + 0x258, last first) gets the contact decision; then AiPartPrepare (+ 0x900) and each active
    // prepared entity's slot + 0x50. Always: the probe results of the ready probe grids applied to their cells.
    if (PrepareVerifyOn()) {
        verifying = true;
        const u64 context = R<u64>(manager + offsetof(AiManager, contact_context)); // census: the contact entities and names the engine is about to walk
        const s64 entities = context != 0 ? R<s32>(context + offsetof(ContactContext, nodes.count)) : 0;
        seen_entities.fetch_add(entities > 0 ? static_cast<u64>(entities) : 0, std::memory_order_relaxed);
        for (s64 e = 1; e <= entities; ++e) {
            if (const u64 entity = R<u64>(R<u64>(context + offsetof(ContactContext, nodes.data)) + 8 * e - 8); entity != 0) {
                seen_names.fetch_add(static_cast<u64>(std::max<s32>(0, R<s32>(entity + offsetof(ContactNode, names.count)))), std::memory_order_relaxed);
            }
        }
        return 0;
    }
    const u64 tcb = GuestTcb();
    const u32 step_bits = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    float step;
    std::memcpy(&step, &step_bits, 4);
    if (!(0.0f >= step)) {
        CallA(At::StepContactGroups, R<u64>(manager + offsetof(AiManager, contact_groups)));
        const u64 context = R<u64>(manager + offsetof(AiManager, contact_context));
        const u64 sink = R<u64>(context + offsetof(ContactContext, sink));
        for (const u64 kind : Binding::ContactKindsToReset) {
            CallA(At::ResetContactKind, sink, u64{R<u32>(Global(kind))});
        }
        CallA(At::ClearContactNodes, context + offsetof(ContactContext, nodes));
        const s64 entities = R<s32>(context + offsetof(ContactContext, nodes.count));
        for (s64 e = entities; e >= 1; --e) {
            const u64 entity = R<u64>(R<u64>(context + offsetof(ContactContext, nodes.data)) + 8 * e - 8);
            if (entity == 0) {
                continue;
            }
            const s64 names = R<s32>(entity + offsetof(ContactNode, names.count));
            for (s64 k = names; k >= 1; --k) {
                prep_iterations.fetch_add(1, std::memory_order_relaxed);
                Apply(Decide(context, entity, k, tcb));
            }
        }
        {
            u32 held = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(context + offsetof(ContactContext, nodes.lock))).compare_exchange_strong(held, 0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Global(At::AiPartPrepare))(step, R<u64>(manager + offsetof(AiManager, stepped_part)));
        const u32 count = R<u32>(manager + offsetof(AiManager, entities.count));
        for (u32 i = 0; i < count; ++i) {
            const u64 entity = R<u64>(R<u64>(manager + offsetof(AiManager, entities.data)) + 8ull * static_cast<s32>(i));
            if (Active(entity) && IsA(entity, At::PreparedClass)) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64)>(Vcall(entity, offsetof(AiEntityFunctions, prepare)))(step, entity);
                prep_updates.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    struct {
        u64 items;
        u32 count, capacity, allocator, zero;
    } list{};
    if (const u64 owner = R<u64>(ThreadAllocatorPlace(tcb)); owner != 0) {
        list.allocator = R<u32>(owner + offsetof(HeapAllocator, table_index));
    }
    CallA(At::LiveObjectsOfClass, R<u64>(Global(At::ProbeGridClassRecord)), reinterpret_cast<u64>(&list));
    for (u32 g = 0; g < list.count; ++g) {
        const u64 grid = R<u64>(list.items + 8ull * static_cast<s32>(g));
        if (GridReady(grid)) {
            prep_grids.fetch_add(1, std::memory_order_relaxed);
            ApplyCells(R<u64>(grid + offsetof(ProbeGrid, cells.data)), R<u32>(grid + offsetof(ProbeGrid, columns)) * R<u32>(grid + offsetof(ProbeGrid, rows)), grid + offsetof(ProbeGrid, running));
        }
    }
    if (list.items != 0) {
        FreeBlock(list.items);
    }
    prep_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

// Verify mid hooks inside the engine's own (only act while verifying on this thread).
u64 PS4_SYSV_ABI PrepareVerifyName(GuestHooks::MidContext* c) { // r12 the entity, rax the name index k, rbp - 0x70 the context
    if (!verifying) {
        return 0;
    }
    predicted = Decide(R<u64>(c->rbp - ContactContextBelowFrame), c->r12, static_cast<s64>(c->rax), GuestTcb());
    actual = Action{};
    have_prediction = true;
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyPush(GuestHooks::MidContext* c) { // r8 the contact component
    if (verifying) {
        actual = Action{1, c->r8, 0, 0};
    }
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyCall(GuestHooks::MidContext* c) { // r8 the component, rsi the chain body
    if (verifying) {
        actual = Action{2, c->r8, c->rsi, 0};
    }
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyNext(GuestHooks::MidContext*) { // the end of one (entity, name)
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
u64 PS4_SYSV_ABI PrepareVerifyCells(GuestHooks::MidContext* c) { // the grid list at rbp - 0x50 (items, count)
    if (!verifying) {
        return 0;
    }
    expected_grids.clear();
    const u64 items = R<u64>(c->rbp - GridListBelowFrame + offsetof(GameArray, data));
    const u32 count = R<u32>(c->rbp - GridListBelowFrame + offsetof(GameArray, count));
    seen_grids.fetch_add(count, std::memory_order_relaxed);
    for (u32 g = 0; g < count; ++g) {
        const u64 grid = R<u64>(items + 8ull * static_cast<s32>(g));
        if (!GridReady(grid)) {
            continue;
        }
        const u32 cells = R<u32>(grid + offsetof(ProbeGrid, columns)) * R<u32>(grid + offsetof(ProbeGrid, rows));
        GridExpect ex{grid, R<u64>(grid + offsetof(ProbeGrid, running)), {}};
        if (cells == 0) { // only the engine's read before the array: worked out on the real memory, nothing written there
            ex.cells.clear();
        } else {
            ex.cells.resize(sizeof(ProbeCell) * cells);
            std::memcpy(ex.cells.data(), reinterpret_cast<const void*>(R<u64>(grid + offsetof(ProbeGrid, cells.data))), ex.cells.size());
            u64 state = ex.state;
            ApplyCells(reinterpret_cast<u64>(ex.cells.data()), cells, reinterpret_cast<u64>(&state));
            ex.state = state;
        }
        expected_grids.push_back(std::move(ex));
    }
    return 0;
}
u64 PS4_SYSV_ABI PrepareVerifyEnd(GuestHooks::MidContext*) { // the step's end
    if (!verifying) {
        return 0;
    }
    verifying = false;
    for (const GridExpect& ex : expected_grids) {
        const u64 cells = R<u64>(ex.grid + offsetof(ProbeGrid, cells.data));
        for (size_t i = 0; i < ex.cells.size() / sizeof(ProbeCell); ++i) {
            const u8* want = ex.cells.data() + sizeof(ProbeCell) * i;
            const u8* got = reinterpret_cast<const u8*>(cells + sizeof(ProbeCell) * i);
            const bool same = std::memcmp(want, got, 0x10) == 0 && std::memcmp(want + offsetof(ProbeCell, state), got + offsetof(ProbeCell, state), 8) == 0;
            (same ? pv_cells_same : pv_cells_differ).fetch_add(1, std::memory_order_relaxed);
            if (!same) {
                PvNote(fmt::format("cell {:#x}[{}] ours state {} x {:08x} engine state {} x {:08x}", ex.grid, i, R<u32>(reinterpret_cast<u64>(want) + offsetof(ProbeCell, state)),
                                   R<u32>(reinterpret_cast<u64>(want)), R<u32>(reinterpret_cast<u64>(got) + offsetof(ProbeCell, state)), R<u32>(reinterpret_cast<u64>(got))));
            }
        }
        if (!ex.cells.empty()) {
            const bool same = R<u64>(ex.grid + offsetof(ProbeGrid, running)) == ex.state;
            (same ? pv_grids_same : pv_grids_differ).fetch_add(1, std::memory_order_relaxed);
            if (!same) {
                PvNote(fmt::format("grid {:#x} state ours {:#x} engine {:#x}", ex.grid, ex.state, R<u64>(ex.grid + offsetof(ProbeGrid, running))));
            }
        }
    }
    expected_grids.clear();
    prep_runs.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

// ---- A14 rest: the controller tasks (ControllerPrepareTick, ControllerTick) ----
namespace {
std::atomic<u64> ctl_prepare_runs{0}, ctl_prepare_calls{0}, ctl_runs{0}, ctl_woken{0}, ctl_slept{0}, ctl_jobs{0};
std::atomic<u64> cv_same{0}, cv_differ{0}, cv_jobs_same{0}, cv_jobs_differ{0};
std::mutex cv_lock;
std::string cv_first;

bool ControllerVerifyOn() {
    static const bool on = Core::Diag::On("TLG_VKB_AI_CONTROLLER_VERIFY", false, Core::Diag::Off::NotOne);
    return on;
}
bool Awake(u64 controller) {
    const u64 info = R<u64>(controller + offsetof(Controller, node));
    return info != 0 && (R<u8>(info + offsetof(SceneNode, state_flags)) & 1) != 0;
}

/// The controller set's two arrays: awake (+ 0x10, count + 0x18, capacity + 0x1c, allocator index + 0x20; a controller's place + 0x3c) and asleep
/// (+ 0x28, count + 0x30, capacity + 0x34, allocator index + 0x38; place + 0x40). The real one keeps them in guest memory; the dry one in a model.
struct RealLists {
    u64 set;
    u64 Base(int list) const { return set + (list == 0 ? offsetof(ControllerSet, awake) : offsetof(ControllerSet, asleep)); }
    u32 Count(int list) const { return R<u32>(Base(list) + offsetof(GameArray, count)); }
    void SetCount(int list, u32 v) { W<u32>(Base(list) + offsetof(GameArray, count), v); }
    u64 At(int list, u64 i) const { return R<u64>(R<u64>(Base(list)) + 8 * i); }
    void Set(int list, u64 i, u64 v) { W<u64>(R<u64>(Base(list)) + 8 * i, v); }
    s32 Place(u64 c, int list) const { return R<s32>(c + (list == 0 ? offsetof(Controller, awake_place) : offsetof(Controller, asleep_place))); }
    void SetPlace(u64 c, int list, s32 v) { W<s32>(c + (list == 0 ? offsetof(Controller, awake_place) : offsetof(Controller, asleep_place)), v); }
    /// Appends (count + 1, the array grown by half, at most 0x80000 more, as the engine's arrays) and returns the old count.
    u32 Push(int list, u64 v) {
        const u64 base = Base(list);
        const u64 count_capacity = R<u64>(base + offsetof(GameArray, count));
        const u32 old = static_cast<u32>(count_capacity), count = old + 1;
        W<u32>(base + offsetof(GameArray, count), count);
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
            W<u32>(base + offsetof(GameArray, capacity), capacity);
            const u64 bytes = static_cast<u32>(capacity << 3);
            if (const u64 storage = R<u64>(base); storage != 0) {
                // the awake array checks the block kind (10) for its allocator; the asleep one takes the index (header + 2) as it is
                u64 allocator;
                if (list == 0) {
                    allocator = AllocatorOf(storage);
                } else {
                    allocator = AllocatorAt(AllocatorIndexOf(storage));
                }
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, storage, bytes, 8, 1);
            } else {
                const u64 allocator = AllocatorAt(R<u32>(base + offsetof(GameArray, allocator)));
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, bytes, 8, 1);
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
        desc.callback = Global(At::ControllerStepJob); // runs the controller's slot + 0x58 with the step
        DropJob(StartJob(desc, At::ControllerJobFunctions, controller, step_bits));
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
        return it != place[l].end() ? it->second : R<s32>(c + (l == 0 ? offsetof(Controller, awake_place) : offsetof(Controller, asleep_place)));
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
    // A14 rest (task ControllerPrepareTick): each awake controller (set *(Game) + 0x28: + 0x10, count + 0x18) gets its slot + 0x50.
    const u64 set = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, controller_set));
    for (u32 i = 0; i < R<u32>(set + offsetof(ControllerSet, awake.count)); ++i) {
        const u64 c = R<u64>(R<u64>(set + offsetof(ControllerSet, awake.data)) + 8ull * static_cast<s32>(i));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(c, offsetof(ControllerFunctions, prepare)))(c);
        ctl_prepare_calls.fetch_add(1, std::memory_order_relaxed);
    }
    ctl_prepare_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI ControllerTick(u64 set, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest (from task ControllerTick on the controller set): woken controllers to the awake array, sleeping ones back, and a job
    // (ControllerStepJob, vtable ControllerJobFunctions: the controller's slot + 0x58 with the step) for each awake one.
    const u32 step_bits = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    if (ControllerVerifyOn()) { // the dry model first, then the engine; its end compares (mid hooks)
        DryLists dry;
        for (int l = 0; l < 2; ++l) {
            const u64 base = set + (l == 0 ? offsetof(ControllerSet, awake) : offsetof(ControllerSet, asleep));
            for (u32 i = 0; i < R<u32>(base + offsetof(GameArray, count)); ++i) {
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

u64 PS4_SYSV_ABI ControllerVerifyJob(GuestHooks::MidContext* c) { // r13 the awake controller getting a job
    if (ctl_verifying) {
        ctl_engine_jobs.push_back(c->r13);
    }
    return 0;
}
u64 PS4_SYSV_ABI ControllerVerifyEnd(GuestHooks::MidContext*) { // the engine's end
    if (!ctl_verifying) {
        return 0;
    }
    ctl_verifying = false;
    bool same = true;
    for (int l = 0; l < 2 && same; ++l) {
        const u64 base = ctl_set + (l == 0 ? offsetof(ControllerSet, awake) : offsetof(ControllerSet, asleep));
        same = R<u32>(base + offsetof(GameArray, count)) == ctl_expected.Count(l);
        for (u32 i = 0; same && i < ctl_expected.Count(l); ++i) {
            same = R<u64>(R<u64>(base) + 8ull * i) == ctl_expected.At(l, i);
        }
        for (const auto& [controller, place] : ctl_expected.place[l]) {
            same = same && R<s32>(controller + (l == 0 ? offsetof(Controller, awake_place) : offsetof(Controller, asleep_place))) == place;
        }
        if (!same) {
            CvNote(fmt::format("list {} engine count {} ours {}", l, R<u32>(base + offsetof(GameArray, count)), ctl_expected.Count(l)));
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
    return {{"enabled", true},
            {"condor_tick", {{"runs", condor_runs.load()}, {"character_updates", condor_char.load()}, {"simple_updates", condor_simple.load()},
                             {"condor_lua", condor_lua.load()}}},
            {"entity_jobs", {{"runs", jobs_runs.load()}, {"jobs", jobs_started.load()}}},
            {"manager_tick", {{"runs", manager_runs.load()}, {"added", manager_added.load()}, {"removed", manager_removed.load()},
                              {"released", manager_released.load()}, {"updates", manager_updates.load()}, {"jobs", manager_jobs.load()}}},
            {"probe_grids", {{"runs", probe_runs.load()}, {"updates", probe_updates.load()}, {"grids", probe_grids.load()}, {"cells", probe_cells.load()},
                             {"queued", probe_queued.load()}, {"verify_same", verify_same.load()}, {"verify_differ", verify_differ.load()},
                             {"verify_first", [] { std::scoped_lock lock(verify_lock); return verify_first; }()}}},
            {"prepare_tick", {{"enabled", true}, {"runs", prep_runs.load()}, {"iterations", prep_iterations.load()},
                              {"present", prep_present.load()}, {"push", prep_push.load()}, {"call", prep_call.load()}, {"updates", prep_updates.load()},
                              {"grids", prep_grids.load()}, {"redo", prep_redo.load()}, {"done", prep_done.load()}, {"grids_done", prep_grids_done.load()},
                              {"verify", PrepareVerifyOn()}, {"seen_grids", seen_grids.load()}, {"seen_entities", seen_entities.load()},
                              {"seen_names", seen_names.load()}, {"verify_contact_same", pv_contact_same.load()},
                              {"verify_contact_differ", pv_contact_differ.load()}, {"verify_contact_actions", pv_contact_actions.load()},
                              {"verify_cells_same", pv_cells_same.load()}, {"verify_cells_differ", pv_cells_differ.load()},
                              {"verify_grids_same", pv_grids_same.load()}, {"verify_grids_differ", pv_grids_differ.load()},
                              {"verify_first", [] { std::scoped_lock lock(pv_lock); return pv_first; }()}}},
            {"controller", {{"enabled", true}, {"prepare_runs", ctl_prepare_runs.load()}, {"prepare_calls", ctl_prepare_calls.load()},
                            {"runs", ctl_runs.load()}, {"woken", ctl_woken.load()}, {"slept", ctl_slept.load()}, {"jobs", ctl_jobs.load()},
                            {"verify", ControllerVerifyOn()}, {"verify_same", cv_same.load()}, {"verify_differ", cv_differ.load()},
                            {"verify_jobs_same", cv_jobs_same.load()}, {"verify_jobs_differ", cv_jobs_differ.load()},
                            {"verify_first", [] { std::scoped_lock lock(cv_lock); return cv_first; }()}}},
            {"camera", NativeCamera::Report()},
            {"census_on", CensusOn()}, {"calls", census_calls.load()}, {"no_task", census_no_task.load()}, {"task_runs", tasks}};
}

} // namespace Core::NativeAi
