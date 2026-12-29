// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's plan of a step: see plan.h. Written from the game's graph run (0x01e4a040), its announcing (0x01e4a5d0), starting (0x01e4a6f0), body (0x01e4a840), counting down (0x01e4a8a0)
// and removing (0x01e49580).
//
// A task of the game (0x98 bytes): name + 0xc, what it waits for + 0x28 (declared) and + 0x40 (in use), + 0x20 bit 0: declared changed; count of what is still open + 0x78 (one for itself from
// the announcing to the end of its start, one for each of its jobs), state + 0x80 (2 announced, 3 starting, 4 started), flags + 0x84 (1 off, 2 waits for its own last run when it starts,
// 4 may run on after the step and is waited for before the next, 8 a script's, 0x10 kept in every mode, 0x20 its body one priority step higher), the word its body waits for + 0x88.

#include "native/new_engine/plan.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/new_engine/engine.h"
#include "native/new_engine/workers.h"

namespace Core::NewEngine::Plan {
namespace {
using namespace Core::NativeGuest;

constexpr u64 Game = 0x06832568, NodeStart = 0x01e4a6f0, NodeBody = 0x01e4a840, BodyRecord = 0x026d7090, CountDown = 0x01e4a8a0, InputsReset = 0x01e49810, ApplyRemovals = 0x01e49580, Delete = 0x024bd8a8;

// ---- the table ----
struct Row {
    std::string_view name;
    u8 part;
};
struct OrderRow {
    u8 first, second;
    char kind;
};
#define ORDER(first, second, kind)
#define TASK(name, part) Row{name, part},
constexpr Row rows[] = {
#include "native/new_engine/plan_table.inc"
};
#undef TASK
#undef ORDER
#define TASK(name, part)
#define ORDER(first, second, kind) OrderRow{first, second, kind},
constexpr OrderRow orders[] = {
#include "native/new_engine/plan_table.inc"
};
#undef TASK
#undef ORDER
constexpr u32 RowCount = static_cast<u32>(std::size(rows));
constexpr const char* PartNames[] = {"?", "1 start", "2 positions", "3 decide", "4 move", "5 physics", "6 settle", "7 question", "8 boy, late part", "picture", "effects", "scripts", "sound", "other"};

const std::unordered_map<std::string_view, s32>& RowOf() {
    static const auto map = [] {
        std::unordered_map<std::string_view, s32> m;
        for (u32 i = 0; i < RowCount; ++i) {
            m.emplace(rows[i].name, static_cast<s32>(i));
        }
        return m;
    }();
    return map;
}
/// The kind of the order between two rows (0: the table has none)
const std::vector<char>& KindOf() {
    static const auto kinds = [] {
        std::vector<char> k(RowCount * RowCount, 0);
        for (const OrderRow& o : orders) {
            k[o.first * RowCount + o.second] = o.kind;
        }
        return k;
    }();
    return kinds;
}
bool Counts(char kind, Order order) {
    return std::strchr(order == Order::Safe ? "NOXSGCL" : "NOXSW", kind) != nullptr;
}

// ---- the plan ----
struct NotedPiece {
    const char* what;
    u64 object, from, to;
    u32 stage, flags;
};
std::array<NotedPiece, 1024> pieces;
std::atomic<u32> pieces_count{0};
u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
/// Orders from one step to the next. The task that sends the question to the card may run on after its step (flag 2). In the game nothing says that the next step has to wait for it: there it always
/// went out long before. It must have: the answer is read (or waited for) by the first of these two, and the second empties the question's tables, and holds the block's lock (+ 0x38) while it
/// waits for the lock + 0x130 that the sending task frees, for which that one needs the first lock: the two would wait for each other for ever (seen in the game, 26 December 2026)
constexpr std::pair<std::string_view, std::string_view> Across[] = {{"DelayPostPhysicsComputeFrame", "DelayPostPhysicsCollectComputeResults"}, {"DelayPostPhysicsComputeFrame", "DelayPrepareTick"}};

struct Task {
    u64 node = 0;
    s32 row = -1;
    u32 flags = 0, inputs = 0;
    std::vector<u32> after;            ///< who waits for it
    std::atomic<u32> left{0};          ///< how many it still waits for in this step
    std::atomic<u32> phase{0};         ///< the step's number * 4 + (0 waits, 1 started, 2 over): the number keeps a thread that was put off its core out of the next step
    std::vector<u32> after_last;       ///< who in the next step waits for this one's run in this step
    std::atomic<u32> late{0};          ///< its last run still went when this step began, and somebody waits for that one's end: whoever ends it tells them
    std::atomic<u32> waits_itself{0};  ///< its own last run still goes: whoever ends that one starts it
    std::atomic<u32> level{0};
    std::atomic<u64> started_ns{0};
    std::atomic<u32> took{0};          ///< this step's length, ns
    float cost = 20.f;                 ///< its length, us, the last steps smoothed (main thread)
    std::atomic<bool> gone{false};     ///< taken out of the game's list at the end of the step: its memory may be somebody else's now
};
struct Data {
    std::unique_ptr<Task[]> tasks;
    u32 count = 0;
    std::vector<u64> looks;            ///< what it was made from: the tasks, their names, flags, inputs
    Order order = Order::Game;         ///< asked for
    bool play = false, own = false;    ///< made in normal play; with our orders
    std::vector<u32> sorted;           ///< every task behind all those it waits for
    std::array<std::pair<u64, u32>, 1024> places{}; ///< task of the game -> index (open addressing)
    std::vector<std::string> names;

