// SPDX-License-Identifier: GPL-2.0-or-later
// Where the time of the game's physics question goes (issue 86, 29 December 2026): asked, taken by our recorder, sent to the card, reached by the card, done, told. Off unless
// /answer_trace?on=1; read with /answer_trace (documents/tools/new-engine/answer.py).

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>

#include "common/types.h"

namespace Core::AnswerTrace {

inline std::atomic<bool> on{false};
[[nodiscard]] inline bool On() {
    return on.load(std::memory_order_relaxed);
}
[[nodiscard]] inline u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

inline std::atomic<u32> resolver_in{0}; ///< what the resolver waits for: 1 the card (two frames back), 2 a pass still being made, 3 the runners
inline std::atomic<u32> resolver_doing{0};       ///< (while on) the kind of the job the resolver works on: Work + 1, 50 one that is run at once (submits, waits), 60 a pass made elsewhere; 0 none
inline std::atomic<u64> resolver_since{0}, resolver_line{0}; ///< since when; how many jobs stand in line
struct Before { ///< (the resolver's) what it did since the last question it took
    u64 jobs = 0, longest = 0, kind = 0;
};
inline Before before{};
constexpr u32 Kept = 1024;
/// One submission to the card, by its number (value % Kept)
struct Sent {
    std::atomic<u64> value{0}, sent{0};         ///< our clock
    std::atomic<u64> first{0}, unit{0}, end{0}; ///< the card's clock (ns): all work before it done; its first physics job reached (0: none); all done
    std::atomic<u32> jobs{0}, jobs_before_unit{0};
    std::atomic<u64> stage_first{0}, stage_end{0}, stage_bytes{0}; ///< the copies to the card in front of it (the card's clock)
};
inline std::array<Sent, Kept> sent{};
/// One question of the game (a compute submit with a counted label)
struct Asked {
    std::atomic<u64> first_begin{0}; ///< of the first job: opening the command buffer (0: opened ahead)
    std::atomic<u64> sub_in{0}, sub_freed{0}, sub_ended{0}, sub_call{0}, sub_called{0}, sub_waits{0}; ///< inside the send of a question that went first: entered, old buffers freed, command buffer ended, the submit call, after it; did it wait for a semaphore
    std::atomic<u64> value{0}, made{0}, taken{0}, closed{0}, popped{0}, before{0}, done{0}, told{0}, queue{0}, sent{0}, card_first{0}, card_unit{0}, card_end{0}, jobs{0}, longest{0}, longest_job{0}, busy{0}, line{0}, doing{0}, doing_since{0}, before_jobs{0}, before_longest{0}, before_longest_kind{0}; ///< our clock; popped: our waiting thread turns to it; before: the submission in front of it was done
};
inline std::array<Asked, Kept> asked{};
inline std::atomic<u64> asked_count{0};

// ---- the two ends of a question's step (30 December 2026): the game's task that asks, and our reader that turns the answer into the game's records ----
struct Ask { ///< DelayPostPhysicsComputeFrame: the game records its question between these two
    std::atomic<u64> begin{0}, end{0};
    std::atomic<u64> ours{0}, dispatches{0}; ///< of that: our time inside the task's compute dispatches, and how many
};
inline thread_local Ask* t_ask = nullptr; ///< set on the asking thread while it records
/// Adds the time of one of our calls to the question being recorded on this thread.
struct AskCall {
    Ask* const ask = t_ask;
    const u64 from = ask != nullptr ? NowNs() : 0;
    ~AskCall() {
        if (ask != nullptr) [[unlikely]] {
            ask->ours.fetch_add(NowNs() - from, std::memory_order_relaxed);
            ask->dispatches.fetch_add(1, std::memory_order_relaxed);
        }
    }
};
struct Read { ///< the reader (01c4c570, ours): entered, the label seen, each list family done
    std::atomic<u64> collect{0}, enter{0}, waited{0}, rays_done{0}, boxes_done{0}, done{0};
    std::atomic<u32> rays{0}, boxes{0}, items{0};
};
inline std::array<Ask, 64> asks{};
inline std::array<Read, 64> reads{};
inline std::atomic<u64> ask_count{0}, read_count{0}, collect_at{0}; ///< collect_at: the task DelayPostPhysicsCollectComputeResults began

inline void NoteSent(u64 value, u64 stage_bytes) {
    Sent& s = sent[value % Kept];
    s.first.store(0), s.unit.store(0), s.end.store(0), s.stage_first.store(0), s.stage_end.store(0), s.stage_bytes.store(stage_bytes);
    s.sent.store(NowNs());
    s.value.store(value);
}
inline void NoteCard(u64 value, u64 first, u64 unit, u64 end, u32 jobs, u32 jobs_before_unit) {
    if (Sent& s = sent[value % Kept]; s.value.load() == value) {
        s.first.store(first), s.unit.store(unit), s.end.store(end), s.jobs.store(jobs), s.jobs_before_unit.store(jobs_before_unit);
    }
}

inline void NoteStage(u64 value, u64 first, u64 end) {
    if (Sent& s = sent[value % Kept]; s.value.load() == value) {
        s.stage_first.store(first), s.stage_end.store(end);
    }
}

// ---- how long each job of a question that went first takes on the card, with the wait in front of it (?jobs=1): by its place in the row ----
struct CardJob {
    u64 tag = 0, seen = 0, waits = 0, ns = 0;
    u32 work = 0;
};
struct JobNote {
    u64 tag;
    u32 work, waits, stamp;
};
inline std::atomic<bool> jobs_on{false};
inline std::mutex jobs_mutex;
inline std::vector<CardJob> card_jobs;

// ---- what the physics jobs share with the work in front of them (?uses=1) ----
struct Used {
    u64 handle, begin, end, tag;
    u32 job;
    u8 queue, work;
    bool write;
};
inline std::atomic<bool> uses_on{false};
struct UsesOf {
    u64 value = 0;
    u32 first_unit = ~0u; ///< the job number of its first physics job
    std::vector<Used> list;
};
inline std::mutex uses_mutex;
inline std::array<UsesOf, 8> uses_of{};
/// (submissions back, 0 read of what was written, 1 write of what was read, 2 both write; queue, work, shader of the other) -> (questions, bytes, an example's buffer)
inline std::map<std::tuple<u32, u32, u32, u32, u64>, std::tuple<u64, u64, u64>> shared_uses;
inline u64 uses_questions = 0, uses_clean = 0, uses_clean_all = 0;
inline std::map<u32, u64> unit_works; ///< the physics jobs by kind of work
inline void NoteUses(u64 value, u32 first_unit, std::vector<Used>&& list) {
    const std::scoped_lock lock{uses_mutex};
    UsesOf& mine = uses_of[value % uses_of.size()];
    mine = {value, first_unit, std::move(list)};
    if (first_unit == ~0u) {
        return;
    }
    ++uses_questions;
    std::map<std::tuple<u32, u32, u32, u32, u64>, std::tuple<u64, u64, u64>> found;
    for (u32 back = 0; back < 4; ++back) {
        const UsesOf& other = uses_of[(value - back) % uses_of.size()];
        if (other.value != value - back) {
            continue;
        }
        for (const Used& e : mine.list) {
            if (e.queue != 1) {
                continue;
            }
            if (back == 0) {
                ++unit_works[e.work];
            }
            for (const Used& a : other.list) {
                if ((back == 0 && (a.queue == 1 || a.job > e.job)) || a.handle != e.handle || !(a.write || e.write) || a.begin >= e.end || e.begin >= a.end) {
                    continue;
                }
                auto& f = found[{back, a.write ? (e.write ? 2u : 0u) : 1u, a.queue, a.work, a.tag}];
                std::get<0>(f) = 1, std::get<1>(f) = std::min(a.end, e.end) - std::max(a.begin, e.begin), std::get<2>(f) = a.handle;
            }
        }
    }
    bool clean = true;
    for (const auto& [key, f] : found) {
        auto& t = shared_uses[key];
        std::get<0>(t) += 1, std::get<1>(t) = std::get<1>(f), std::get<2>(t) = std::get<2>(f);
        clean &= std::get<0>(key) != 0;
    }
    uses_clean += clean, uses_clean_all += found.empty();
}

} // namespace Core::AnswerTrace
