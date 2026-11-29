// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A14: see native_ai.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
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
    if (!(0.0f < step)) {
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

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "ai_condor_tick") {
        return reinterpret_cast<u64>(&CondorTick);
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
            {"census_on", CensusOn()}, {"calls", census_calls.load()}, {"no_task", census_no_task.load()}, {"task_runs", tasks}};
}

} // namespace Core::NativeAi