    [[nodiscard]] Task* Find(u64 node) const {
        for (u32 h = static_cast<u32>((node >> 4) * 0x9e3779b97f4a7c15ull >> 54);; h = (h + 1) & 1023) {
            if (places[h].first == node) {
                return &tasks[places[h].second];
            }
            if (places[h].first == 0) {
                return nullptr;
            }
        }
    }
    void Place(u64 node, u32 index) {
        u32 h = static_cast<u32>((node >> 4) * 0x9e3779b97f4a7c15ull >> 54);
        while (places[h].first != 0) {
            h = (h + 1) & 1023;
        }
        places[h] = {node, index};
    }
};
std::atomic<Data*> current{nullptr};
std::vector<std::pair<u64, std::unique_ptr<Data>>> old_plans; ///< (main thread) kept a while: a job of the last step may still look into one
std::unique_ptr<Data> owned;
u64 step = 0;                                     ///< (main thread)
std::atomic<s32> to_start{0}, to_end{0};
std::atomic<bool> settling{false};                ///< the main thread waits for runs of the last step
u64 step_from = 0;
std::atomic<u64> c_steps{0}, c_own_steps{0}, c_made{0}, c_circles{0}, c_unknown_pairs{0}, c_waited_itself{0}, c_waited_across{0}, c_ended{0}, c_settled{0}, c_handed_late{0};
std::mutex report_lock;
std::atomic<bool> last_step_wanted{false};
nlohmann::json last_step;                         ///< (lock)
nlohmann::json report_plan, report_row;           ///< (lock) of the last plan made, of the last look at the longest chain
double step_us = 0, row_us = 0;                   ///< (lock) smoothed

std::atomic_ref<s32> Open(u64 node) {
    return std::atomic_ref<s32>(*reinterpret_cast<s32*>(node + 0x78));
}
std::atomic_ref<u32> State(u64 node) {
    return std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + 0x80));
}
/// The game's own test: a task that is just being started holds one count itself
bool NodeOver(u64 node) {
    const s32 open = Open(node).load(std::memory_order_acquire);
    return State(node).load(std::memory_order_acquire) == 3 ? open == 1 : open == 0;
}
std::string_view NameOf(u64 node) {
    std::string_view name = NameTextOf(R<u32>(node + 0xc));
    return name.starts_with("Task:") ? name.substr(5) : name;
}
/// Normal play: the mode in which the game has the inputs our table was made from (0x0125c510 rewires eight of them when the mode changes: game + 0x19c), and no single step is asked for
bool InPlay() {
    const u64 game = R<u64>(Global(Game));
    return game != 0 && R<u32>(game + 0x19c) == 1 && R<u32>(R<u64>(Global(App)) + 0x1bc) == 0;
}

