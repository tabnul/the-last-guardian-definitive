// SPDX-License-Identifier: GPL-2.0-or-later
#include "tlg_perf_stats.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>
#include <atomic>
#include "tlg_toggles.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include <vk_mem_alloc.h>

#ifndef _WIN32
#include <cstring>
#include <dlfcn.h>
#include <sys/sysinfo.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#endif

namespace TlgPerfStats {

namespace {

std::mutex mutex;
Sample latest;
std::once_flag started;

#ifdef _WIN32
uint64_t Ticks(const FILETIME& time) {
    return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

// This process's use of the GPU's 3D engines, as Task Manager shows it ("GPU Engine" counters,
// any vendor). Negative until the second sample or without the counters.
class GpuUsage {
public:
    GpuUsage() {
        if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) {
            query = nullptr;
            return;
        }
        if (PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter) !=
            ERROR_SUCCESS) {
            PdhCloseQuery(query);
            query = nullptr;
            return;
        }
        PdhCollectQueryData(query);
        pid = L"pid_" + std::to_wstring(GetCurrentProcessId()) + L"_";
    }

    float Percent() {
        if (!query || PdhCollectQueryData(query) != ERROR_SUCCESS) {
            return -1.0f;
        }
        DWORD size = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count,
                                         nullptr) != PDH_STATUS(PDH_MORE_DATA)) {
            return -1.0f;
        }
        buffer.resize(size);
        auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, &count,
                                         items) != ERROR_SUCCESS) {
            return -1.0f;
        }
        double total = 0.0;
        for (DWORD i = 0; i < count; ++i) {
            const wchar_t* name = items[i].szName;
            if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA && wcsstr(name, pid.c_str()) &&
                wcsstr(name, L"engtype_3D")) {
                total += items[i].FmtValue.doubleValue;
            }
        }
        return std::clamp(float(total), 0.0f, 100.0f);
    }

private:
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER counter = nullptr;
    std::wstring pid;
    std::vector<unsigned char> buffer;
};

void Run(Device device) {
    GpuUsage gpu;
    FILETIME created, ended, kernel, user, now;
    uint64_t last_process = 0, last_wall = 0;
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    constexpr double GiB = 1024.0 * 1024.0 * 1024.0;
    while (true) {
        Sample s;
        s.gpu_name = device.name;
        GetSystemTimeAsFileTime(&now);
        if (GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) {
            const uint64_t process = Ticks(kernel) + Ticks(user), wall = Ticks(now);
            if (last_wall) {
                s.cpu_percent = CpuPercent(process - last_process, wall - last_wall, cores);
            }
            last_process = process;
            last_wall = wall;
        }
        PROCESS_MEMORY_COUNTERS memory{};
        if (K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory))) {
            s.ram_used_gb = double(memory.WorkingSetSize) / GiB;
        }
        MEMORYSTATUSEX system{.dwLength = sizeof(MEMORYSTATUSEX)};
        if (GlobalMemoryStatusEx(&system)) {
            s.ram_total_gb = double(system.ullTotalPhys) / GiB;
        }
        if (device.can_report_memory && device.can_report_memory()) {
            s.vram_used_gb = double(device.memory_used()) / GiB;
            s.vram_total_gb = double(device.memory_budget()) / GiB;
        }
        s.gpu_percent = gpu.Percent();
        {
            std::scoped_lock lock{mutex};
            latest = std::move(s);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}
