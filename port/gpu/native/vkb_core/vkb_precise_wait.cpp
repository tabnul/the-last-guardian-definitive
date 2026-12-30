// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/vkb_core/vkb_precise_wait.h"

#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <time.h>
#endif

namespace VkbVulkan {

void WaitUntil(std::chrono::steady_clock::time_point target) {
    using namespace std::chrono;
#ifdef _WIN32
    // one timer per waiting thread (only the present thread waits); null when the high-resolution kind is missing (Windows before 10 1803): the loop alone
    static thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    while (timer != nullptr) {
        const auto left = target - steady_clock::now();
        if (left <= microseconds(700)) {
            break;
        }
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(duration_cast<nanoseconds>(left - microseconds(500)).count() / 100); // relative, 100 ns units
        if (!SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
            break;
        }
        WaitForSingleObject(timer, INFINITE);
    }
#endif
    while (steady_clock::now() < target) {
        std::this_thread::yield();
    }
}

void Nap() {
#ifdef _WIN32
    static thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due{};
    due.QuadPart = -5000; // relative, 100 ns units: 0.5 ms
    if (timer != nullptr && SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
        WaitForSingleObject(timer, INFINITE);
        return;
    }
    std::this_thread::yield();
#else
    const timespec time{0, 50'000};
    nanosleep(&time, nullptr);
#endif
}

} // namespace VkbVulkan
