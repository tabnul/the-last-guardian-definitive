// SPDX-License-Identifier: GPL-2.0-or-later
// See havok_probe.h. The queue's loop (0x01016350) takes a task record (rbx) and calls slot + 0x10 of the object at record + 0x38 (0x010164c7).
// The record holds the list of the records that wait for it (+ 0x10, count + 0x18) until the loop takes the queue's mutex again.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <x86intrin.h>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/new_engine/havok_probe.h"

namespace Core::NewEngine::HavokProbe {
namespace {
using namespace Core::NativeGuest;

constexpr u32 Rows = 40000, Steps = 1024, MaxAfter = 24;
struct Row {
    std::atomic<u32> done;
    u32 thread, after_count;
    u64 from, to, run, record;
    std::array<u64, MaxAfter> after;
};
struct Step {
    std::atomic<u32> done;
    u32 thread;
    u64 from, to;
};
std::atomic<bool> on{false};
std::unique_ptr<Row[]> rows;
std::unique_ptr<Step[]> steps;
std::atomic<u32> next_row{0}, next_step{0}, threads{0};
u64 tsc_from = 0;
std::chrono::steady_clock::time_point clock_from;

u32 Thread() {
    thread_local const u32 t = threads.fetch_add(1, std::memory_order_relaxed);
    return t;
}
struct Open {
    u64 from, record;
};
thread_local std::array<Open, 8> open;
thread_local u32 depth = 0;
thread_local u64 step_from = 0;

/// 0x010164c0: rbx = the record of the task that is about to run
u64 PS4_SYSV_ABI Before(GuestHooks::MidContext* c) {
    if (on.load(std::memory_order_acquire) && depth < open.size()) {
        open[depth++] = {__rdtsc(), c->rbx};
    }
    return 0;
}
/// 0x010164ca: the task has returned, rbx still its record
u64 PS4_SYSV_ABI After(GuestHooks::MidContext* c) {
    if (depth == 0 || open[depth - 1].record != c->rbx) {
        return 0;
    }
    const u64 to = __rdtsc();
    const Open o = open[--depth];
    const u32 i = next_row.fetch_add(1, std::memory_order_relaxed);
    if (i >= Rows) {
        next_row.store(Rows, std::memory_order_relaxed);
        return 0;
    }
    Row& r = rows[i];
    r.thread = Thread(), r.from = o.from, r.to = to, r.record = o.record;
    const u64 task = R<u64>(o.record + 0x38);
    r.run = R<u64>(R<u64>(task) + 0x10) - Global(0x01000000) + 0x01000000; // (the address as in the database)
    const u32 n = std::min(R<u32>(o.record + 0x18), MaxAfter);
    const u64 list = R<u64>(o.record + 0x10);
    for (u32 k = 0; k < n; ++k) {
        r.after[k] = R<u64>(list + k * 8);
    }
    r.after_count = n;
    r.done.store(1, std::memory_order_release);
    return 0;
}
} // namespace

void Restart() {
    const bool was = on.exchange(false);
    if (!rows) {
        rows = std::make_unique<Row[]>(Rows), steps = std::make_unique<Step[]>(Steps);
    }
    for (u32 i = 0; i < Rows; ++i) {
        rows[i].done.store(0, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < Steps; ++i) {
        steps[i].done.store(0, std::memory_order_relaxed);
    }
    next_row.store(0), next_step.store(0);
    tsc_from = __rdtsc(), clock_from = std::chrono::steady_clock::now();
    on.store(was, std::memory_order_release);
}
void Switch(bool wanted) {
    if (wanted == on.load(std::memory_order_relaxed)) {
        return;
    }
    if (wanted) {
        Restart();
    }
    on.store(wanted, std::memory_order_release);
}
void StepBegin() {
    step_from = on.load(std::memory_order_acquire) ? __rdtsc() : 0;
}
void StepEnd() {
    if (step_from == 0 || next_row.load(std::memory_order_relaxed) >= Rows) {
        return;
    }
    const u32 i = next_step.fetch_add(1, std::memory_order_relaxed);
    if (i < Steps) {
        steps[i].thread = Thread(), steps[i].from = step_from, steps[i].to = __rdtsc();
        steps[i].done.store(1, std::memory_order_release);
    }
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "new_engine_havok_task") {
        return reinterpret_cast<u64>(&Before);
    }
    if (n == "new_engine_havok_task_done") {
        return reinterpret_cast<u64>(&After);
    }
    return 0;
}
nlohmann::json Dump() {
    nlohmann::json j;
    j["on"] = on.load();
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - clock_from).count();
    j["tsc_per_us"] = tsc_from != 0 && us > 0 ? static_cast<double>(__rdtsc() - tsc_from) / us : 0.0;
    j["rows"] = nlohmann::json::array(), j["steps"] = nlohmann::json::array();
    for (u32 i = 0; rows && i < std::min(next_row.load(), Rows); ++i) {
        const Row& r = rows[i];
        if (r.done.load(std::memory_order_acquire) == 0) {
            continue;
        }
        nlohmann::json after = nlohmann::json::array();
        for (u32 k = 0; k < r.after_count; ++k) {
            after.push_back(r.after[k]);
        }
        j["rows"].push_back({r.thread, r.from, r.to, r.run, r.record, after});
    }
    for (u32 i = 0; steps && i < std::min(next_step.load(), Steps); ++i) {
        if (steps[i].done.load(std::memory_order_acquire) != 0) {
            j["steps"].push_back({steps[i].thread, steps[i].from, steps[i].to});
        }
    }
    return j;
}

} // namespace Core::NewEngine::HavokProbe
