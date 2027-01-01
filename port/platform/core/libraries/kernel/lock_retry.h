// SPDX-License-Identifier: GPL-2.0-or-later
// A try for a taken lock of the game comes again sooner than the 100 us the game sleeps for.
//
// The game's spin locks (written out at more than 1,600 places) try once, and if the lock is taken sleep 100 us on a one-shot timer (sceKernelAddHRTimerEvent, then
// sceKernelWaitEqueue) and try again. That sleep is a yield loop here (equeue.cpp) that lasts the whole 100 us, and longer when the loop loses its core, while the lock is mostly
// free after a few. While this is on, the first such sleep of a row lasts `first_ns` of CPU pauses and each following one twice as long, up to the 100 us asked for. A sleep is
// "of a row" when it begins within 20 us of the last one's end.
//
// Some other places set the same timer and wait for something else (a task that runs, a file, the end of the sound): who switches this on names them (`other_waits`), and they
// sleep as long as they ask. So does code of ours under a FullSleep.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <span>

#include "base/types.h"

namespace Libraries::Kernel::LockRetry {

inline std::atomic<bool> on{false};
inline std::atomic<u32> first_ns{2000};
inline std::atomic<u64> lock_sleeps{0}, shortened{0}, saved_ns{0}, other_sleeps{0};

/// Where the calls return to that set the timer for something else than a lock, in order. Set before `on`, and never again.
inline std::span<const u64> other_waits;

inline thread_local bool t_full_sleep = false;
/// Code of ours that sleeps like a lock of the game but waits for something else
struct FullSleep {
    FullSleep() { t_full_sleep = true; }
    ~FullSleep() { t_full_sleep = false; }
    FullSleep(const FullSleep&) = delete;
    FullSleep& operator=(const FullSleep&) = delete;
};

/// Is the timer of `asked` ns, set by the call that returns to `caller`, a lock's sleep?
inline bool ForALock(std::chrono::nanoseconds asked, u64 caller) {
    if (!on.load(std::memory_order_acquire) || asked != std::chrono::microseconds{100}) {
        return false;
    }
    if (t_full_sleep || std::ranges::binary_search(other_waits, caller)) {
        other_sleeps.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

/// How long a lock's sleep of `asked` ns lasts. `last_end`, `in_row`: the thread's own
inline std::chrono::nanoseconds Sleep(std::chrono::nanoseconds asked, std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point last_end, u32& in_row) {
    using std::chrono::nanoseconds;
    in_row = now - last_end < std::chrono::microseconds{20} ? std::min(in_row + 1, 16u) : 0;
    const auto wait = std::min(asked, nanoseconds{static_cast<s64>(first_ns.load(std::memory_order_relaxed)) << in_row});
    lock_sleeps.fetch_add(1, std::memory_order_relaxed);
    if (wait < asked) {
        shortened.fetch_add(1, std::memory_order_relaxed);
        saved_ns.fetch_add((asked - wait).count(), std::memory_order_relaxed);
    }
    return wait;
}

} // namespace Libraries::Kernel::LockRetry