/// As the game does it at this place: the inputs in use made anew from the declared ones where they changed
void RenewInputs(u64 system) {
    if (R<u32>(R<u64>(Global(App)) + 0x1bc) != 0) {
        return;
    }
    const u32 n = R<u32>(system + 0x30);
    for (u32 i = 0; i < n; ++i) {
        const u64 node = R<u64>(R<u64>(system + 0x28) + 8ull * i);
        if ((R<u8>(node + 0x20) & 1) == 0) {
            continue;
        }
        const u32 inputs = R<u32>(node + 0x30);
        CallA(InputsReset, node + 0x40, u64{inputs});
        if (inputs != 0) {
            W<u32>(node + 0x48, inputs);
            const u64 from = R<u64>(node + 0x28), to = R<u64>(node + 0x40);
            for (u32 k = 0; k < inputs; ++k) {
                const u64 input = R<u64>(from + 8ull * k);
                W<u64>(to + 8ull * k, input);
                AddRef(input);
            }
        }
        W<u8>(node + 0x20, R<u8>(node + 0x20) & 0xfe);
    }
}
/// What the plan depends on
void Look(u64 system, std::vector<u64>& out) {
    const u32 n = R<u32>(system + 0x30);
    const u64 list = R<u64>(system + 0x28);
    for (u32 i = 0; i < n; ++i) {
        const u64 node = R<u64>(list + 8ull * i);
        const u32 inputs = R<u32>(node + 0x48);
        out.push_back(node);
        out.push_back(u64{R<u32>(node + 0xc)} << 32 | (R<u32>(node + 0x84) & 0xff) << 16 | inputs);
        for (u32 k = 0; k < inputs; ++k) {
            out.push_back(R<u64>(R<u64>(node + 0x40) + 8ull * k));
        }
    }
}
/// Every task behind those it waits for; empty when they wait in a circle
std::vector<u32> Sorted(const Data& d) {
    std::vector<u32> left(d.count), out;
    for (u32 i = 0; i < d.count; ++i) {
        if ((left[i] = d.tasks[i].inputs) == 0) {
            out.push_back(i);
        }
    }
    for (std::size_t at = 0; at < out.size(); ++at) {
        for (const u32 b : d.tasks[out[at]].after) {
            if (--left[b] == 0) {
                out.push_back(b);
            }
        }
    }
    if (out.size() != d.count) {
        out.clear();
    }
    return out;
}
/// The orders of `d`, by `order`. False: they make a circle
bool Connect(Data& d, u64 system, Order order) {
    std::vector<std::vector<u32>> before(d.count);
    const auto add = [&](u32 a, u32 b) {
        if (a != b && std::find(before[b].begin(), before[b].end(), a) == before[b].end()) {
            before[b].push_back(a);
        }
    };
    const u64 list = R<u64>(system + 0x28);
    const auto& kinds = KindOf();
    std::vector<s32> at(RowCount, -1);
    for (u32 i = 0; i < d.count; ++i) {
        if (d.tasks[i].row >= 0) {
            at[static_cast<u32>(d.tasks[i].row)] = static_cast<s32>(i);
        }
    }
    u64 unknown = 0;
    for (u32 b = 0; b < d.count; ++b) { // the game's inputs: all of them, or those our table says nothing about
        const u64 node = R<u64>(list + 8ull * b);
        for (u32 k = 0, n = R<u32>(node + 0x48); k < n; ++k) {
            const Task* a = d.Find(R<u64>(R<u64>(node + 0x40) + 8ull * k));
            if (a == nullptr) {
                continue; // (not one of the system's tasks: nobody starts it, the game's test finds it over at once)
            }
            const s32 ra = a->row, rb = d.tasks[b].row;
            if (order == Order::Game || ra < 0 || rb < 0 || kinds[static_cast<u32>(ra) * RowCount + static_cast<u32>(rb)] == 0) {
                add(static_cast<u32>(a - d.tasks.get()), b);
                unknown += order != Order::Game;
            }
        }
    }
    if (order != Order::Game) {
        for (const OrderRow& o : orders) {
            if (Counts(o.kind, order) && at[o.first] >= 0 && at[o.second] >= 0) {
                add(static_cast<u32>(at[o.first]), static_cast<u32>(at[o.second]));
            }
        }
    }
    for (u32 i = 0; i < d.count; ++i) {
        d.tasks[i].after.clear();
    }
    for (u32 b = 0; b < d.count; ++b) {
        d.tasks[b].inputs = static_cast<u32>(before[b].size());
        for (const u32 a : before[b]) {
            d.tasks[a].after.push_back(b);
        }
    }
    d.sorted = Sorted(d);
    c_unknown_pairs.store(unknown, std::memory_order_relaxed);
    return !d.sorted.empty() || d.count == 0;
}
void NotePlan(const Data& d) {
    nlohmann::json j;
    j["tasks"] = d.count, j["our_order"] = d.own;
    u32 edges = 0;
    for (u32 i = 0; i < d.count; ++i) {
        edges += d.tasks[i].inputs;
        if (d.tasks[i].row < 0) {
            j["not_in_our_table"].push_back(d.names[i]);
        }
        if ((d.tasks[i].flags & 6) != 0) {
            j["may_run_on"].push_back(fmt::format("{} ({})", d.names[i], d.tasks[i].flags & 6));
        }
    }
    j["orders"] = edges;
    std::vector<bool> there(RowCount);
    for (u32 i = 0; i < d.count; ++i) {
        if (d.tasks[i].row >= 0) {
            there[static_cast<u32>(d.tasks[i].row)] = true;
        }
    }
    for (u32 r = 0; r < RowCount; ++r) {
        if (!there[r]) {
            j["not_there_now"].push_back(rows[r].name);
        }
    }
    const std::scoped_lock lock{report_lock};
    report_plan = std::move(j);
}
std::unique_ptr<Data> Make(u64 system, std::vector<u64>&& looks, Order order, bool play, const Data* last) {
    auto d = std::make_unique<Data>();
    d->count = std::min(R<u32>(system + 0x30), 900u); // (some 125 in play)
    d->tasks = std::make_unique<Task[]>(d->count);
    d->looks = std::move(looks), d->order = order, d->play = play;
    d->names.resize(d->count);
    const u64 list = R<u64>(system + 0x28);
    for (u32 i = 0; i < d->count; ++i) {
        Task& t = d->tasks[i];
        t.node = R<u64>(list + 8ull * i);
        t.flags = R<u32>(t.node + 0x84);
        const std::string_view name = NameOf(t.node);
        d->names[i] = name;
        if (const auto it = RowOf().find(name); it != RowOf().end()) {
            t.row = it->second;
        }
        d->Place(t.node, i);
        if (last != nullptr) {
            if (const Task* before = last->Find(t.node); before != nullptr) {
                t.cost = before->cost, t.level.store(before->level.load(std::memory_order_relaxed), std::memory_order_relaxed);
            }
        }
    }
    for (const auto& [first, second] : Across) {
        const auto a = std::find(d->names.begin(), d->names.end(), first), b = std::find(d->names.begin(), d->names.end(), second);
        if (a != d->names.end() && b != d->names.end()) {
            d->tasks[static_cast<std::size_t>(a - d->names.begin())].after_last.push_back(static_cast<u32>(b - d->names.begin()));
        }
    }
    d->own = play && order != Order::Game;
    if (d->own && !Connect(*d, system, order)) {
        c_circles.fetch_add(1, std::memory_order_relaxed);
        d->own = false;
    }
    if (!d->own && !Connect(*d, system, Order::Game)) {
        c_circles.fetch_add(1, std::memory_order_relaxed); // (the game's own inputs in a circle: it would hang too. Those in it are started at the end: see Begin)
    }
    c_made.fetch_add(1, std::memory_order_relaxed);
    NotePlan(*d);
    return d;
}

