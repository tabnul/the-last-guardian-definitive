// SPDX-License-Identifier: GPL-2.0-or-later
// Names of threads, and waits that are exact below a millisecond on Windows too.
#pragma once

#include <chrono>
#include <string>

#include "base/types.h"

namespace Base {

/// The name debuggers and profilers show. Linux keeps the first 15 characters.
void NameThisThread(const char* name);
[[nodiscard]] std::string NameOfThisThread();

/// Sleeps that end at their moment (std::this_thread::sleep_until rounds up to whole milliseconds on Windows, and a condition variable's timed wait spins there) and that
/// another thread can end early.
class TickWaiter {
public:
    using Clock = std::chrono::steady_clock;
    TickWaiter();
    ~TickWaiter();
    TickWaiter(const TickWaiter&) = delete;
    TickWaiter& operator=(const TickWaiter&) = delete;

    /// Any thread: ends a WaitUntil now, or the next one if nobody waits yet (no wake-up is lost).
    void Wake();
    /// One thread only. Returns true as soon as ready() is true (checked first and after every wake), false at the deadline. ready() takes the locks it needs itself.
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
    /// One thread only: sleeps until the deadline (Wake() is ignored).
    void SleepUntil(Clock::time_point deadline);

private:
    u64 Generation();
    bool Wait(Clock::time_point deadline, u64 seen); // false at the deadline
    struct Impl;
    Impl* impl;
};

/// Keeps a loop at one round per `period`: what a round took too long is taken off the next pauses, what it left over is slept at the next Begin.
class RoundTimer {
public:
    explicit RoundTimer(std::chrono::nanoseconds period) : period{period} {}
    void Begin();
    void End();
    /// Time still to be slept; below zero = the loop is behind.
    [[nodiscard]] std::chrono::nanoseconds Left() const { return left; }

private:
    using Clock = std::chrono::steady_clock;
    std::chrono::nanoseconds period, left{};
    Clock::time_point begun{};
    TickWaiter sleeper;
};

} // namespace Base
