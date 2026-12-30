// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/output/frame_statistics.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#endif

#include "arico/diag/frame_costs.h"
#include "arico/diag/settings.h"
#include "arico/diag/switch_reader.h"
#include "arico/output/vkb_presenter.h"

namespace Core::FrameStatistics {
namespace {

using Clock = std::chrono::steady_clock;

/// The processor time of the whole program so far, in microseconds.
u64 ProcessorTime() {
#ifdef _WIN32
    FILETIME created, ended, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) {
        return 0;
    }
    const auto ticks = [](const FILETIME& t) { return (u64(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) / 10;
#else
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        return 0;
    }
    return u64(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000 + u64(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec);
#endif
}

/// What is measured from one set of lines to the next (the screen thread only).
class Window {
public:
    void Flip() {
        const auto now = Clock::now();
        const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
        worst_ms = std::max(worst_ms, frame_ms);
        ++frames;
        if (running) {
            frame_times.push_back(frame_ms);
            if (frame_ms > 40.0 && stalls_shown < 10) {
                ++stalls_shown;
                std::printf("Stall: %.1f ms frame; new engine; %s\n", frame_ms, Causes().c_str());
            }
        }
        before_last = at_last;
        at_last = Costs();
        running = true;
        const double seconds = std::chrono::duration<double>(now - start).count();
        if (seconds < length_s) {
            return;
        }
        std::printf("Frame stats: %.1f FPS, worst frame %.1f ms (vblank %u Hz); new engine\n", frames / seconds, worst_ms, Core::Settings::VblankRate());
        Pacing();
        Processor(seconds);
        CardMemory();
        frame_times.clear();
        stalls_shown = 0;
        start = now;
        frames = 0;
        worst_ms = 0;
    }

private:
    struct Sum {
        u64 count = 0, ns = 0;
    };
    using Sums = std::array<Sum, FrameCosts::costs.size()>;
    static Sums Costs() {
        Sums sums;
        for (size_t i = 0; i < sums.size(); ++i) {
            sums[i] = {FrameCosts::costs[i].count.load(std::memory_order_relaxed), FrameCosts::costs[i].ns.load(std::memory_order_relaxed)};
        }
        return sums;
    }
    /// What the engine did in this frame and the one before it (a frame is prepared while the one before it is still on its way to the screen).
    std::string Causes() const {
        const Sums now = Costs();
        std::string text;
        for (size_t i = 0; i < now.size(); ++i) {
            if (const u64 count = now[i].count - before_last[i].count; count != 0) {
                char part[96];
                std::snprintf(part, sizeof(part), "%s%s %llu (%.1f ms)", text.empty() ? "" : ", ", FrameCosts::Names[i], static_cast<unsigned long long>(count),
                              (now[i].ns - before_last[i].ns) / 1e6);
                text += part;
            }
        }
        return text.empty() ? "no engine work counted" : text;
    }
    void Pacing() const {
        if (frame_times.size() <= 2) {
            return;
        }
        std::vector<double> sorted = frame_times;
        std::ranges::sort(sorted);
        const double median = sorted[sorted.size() / 2];
        double sum = 0, squares = 0;
        u32 slow = 0;
        for (const double ms : sorted) {
            sum += ms;
            squares += ms * ms;
            slow += ms > 1.5 * median;
        }
        const double mean = sum / sorted.size();
        std::printf("Frame pacing: median %.2f ms, stddev %.2f ms, p99 %.2f ms, %u frames over 1.5x median\n", median,
                    std::sqrt(std::max(0.0, squares / sorted.size() - mean * mean)), sorted[std::min(sorted.size() - 1, sorted.size() * 99 / 100)], slow);
    }
    /// The processor use of the whole program ("cores busy": processor time per time on the clock).
    void Processor(double seconds) {
        const u64 time_us = ProcessorTime();
        const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
        if (processor_us && time_us >= processor_us) {
            const double busy = (time_us - processor_us) / (seconds * 1e6);
            std::printf("CPU stats: process %.1f%% of %u threads (%.2f cores busy)\n", std::min(100.0, busy * 100.0 / threads), threads, busy);
        }
        processor_us = time_us;
    }
    /// The graphics card's memory, for troubleshooting from a log (owner 2026-12-25).
    static void CardMemory() {
        u64 used = 0, budget = 0;
        if (VkbVulkan::g_presenter) {
            VkbVulkan::g_presenter->GpuMemory(used, budget);
        }
        if (budget) {
            std::printf("GPU memory: %llu MiB in use of %llu MiB the driver allows now; new engine\n", static_cast<unsigned long long>(used >> 20),
                        static_cast<unsigned long long>(budget >> 20));
        }
    }

    const double length_s = [] {
        const int ms = Core::Diag::Int("TLG_FRAME_STATS_MS", 0);
        return ms > 0 ? ms / 1000.0 : 5.0;
    }();
    Clock::time_point start = Clock::now(), last = start;
    std::vector<double> frame_times; ///< ms
    double worst_ms{};
    u64 processor_us{};
    u32 frames{};
    u32 stalls_shown{};
    Sums at_last{}, before_last{}; ///< the engine work counted up to the last flip and the one before it
    bool running{}; ///< the first flip has no frame time
};

} // namespace

void NoteFlip() {
    static const bool wanted = Core::Settings::Flag("TLG_FRAME_STATS", false);
    if (!wanted) {
        return;
    }
    static Window window;
    window.Flip();
}

} // namespace Core::FrameStatistics