/// The longest chain of the step from the lengths of the last ones: what lies on it goes first, what has a lot of time last
void FindRow(Data& d) {
    if (d.sorted.empty()) {
        return;
    }
    std::vector<float> from(d.count, 0.f), to(d.count, 0.f); // the longest way to a task's start, and from its start to the end
    for (const u32 i : d.sorted) {
        for (const u32 b : d.tasks[i].after) {
            from[b] = std::max(from[b], from[i] + d.tasks[i].cost);
        }
    }
    float whole = 1.f;
    for (std::size_t k = d.sorted.size(); k-- > 0;) {
        const u32 i = d.sorted[k];
        float rest = 0.f;
        for (const u32 b : d.tasks[i].after) {
            rest = std::max(rest, to[b]);
        }
        to[i] = d.tasks[i].cost + rest;
        whole = std::max(whole, from[i] + to[i]);
    }
    for (u32 i = 0; i < d.count; ++i) {
        const float spare = (whole - from[i] - to[i]) / whole;
        const bool runs_on = (d.tasks[i].flags & 6) != 0 && d.tasks[i].after.empty(); // (nobody in this step waits for it, not even its end)
        d.tasks[i].level.store(runs_on ? Workers::Beyond : spare < 0.1f ? Workers::Chain : spare < 0.45f ? Workers::Soon : Workers::Spare, std::memory_order_relaxed);
    }
    nlohmann::json chain = nlohmann::json::array();
    for (s32 at = -1;;) {
        s32 next = -1;
        float most = 0.f;
        if (at < 0) {
            for (u32 i = 0; i < d.count; ++i) {
                if (d.tasks[i].inputs == 0 && to[i] > most) {
                    next = static_cast<s32>(i), most = to[i];
                }
            }
        } else {
            for (const u32 b : d.tasks[static_cast<u32>(at)].after) {
                if (to[b] > most) {
                    next = static_cast<s32>(b), most = to[b];
                }
            }
        }
        if (next < 0) {
            break;
        }
        at = next;
        const Task& t = d.tasks[static_cast<u32>(at)];
        chain.push_back({{"task", d.names[static_cast<u32>(at)]}, {"part", PartNames[t.row >= 0 ? rows[t.row].part : 0]}, {"us", static_cast<u32>(t.cost)}});
    }
    const std::scoped_lock lock{report_lock};
    report_row = std::move(chain);
    row_us = whole;
}

