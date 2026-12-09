// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: numbers for the performance overlay (tlg_overlay.cpp). A thread started once samples
// CPU, RAM, GPU use (Windows counters) and VRAM (VK_EXT_memory_budget) twice a second;
// a value that cannot be measured stays negative and shows as "n/a".

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>

namespace Vulkan {
class Instance;
}

namespace TlgPerfStats {

/// tlg (issue #79): the instance MemoryStopReport reads the video memory figures from.
void SetMemoryReportInstance(const Vulkan::Instance* instance);
/// tlg (issue #79): "Memory at stop" lines, printed when a Vulkan call or an arena allocation
/// fails for lack of memory: the process and system memory (the driver's "host memory"), every
/// Vulkan heap, and the sparse buffer arenas. Any thread; never throws.
void MemoryStopReport();

/// tlg (issue #149): system RAM as the player's own monitor shows it. Values in MiB, -1 when the
/// system does not tell. Process: resident set (Linux VmRSS) or working set (Windows), its peak,
/// and on Windows the private commit. System: RAM available to programs, swap or page file free.
struct RamNow {
    long long process = -1, process_peak = -1, process_private = -1;
    // Linux: the process's own memory (RssAnon + RssFile) and what the game memory file holds (pages
    // swapped out included), each page counted once; other shared memory is in neither; process (VmRSS) counts game memory pages once per mapping, up to twice.
    long long own = -1, game_memory = -1, game_reserved = -1;
    long long system_available = -1, system_total = -1, swap_free = -1, swap_total = -1;
};
RamNow ReadRam();
/// One line of text (no newline) for RamNow: "process 9214 MiB (peak 9300), ...".
std::string FormatRam(const RamNow& ram);
/// tlg (issue #149): watch RAM twice a second and print a "RAM jump" / "RAM low" line at once when
/// the process grew by 512 MiB or the system is low. Starts once; later calls do nothing. With
/// line_every_5s the same thread also prints the "RAM stats" line every 5 s (the new engine, whose
/// frame path has no stats window of its own; the normal renderer prints it from videoout).
void StartRamWatch(bool line_every_5s);

/// Overlay items (TlgSettings::Values::overlay_items).
enum Item : unsigned {
    Fps = 1u << 0,
    FrameTime = 1u << 1,
    Upscaler = 1u << 2,
    Gpu = 1u << 3,
    Cpu = 1u << 4,
    Ram = 1u << 5,
    Vram = 1u << 6,
    Low1 = 1u << 7, ///< 1% low: the frame rate of the slowest 1% of the frames in the last 10 s
    AllItems = (1u << 8) - 1,
};
// tlg: the game renders natively (no upscaler), so the defaults show GPU load and VRAM instead.
inline constexpr unsigned DefaultItems = Fps | Low1 | FrameTime | Gpu | Vram;
/// The overlay's order of the items (the menu's checkboxes and the text)
inline constexpr unsigned ItemOrder[] = {Fps, Low1, FrameTime, Upscaler, Gpu, Cpu, Ram, Vram};

struct Sample {
    float fps = 0.0f, frame_ms = 0.0f;
    float low1_fps = -1.0f; ///< -1: not enough frames yet
    float fg_fps = -1.0f;   ///< frames on screen with frame generation (real + generated); -1: frame generation not running
    std::string fg_name;    ///< which frame generation runs, with its version ("DLSS", "FSR 3.1.4"); empty: not known
    std::string upscaler;
    std::string gpu_name;
    float gpu_percent = -1.0f, cpu_percent = -1.0f;
    double ram_used_gb = -1.0, ram_total_gb = -1.0, vram_used_gb = -1.0, vram_total_gb = -1.0;
};

/// Process CPU time over wall time on every core, 0 to 100; -1 without a wall interval.
inline float CpuPercent(uint64_t process_delta, uint64_t wall_delta, unsigned cores) {
    if (!wall_delta || !cores) {
        return -1.0f;
    }
    return std::clamp(float(double(process_delta) * 100.0 / (double(wall_delta) * cores)), 0.0f, 100.0f);
}

/// The overlay text for the items in `mask`: one line each, or one line when `row`.
inline std::string Format(const Sample& s, unsigned mask, bool row) {
    std::string out;
    char part[160];
    const auto add = [&] {
        if (!out.empty()) {
            out += row ? "   " : "\n";
        }
        out += part;
    };
    const auto pair = [](char* to, size_t size, const char* label, double used, double total) {
        if (used < 0.0) {
            std::snprintf(to, size, "%s n/a", label);
        } else if (total < 0.0) {
            std::snprintf(to, size, "%s %.1f GB", label, used);
        } else {
            std::snprintf(to, size, "%s %.1f / %.1f GB", label, used, total);
        }
    };
    if (mask & Fps) {
        std::snprintf(part, sizeof(part), "%.0f FPS", s.fps);
        add();
        if (s.fg_fps >= 0.0f) {
            if (s.fg_name.empty()) {
                std::snprintf(part, sizeof(part), "Frame gen %.0f FPS", s.fg_fps);
            } else {
                std::snprintf(part, sizeof(part), "Frame gen (%s) %.0f FPS", s.fg_name.c_str(), s.fg_fps);
            }
            add();
        }
    }
    if (mask & Low1) {
        if (s.low1_fps < 0.0f) {
            std::snprintf(part, sizeof(part), "1%% low n/a");
        } else {
            std::snprintf(part, sizeof(part), "1%% low %.0f FPS", s.low1_fps);
        }
        add();
    }
    if (mask & FrameTime) {
        std::snprintf(part, sizeof(part), "%.1f ms", s.frame_ms);
        add();
    }
    if (mask & Upscaler) {
        std::snprintf(part, sizeof(part), "%s", s.upscaler.empty() ? "Native" : s.upscaler.c_str());
        add();
    }
    if (mask & Gpu) {
        const char* name = s.gpu_name.empty() ? "GPU" : s.gpu_name.c_str();
        if (s.gpu_percent < 0.0f) {
            std::snprintf(part, sizeof(part), "%s n/a", name);
        } else {
            std::snprintf(part, sizeof(part), "%s %.0f%%", name, s.gpu_percent);
        }
        add();
    }
    if (mask & Cpu) {
        if (s.cpu_percent < 0.0f) {
            std::snprintf(part, sizeof(part), "CPU n/a");
        } else {
            std::snprintf(part, sizeof(part), "CPU %.0f%%", s.cpu_percent);
        }
        add();
    }
    if (mask & Ram) {
        pair(part, sizeof(part), "RAM", s.ram_used_gb, s.ram_total_gb);
        add();
    }
    if (mask & Vram) {
        pair(part, sizeof(part), "VRAM", s.vram_used_gb, s.vram_total_gb);
        add();
    }
    return out;
}

/// Starts the sampling thread the first time; later calls do nothing.
void Start(const Vulkan::Instance& instance);

/// VKB: the device figures the sampler reads, for a presenter without a Vulkan::Instance (the engine-to-Vulkan backend, TLG_VKB=1)
struct Device {
    std::string name;
    std::function<bool()> can_report_memory;
    std::function<uint64_t()> memory_used;   ///< bytes of device-local memory in use
    std::function<uint64_t()> memory_budget; ///< the driver's budget of those heaps now
};
void Start(Device device);
/// The latest CPU, RAM, GPU and VRAM values (the caller fills FPS, frametime and upscaler).
Sample Latest();

} // namespace TlgPerfStats
