// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's scheduler: see workers.h. Written from the game's worker loop (0x01e4c420), its enqueue (0x01e4ac30) and its job run (0x01e4baf0).
//
// No wake-up may get lost. The rule is the same everywhere: whoever has news writes it, then a full barrier, then looks who sleeps; whoever goes to sleep says so, then a full barrier, then
// looks for news once more.

#include "arico/diag/switch_reader.h"
#include "arico/systems/new_engine/workers.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <utility>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#elif defined(_WIN32)
// (not <windows.h>: its macro Yield would take our function's name)
extern "C" __declspec(dllimport) int __stdcall WaitOnAddress(volatile void* address, void* compare, std::size_t size, unsigned long milliseconds);
extern "C" __declspec(dllimport) void __stdcall WakeByAddressSingle(void* address);
#endif

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/binding/animation.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_functions.h"
#include "arico/binding/job.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/sound_manager.h"
#include "arico/binding/task_graph.h"
#include "arico/binding/thread_words.h"
#include "arico/binding/world.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/plan.h"

namespace Core::NewEngine::Workers {
namespace {
using namespace Core::NativeGuest;
using namespace Core::Binding;

constexpr u32 MainSeat = 0, MostWorkers = 15, Outside = MostWorkers + 1, Seats = Outside + 1; // the main thread, the game's workers, everybody else (no thread sits there)

u32 FromEnv(Diag::Name name, u32 otherwise) {
    const char* e = Diag::Raw(name);
    return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : otherwise;
}
/// How long a thread without work stays awake while a step runs (a wake-up costs more than the gap between most tasks). 0: asleep at once
std::atomic<u32> spin_us{FromEnv("TLG_NE_SPIN_US", 10)};
/// The same for the main thread's seat, which takes no jobs (it looks for "done" alone); ~0: as the workers
std::atomic<u32> main_spin_us{~0u};
/// How often somebody looks at jobs that wait for a word nobody tells of
constexpr u32 LookUs = 50;

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// Times in us: under 2, 5, 10, 20, 40, 80, 160, 320, and longer
struct Times {
    static constexpr std::array<u32, 8> Under{2, 5, 10, 20, 40, 80, 160, 320};
    std::array<std::atomic<u64>, 9> counts{};
    void Add(u64 ns) {
        u32 i = 0;
        while (i < Under.size() && ns >= u64{Under[i]} * 1000) {
            ++i;
        }
        counts[i].fetch_add(1, std::memory_order_relaxed);
    }
    nlohmann::json Report() const {
        nlohmann::json j = nlohmann::json::array();
        for (const auto& n : counts) {
            j.push_back(n.load());
        }
        return j;
    }
};
Times woke_after, piece_after, first_helper_after; ///< sleeper chosen -> running; piece put -> begun; shared-out call -> its first helper
std::atomic<u64> at_put{0}, at_put_looking{0}, at_put_asleep{0}, at_put_nobody_looking{0}, spun_ns{0};

// ---- the queues ----
/// Bit s of has[level]: seat s has something of this level. Set and cleared under that queue's lock
std::array<std::atomic<u32>, Levels> has{};
/// First in, first out, a short lock. An entry is a job of the game (its address) or a piece of our own work (its address + 1)
struct alignas(64) Queue {
    static constexpr u32 Size = 2048;
    std::atomic<u32> lock{0};
    u32 read = 0, write = 0; // (under the lock)
    std::array<u64, Size> at{};