void Start(Data& d, Task& t);
/// One less to wait for: the last one starts it
void Free(Data& d, Task& t) {
    if (t.left.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        Start(d, t);
    }
}
void MaybeOver() {
    if (Over()) {
        Workers::WakeMain();
    }
}
/// All jobs of a task have run: those that waited only for it start now, on this thread
void Finish(Data& d, Task& t) {
    t.took.store(static_cast<u32>(std::min<u64>(NowNs() - t.started_ns.load(std::memory_order_relaxed), 0xffffffffull)), std::memory_order_relaxed);
    c_ended.fetch_add(1, std::memory_order_relaxed);
    for (const u32 b : t.after) {
        Free(d, d.tasks[b]);
    }
    if ((t.flags & 6) == 0) { // (last: with this count the step may end)
        to_end.fetch_sub(1, std::memory_order_acq_rel);
        MaybeOver();
    }
}
/// Started and nothing of it open any more: over, once
void LookWhetherOver(Data& d, Task& t) {
    u32 phase = t.phase.load(std::memory_order_acquire);
    if ((phase & 3) == 1 && NodeOver(t.node) && t.phase.compare_exchange_strong(phase, phase + 1, std::memory_order_acq_rel)) {
        Finish(d, t);
    }
}
/// The game's start of a task (0x01e4a6f0 and what follows it in 0x01e4a040), on any thread: its body as a job in our queues. The name the game prints for a profiler is left out
void Start(Data& d, Task& t) {
    const u64 node = t.node;
    if ((t.flags & 2) != 0 && Open(node).load(std::memory_order_acquire) > 1) { // jobs of its last run still go. The game waits here; ours goes on, and whoever ends the last of them starts it
        c_waited_itself.fetch_add(1, std::memory_order_relaxed);
        t.waits_itself.store(1, std::memory_order_seq_cst);
        if (Open(node).load(std::memory_order_seq_cst) > 1 || t.waits_itself.exchange(0, std::memory_order_seq_cst) == 0) {
            return;
        }
    }
    const u64 tcb = GuestTcb(), before = R<u64>(tcb - 0x18);
    t.started_ns.store(NowNs(), std::memory_order_relaxed);
    CallA(NodeStart, node); // state 3, this thread's current task: a job made now belongs to it (the game's function, so that the timeline still sees each start; it waits for nothing here)
    struct alignas(8) {
        u64 callback;
        u32 kind, pad0;
        u64 signal, word;
        u32 mask, pad1;
    } const what{Global(NodeBody), (R<u32>(node + 0x84) & 0x20) * 2 + 0x10, 0, 0, R<u64>(node + 0x88), 0xffffffffu, 0};
    const u64 job = CallA(JobCreate, reinterpret_cast<u64>(&what));
    W<u64>(job + 0x30, Global(BodyRecord));
    W<u64>(job + 0x38, 0);
    W<u64>(tcb - 0x18, before);
    const u32 phase = t.phase.load(std::memory_order_relaxed);
    if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(job + 0x28)).fetch_sub(1) == 1) {
        if ((R<u8>(R<u64>(Global(JobPool)) + 0x100) & 1) != 0) { // the game's switch "every job at once on the thread that makes it"
            CallA(JobRun, R<u64>(Global(JobPool)), job, u64{0xffffffffu});
        } else {
            Workers::Post(job);
        }
    }
    State(node).store(4, std::memory_order_release);
    t.phase.store(phase + 1, std::memory_order_seq_cst); // (before the count goes down: whoever takes it to 0 finds the task started)
    CallA(CountDown, node + 0x58);
    to_start.fetch_sub(1, std::memory_order_acq_rel);
    LookWhetherOver(d, t);
    MaybeOver();
}
/// `t`, whose last run is over now, told to those who waited for that (once)
void LastRunOver(Data& d, Task& t) {
    if (t.late.exchange(0, std::memory_order_seq_cst) != 0) {
        for (const u32 b : t.after_last) {
            Free(d, d.tasks[b]);
        }
    }
}
/// Runs of the last step that may go on after its end: all over?
bool Settled() {
    const Data* d = current.load(std::memory_order_acquire);
    if (d == nullptr) {
        return true;
    }
    for (u32 i = 0; i < d->count; ++i) {
        if ((d->tasks[i].flags & 4) != 0 && !d->tasks[i].gone && !NodeOver(d->tasks[i].node)) {
            return false;
        }
    }
    return true;
}
bool ours_last = false; ///< (main thread) the last step was ours
/// The same for every task that may go on, also those the next step of ours only watches (flag 2: the question to the card)
bool AllSettled() {
    const Data* d = current.load(std::memory_order_acquire);
    if (d == nullptr) {
        return true;
    }
    for (u32 i = 0; i < d->count; ++i) {
        if ((d->tasks[i].flags & 6) != 0 && !d->tasks[i].gone && !NodeOver(d->tasks[i].node)) {
            return false;
        }
    }
    return true;
}
} // namespace

