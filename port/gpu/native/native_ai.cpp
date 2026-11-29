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

u64 FindHandler(const char* name) {
    const std::string_view n{name};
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
    return {{"census_on", CensusOn()}, {"calls", census_calls.load()}, {"no_task", census_no_task.load()}, {"task_runs", tasks}};
}

} // namespace Core::NativeAi
