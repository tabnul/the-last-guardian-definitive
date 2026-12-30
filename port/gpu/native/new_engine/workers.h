// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's scheduler (see engine.h): every worker has its own queues, whoever has nothing takes from the others.
//
// The game has one ring for each kind of job, a lock on each, and one semaphore: every job that is handed out wakes somebody, every task that ends wakes the main thread, which looks
// through a list and wakes a worker again. Here
//   - a job goes to the queue of the thread that made it; the thread itself or whoever is free takes it;
//   - a sleeper is woken only when nobody is awake and looking;
//   - the thread that ends a task starts the tasks behind it and goes on with the first of them itself;
//   - a job that may not run yet (its sync word is closed) lies aside until somebody says that a word was opened; one sleeper looks now and then, for words nobody tells of;
//   - the main thread works too while a step runs.

#pragma once

#include <atomic>
#include <type_traits>

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/native_intrin.h"

namespace Core::NewEngine::Workers {

/// What goes first. Chain: on the longest chain of the step; Beyond: runs on after the step, and the next one waits for it; Soon: some time left; Spare: a lot of time left; Later: loading and the
/// like. The main thread leaves Beyond and Later to the others: it would come out of the step late
constexpr u32 Levels = 5, Chain = 0, Beyond = 1, Soon = 2, Spare = 3, Later = 4;

/// A piece of our own work: it goes through the same queues as the game's jobs, but needs none of the game's job records
struct Work {
    void (*run)(Work*) = nullptr;
    u64 task = 0; ///< the task of the game it belongs to: the running thread's current task (TCB - 0x18) meanwhile
    u32 level = Chain;
    u64 handed_ns = 0; ///< when it was put into a queue (for the report)
};

/// A job of the game is ready (0x01e4ac30): into our queues, or aside while its sync word is closed. Any thread
void Post(u64 job);
void Put(Work* work);
/// Several pieces at once: with wake bit 1 the sleepers for all of them are woken now, else one Put after another
void PutMany(Work* const* works, u32 n);
/// The first helper of a shared-out call began (the report: how long after the handing out)
void EachBegan(u64 handed_ns);
[[nodiscard]] u64 Clock(); ///< ns, steady
/// How sleepers are called (live, `/new_engine?wake=bits`, TLG_NE_WAKE; 0: as before). 1: a shared-out call wakes a sleeper for every piece nobody awake is looking
/// for (else one looker takes one piece and calls one more, and the rest of the pieces wait). 2: whoever takes work and leaves some behind calls the next sleeper
/// (else only the last looker does, so a burst of jobs or pieces gets two threads). 4: up to `hold` workers stay awake up to `hold_us` in a step before they sleep
/// (processor time for it: at most hold workers, only while a step runs)
void SetWake(u32 bits);
void SetHold(u32 workers);
void SetHoldUs(u32 us);
/// Sync words were opened: the jobs that lie aside are looked at
void Told();
/// For our job run (0x01e4baf0): true once, for the run that a queue's entry begins. Only that one may Keep(true) while it releases the job's signal group: the most urgent job set free then
/// stays with this thread
[[nodiscard]] bool TakeKeepRight();
void Keep(bool on);
/// A worker thread of the game (0x01e4c420, after its start-up): runs until the job system stops
void Loop(u64 system, u64 tcb, s32 kind);
/// The main thread works as one of us until `done` says so
void HelpUntil(u64 system, bool (*done)());
/// The step is over, or something else the main thread waits for in HelpUntil
void WakeMain();
/// The task and level our own pieces made on this thread now belong to
[[nodiscard]] u64 CurrentTask();
/// A job was posted: the game's workers may begin (before that the game itself is not set up)
[[nodiscard]] bool Begun();
/// Are there other threads that could take a piece?
[[nodiscard]] bool Open();
void Yield();

[[nodiscard]] nlohmann::json Report();
void SetSpin(u32 us);
/// The main thread's seat on its own (until set: as the workers)
void SetMainSpin(u32 us);

/// What became of the calls of Each (report "each"): asked; left to the caller alone (one index, or no worker seated); pieces put into the queues; indices a
/// helper took; helpers that came when nothing was left
inline std::atomic<u64> each_asked{0}, each_alone{0}, each_pieces{0}, each_by_helpers{0}, each_late{0};

/// f(0) to f(count - 1), each once, by this thread and by everybody who is free; returns when all are done. A helper that comes late finds nothing left and leaves, nobody waits for
/// it. `helpers` at most are called
template <class F>
void Each(u32 count, F&& f, u32 helpers = 7) {
    using Body = std::remove_reference_t<F>;
    each_asked.fetch_add(1, std::memory_order_relaxed);
    if (count < 2 || helpers == 0 || !Open()) {
        each_alone.fetch_add(1, std::memory_order_relaxed);
        for (u32 i = 0; i < count; ++i) {
            f(i);
        }
        return;
    }
    struct Shared {
        struct Helper : Work {
            Shared* shared = nullptr;
        };
        std::atomic<u32> users{1}, next{0}, done{0};
        u32 count = 0;
        Body* body = nullptr;
        Helper help[15];
        u64 handed_ns = 0;
        std::atomic<bool> begun{false};
        u32 Go() {
            u32 did = 0;
            for (u32 i; (i = next.fetch_add(1, std::memory_order_relaxed)) < count; ++did) {
                (*body)(i); // (never after the caller has left: it stays until every index taken is done)
                done.fetch_add(1, std::memory_order_release);
            }
            return did;
        }
        void Leave() {
            if (users.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                delete this;
            }
        }
        static void Run(Work* work) {
            Shared* s = static_cast<Helper*>(work)->shared;
            if (!s->begun.exchange(true, std::memory_order_relaxed)) {
                EachBegan(s->handed_ns);
            }
            if (const u32 did = s->Go(); did != 0) {
                each_by_helpers.fetch_add(did, std::memory_order_relaxed);
            } else {
                each_late.fetch_add(1, std::memory_order_relaxed);
            }
            s->Leave();
        }
    };
    auto* s = new Shared;
    s->count = count, s->body = &f;
    const u32 n = helpers < count - 1 ? (helpers < 15 ? helpers : 15) : (count - 1 < 15 ? count - 1 : 15);
    s->users.fetch_add(n, std::memory_order_relaxed);
    each_pieces.fetch_add(n, std::memory_order_relaxed);
    const u64 task = CurrentTask();
    Work* all[15];
    for (u32 k = 0; k < n; ++k) {
        s->help[k].run = &Shared::Run, s->help[k].task = task, s->help[k].shared = s;
        all[k] = &s->help[k];
    }
    s->handed_ns = Clock();
    PutMany(all, n);
    s->Go();
    for (u32 tries = 0; s->done.load(std::memory_order_acquire) != count; ++tries) {
        if (tries < 2000) {
            _mm_pause();
        } else {
            Yield(); // (a helper was put off its core in the middle of a piece)
        }
    }
    s->Leave();
}

} // namespace Core::NewEngine::Workers