bool Over() {
    return to_start.load(std::memory_order_acquire) == 0 && to_end.load(std::memory_order_acquire) == 0;
}
u32 LevelOf(u64 task) {
    const Data* d = current.load(std::memory_order_acquire);
    const Task* t = d != nullptr ? d->Find(task) : nullptr;
    return t != nullptr ? t->level.load(std::memory_order_relaxed) : Workers::Soon;
}

void HandOver(u64 system) {
    if (!std::exchange(ours_last, false) || AllSettled()) { // (only after a step of ours: the game's own run may take tasks away that our plan still names)
        return;
    }
    c_handed_late.fetch_add(1, std::memory_order_relaxed);
    settling.store(true, std::memory_order_seq_cst);
    Workers::HelpUntil(system, AllSettled);
    settling.store(false, std::memory_order_seq_cst);
}
void Begin(u64 system) {
    ours_last = true;
    RenewInputs(system);
    if (!Settled()) { // the game waits here too, for the tasks with flag 4
        c_settled.fetch_add(1, std::memory_order_relaxed);
        settling.store(true, std::memory_order_seq_cst);
        Workers::HelpUntil(system, Settled);
        settling.store(false, std::memory_order_seq_cst);
    }
    const Order order = WantedOrder();
    const bool play = InPlay();
    std::vector<u64> looks;
    looks.reserve(1024);
    Look(system, looks);
    if (owned == nullptr || owned->order != order || owned->play != play || owned->looks != looks) {
        auto fresh = Make(system, std::move(looks), order, play, owned.get());
        current.store(fresh.get(), std::memory_order_release);
        if (owned != nullptr) {
            old_plans.emplace_back(step, std::move(owned));
        }
        owned = std::move(fresh);
        FindRow(*owned);
    }
    std::erase_if(old_plans, [](const auto& p) { return p.first + 600 < step; });
    Data& d = *owned;
    ++step;
    c_steps.fetch_add(1, std::memory_order_relaxed), c_own_steps.fetch_add(d.own, std::memory_order_relaxed);
    if (step % 32 == 0) {
        FindRow(d);
    }
    s32 must_end = 0;
    for (u32 i = 0; i < d.count; ++i) { // all of them announced before the first one starts
        Task& t = d.tasks[i];
        must_end += (t.flags & 6) == 0;
        t.left.store(t.inputs + 1, std::memory_order_relaxed); // (one for this function: nobody starts before all is said)
        t.waits_itself.store(0, std::memory_order_relaxed);
        Open(t.node).fetch_add(1);
        State(t.node).store(2, std::memory_order_release);
        t.phase.store(static_cast<u32>(step) << 2, std::memory_order_release);
    }
    to_end.store(must_end), to_start.store(static_cast<s32>(d.count));
    for (u32 i = 0; i < d.count; ++i) {
        Task& t = d.tasks[i];
        if (t.after_last.empty() || Open(t.node).load(std::memory_order_seq_cst) <= 1) { // (1: announced)
            continue;
        }
        c_waited_across.fetch_add(1, std::memory_order_relaxed);
        for (const u32 b : t.after_last) {
            d.tasks[b].left.fetch_add(1, std::memory_order_relaxed);
        }
        t.late.store(1, std::memory_order_seq_cst);
        if (Open(t.node).load(std::memory_order_seq_cst) <= 1) { // (it ended meanwhile, perhaps before it could see that somebody waits)
            LastRunOver(d, t);
        }
    }
    step_from = NowNs();
    pieces_count.store(0, std::memory_order_relaxed);
    for (u32 i = 0; i < d.count; ++i) {
        Free(d, d.tasks[i]);
    }
    if (d.sorted.empty() && d.count != 0) { // a circle, even with the game's inputs: nothing would ever start its tasks. One after the other then
        for (u32 i = 0; i < d.count; ++i) {
            if (d.tasks[i].inputs != 0 && d.tasks[i].left.exchange(0x3fffffff, std::memory_order_acq_rel) != 0) {
                Start(d, d.tasks[i]);
            }
        }
    }
}