    void Lock() {
        for (u32 tries = 0;; ++tries) {
            u32 open = 0;
            if (lock.load(std::memory_order_relaxed) == 0 && lock.compare_exchange_weak(open, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                return;
            }
            if (tries < 200) {
                _mm_pause();
            } else {
                std::this_thread::yield();
            }
        }
    }
    void Unlock() {
        lock.store(0, std::memory_order_release);
    }
    bool Put(u64 entry, u32 seat, u32 level) {
        Lock();
        const bool room = write - read < Size;
        if (room) {
            at[write % Size] = entry;
            if (write++ == read) {
                has[level].fetch_or(1u << seat, std::memory_order_seq_cst);
            }
        }
        Unlock();
        return room;
    }
    u64 Take(u32 seat, u32 level) {
        Lock();
        u64 entry = 0;
        if (read != write) {
            entry = at[read % Size];
            if (++read == write) {
                has[level].fetch_and(~(1u << seat), std::memory_order_seq_cst);
            }
        }
        Unlock();
        return entry;
    }
};

struct alignas(64) Seat {
    std::array<Queue, Levels> queues{};
    alignas(64) std::atomic<u32> word{0}; ///< 1: somebody woke this one
    std::atomic<u64> roused_ns{0};        ///< when
    std::atomic<u64> since{0};            ///< asleep since
#if !defined(__linux__) && !defined(_WIN32)
    std::mutex mutex;
    std::condition_variable changed;
#endif
    // counted by the seat's own thread
    alignas(64) std::atomic<u64> jobs{0}, pieces{0}, stolen{0}, kept{0}, sleeps{0}, looks{0}, spins_won{0}, spins_lost{0};
};
std::array<Seat, Seats> seats;
std::atomic<u32> seated{0};          ///< bits: seats a worker sits in
alignas(64) std::atomic<u32> idle{0}; ///< bits: seats asleep
alignas(64) std::atomic<s32> looking{0}; ///< threads awake without work: they find a new job by themselves
std::mutex spill_lock;
std::deque<std::pair<u64, u32>> spill; ///< what fits in no queue (never expected)
std::atomic<u32> spilled{0};

thread_local s32 t_seat = -1;
thread_local bool t_looking = false; ///< counted in `looking`
// What the end of a job sets free: the most urgent one stays with this thread, no queue, nobody woken; the others are posted
thread_local bool t_right = false;   ///< the job run that begins now is the one of RunEntry (a job run inside a job keeps nothing: its thread may be waiting for what it keeps)
thread_local bool t_keeps = false;   ///< now
thread_local u64 t_mine = 0;         ///< the one kept
std::atomic<u64> c_posted{0}, c_put{0}, c_outside{0}, c_wakes{0}, c_no_wake{0}, c_parked{0}, c_unparked{0}, c_told{0}, c_untold{0}, c_spilled{0}, c_hangs{0};

void Bump(std::atomic<u64>& counter) { // (one writer)
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
/// Is there work?
bool Anything() {
    u32 any = spilled.load(std::memory_order_seq_cst);
    for (u32 level = 0; level < Levels; ++level) {
        any |= has[level].load(std::memory_order_seq_cst);
    }
    return any != 0;
}

// ---- asleep and awake ----
void Asleep(Seat& s, u32 most_us) {
#ifdef __linux__
    const timespec limit{static_cast<time_t>(most_us / 1000000), static_cast<long>(most_us % 1000000) * 1000};
    syscall(SYS_futex, reinterpret_cast<u32*>(&s.word), FUTEX_WAIT_PRIVATE, 0, &limit, nullptr, 0);
#elif defined(_WIN32)
    if (most_us < 1000) { // Windows waits in whole ms (a sleep of 50 us lasts 1 ms or more): the one thread that looks at untold jobs stays awake for so short a time
        const u64 end = NowNs() + u64{most_us} * 1000;
        while (s.word.load(std::memory_order_acquire) == 0 && NowNs() < end) {
            for (u32 i = 0; i < 24; ++i) {
                _mm_pause();
            }
        }
        return;
    }
    u32 asleep = 0;
    WaitOnAddress(&s.word, &asleep, sizeof asleep, most_us / 1000);
#else
    std::unique_lock lock{s.mutex};
    s.changed.wait_for(lock, std::chrono::microseconds(most_us), [&] { return s.word.load(std::memory_order_acquire) != 0; });
#endif
}
void Rouse(Seat& s) {
    s.roused_ns.store(NowNs(), std::memory_order_relaxed);
    s.word.store(1, std::memory_order_release);
#ifdef __linux__
    syscall(SYS_futex, reinterpret_cast<u32*>(&s.word), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
#elif defined(_WIN32)
    WakeByAddressSingle(&s.word);
#else
    { const std::scoped_lock lock{s.mutex}; }
    s.changed.notify_one();
#endif
    c_wakes.fetch_add(1, std::memory_order_relaxed);
}
/// Up to `n` sleepers woken: the last one to fall asleep first (its caches are warm), the main thread only when nobody else sleeps
void Wake(u32 n) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    while (n != 0) {
        const u32 asleep = idle.load(std::memory_order_seq_cst);
        if (asleep == 0) {
            return;
        }
        u32 best = MainSeat;
        u64 latest = 0;
        for (u32 m = asleep & ~(1u << MainSeat); m != 0; m &= m - 1) {
            const u32 s = static_cast<u32>(std::countr_zero(m));
            if (const u64 t = seats[s].since.load(std::memory_order_relaxed); t >= latest) {
                best = s, latest = t;
            }
        }
        const u32 bit = 1u << best;
        if ((idle.fetch_and(~bit, std::memory_order_seq_cst) & bit) == 0) {
            continue; // (it woke by itself, or somebody else took it)
        }
        Rouse(seats[best]);
        --n;
    }
}
/// There is one more thing to do: a thread that is awake and looking finds it, else a sleeper is woken
void News() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (looking.load(std::memory_order_seq_cst) > 0) {
        c_no_wake.fetch_add(1, std::memory_order_relaxed);
        return; // (the looker that takes it calls the next one if there is more: Found)
    }
    Wake(1);
}

// ---- jobs that may not run yet ----
std::mutex aside_lock;
std::vector<u64> aside;
std::atomic<u32> aside_count{0}, aside_untold{0}; ///< all of them; those with a word nobody tells of
std::atomic<bool> lookout{false};                 ///< somebody sleeps with a short limit and looks at them
/// Whoever opens this job's word tells us: a character's animation job (CharacterJob, the character first in its payload) that waits for the character's stopped_lock (DelayPrepareTick opens it:
/// JobLocksOpened), and the job that reads the card's answer (CollectJob, the query label: NotifyQueryLabel)
bool IsTold(u64 job) {
    const u64 callback = R<u64>(job + offsetof(JobRecord, callback));
    return (callback == Global(At::CharacterJob) && R<u64>(job + offsetof(JobRecord, sync_word)) == R<u64>(job + offsetof(JobRecord, payload)) + offsetof(CharacterAnimation, stopped_lock)) || callback == Global(At::CollectJob);
}
/// (under the lock)
void CountAside() {
    aside_count.store(static_cast<u32>(aside.size()), std::memory_order_seq_cst);
    aside_untold.store(static_cast<u32>(std::count_if(aside.begin(), aside.end(), [](u64 job) { return !IsTold(job); })), std::memory_order_seq_cst);
}

bool MayRun(u64 job) {
    const u64 word = R<u64>(job + offsetof(JobRecord, sync_word));
    return word == 0 || (std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).load(std::memory_order_acquire) & R<u32>(job + offsetof(JobRecord, sync_mask))) == 0;
}
void Queued(u64 entry, u32 level) {
    const u32 seat = t_seat >= 0 ? static_cast<u32>(t_seat) : Outside;
    if (seat == Outside) {
        c_outside.fetch_add(1, std::memory_order_relaxed);
    }
    if (!seats[seat].queues[level].Put(entry, seat, level) && !seats[Outside].queues[level].Put(entry, Outside, level)) {
        const std::scoped_lock lock{spill_lock};
        spill.emplace_back(entry, level);
        spilled.store(static_cast<u32>(spill.size()), std::memory_order_seq_cst);
        c_spilled.fetch_add(1, std::memory_order_relaxed);
    }
    News();
}
u32 LevelOfJob(u64 job) {
    if (const u64 task = R<u64>(job + offsetof(JobRecord, owner_task)); task != 0) {
        return Plan::LevelOf(task);
    }
    if (t_seat == static_cast<s32>(MainSeat)) {
        return Chain; // (made between two steps by the main thread, which waits for it)
    }
    return (R<u32>(job + offsetof(JobRecord, kind)) & 0x20) != 0 ? Later : Soon;
}
/// Those whose word is open now go into the queues. How many
u32 LookAside() {
    if (aside_count.load(std::memory_order_seq_cst) == 0) {
        return 0;
    }
    std::vector<u64> open;
    {
        const std::scoped_lock lock{aside_lock};
        for (std::size_t i = 0; i < aside.size();) {
            if (MayRun(aside[i])) {
                open.push_back(aside[i]);
                aside[i] = aside.back(), aside.pop_back();
            } else {
                ++i;
            }
        }
        CountAside();
    }
    for (const u64 job : open) {
        Queued(job, LevelOfJob(job));
    }
    c_unparked.fetch_add(open.size(), std::memory_order_relaxed);
    return static_cast<u32>(open.size());
}
void PutAside(u64 job) {
    {
        const std::scoped_lock lock{aside_lock};
        aside.push_back(job);
        CountAside();
    }
    c_parked.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (MayRun(job)) {
        LookAside(); // (it opened meanwhile)
    } else if (aside_untold.load(std::memory_order_seq_cst) != 0 && !lookout.load(std::memory_order_seq_cst)) {
        Wake(1); // (somebody has to look now and then)
    }
}

std::string WhatIsAside() {
    const std::scoped_lock lock{aside_lock};
    std::string text = fmt::format("{}", aside.size());
    for (std::size_t i = 0; i < aside.size() && i < 12; ++i) {
        const u64 job = aside[i], word = R<u64>(job + offsetof(JobRecord, sync_word)), base = NativeDraw::ImageBase();
        text += fmt::format(" [callback {:x}, word {:#x} = {:#x}]", R<u64>(job + offsetof(JobRecord, callback)) - base + At::ImageStart, word, word != 0 ? R<u32>(word) : 0);
    }
    return text;
}

// ---- one thread at work ----
u64 Find(u32 me) {
    for (u32 level = 0; level < Levels; ++level) {
        const u32 mask = has[level].load(std::memory_order_acquire);
        if (mask == 0) {
            continue;
        }
        if ((mask >> me & 1) != 0) {
            if (const u64 entry = seats[me].queues[level].Take(me, level); entry != 0) {
                return entry;
            }
        }
        for (u32 k = 1; k < Seats; ++k) {
            const u32 s = (me + k) % Seats;
            if ((mask >> s & 1) != 0) {
                if (const u64 entry = seats[s].queues[level].Take(s, level); entry != 0) {
                    Bump(seats[me].stolen);
                    return entry;
                }
            }
        }
    }
    if (spilled.load(std::memory_order_acquire) != 0) {
        const std::scoped_lock lock{spill_lock};
        if (!spill.empty()) {
            const u64 entry = spill.front().first;
            spill.pop_front();
            spilled.store(static_cast<u32>(spill.size()), std::memory_order_seq_cst);
            return entry;
        }
    }
    return 0;
}
/// The game's two special duties of a worker: number 7 meets the holder of the sound manager's recursive lock, number 1 tells the graphics owner that a worker is free (its step function; under
/// its default skip hook that call does nothing)
void Duty(s32 kind) {
    if (kind != 7 && kind != 1) {
        return;
    }
    const u64 app = R<u64>(Global(Binding::At::App));
    if (app == 0 || R<u64>(app + (kind == 7 ? offsetof(GameApp, sound_manager) : offsetof(GameApp, graphics))) == 0) {
        return; // (not made yet)
    }
    if (kind == 7) {
        const u64 sound = R<u64>(app + offsetof(GameApp, sound_manager));
        const u64 self = CallA(Binding::At::ThreadSelf);
        if (R<u64>(sound + offsetof(SoundManager, lock.holder)) != self) {
            CallA(At::MutexLock, sound + offsetof(SoundManager, lock.mutex));
            W<u64>(sound + offsetof(SoundManager, lock.holder), self);
        }
        W<s32>(sound + offsetof(SoundManager, lock.depth), R<s32>(sound + offsetof(SoundManager, lock.depth)) + 1);
        W<u32>(sound + offsetof(SoundManager, lock_wanted), 1);
        const u64 again = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, sound_manager));
        W<u32>(again + offsetof(SoundManager, lock_wanted), 0);
        W<s32>(again + offsetof(SoundManager, lock.depth), R<s32>(again + offsetof(SoundManager, lock.depth)) - 1);
        if (R<s32>(again + offsetof(SoundManager, lock.depth)) == 0) {
            W<u64>(again + offsetof(SoundManager, lock.holder), 0);
            CallA(At::MutexUnlock, again + offsetof(SoundManager, lock.mutex));
        }
    } else {
        const u64 device = R<u64>(app + offsetof(GameApp, graphics));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(device, offsetof(GraphicsOwnerFunctions, step)))(device); // (as the loop in native_frame.cpp; its hook WaitRenderChain returns at once)
    }
}
/// One entry run on this thread. Returns the job of the game it set free and this thread goes on with itself (0: none)
u64 RunEntry(u64 entry, u64 system, u64 tcb, u32 me) {
    if ((entry & 1) != 0) {
        Work* const work = reinterpret_cast<Work*>(entry & ~u64{1});
        if (work->handed_ns != 0) {
            piece_after.Add(NowNs() - work->handed_ns);
        }
        const u64 before = R<u64>(ThreadJobOwnerPlace(tcb));
        W<u64>(ThreadJobOwnerPlace(tcb), work->task);
        work->run(work);
        W<u64>(ThreadJobOwnerPlace(tcb), before);
        Bump(seats[me].pieces);
        return 0;
    }
    const u64 task = R<u64>(entry + offsetof(JobRecord, owner_task)); // (read now: the job record goes back to the pool)
    t_right = true;               // (what its signal group sets free may stay here: JobRun in native_frame.cpp asks TakeKeepRight)
    CallA(Binding::At::RunJob, system, entry); // the game's address: our run and the tools' hooks on it
    t_right = false;
    if (task != 0) {
        t_keeps = true;
        Plan::JobEnded(task);
        t_keeps = false;
        if (!InStep() && std::atomic_ref<s32>(*reinterpret_cast<s32*>(task + offsetof(TaskNode, pending_jobs))).load(std::memory_order_acquire) <= 1) {
            CallA(At::SignalSema, R<u64>(system + offsetof(JobPoolRecord, idle_semaphore)), u64{1}); // (the game's own graph run waits on it)
        }
    }
    Bump(seats[me].jobs);
    return std::exchange(t_mine, u64{0});
}
/// This thread was looking and has taken an entry (or somebody else was faster): with more left and nobody else looking, one more is called
void Taken() {
    if (t_looking) {
        t_looking = false;
        if (looking.fetch_sub(1, std::memory_order_seq_cst) == 1 && Anything()) {
            Wake(1);
        }
    }
}
/// Nothing to do: awake for a moment while a step runs, then asleep until there is news. `done` (main thread): news too. The main thread takes no jobs: for it only `done` counts
void Rest(u32 me, u64 system, bool (*done)()) {
    Seat& s = seats[me];
    const bool works = me != MainSeat;
    const u32 of_main = me == MainSeat ? main_spin_us.load(std::memory_order_relaxed) : ~0u;
    u32 most = of_main != ~0u ? of_main : spin_us.load(std::memory_order_relaxed);
    if (most != 0 && InStep()) {
        if (works) {
            t_looking = true;
            looking.fetch_add(1, std::memory_order_seq_cst);
        }
        const u64 from = NowNs(), end = from + u64{most} * 1000;
        const auto spun = [&] { spun_ns.fetch_add(NowNs() - from, std::memory_order_relaxed); };
        do {
            for (u32 i = 0; i < 24; ++i) {
                _mm_pause();
            }
            if ((works && Anything()) || (done != nullptr && done())) {
                spun();
                Bump(s.spins_won);
                return; // (still counted as looking until it has taken something: Taken)
            }
        } while (NowNs() < end);
        spun();
        if (works) {
            t_looking = false;
            looking.fetch_sub(1, std::memory_order_seq_cst);
        }
        Bump(s.spins_lost);
    }
    bool looks = false; // this one looks at the jobs that lie aside
    if (works && aside_untold.load(std::memory_order_seq_cst) != 0) {
        bool nobody = false;
        looks = lookout.compare_exchange_strong(nobody, true, std::memory_order_seq_cst);
    }
    const u32 bit = 1u << me;
    s.word.store(0, std::memory_order_relaxed);
    s.since.store(NowNs(), std::memory_order_relaxed);
    idle.fetch_or(bit, std::memory_order_seq_cst);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const bool news = (works && Anything()) || (done != nullptr && done()) || R<u32>(system + offsetof(JobPoolRecord, quit_wanted)) != 0 || (works && !looks && aside_untold.load(std::memory_order_seq_cst) != 0 && !lookout.load(std::memory_order_seq_cst));
    if (!news) {
        const bool worker = me != MainSeat;
        if (worker) { // the game counts the workers that are awake; outside a step of ours its main thread waits for one that goes to sleep
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(system + offsetof(JobPoolRecord, awake_workers))).fetch_sub(1);
            if (!InStep()) {
                CallA(At::SignalSema, R<u64>(system + offsetof(JobPoolRecord, idle_semaphore)), u64{1});
            }
        }
        Asleep(s, looks ? LookUs : aside_count.load(std::memory_order_relaxed) != 0 ? 2000 : 100000); // (2 ms: a net under those who should have told)
        if (s.word.load(std::memory_order_acquire) != 0) {
            woke_after.Add(NowNs() - s.roused_ns.load(std::memory_order_relaxed));
        }
        if (worker) {
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(system + offsetof(JobPoolRecord, awake_workers))).fetch_add(1);
        }
        Bump(looks ? s.looks : s.sleeps);
    }
    if ((idle.fetch_and(~bit, std::memory_order_seq_cst) & bit) == 0) {
        while (s.word.load(std::memory_order_acquire) == 0) { // (somebody chose this one: its word is about to be set)
            _mm_pause();
        }
    }
    c_untold.fetch_add(LookAside(), std::memory_order_relaxed);
    if (looks) {
        lookout.store(false, std::memory_order_seq_cst);
        if (aside_untold.load(std::memory_order_seq_cst) != 0 && Anything()) {
            Wake(1); // (this one goes to work: the look-out is somebody else's now)
        }
    }
}
/// The game's own rings: nothing goes there with our scheduler on. A job found there all the same is not left behind
void EmptyRings(u64 system) {
    for (const u64 ring : {system + offsetof(JobPoolRecord, main_ring), system + offsetof(JobPoolRecord, second_ring), system + offsetof(JobPoolRecord, third_ring), system + offsetof(JobPoolRecord, blocked_ring)}) {
        const auto read = std::atomic_ref<u32>(*reinterpret_cast<u32*>(ring + offsetof(JobRing, read_index))), write = std::atomic_ref<u32>(*reinterpret_cast<u32*>(ring + offsetof(JobRing, write_index)));
        while (read.load(std::memory_order_acquire) != write.load(std::memory_order_acquire)) {
            SpinLock(ring + offsetof(JobRing, lock));
            u64 job = 0;
            if (const u32 r = read.load(std::memory_order_relaxed); r != write.load(std::memory_order_relaxed)) {
                job = R<u64>(R<u64>(ring + offsetof(JobRing, entries)) + 8ull * ((R<u32>(ring + offsetof(JobRing, size)) - 1) & r));
                read.store(r + 1, std::memory_order_release);
            }
            SpinUnlock(ring + offsetof(JobRing, lock));
            if (job != 0) {
                Post(job);
            }
        }
    }
}
} // namespace

