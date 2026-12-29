// SPDX-License-Identifier: GPL-2.0-or-later
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "base/log.h"
#include "base/threads.h"

namespace Base {

#ifdef _WIN32

void NameThisThread(const char* name) {
    std::wstring wide(static_cast<size_t>(std::max(MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0), 1)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wide.data(), static_cast<int>(wide.size()));
    SetThreadDescription(GetCurrentThread(), wide.c_str());
}

std::string NameOfThisThread() {
    PWSTR wide{};
    if (FAILED(GetThreadDescription(GetCurrentThread(), &wide)) || !wide) {
        return "<unknown name>";
    }
    std::string name(static_cast<size_t>(std::max(WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr), 1)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, name.data(), static_cast<int>(name.size()), nullptr, nullptr);
    LocalFree(wide);
    name.resize(std::strlen(name.c_str()));
    return name;
}

#else

void NameThisThread(const char* name) {
    const std::string kept(name, std::min<size_t>(std::strlen(name), 15)); // a longer name is refused as a whole
    if (const int error = pthread_setname_np(pthread_self(), kept.c_str())) {
        LOG_ERROR(Common, "the thread name '{}' was refused: {}", kept, std::strerror(error));
    }
}

std::string NameOfThisThread() {
    char name[64]{};
    return pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 ? std::string{name} : std::string{"<unknown name>"};
}

#endif

void RoundTimer::Begin() {
    const auto before = Clock::now();
    if (left.count() > 0) {
        sleeper.SleepUntil(before + std::chrono::duration_cast<Clock::duration>(left));
    }
    begun = Clock::now();
    left -= begun - before;
}

void RoundTimer::End() { left += period - (Clock::now() - begun); }

#ifdef _WIN32

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

struct TickWaiter::Impl {
    HANDLE timer{};
    HANDLE event{}; // auto-reset: a Wake() with nobody waiting ends the next wait
    std::atomic<u64> generation{};

    // Arms the timer for the deadline (rounded up to 100 ns); false if the deadline has passed.
    bool Arm(Clock::time_point deadline) {
        const auto left = deadline - Clock::now();
        if (left <= Clock::duration::zero()) {
            return false;
        }
        const auto ticks = (std::chrono::duration_cast<std::chrono::nanoseconds>(left).count() + 99) / 100;
        LARGE_INTEGER due{.QuadPart = -static_cast<LONGLONG>(ticks)};
        return SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0) != 0;
    }
};

TickWaiter::TickWaiter() : impl{new Impl} {
    impl->timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!impl->timer) { // before Windows 10 1803: a normal timer (sleeps to the next system timer tick)
        impl->timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    impl->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

TickWaiter::~TickWaiter() {
    CloseHandle(impl->timer);
    CloseHandle(impl->event);
    delete impl;
}

void TickWaiter::Wake() {
    impl->generation.fetch_add(1, std::memory_order_release);
    SetEvent(impl->event);
}

u64 TickWaiter::Generation() {
    return impl->generation.load(std::memory_order_acquire);
}

bool TickWaiter::Wait(Clock::time_point deadline, u64 seen) {
    if (Generation() != seen) {
        return true;
    }
    if (!impl->Arm(deadline)) {
        return false;
    }
    const HANDLE handles[2] = {impl->event, impl->timer};
    const DWORD ret = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    if (ret == WAIT_OBJECT_0) {
        return true;
    }
    return Clock::now() < deadline; // timer: early by a rounding step -> the caller waits again
}

void TickWaiter::SleepUntil(Clock::time_point deadline) {
    while (impl->Arm(deadline)) {
        WaitForSingleObject(impl->timer, INFINITE);
    }
}

#else

struct TickWaiter::Impl {
    std::mutex mutex;
    std::condition_variable cv;
    u64 generation{};
};

TickWaiter::TickWaiter() : impl{new Impl} {}

TickWaiter::~TickWaiter() {
    delete impl;
}

void TickWaiter::Wake() {
    {
        std::scoped_lock lock{impl->mutex};
        ++impl->generation;
    }
    impl->cv.notify_all();
}

u64 TickWaiter::Generation() {
    std::scoped_lock lock{impl->mutex};
    return impl->generation;
}

bool TickWaiter::Wait(Clock::time_point deadline, u64 seen) {
    std::unique_lock lock{impl->mutex};
    return impl->cv.wait_until(lock, deadline, [&] { return impl->generation != seen; });
}

void TickWaiter::SleepUntil(Clock::time_point deadline) {
    std::this_thread::sleep_until(deadline);
}

#endif

} // namespace Base
