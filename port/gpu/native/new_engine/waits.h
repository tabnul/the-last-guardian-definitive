// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Waits" (16384): waits inside a game step that are longer than what is waited for.
//
// The engine's spin locks (inlined at well over a thousand places) try once, and if the lock is taken sleep 100 us on a PS4 timer (sceKernelAddHRTimerEvent +
// sceKernelWaitEqueue, the queue named ThreadSleep) and try again. The sleep is a yield loop here (equeue.cpp) that lasts the whole 100 us, and longer when the
// yield loses the core, while the lock is mostly free after a few. With the part on, the first such sleep of a row lasts `first` ns of CPU pauses and each
// following one twice as long, up to the 100 us asked for: a lock is looked at again soon, and a thread that really means to wait (a poll with a count of
// tries) waits less only for the first few of them, under 100 us in all. A sleep is "of a row" when it begins within 20 us of the last one's end: a try for the lock.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>

#include <nlohmann/json_fwd.hpp>

#include "common/types.h"

namespace Core::NewEngine::Waits {

inline std::atomic<bool> on{false};
inline std::atomic<u32> first_ns{2000};
inline std::atomic<u64> retries{0}, shortened{0}, saved_ns{0};

/// How long this sleep of `asked` ns lasts
inline std::chrono::nanoseconds Retry(std::chrono::nanoseconds asked, std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point last_end,
                                      u32& in_row) {
    using std::chrono::nanoseconds;
    if (!on.load(std::memory_order_relaxed) || asked < nanoseconds{90'000} || asked > nanoseconds{110'000}) {
        return asked; // (only the lock retry's 100 us)
    }
    in_row = now - last_end < std::chrono::microseconds{20} ? std::min(in_row + 1, 16u) : 0;
    const auto wait = std::min(asked, nanoseconds{static_cast<s64>(first_ns.load(std::memory_order_relaxed)) << in_row});
    retries.fetch_add(1, std::memory_order_relaxed);
    if (wait < asked) {
        shortened.fetch_add(1, std::memory_order_relaxed);
        saved_ns.fetch_add((asked - wait).count(), std::memory_order_relaxed);
    }
    return wait;
}

void Switch(bool wanted);
void SetFirst(u32 ns);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::Waits