void Yield() {
    std::this_thread::yield();
}
u64 CurrentTask() {
    return R<u64>(ThreadJobOwnerPlace());
}
bool Begun() {
    return c_posted.load(std::memory_order_acquire) != 0;
}
bool Open() {
    return seated.load(std::memory_order_relaxed) != 0;
}
void Post(u64 job) {
    c_posted.fetch_add(1, std::memory_order_acq_rel);
    if (!MayRun(job)) {
        PutAside(job);
        return;
    }
    u32 level = LevelOfJob(job);
    if (t_keeps) { // (only a run begun by RunEntry keeps: this thread has a seat)
        if (t_mine == 0) {
            t_mine = job;
            return;
        }
        if (const u32 mine = LevelOfJob(t_mine); level < mine) {
            std::swap(job, t_mine), level = mine;
        }
    }
    Queued(job, level);
}
namespace {
void PutPiece(Work* work) {
    c_put.fetch_add(1, std::memory_order_relaxed);
    const u32 look = static_cast<u32>(std::max(looking.load(std::memory_order_relaxed), 0));
    at_put.fetch_add(1, std::memory_order_relaxed);
    at_put_looking.fetch_add(look, std::memory_order_relaxed);
    at_put_nobody_looking.fetch_add(look == 0 ? 1 : 0, std::memory_order_relaxed);
    at_put_asleep.fetch_add(std::popcount(idle.load(std::memory_order_relaxed) & ~(1u << MainSeat)), std::memory_order_relaxed);
    work->handed_ns = NowNs();
    Queued(reinterpret_cast<u64>(work) | 1, work->task != 0 ? Plan::LevelOf(work->task) : std::min(work->level, Levels - 1));
}
} // namespace