#else
// tlg: Linux measurements. CPU and RAM from /proc, VRAM from VK_EXT_memory_budget, GPU load from
// NVML (NVIDIA, loaded at run time) or the amdgpu sysfs counter; anything else stays "n/a".
class GpuUsage {
public:
    GpuUsage() {
        for (int card = 0; card < 8 && !sysfs; ++card) {
            char path[96];
            std::snprintf(path, sizeof(path), "/sys/class/drm/card%d/device/gpu_busy_percent", card);
            if (std::FILE* f = std::fopen(path, "r")) { std::fclose(f); sysfs_path = path; sysfs = true; }
        }
        if (sysfs) return;
        nvml = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!nvml) return;
        using Init = int (*)();
        using Handle = int (*)(unsigned, void**);
        auto init = reinterpret_cast<Init>(dlsym(nvml, "nvmlInit_v2"));
        auto handle = reinterpret_cast<Handle>(dlsym(nvml, "nvmlDeviceGetHandleByIndex_v2"));
        rates = reinterpret_cast<Rates>(dlsym(nvml, "nvmlDeviceGetUtilizationRates"));
        if (!init || !handle || !rates || init() != 0 || handle(0, &device) != 0) rates = nullptr;
    }
    float Percent() {
        if (sysfs) {
            std::FILE* f = std::fopen(sysfs_path.c_str(), "r");
            int value = -1;
            if (f) { if (std::fscanf(f, "%d", &value) != 1) value = -1; std::fclose(f); }
            return value < 0 ? -1.0f : float(value);
        }
        struct { unsigned gpu, memory; } u{};
        return rates && rates(device, &u) == 0 ? float(u.gpu) : -1.0f;
    }
private:
    using Rates = int (*)(void*, void*);
    bool sysfs = false;
    std::string sysfs_path;
    void* nvml = nullptr;
    void* device = nullptr;
    Rates rates = nullptr;
};

uint64_t ProcessTicks() { // utime + stime in clock ticks
    std::FILE* f = std::fopen("/proc/self/stat", "r");
    if (!f) return 0;
    char buffer[1024];
    const size_t n = std::fread(buffer, 1, sizeof(buffer) - 1, f);
    std::fclose(f);
    buffer[n] = 0;
    const char* p = std::strrchr(buffer, ')'); // the command name may contain spaces
    unsigned long long utime = 0, stime = 0;
    if (!p || std::sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) != 2)
        return 0;
    return utime + stime;
}

void Run(Device device) {
    GpuUsage gpu;
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    const long hz = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE);
    constexpr double GiB = 1024.0 * 1024.0 * 1024.0;
    uint64_t last_process = 0;
    auto last_wall = std::chrono::steady_clock::now();
    while (true) {
        Sample s;
        s.gpu_name = device.name;
        const uint64_t process = ProcessTicks();
        const auto wall = std::chrono::steady_clock::now();
        if (last_process && hz > 0) {
            const uint64_t wall_ticks = uint64_t(std::chrono::duration<double>(wall - last_wall).count() * double(hz));
            s.cpu_percent = CpuPercent(process - last_process, wall_ticks, cores);
        }
        last_process = process;
        last_wall = wall;
        if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
            unsigned long long size = 0, resident = 0;
            if (std::fscanf(f, "%llu %llu", &size, &resident) == 2) s.ram_used_gb = double(resident) * double(page) / GiB;
            std::fclose(f);
        }
        struct sysinfo info{};
        if (sysinfo(&info) == 0) s.ram_total_gb = double(info.totalram) * double(info.mem_unit) / GiB;
        if (device.can_report_memory && device.can_report_memory()) {
            s.vram_used_gb = double(device.memory_used()) / GiB;
            s.vram_total_gb = double(device.memory_budget()) / GiB;
        }
        s.gpu_percent = gpu.Percent();
        {
            std::scoped_lock lock{mutex};
            latest = std::move(s);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}
#endif

} // namespace

#ifndef _WIN32
extern "C" int64_t runtime_memory_pool_ram(uint64_t* file_bytes);
#endif