void End(u64 system) {
    Data& d = *owned;
    const float length = static_cast<float>(NowNs() - step_from) / 1000.f;
    for (u32 i = 0; i < d.count; ++i) {
        Task& t = d.tasks[i];
        if ((t.phase.load(std::memory_order_acquire) & 3) == 2) {
            t.cost += (static_cast<float>(t.took.load(std::memory_order_relaxed)) / 1000.f - t.cost) * 0.1f;
        }
    }
    {
        const std::scoped_lock lock{report_lock};
        step_us += (length - step_us) * 0.05;
        if (last_step_wanted.exchange(false, std::memory_order_acq_rel)) {
            std::vector<u32> by_start(d.count);
            for (u32 i = 0; i < d.count; ++i) {
                by_start[i] = i;
            }
            std::sort(by_start.begin(), by_start.end(), [&](u32 a, u32 b) { return d.tasks[a].started_ns.load() < d.tasks[b].started_ns.load(); });
            last_step = {{"length_us", length}, {"our_order", d.own}, {"tasks", nlohmann::json::array()}};
            for (const u32 i : by_start) {
                const Task& t = d.tasks[i];
                last_step["tasks"].push_back({{"task", d.names[i]}, {"start_us", (static_cast<double>(t.started_ns.load()) - static_cast<double>(step_from)) / 1000.0}, {"took_us", t.took.load() / 1000.0},
                                              {"level", t.level.load()}, {"part", PartNames[t.row >= 0 ? rows[t.row].part : 0]}});
            }
            for (u32 i = 0, n = std::min<u32>(pieces_count.load(), static_cast<u32>(pieces.size())); i < n; ++i) {
                const NotedPiece& p = pieces[i];
                const u64 entity = R<u64>(p.object + 0x28); // (the characters' and the AI's extensions: the object they belong to, its name + 0xc)
                last_step["pieces"].push_back({{"what", p.what}, {"name", entity != 0 ? NameTextOf(R<u32>(entity + 0xc)) : ""}, {"object", p.object}, {"stage", p.stage}, {"flags", p.flags},
                                               {"start_us", (static_cast<double>(p.from) - static_cast<double>(step_from)) / 1000.0}, {"took_us", static_cast<double>(p.to - p.from) / 1000.0}});
            }
        }
    }
    // what the game does when all is over: tasks that asked to be removed go, and the list + 0x130 (count + 0x138) loses the entries marked + 0x18
    CallA(ApplyRemovals, system);
    if (const u32 n = R<u32>(system + 0x30); n < d.count) {
        std::vector<u64> there(n);
        for (u32 i = 0; i < n; ++i) {
            there[i] = R<u64>(R<u64>(system + 0x28) + 8ull * i);
        }
        std::sort(there.begin(), there.end());
        for (u32 i = 0; i < d.count; ++i) {
            if (!std::binary_search(there.begin(), there.end(), d.tasks[i].node)) {
                d.tasks[i].gone.store(true, std::memory_order_release);
            }
        }
    }
    for (s32 i = R<s32>(system + 0x138) - 1; i >= 0; --i) {
        const u64 at = R<u64>(system + 0x130);
        const u64 entry = R<u64>(at + 8ull * static_cast<u32>(i));
        if (entry == 0 || R<u32>(entry + 0x18) == 0) {
            continue;
        }
        const u32 last = R<u32>(system + 0x138) - 1;
        if (static_cast<u32>(i) < last) {
            W<u64>(at + 8ull * static_cast<u32>(i), R<u64>(at + 8ull * last));
        }
        W<u32>(system + 0x138, last);
        CallA(Delete, entry);
    }
}