void Put(Work* work) {
    PutPiece(work);
}
void PutMany(Work* const* works, u32 n) {
    for (u32 k = 0; k < n; ++k) {
        PutPiece(works[k]);
    }
}
void EachBegan(u64 handed_ns) {
    first_helper_after.Add(NowNs() - handed_ns);
}
u64 Clock() {
    return NowNs();
}
bool TakeKeepRight() {
    return std::exchange(t_right, false);
}
void Keep(bool on) {
    t_keeps = on;
}
void Told() {
    c_told.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst); // (the words are open before the jobs are looked at)
    LookAside();
}

void Loop(u64 system, u64 tcb, s32 kind) {
    u32 me = 0;
    for (u32 taken = seated.load();;) { // a free seat of a worker
        const u32 free = ~taken & ((1u << (MostWorkers + 1)) - 2);
        if (free == 0) {
            me = MostWorkers; // (more workers than seats: two share one; their queue has a lock)
            break;
        }
        me = static_cast<u32>(std::countr_zero(free));
        if (seated.compare_exchange_weak(taken, taken | 1u << me)) {
            break;
        }
    }
    t_seat = static_cast<s32>(me);
    u64 next = 0;
    for (;;) {
        if (!t_looking && next == 0) { // (it may have to wait for the app's lock: not while others count on this one, nor with a job in hand)
            Duty(kind);
        }
        u64 entry = std::exchange(next, u64{0});
        if (entry != 0) {
            Bump(seats[me].kept);
        } else {
            entry = Find(me);
        }
        Taken();
        if (entry == 0) {
            if (R<u32>(system + offsetof(JobPoolRecord, quit_wanted)) != 0) {
                break;
            }
            EmptyRings(system);
            Rest(me, system, nullptr);
            continue;
        }
        if ((entry & 1) == 0 && !MayRun(entry)) {
            PutAside(entry);
            continue;
        }
        W<u64>(ThreadAllocatorPlace(tcb), 0); // (no allocator chosen by the job before)
        next = RunEntry(entry, system, tcb, me);
    }
    Taken();
    t_seat = -1;
    seated.fetch_and(~(1u << me));
    for (u32 level = 0; level < Levels; ++level) { // (nothing left behind in this seat)
        while (const u64 entry = seats[me].queues[level].Take(me, level)) {
            Queued(entry, level);
        }
    }
}