RamNow ReadRam() {
    RamNow ram;
#ifdef _WIN32
    constexpr unsigned long long MiB = 1024 * 1024;
    PROCESS_MEMORY_COUNTERS_EX process{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process),
                                sizeof(process))) {
        ram.process = static_cast<long long>(process.WorkingSetSize / MiB);
        ram.process_peak = static_cast<long long>(process.PeakWorkingSetSize / MiB);
        ram.process_private = static_cast<long long>(process.PrivateUsage / MiB);
    }
    MEMORYSTATUSEX system{.dwLength = sizeof(MEMORYSTATUSEX)};
    if (GlobalMemoryStatusEx(&system)) {
        ram.system_available = static_cast<long long>(system.ullAvailPhys / MiB);
        ram.system_total = static_cast<long long>(system.ullTotalPhys / MiB);
        ram.swap_free = static_cast<long long>(system.ullAvailPageFile / MiB);
        ram.swap_total = static_cast<long long>(system.ullTotalPageFile / MiB);
    }
#else
    // /proc lines read "Name:   12345 kB".
    const auto read_kb = [](const char* path, const char* const* names, long long* out, int n) {
        std::FILE* f = std::fopen(path, "r");
        if (!f) {
            return;
        }
        char line[256];
        while (std::fgets(line, sizeof(line), f)) {
            for (int i = 0; i < n; ++i) {
                const size_t len = std::strlen(names[i]);
                if (!std::strncmp(line, names[i], len) && line[len] == ':') {
                    out[i] = std::strtoll(line + len + 1, nullptr, 10) / 1024;
                }
            }
        }
        std::fclose(f);
    };
    static const char* const process_names[] = {"VmRSS", "VmHWM", "RssAnon", "RssFile"};
    long long process[4] = {-1, -1, -1, -1};
    read_kb("/proc/self/status", process_names, process, 4);
    ram.process = process[0];
    ram.process_peak = process[1];
    if (process[2] >= 0 && process[3] >= 0) {
        ram.own = process[2] + process[3];
    }
    uint64_t reserved = 0;
    if (const int64_t game = runtime_memory_pool_ram(&reserved); game >= 0) {
        ram.game_memory = game >> 20;
        ram.game_reserved = static_cast<long long>(reserved >> 20);
    }
    static const char* const system_names[] = {"MemAvailable", "MemTotal", "SwapFree",
                                               "SwapTotal"};
    long long system[4] = {-1, -1, -1, -1};
    read_kb("/proc/meminfo", system_names, system, 4);
    ram.system_available = system[0];
    ram.system_total = system[1];
    ram.swap_free = system[2];
    ram.swap_total = system[3];
#endif
    return ram;
}

std::string FormatRam(const RamNow& ram) {
    char text[320];
    int n = std::snprintf(text, sizeof(text), "process %lld MiB (peak %lld)", ram.process,
                          ram.process_peak);
    if (ram.process_private >= 0 && n > 0 && n < int(sizeof(text))) {
        n += std::snprintf(text + n, sizeof(text) - n, ", private %lld MiB", ram.process_private);
    }
    // Linux: game memory is mapped twice, so the process figure counts its pages up to twice.
    if (ram.own >= 0 && ram.game_memory >= 0 && n > 0 && n < int(sizeof(text))) {
        n += std::snprintf(text + n, sizeof(text) - n,
                           ", counted once %lld MiB (program %lld, game memory %lld of %lld)",
                           ram.own + ram.game_memory, ram.own, ram.game_memory, ram.game_reserved);
    }
    if (n > 0 && n < int(sizeof(text))) {
#ifdef _WIN32
        const char* swap = "commit";
#else
        const char* swap = "swap";
#endif
        std::snprintf(text + n, sizeof(text) - n,
                      "; system available %lld of %lld MiB, %s free %lld of %lld MiB",
                      ram.system_available, ram.system_total, swap, ram.swap_free,
                      ram.swap_total);
    }
    return text;
}

