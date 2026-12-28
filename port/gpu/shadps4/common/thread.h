// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include "common/types.h"

namespace Common {

enum class ThreadPriority : u32 {
    Low = 0,
    Normal = 1,
    High = 2,
    VeryHigh = 3,
    Critical = 4,
};

void SetCurrentThreadRealtime(std::chrono::nanoseconds period_ns);

void SetCurrentThreadPriority(ThreadPriority new_priority);

void SetCurrentThreadName(const char* name);

void SetThreadName(void* thread, const char* name);

bool AccurateSleep(std::chrono::nanoseconds duration, std::chrono::nanoseconds* remaining,
                   bool interruptible);

class AccurateTimer {
    std::chrono::nanoseconds target_interval{};
    std::chrono::nanoseconds total_wait{};

    std::chrono::high_resolution_clock::time_point start_time;

public:
    explicit AccurateTimer(std::chrono::nanoseconds target_interval);

    void Start();

    void End();

    std::chrono::nanoseconds GetTotalWait() const {
        return total_wait;
    }
};

std::string GetCurrentThreadName();

// tlg: a wait that sleeps until a deadline or until Wake(), precise below 1 ms. The present threads wait for the
// next 1 ms vblank tick with std::condition_variable::wait_until / std::this_thread::sleep_until; on Windows the C++
// library of our clang build (libc++) turns a wait shorter than 1 ms into a 0 ms wait and retries until the deadline,
// so the thread never sleeps and keeps a whole core busy. Windows: a high-resolution waitable timer plus an event.
// Elsewhere (precise library waits): a condition variable.
class TickWaiter {
public:
    using Clock = std::chrono::steady_clock;

    TickWaiter();
    ~TickWaiter();
    TickWaiter(const TickWaiter&) = delete;
    TickWaiter& operator=(const TickWaiter&) = delete;

    // Any thread: ends a WaitUntil now, or the next one if nobody waits yet (no wake-up is lost).
    void Wake();

    // One thread only. Returns true as soon as ready() is true (checked first and after every wake), false at the
    // deadline. ready() takes the locks it needs itself.
    template <class Ready>
    bool WaitUntil(Clock::time_point deadline, Ready&& ready) {
        while (true) {
            const u64 seen = Generation();
            if (ready()) {
                return true;
            }
            if (!Wait(deadline, seen)) {
                return ready();
            }
        }
    }

    // One thread only: sleeps until the deadline (Wake() is ignored).
    void SleepUntil(Clock::time_point deadline);

private:
    u64 Generation();
    bool Wait(Clock::time_point deadline, u64 seen); // false at the deadline
    struct Impl;
    Impl* impl;
};

} // namespace Common