namespace {
/// For the report of a step that hangs: who holds the two locks that most tasks meet at, the world's and the class table's
std::string TheLocks() {
    const u64 app = R<u64>(Global(At::App)), world = app != 0 ? R<u64>(app + offsetof(GameApp, world)) : 0, classes = R<u64>(Global(At::ObjectManager));
    if (world == 0 || classes == 0) {
        return "no world";
    }
    return fmt::format("world: word {:x}, writer {:x} ({} deep), attachments lock {}; class lock: holder {:x} ({} deep)", R<u32>(world + offsetof(World, readers)), R<u64>(world + offsetof(World, writer_thread)),
                       R<s32>(world + offsetof(World, write_depth)), R<u32>(world + offsetof(World, attachments.lock)), R<u64>(classes + offsetof(ClassRegistry, lock.holder)), R<u32>(classes + offsetof(ClassRegistry, lock.depth)));
}
} // namespace
void HelpUntil(u64 system, bool (*done)()) {
    const u64 tcb = GuestTcb();
    t_seat = static_cast<s32>(MainSeat);
    // While the main thread waits for the step, the last reference of an object does not destroy it here in the middle of it (ThreadWords::destroys bit 0)
    const u64 destroys = ThreadWordsAt(tcb) + offsetof(ThreadWords, destroys);
    const u8 rights = R<u8>(destroys);
    W<u8>(destroys, rights & ~u8{1});
    u64 quiet_since = NowNs();
    while (!done()) {
        Rest(MainSeat, system, done);
        if (NowNs() - quiet_since > 3'000'000'000ull) { // (a step takes some 10 ms: this one hangs)
            quiet_since = NowNs();
            if (c_hangs.fetch_add(1, std::memory_order_relaxed) < 10) {
                LOG_ERROR(Core, "NEW ENGINE: the main thread has waited 3 s for the step. {}; jobs aside: {}; {}", Plan::WhatIsOpen(), WhatIsAside(), TheLocks());
            }
        }
    }
    W<u8>(destroys, rights);
}
void WakeMain() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    constexpr u32 bit = 1u << MainSeat;
    if ((idle.load(std::memory_order_seq_cst) & bit) != 0 && (idle.fetch_and(~bit, std::memory_order_seq_cst) & bit) != 0) {
        Rouse(seats[MainSeat]);
    }
}