void Start(const Vulkan::Instance& instance) {
    // ponytail: never joined; a thread that ended while the game ran crashed in ntdll
    // (vk_pipeline_serialization.cpp, StopWarmUp). It sleeps between samples.
    std::call_once(started, [&] {
        Device device{.name = std::string(instance.GetModelName()),
                      .can_report_memory = [&instance] { return instance.CanReportMemoryUsage(); },
                      .memory_used = [&instance] { return uint64_t(instance.GetDeviceMemoryUsage()); },
                      .memory_budget = [&instance] { return uint64_t(instance.GetDeviceMemoryBudgetNow()); }};
        std::thread(Run, std::move(device)).detach();
    });
}

void Start(Device device) { // VKB
    std::call_once(started, [&] { std::thread(Run, std::move(device)).detach(); });
}

namespace {
std::atomic<const Vulkan::Instance*> report_instance{nullptr};
}

void StartRamWatch(bool line_every_5s) {
    // tlg (issue #149): RAM filled up within seconds and the game crashed between two 5 s stats
    // reports. Check twice a second and print at once when the process grew by 512 MiB since the
    // last line, or when the system is under 1 GiB available and lost another 256 MiB. Never
    // joined (see Start); two small file reads per check.
    static std::once_flag ram_watch_started;
    std::call_once(ram_watch_started, [line_every_5s] {
        std::thread([line_every_5s] {
            const auto start = std::chrono::steady_clock::now();
            RamNow last = ReadRam();
            unsigned checks = 0;
            while (true) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                const RamNow now = ReadRam();
                if (line_every_5s && ++checks % 10 == 0) {
                    std::printf("RAM stats: %s\n", FormatRam(now).c_str());
                    std::fflush(stdout);
                }
                // After a drop, measure the next rise from the lower point.
                last.process = (std::min)(last.process, now.process);
                const bool jump = now.process >= 0 && now.process - last.process >= 512;
                const bool low = now.system_available >= 0 && now.system_available < 1024 &&
                                 last.system_available - now.system_available >= 256;
                if (jump || low) {
                    const double seconds =
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
                            .count();
                    std::printf("RAM %s at %.1f s: process +%lld MiB since the last RAM line; %s\n",
                                jump ? "jump" : "low", seconds, now.process - last.process,
                                FormatRam(now).c_str());
                    std::fflush(stdout);
                    last = now;
                } else {
                    last.system_available = (std::max)(last.system_available, now.system_available);
                }
            }
        }).detach();
    });
}

void SetMemoryReportInstance(const Vulkan::Instance* instance) {
    report_instance.store(instance, std::memory_order_release);
    StartRamWatch(false);
    // tlg (issue #79, diagnostics): TLG_MEMORY_LINE_S=N prints the buffer arena pieces every N s.
    const char* env = std::getenv("TLG_MEMORY_LINE_S");
    const long seconds = env ? std::strtol(env, nullptr, 10) : 0;
    static std::once_flag line_started;
    if (seconds > 0) {
        std::call_once(line_started, [seconds] {
            std::thread([seconds] {
                while (true) {
                    std::this_thread::sleep_for(std::chrono::seconds(seconds));
                    std::printf("Memory now: %llu buffer arena pieces, %llu MiB filled, %llu "
                                "arenas reserving %llu MiB, %llu sparse binds\n",
                                static_cast<unsigned long long>(TlgStats::arena_backing_allocs.load(
                                    std::memory_order_relaxed)),
                                static_cast<unsigned long long>(TlgStats::arena_resident_bytes.load(
                                    std::memory_order_relaxed) >> 20),
                                static_cast<unsigned long long>(
                                    TlgStats::arena_live_count.load(std::memory_order_relaxed)),
                                static_cast<unsigned long long>(
                                    TlgStats::arena_live_bytes.load(std::memory_order_relaxed) >> 20),
                                static_cast<unsigned long long>(
                                    TlgStats::arena_binds_total.load(std::memory_order_relaxed)));
                    std::fflush(stdout);
                }
            }).detach();
        });
    }
}