void JobEnded(u64 task) {
    Data* d = current.load(std::memory_order_acquire);
    Task* t = d != nullptr ? d->Find(task) : nullptr;
    if (t == nullptr) {
        return;
    }
    LookWhetherOver(*d, *t);
    if (t->late.load(std::memory_order_seq_cst) != 0 && Open(task).load(std::memory_order_seq_cst) <= 1) {
        LastRunOver(*d, *t);
    }
    if (t->waits_itself.load(std::memory_order_seq_cst) != 0 && Open(task).load(std::memory_order_seq_cst) <= 1 && t->waits_itself.exchange(0, std::memory_order_seq_cst) != 0) {
        Start(*d, *t);
    }
    if (settling.load(std::memory_order_seq_cst) && Settled()) { // (HandOver looks for itself whether that is all)
        Workers::WakeMain();
    }
}

std::string WhatIsOpen() {
    const Data* d = current.load(std::memory_order_acquire);
    if (d == nullptr) {
        return "no plan yet";
    }
    std::string started = "started, not over:", waits = "waiting:";
    u32 more = 0;
    for (u32 i = 0; i < d->count; ++i) {
        const Task& t = d->tasks[i];
        const u32 phase = t.phase.load(std::memory_order_acquire) & 3;
        const s32 open = std::atomic_ref<s32>(*reinterpret_cast<s32*>(t.node + 0x78)).load(std::memory_order_acquire);
        if (phase == 1) {
            started += fmt::format(" {} ({} jobs open)", d->names[i], open);
        } else if (phase == 0) {
            if (waits.size() < 600) {
                waits += fmt::format(" {} (for {}{})", d->names[i], t.left.load(), t.waits_itself.load() != 0 ? ", its own last run" : "");
            } else {
                ++more;
            }
        }
    }
    return fmt::format("{}; {}{}; still to start {}, to end {}", started, waits, more != 0 ? fmt::format(" and {} more", more) : "", to_start.load(), to_end.load());
}
nlohmann::json OpenTasks() {
    nlohmann::json j = nlohmann::json::array();
    const u64 system = R<u64>(Global(JobPool));
    if (system == 0) {
        return j;
    }
    const u64 list = R<u64>(system + 0x28);
    for (u32 i = 0, n = std::min(R<u32>(system + 0x30), 900u); i < n; ++i) {
        const u64 node = R<u64>(list + 8ull * i);
        if (const s32 open = Open(node).load(std::memory_order_acquire); open != 0) { // (state 2: announced, 3 and 4: started; an announced task has one open itself)
            j.push_back(fmt::format("{} state {} open {}", NameOf(node), State(node).load(std::memory_order_acquire), open));
        }
    }
    return j;
}
u64 PieceNow() {
    return NowNs();
}
void NotePiece(const char* what, u64 object, u32 stage, u32 flags, u64 from) {
    if (const u32 i = pieces_count.fetch_add(1, std::memory_order_relaxed); i < pieces.size()) {
        pieces[i] = {what, object, from, NowNs(), stage, flags};
    }
}
nlohmann::json LastStep() {
    last_step_wanted.store(true, std::memory_order_release);
    const std::scoped_lock lock{report_lock};
    return last_step.is_null() ? nlohmann::json{{"note", "ask again: the next step writes it down"}} : last_step;
}
nlohmann::json Report() {
    nlohmann::json j;
    j["steps"] = c_steps.load(), j["with_our_order"] = c_own_steps.load(), j["plans_made"] = c_made.load(), j["circles"] = c_circles.load();
    j["tasks_ended"] = c_ended.load(), j["waited_for_its_own_last_run"] = c_waited_itself.load(), j["waited_for_the_last_question_to_go_out"] = c_waited_across.load(), j["waited_for_the_last_step"] = c_settled.load(), j["waited_before_the_game_ran_a_step"] = c_handed_late.load();
    j["game_inputs_we_have_not_judged"] = c_unknown_pairs.load();
    const std::scoped_lock lock{report_lock};
    j["plan"] = report_plan, j["step_us"] = step_us, j["longest_chain_us"] = row_us, j["longest_chain"] = report_row;
    return j;
}

} // namespace Core::NewEngine::Plan