nlohmann::json Report() {
    nlohmann::json j;
    j["spin_us"] = spin_us.load();
    j["main_spin_us"] = main_spin_us.load() != ~0u ? main_spin_us.load() : spin_us.load();
    j["posted"] = c_posted.load(); j["own_pieces"] = c_put.load(), j["from_outside"] = c_outside.load();
    j["woken"] = c_wakes.load(), j["found_by_a_looker"] = c_no_wake.load();
    j["aside"] = {{"put", c_parked.load()}, {"back", c_unparked.load()}, {"told", c_told.load()}, {"found_without_being_told", c_untold.load()}, {"now", aside_count.load()}, {"what", WhatIsAside()}};
    j["spilled"] = c_spilled.load(), j["steps_that_hung"] = c_hangs.load();
    j["each"] = {{"asked", each_asked.load()}, {"alone", each_alone.load()}, {"pieces", each_pieces.load()}, {"by_helpers", each_by_helpers.load()}, {"came_late", each_late.load()}};
    j["us_under"] = Times::Under;
    j["woke_after"] = woke_after.Report(), j["piece_began_after"] = piece_after.Report(), j["first_helper_after"] = first_helper_after.Report();
    j["at_put"] = {{"pieces", at_put.load()}, {"lookers", at_put_looking.load()}, {"asleep", at_put_asleep.load()}, {"nobody_looking", at_put_nobody_looking.load()}};
    j["spun_ms"] = spun_ns.load() / 1000000;
    j["asleep_now"] = fmt::format("{:b}", idle.load());
    for (u32 s = 0; s < Outside; ++s) {
        if (s != MainSeat && (seated.load() >> s & 1) == 0) {
            continue;
        }
        const Seat& t = seats[s];
        j["threads"].push_back({{"seat", s}, {"jobs", t.jobs.load()}, {"pieces", t.pieces.load()}, {"stolen", t.stolen.load()}, {"went_on_itself", t.kept.load()}, {"sleeps", t.sleeps.load()},
                                {"short_looks", t.looks.load()}, {"awake_and_found", t.spins_won.load()}, {"awake_for_nothing", t.spins_lost.load()}});
    }
    return j;
}
void SetSpin(u32 us) {
    spin_us.store(std::min(us, 2000u));
}
void SetMainSpin(u32 us) {
    main_spin_us.store(std::min(us, 2000u));
}

} // namespace Core::NewEngine::Workers