void MemoryStopReport() {
    static std::atomic<bool> reported{false};
    if (reported.exchange(true)) {
        return;
    }
    const auto mib = [](unsigned long long bytes) { return bytes >> 20; };
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX process{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process),
                                sizeof(process))) {
        std::printf("Memory at stop: process private %llu MiB (peak %llu), working set %llu MiB "
                    "(peak %llu)\n",
                    mib(process.PrivateUsage), mib(process.PeakPagefileUsage),
                    mib(process.WorkingSetSize), mib(process.PeakWorkingSetSize));
    }
    MEMORYSTATUSEX system{.dwLength = sizeof(MEMORYSTATUSEX)};
    if (GlobalMemoryStatusEx(&system)) {
        std::printf("Memory at stop: system RAM free %llu of %llu MiB, commit free %llu of %llu "
                    "MiB, process address space free %llu MiB\n",
                    mib(system.ullAvailPhys), mib(system.ullTotalPhys),
                    mib(system.ullAvailPageFile), mib(system.ullTotalPageFile),
                    mib(system.ullAvailVirtual));
    }
#else
    if (std::FILE* f = std::fopen("/proc/self/status", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), f)) {
            if (!std::strncmp(line, "VmRSS:", 6) || !std::strncmp(line, "VmSize:", 7) ||
                !std::strncmp(line, "VmPeak:", 7) || !std::strncmp(line, "VmHWM:", 6)) {
                std::printf("Memory at stop: process %s", line);
            }
        }
        std::fclose(f);
    }
    struct sysinfo info {};
    if (sysinfo(&info) == 0) {
        const unsigned long long unit = info.mem_unit;
        std::printf("Memory at stop: system RAM free %llu of %llu MiB, swap free %llu of %llu "
                    "MiB\n",
                    mib(info.freeram * unit), mib(info.totalram * unit),
                    mib(info.freeswap * unit), mib(info.totalswap * unit));
    }
#endif
    if (const Vulkan::Instance* instance = report_instance.load(std::memory_order_acquire)) {
        const auto& props = instance->GetMemoryProperties();
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
        vmaGetHeapBudgets(instance->GetAllocator(), budgets);
        unsigned long long blocks = 0;
        for (uint32_t i = 0; i < props.memoryHeapCount; ++i) {
            const bool device_local = static_cast<bool>(props.memoryHeaps[i].flags &
                                                        vk::MemoryHeapFlagBits::eDeviceLocal);
            blocks += budgets[i].statistics.blockCount;
            std::printf("Memory at stop: Vulkan heap %u (%s, %llu MiB): driver says %llu MiB "
                        "used of %llu MiB allowed; allocator %llu MiB in %u blocks\n",
                        i, device_local ? "video memory" : "system memory",
                        mib(props.memoryHeaps[i].size), mib(budgets[i].usage),
                        mib(budgets[i].budget), mib(budgets[i].statistics.blockBytes),
                        budgets[i].statistics.blockCount);
        }
        const auto limits = instance->GetPhysicalDevice().getProperties().limits;
        const unsigned long long backing =
            TlgStats::arena_backing_allocs.load(std::memory_order_relaxed);
        std::printf("Memory at stop: %llu memory allocations (%llu allocator blocks + %llu "
                    "buffer arena pieces), driver allows %u\n",
                    blocks + backing, blocks, backing, limits.maxMemoryAllocationCount);
    }
    std::printf("Memory at stop: buffer arenas %llu alive reserving %llu MiB; "
                "%llu MiB filled; %llu sparse binds since the start\n",
                static_cast<unsigned long long>(
                    TlgStats::arena_live_count.load(std::memory_order_relaxed)),
                mib(TlgStats::arena_live_bytes.load(std::memory_order_relaxed)),
                mib(TlgStats::arena_resident_bytes.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(
                    TlgStats::arena_binds_total.load(std::memory_order_relaxed)));
    std::fflush(stdout);
}

Sample Latest() {
    std::scoped_lock lock{mutex};
    return latest;
}

} // namespace TlgPerfStats
