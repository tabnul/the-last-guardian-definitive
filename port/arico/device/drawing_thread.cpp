// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/drawing_thread.h"

#include <algorithm>
#include <atomic>
#include <chrono>

#ifdef _WIN32
#include <windows.h>
#else
#include <ctime>
#endif

namespace Core::Device {

namespace {
constexpr u64 LookEvery = 700'000'000, NoMeasure = 2'000'000'000; ///< ns; a gap longer than the second is a loading screen or a stop
std::atomic<u32> percent{0}, looks{0};
thread_local bool draws = false;

u64 Now() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
/// Processor time of the calling thread
u64 Worked() {
#ifdef _WIN32
    FILETIME made, gone, kernel, user;
    if (GetThreadTimes(GetCurrentThread(), &made, &gone, &kernel, &user) == 0) {
        return 0;
    }
    const auto ticks = [](const FILETIME& t) { return static_cast<u64>(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 100;
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<u64>(t.tv_sec) * 1'000'000'000 + static_cast<u64>(t.tv_nsec);
#endif
}
} // namespace

void NoteDrawingThread() {
    draws = true;
    thread_local u64 wall_before = 0, worked_before = 0;
    const u64 now = Now();
    if (now - wall_before < LookEvery) {
        return;
    }
    const u64 worked = Worked();
    if (wall_before != 0 && now - wall_before < NoMeasure) {
        percent.store(static_cast<u32>(std::min<u64>(100 * (worked - worked_before) / (now - wall_before), 100)), std::memory_order_relaxed);
        looks.fetch_add(1, std::memory_order_release);
    }
    wall_before = now, worked_before = worked;
}

bool OnDrawingThread() noexcept {
    return draws;
}

DrawingLoad LoadOfDrawingThread() noexcept {
    const u32 n = looks.load(std::memory_order_acquire);
    return {.percent = percent.load(std::memory_order_relaxed), .looks = n};
}

} // namespace Core::Device
