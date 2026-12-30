// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's scheduler: see workers.h. Written from the game's worker loop (0x01e4c420), its enqueue (0x01e4ac30) and its job run (0x01e4baf0).
//
// No wake-up may get lost. The rule is the same everywhere: whoever has news writes it, then a full barrier, then looks who sleeps; whoever goes to sleep says so, then a full barrier, then
// looks for news once more.

#include "native/new_engine/workers.h"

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

#include "common/logging/log.h"
#include "native/native_guest.h"
#include "native/new_engine/engine.h"
#include "native/new_engine/plan.h"

namespace Core::NewEngine::Workers {
namespace {
using namespace Core::NativeGuest;

constexpr u32 MainSeat = 0, MostWorkers = 15, Outside = MostWorkers + 1, Seats = Outside + 1; // the main thread, the game's workers, everybody else (no thread sits there)
constexpr u64 SignalSema = 0x024bf028;

u32 FromEnv(const char* name, u32 otherwise) {
    const char* e = std::getenv(name);
    return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : otherwise;
}
/// How long a thread without work stays awake while a step runs (a wake-up costs 5 to 50 us, most tasks follow each other faster). 0: asleep at once
std::atomic<u32> spin_us{FromEnv("TLG_NE_SPIN_US", 10)};
/// The same for the main thread's seat, which takes no jobs (it looks for "done" alone); ~0: as the workers
std::atomic<u32> main_spin_us{~0u};
/// How often somebody looks at jobs that wait for a word nobody tells of
constexpr u32 LookUs = 50;

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// ---- how sleepers are called, and what it takes them (see SetWake in workers.h) ----
constexpr u32 WakeForAll = 1, WakeOnward = 2, WakeHold = 4;
std::atomic<u32> wake_bits{FromEnv("TLG_NE_WAKE", 0)}, hold_workers{2}, hold_us{200}, holding{0};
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
std::atomic<u64> at_put{0}, at_put_looking{0}, at_put_asleep{0}, at_put_nobody_looking{0}, spun_ns{0}, held_ns{0};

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
std::atomic<u64> c_posted{0}, c_put{0}, c_outside{0}, c_wakes{0}, c_no_wake{0}, c_parked{0}, c_unparked{0}, c_told{0}, c_untold{0}, c_spilled{0}, c_main_jobs{0}, c_hangs{0};

void Bump(std::atomic<u64>& counter) { // (one writer)
    counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}
/// Does a thread of this seat take this level?
constexpr bool Takes(u32 seat, u32 level) {
    return seat != MainSeat || (level != Beyond && level != Later);
}
/// Is there work (for a thread of this seat)?
bool Anything(u32 seat = Outside) {
    u32 any = spilled.load(std::memory_order_seq_cst);
    for (u32 level = 0; level < Levels; ++level) {
        any |= Takes(seat, level) ? has[level].load(std::memory_order_seq_cst) : 0;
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
/// Whoever opens this job's word tells us: a character's animation job (callback 0x01caa310, the character + 0x40) that waits for its lock + 0x8c (DelayPrepareTick opens it:
/// JobLocksOpened), and the job that reads the card's answer (0x01729b90, the query label: NotifyQueryLabel)
bool IsTold(u64 job) {
    const u64 callback = R<u64>(job + 8);
    return (callback == Global(0x01caa310) && R<u64>(job + 0x18) == R<u64>(job + 0x40) + 0x8c) || callback == Global(0x01729b90);
}
/// (under the lock)
void CountAside() {
    aside_count.store(static_cast<u32>(aside.size()), std::memory_order_seq_cst);
    aside_untold.store(static_cast<u32>(std::count_if(aside.begin(), aside.end(), [](u64 job) { return !IsTold(job); })), std::memory_order_seq_cst);
}

bool MayRun(u64 job) {
    const u64 word = R<u64>(job + 0x18);
    return word == 0 || (std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).load(std::memory_order_acquire) & R<u32>(job + 0x20)) == 0;
}
void Queued(u64 entry, u32 level, bool news = true) {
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
    if (news) {
        News();
    }
}
u32 LevelOfJob(u64 job) {
    if (const u64 task = R<u64>(job); task != 0) {
        return Plan::LevelOf(task);
    }
    if (t_seat == static_cast<s32>(MainSeat)) {
        return Chain; // (made between two steps by the main thread, which waits for it)
    }
    return (R<u32>(job + 0x24) & 0x20) != 0 ? Later : Soon;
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
        const u64 job = aside[i], word = R<u64>(job + 0x18), base = NativeDraw::ImageBase();
        text += fmt::format(" [callback {:x}, word {:#x} = {:#x}]", R<u64>(job + 8) - base + 0x1000000, word, word != 0 ? R<u32>(word) : 0);
    }
    return text;
}

// ---- one thread at work ----
u64 Find(u32 me) {
    for (u32 level = 0; level < Levels; ++level) {
        const u32 mask = has[level].load(std::memory_order_acquire);
        if (mask == 0 || !Takes(me, level)) {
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
/// The game's two special duties of a worker: number 7 meets the holder of the app's recursive lock (app + 0x100: mutex + 0x170, owner + 0x178, depth + 0x180), number 1 tells the
/// render device that a worker is free (App + 0x48, virtual + 0x48; under its default skip hook that call does nothing)
void Duty(s32 kind) {
    if (kind != 7 && kind != 1) {
        return;
    }
    const u64 app = R<u64>(Global(App));
    if (app == 0 || R<u64>(app + (kind == 7 ? 0x100 : 0x48)) == 0) {
        return; // (not made yet)
    }
    if (kind == 7) {
        const u64 lock = R<u64>(app + 0x100);
        const u64 self = CallA(PthreadSelf);
        if (R<u64>(lock + 0x178) != self) {
            CallA(MutexLock, lock + 0x170);
            W<u64>(lock + 0x178, self);
        }
        W<s32>(lock + 0x180, R<s32>(lock + 0x180) + 1);
        W<u32>(lock + 0x188, 1);
        const u64 again = R<u64>(R<u64>(Global(App)) + 0x100);
        W<u32>(again + 0x188, 0);
        W<s32>(again + 0x180, R<s32>(again + 0x180) - 1);
        if (R<s32>(again + 0x180) == 0) {
            W<u64>(again + 0x178, 0);
            CallA(MutexUnlock, again + 0x170);
        }
    } else {
        const u64 device = R<u64>(app + 0x48);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(device, 0x48))(device); // (as the loop in native_frame.cpp; its hook WaitRenderChain returns at once)
    }
}
/// One entry run on this thread. Returns the job of the game it set free and this thread goes on with itself (0: none)
u64 RunEntry(u64 entry, u64 system, u64 tcb, u32 me) {
    if ((entry & 1) != 0) {
        Work* const work = reinterpret_cast<Work*>(entry & ~u64{1});
        if (work->handed_ns != 0) {
            piece_after.Add(NowNs() - work->handed_ns);
        }
        const u64 before = R<u64>(tcb - 0x18);
        W<u64>(tcb - 0x18, work->task);
        work->run(work);
        W<u64>(tcb - 0x18, before);
        Bump(seats[me].pieces);
        return 0;
    }
    const u64 task = R<u64>(entry); // (read now: the job record goes back to the pool)
    t_right = true;               // (what its signal group sets free may stay here: JobRun in native_frame.cpp asks TakeKeepRight)
    CallA(JobRun, system, entry); // the game's address: our run and the tools' hooks on it
    t_right = false;
    if (task != 0) {
        t_keeps = true;
        Plan::JobEnded(task);
        t_keeps = false;
        if (!InStep() && std::atomic_ref<s32>(*reinterpret_cast<s32*>(task + 0x78)).load(std::memory_order_acquire) <= 1) {
            CallA(SignalSema, R<u64>(system + 0x1b0), u64{1}); // (the game's own graph run waits on it)
        }
    }
    Bump(seats[me].jobs);
    return std::exchange(t_mine, u64{0});
}
/// This thread was looking and has taken an entry (or somebody else was faster): with more left and nobody else looking, one more is called
void Taken(bool got) {
    if (t_looking) {
        t_looking = false;
        if (looking.fetch_sub(1, std::memory_order_seq_cst) == 1 && Anything()) {
            Wake(1);
        }
    } else if (got && (wake_bits.load(std::memory_order_relaxed) & WakeOnward) != 0 && looking.load(std::memory_order_seq_cst) == 0 &&
               idle.load(std::memory_order_relaxed) != 0 && Anything()) {
        Wake(1);
    }
}
/// Nothing to do: awake for a moment while a step runs, then asleep until there is news. `done` (main thread): news too. `works` false: this thread takes no jobs, only `done` counts
void Rest(u32 me, u64 system, bool (*done)(), bool works = true) {
    Seat& s = seats[me];
    const u32 of_main = me == MainSeat ? main_spin_us.load(std::memory_order_relaxed) : ~0u;
    u32 most = of_main != ~0u ? of_main : spin_us.load(std::memory_order_relaxed);
    bool held = false; // this one stays awake longer: one of the few that are there for the next small piece
    if (works && me != MainSeat && (wake_bits.load(std::memory_order_relaxed) & WakeHold) != 0 && InStep()) {
        if (holding.fetch_add(1, std::memory_order_seq_cst) < hold_workers.load(std::memory_order_relaxed)) {
            held = true, most = std::max(most, hold_us.load(std::memory_order_relaxed));
        } else {
            holding.fetch_sub(1, std::memory_order_seq_cst);
        }
    }
    if (most != 0 && InStep()) {
        if (works) {
            t_looking = true;
            looking.fetch_add(1, std::memory_order_seq_cst);
        }
        const u64 from = NowNs(), end = from + u64{most} * 1000;
        const auto spun = [&] {
            const u64 ns = NowNs() - from;
            spun_ns.fetch_add(ns, std::memory_order_relaxed);
            if (held) {
                held_ns.fetch_add(ns, std::memory_order_relaxed);
                holding.fetch_sub(1, std::memory_order_seq_cst);
                held = false;
            }
        };
        do {
            for (u32 i = 0; i < 24; ++i) {
                _mm_pause();
            }
            if ((works && Anything(me)) || (done != nullptr && done())) {
                spun();
                Bump(s.spins_won);
                return; // (still counted as looking until it has taken something: Taken)
            }
        } while (NowNs() < end && (!held || InStep()));
        spun();
        if (works) {
            t_looking = false;
            looking.fetch_sub(1, std::memory_order_seq_cst);
        }
        Bump(s.spins_lost);
    }
    if (held) { // (the step ended meanwhile)
        holding.fetch_sub(1, std::memory_order_seq_cst);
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
    const bool news = (works && Anything(me)) || (done != nullptr && done()) || R<u32>(system + 0x118) != 0 || (works && !looks && aside_untold.load(std::memory_order_seq_cst) != 0 && !lookout.load(std::memory_order_seq_cst));
    if (!news) {
        const bool worker = me != MainSeat;
        if (worker) { // the game counts the workers that are awake (+ 0x110); outside a step of ours its main thread waits for one that goes to sleep
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(system + 0x110)).fetch_sub(1);
            if (!InStep()) {
                CallA(SignalSema, R<u64>(system + 0x1b0), u64{1});
            }
        }
        Asleep(s, looks ? LookUs : aside_count.load(std::memory_order_relaxed) != 0 ? 2000 : 100000); // (2 ms: a net under those who should have told)
        if (s.word.load(std::memory_order_acquire) != 0) {
            woke_after.Add(NowNs() - s.roused_ns.load(std::memory_order_relaxed));
        }
        if (worker) {
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(system + 0x110)).fetch_add(1);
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
    for (const u64 ring : {system + 0x160, system + 0x148, system + 0x178, system + 0x190}) {
        const auto read = std::atomic_ref<u32>(*reinterpret_cast<u32*>(ring + 0xc)), write = std::atomic_ref<u32>(*reinterpret_cast<u32*>(ring + 0x10));
        while (read.load(std::memory_order_acquire) != write.load(std::memory_order_acquire)) {
            SpinLock(ring + 0x14);
            u64 job = 0;
            if (const u32 r = read.load(std::memory_order_relaxed); r != write.load(std::memory_order_relaxed)) {
                job = R<u64>(R<u64>(ring) + 8ull * ((R<u32>(ring + 8) - 1) & r));
                read.store(r + 1, std::memory_order_release);
            }
            SpinUnlock(ring + 0x14);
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
    return R<u64>(GuestTcb() - 0x18);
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
    if (t_keeps && Takes(static_cast<u32>(t_seat), level)) { // (only a run begun by RunEntry keeps: this thread has a seat)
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
void PutPiece(Work* work, bool news) {
    c_put.fetch_add(1, std::memory_order_relaxed);
    const u32 look = static_cast<u32>(std::max(looking.load(std::memory_order_relaxed), 0));
    at_put.fetch_add(1, std::memory_order_relaxed);
    at_put_looking.fetch_add(look, std::memory_order_relaxed);
    at_put_nobody_looking.fetch_add(look == 0 ? 1 : 0, std::memory_order_relaxed);
    at_put_asleep.fetch_add(std::popcount(idle.load(std::memory_order_relaxed) & ~(1u << MainSeat)), std::memory_order_relaxed);
    work->handed_ns = NowNs();
    Queued(reinterpret_cast<u64>(work) | 1, work->task != 0 ? Plan::LevelOf(work->task) : std::min(work->level, Levels - 1), news);
}
} // namespace

void Put(Work* work) {
    PutPiece(work, true);
}
void PutMany(Work* const* works, u32 n) {
    const bool together = (wake_bits.load(std::memory_order_relaxed) & WakeForAll) != 0;
    for (u32 k = 0; k < n; ++k) {
        PutPiece(works[k], !together);
    }
    if (together) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const u32 look = static_cast<u32>(std::max(looking.load(std::memory_order_seq_cst), 0));
        if (n > look) {
            Wake(n - look);
        }
    }
}
void EachBegan(u64 handed_ns) {
    first_helper_after.Add(NowNs() - handed_ns);
}
u64 Clock() {
    return NowNs();
}
void SetWake(u32 bits) {
    wake_bits.store(bits);
}
void SetHold(u32 workers) {
    hold_workers.store(std::min(workers, MostWorkers));
}
void SetHoldUs(u32 us) {
    hold_us.store(std::min(us, 5000u));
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
        Taken(entry != 0);
        if (entry == 0) {
            if (R<u32>(system + 0x118) != 0) {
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
        W<u64>(tcb - 0x40, 0); // (no allocator chosen by the job before)
        next = RunEntry(entry, system, tcb, me);
    }
    Taken(false);
    t_seat = -1;
    seated.fetch_and(~(1u << me));
    for (u32 level = 0; level < Levels; ++level) { // (nothing left behind in this seat)
        while (const u64 entry = seats[me].queues[level].Take(me, level)) {
            Queued(entry, level);
        }
    }
}

void HelpUntil(u64 system, bool (*done)()) {
    const u64 tcb = GuestTcb();
    t_seat = static_cast<s32>(MainSeat);
    // The main thread as a worker: no task of its own, no allocator chosen, and the last reference of an object does not destroy it here in the middle of a step (TCB - 0x48 bit 0)
    const u64 task = R<u64>(tcb - 0x18), allocator = R<u64>(tcb - 0x40);
    const u8 rights = R<u8>(tcb - 0x48);
    W<u8>(tcb - 0x48, rights & ~u8{1});
    const bool works = Has(Part::MainWorks);
    u64 next = 0, quiet_since = NowNs();
    while (next != 0 || !done()) {
        u64 entry = std::exchange(next, u64{0});
        entry = entry != 0 || !works ? entry : Find(MainSeat);
        Taken(entry != 0);
        if (entry == 0) {
            Rest(MainSeat, system, done, works);
            if (NowNs() - quiet_since > 3'000'000'000ull) { // (a step takes some 10 ms: this one hangs)
                quiet_since = NowNs();
                if (c_hangs.fetch_add(1, std::memory_order_relaxed) < 10) {
                    LOG_ERROR(Core, "NEW ENGINE: the main thread has waited 3 s for the step. {}; jobs aside: {}", Plan::WhatIsOpen(), WhatIsAside());
                }
            }
            continue;
        }
        quiet_since = NowNs();
        if ((entry & 1) == 0 && !MayRun(entry)) {
            PutAside(entry);
            continue;
        }
        W<u64>(tcb - 0x18, 0), W<u64>(tcb - 0x40, 0);
        next = RunEntry(entry, system, tcb, MainSeat);
        c_main_jobs.fetch_add(1, std::memory_order_relaxed);
    }
    Taken(false);
    W<u64>(tcb - 0x18, task), W<u64>(tcb - 0x40, allocator);
    W<u8>(tcb - 0x48, rights);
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
    j["spilled"] = c_spilled.load(), j["main_thread_jobs"] = c_main_jobs.load(), j["steps_that_hung"] = c_hangs.load();
    j["each"] = {{"asked", each_asked.load()}, {"alone", each_alone.load()}, {"pieces", each_pieces.load()}, {"by_helpers", each_by_helpers.load()}, {"came_late", each_late.load()}};
    j["wake"] = {{"bits", wake_bits.load()}, {"hold", hold_workers.load()}, {"hold_us", hold_us.load()}};
    j["us_under"] = Times::Under;
    j["woke_after"] = woke_after.Report(), j["piece_began_after"] = piece_after.Report(), j["first_helper_after"] = first_helper_after.Report();
    j["at_put"] = {{"pieces", at_put.load()}, {"lookers", at_put_looking.load()}, {"asleep", at_put_asleep.load()}, {"nobody_looking", at_put_nobody_looking.load()}};
    j["spun_ms"] = spun_ns.load() / 1000000, j["held_ms"] = held_ns.load() / 1000000;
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
