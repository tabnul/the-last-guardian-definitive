// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_dispatch_thread.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <emmintrin.h>
#include <nlohmann/json.hpp>

#include "arico/device/drawing_thread.h"
#include "arico/device/guarded_job.h"
#include "arico/device/particle_constants.h"
#include "arico/diag/native_framewalk.h"
#include "arico/diag/native_test_delay.h"
#include "arico/diag/switch_reader.h"
#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/native_vkb_compute.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/scene_rules.h"
#include "arico/vk/vk_places.h"
#include "arico/vk/vk_programs.h"
#include "base/threads.h"

namespace Core::Device::DispatchThread {

namespace {

namespace Stream = Core::Vkb::Stream;

constexpr u32 RunLength = 32, MostRuns = 16;
constexpr u32 CensusLabel = 12; ///< how the stream's counters name a wait for this thread

/// One dispatch as the game's call left it, with what its state points at
struct Taken {
    QueueId queue{};
    ProgramId program{};
    DispatchArguments arguments{};
    Dispatches::Turn turn{};
    ShaderId shader{};
    std::vector<BufferBinding> constants;
    std::vector<ViewBinding> views, write_views;
    std::vector<SamplerBinding> samplers;
    std::vector<u32> user_words;
    std::vector<u8> bytes; ///< constants that are not in this frame's ring: the game may write the next values there after the call
    ParticleConstants::Given noted{};
};
struct Run {
    std::array<Taken, RunLength> jobs;
    u32 count{};
    Stream::Splice* place{};
};

struct Shared {
    std::mutex mutex;
    std::vector<std::unique_ptr<Run>> all;
    std::vector<Run*> free;
    std::deque<Run*> sent;
    std::atomic<u32> news{0}, asleep{0};
    bool started{};
};
Shared& State() {
    static Shared* const state = new Shared; // (the thread outlives the end of the program's other objects)
    return *state;
}
std::atomic<u64> runs{0}, taken{0}, wakes{0}, faults{0}, changes{0};
enum Kept : u32 { ForTheGame, StaysByKind, ForTools, ByConstants, NoRunFree, KeptCount };
std::array<std::atomic<u64>, KeptCount> kept{};

thread_local Run* open_run = nullptr; ///< the drawing thread's

/// 3 (default from 12 processor threads on): by itself, 1: always, 0: never
constexpr u32 ByItself = 3;
u32 Wanted() {
    static const u32 asked = [] {
        const char* e = Diag::Raw("TLG_VKB_COMPUTE_THREAD");
        return e != nullptr && (e[0] == '0' || e[0] == '1' || e[0] == '3') ? static_cast<u32>(e[0] - '0') : std::thread::hardware_concurrency() >= 12 ? ByItself : 0u;
    }();
    const int live = TestDelay::ComputeThread();
    return live >= 0 ? static_cast<u32>(live) : asked;
}
/// On above 88 % of the drawing thread's time, off again below 82 %, two looks in a row (one alone may be the end of a loading screen)
bool On() {
    const u32 wanted = Wanted();
    if (wanted != ByItself) {
        return wanted != 0;
    }
    constexpr u32 OnAbove = 88, OffBelow = 82;
    thread_local bool on = false;
    thread_local u32 looks = 0, in_a_row = 0;
    if (const DrawingLoad load = LoadOfDrawingThread(); load.looks != looks) {
        looks = load.looks;
        const bool want = load.percent > (on ? OffBelow : OnAbove);
        in_a_row = want != on ? in_a_row + 1 : 0;
        if (in_a_row == 2) {
            on = want, in_a_row = 0;
            changes.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return on;
}

bool Keep(Kept why) {
    kept[why].fetch_add(1, std::memory_order_relaxed);
    return false;
}

/// What stays on the drawing thread: the work the game waits for, the combine (it takes along the frame's own state), programs that write images, and what writes into the game's memory.
bool MayGo(const Dispatches::Program& program, const StageBindings& stage) {
    if (program.arrays || Vkb::Compute::IsQuestion(program.hash) || program.hash == Vk::CombineCs ||
        std::ranges::any_of(program.images, &ImagePlace::written)) {
        return Keep(StaysByKind);
    }
    if (!Dispatches::StaysOnCard(program, stage)) {
        return Keep(ForTheGame);
    }
    // tools that want the work in the order of the calls; without the recording thread nobody fills a place in the stream
    return (!FrameWalk::DebuggerMode() && !Vkb::Compute::FrameDumpArmed() && Stream::RecorderOn()) || Keep(ForTools);
}

Run* FreeRun() {
    Shared& shared = State();
    const std::scoped_lock lock{shared.mutex};
    if (!shared.free.empty()) {
        Run* const run = shared.free.back();
        shared.free.pop_back();
        return run;
    }
    if (shared.all.size() == MostRuns) {
        return nullptr;
    }
    return shared.all.emplace_back(std::make_unique<Run>()).get();
}
void GiveBack(Run* run) {
    run->count = 0, run->place = nullptr;
    const std::scoped_lock lock{State().mutex};
    State().free.push_back(run);
}

template <class T>
void Copy(std::vector<T>& to, std::span<const T> from) {
    to.assign(from.begin(), from.end());
}
/// False: a block is too large to take along
bool CopyConstants(Taken& job) {
    u64 bytes = 0;
    Storage::Memory in_ring;
    const auto outside = [&](const BufferBinding& bound) {
        return bound.memory.address != 0 && bound.memory.bytes != 0 && !CardMemory::InRing(bound.memory.address, bound.memory.bytes, in_ring);
    };
    for (const BufferBinding& bound : job.constants) {
        if (outside(bound)) {
            if (bound.memory.bytes > CardMemory::MostCopiedConstants) {
                return false;
            }
            bytes += (bound.memory.bytes + 15) & ~u64{15};
        }
    }
    job.bytes.resize(bytes);
    u64 at = 0;
    for (BufferBinding& bound : job.constants) {
        if (outside(bound)) {
            std::memcpy(job.bytes.data() + at, reinterpret_cast<const void*>(bound.memory.address), bound.memory.bytes);
            bound.memory.address = reinterpret_cast<u64>(job.bytes.data() + at);
            at += (bound.memory.bytes + 15) & ~u64{15};
        }
    }
    return true;
}

void Make(const Taken& job) {
    const Vkb::QueueScope scope{job.queue.value};
    const Dispatches::Program* const program = Programs::Dispatch(job.program, &Vkb::Compute::ProgramOf);
    if (program == nullptr) {
        return;
    }
    DispatchState state{.program = job.program};
    state.compute = {.shader = job.shader, .constants = job.constants, .views = job.views, .samplers = job.samplers, .write_views = job.write_views, .user_words = job.user_words};
    ParticleConstants::Give(&job.noted);
    (void)Dispatches::Run(*program, state, job.arguments, job.turn);
    ParticleConstants::Give(nullptr);
}

Run* Next(u32& seen) {
    Shared& shared = State();
    seen = shared.news.load(std::memory_order_seq_cst);
    const std::scoped_lock lock{shared.mutex};
    if (shared.sent.empty()) {
        return nullptr;
    }
    Run* const run = shared.sent.front();
    shared.sent.pop_front();
    return run;
}
/// A short look, the next run is often near; then asleep
void WaitForNews(u32 seen) {
    Shared& shared = State();
    for (u32 i = 0, most = TestDelay::ComputeSpin(); i < most; ++i) {
        if (shared.news.load(std::memory_order_relaxed) != seen) {
            return;
        }
        _mm_pause();
    }
    shared.asleep.store(1, std::memory_order_seq_cst);
    shared.news.wait(seen, std::memory_order_seq_cst);
    shared.asleep.store(0, std::memory_order_seq_cst);
}
void Main() {
    Base::NameThisThread("vkb:Compute");
    for (;;) {
        u32 seen = 0;
        Run* const run = Next(seen);
        if (run == nullptr) {
            WaitForNews(seen);
            continue;
        }
        Stream::SinkTo(run->place);
        for (u32 i = 0; i < run->count; ++i) {
            if (!RunGuardedJob([](void* job) { Make(*static_cast<const Taken*>(job)); }, &run->jobs[i])) {
                ParticleConstants::Give(nullptr);
                faults.fetch_add(1, std::memory_order_relaxed);
            }
        }
        Stream::SinkTo(nullptr);
        Stream::CloseSplice(run->place);
        GiveBack(run);
    }
}

/// The open run gets its place in the stream, here and now, and goes to the thread. The stream calls this in front of the drawing thread's next job.
void Send() {
    Run* const run = std::exchange(open_run, nullptr);
    Stream::CallBeforeNextJob(nullptr);
    if (run == nullptr) {
        return;
    }
    if (run->count == 0) {
        GiveBack(run);
        return;
    }
    run->place = Stream::OpenSpliceNoHook(std::ranges::any_of(std::span{run->jobs}.first(run->count), [](const Taken& job) { return job.queue.value == 1; })); // (the question's queue)
    run->place->label = CensusLabel;
    runs.fetch_add(1, std::memory_order_relaxed);
    taken.fetch_add(run->count, std::memory_order_relaxed);
    Shared& shared = State();
    {
        const std::scoped_lock lock{shared.mutex};
        shared.sent.push_back(run);
        if (!std::exchange(shared.started, true)) {
            std::thread{Main}.detach();
        }
    }
    shared.news.fetch_add(1, std::memory_order_seq_cst);
    if (shared.asleep.load(std::memory_order_seq_cst) != 0) {
        wakes.fetch_add(1, std::memory_order_relaxed);
        shared.news.notify_one();
    }
}

bool PutAside(QueueId queue, const Dispatches::Program& program, const DispatchState& state, const DispatchArguments& arguments, const Dispatches::Turn& turn) {
    Stream::CloseDrawBatch(Stream::Work::Dispatch); // the draws so far come first
    if (open_run == nullptr) {
        open_run = FreeRun();
        if (open_run == nullptr) {
            return Keep(NoRunFree);
        }
        Stream::CallBeforeNextJob(&Send);
    }
    Taken& job = open_run->jobs[open_run->count];
    job.queue = queue, job.program = state.program, job.arguments = arguments, job.turn = turn, job.shader = state.compute.shader;
    Copy(job.constants, state.compute.constants);
    Copy(job.views, state.compute.views);
    Copy(job.write_views, state.compute.write_views);
    Copy(job.samplers, state.compute.samplers);
    Copy(job.user_words, state.compute.user_words);
    job.noted = Vkb::Compute::NotedFor(program, state.compute);
    if (!CopyConstants(job)) {
        return Keep(ByConstants);
    }
    if (++open_run->count == RunLength) {
        Send();
    }
    return true;
}

} // namespace

bool Take(QueueId queue, const Dispatches::Program& program, const DispatchState& state, const DispatchArguments& arguments, const Dispatches::Turn& turn) {
    if (!OnDrawingThread()) {
        return false;
    }
    if (On() && MayGo(program, state.compute) && PutAside(queue, program, state, arguments, turn)) {
        return true;
    }
    Stream::RunBeforeNextJob(); // recorded by the caller: what was put aside goes first
    return false;
}

nlohmann::json Report() {
    const DrawingLoad load = LoadOfDrawingThread();
    return {{"wanted", Wanted()}, {"drawing_thread_busy", load.percent}, {"changes", changes.load()}, {"runs", runs.load()}, {"dispatches", taken.load()}, {"wakes", wakes.load()},
            {"faults", faults.load()},
            {"kept", {{"writes_for_the_game", kept[ForTheGame].load()}, {"stays_by_kind", kept[StaysByKind].load()}, {"for_tools", kept[ForTools].load()},
                      {"constants", kept[ByConstants].load()}, {"no_run_free", kept[NoRunFree].load()}}}};
}

} // namespace Core::Device::DispatchThread
