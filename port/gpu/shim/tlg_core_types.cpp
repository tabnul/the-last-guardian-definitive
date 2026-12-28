// SPDX-License-Identifier: GPL-2.0-or-later
// tlg (issue #169): see tlg_core_types.h.

#include "tlg_core_types.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fstream>
#include <sched.h>
#include <sstream>
#endif

namespace TlgCoreTypes {
namespace {

constexpr unsigned MaxLogical = 256;
constexpr const char* RoleNames[RoleCount] = {"GPU thread", "recorder", "draw prep",
                                              "game threads (at write faults)"};

// Logical processor -> 1 fast core, 0 slow core, -1 unknown.
struct Layout {
    signed char fast[MaxLogical];
    unsigned fast_count = 0, slow_count = 0;
    bool hybrid = false;
    bool single_group = true; // Windows: the busy figures cover group 0 only
};

std::atomic<std::uint64_t> samples[RoleCount];
std::atomic<std::uint64_t> fast_samples[RoleCount];

#ifdef _WIN32
unsigned Index(unsigned group, unsigned number) {
    return group * 64 + number;
}

Layout ReadLayout() {
    Layout l;
    for (auto& f : l.fast) {
        f = -1;
    }
    ULONG length = 0;
    GetSystemCpuSetInformation(nullptr, 0, &length, GetCurrentProcess(), 0);
    if (!length) {
        return l;
    }
    std::vector<char> buffer(length);
    if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()),
                                    length, &length, GetCurrentProcess(), 0)) {
        return l;
    }
    // EfficiencyClass: higher is faster; on CPUs with one core type every set has the same.
    struct Set {
        unsigned index;
        unsigned char efficiency;
    };
    std::vector<Set> sets;
    unsigned char top = 0, bottom = 255;
    for (size_t offset = 0; offset < length;) {
        const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
        if (!info->Size) {
            break;
        }
        if (info->Type == CpuSetInformation) {
            const unsigned index = Index(info->CpuSet.Group, info->CpuSet.LogicalProcessorIndex);
            if (index < MaxLogical) {
                sets.push_back({index, info->CpuSet.EfficiencyClass});
                top = (std::max)(top, info->CpuSet.EfficiencyClass);
                bottom = (std::min)(bottom, info->CpuSet.EfficiencyClass);
            }
            l.single_group &= info->CpuSet.Group == 0;
        }
        offset += info->Size;
    }
    if (sets.empty() || top == bottom) {
        return l;
    }
    l.hybrid = true;
    for (const auto& s : sets) {
        const bool fast = s.efficiency == top;
        l.fast[s.index] = fast ? 1 : 0;
        ++(fast ? l.fast_count : l.slow_count);
    }
    return l;
}

int CurrentLogical() {
    PROCESSOR_NUMBER number;
    GetCurrentProcessorNumberEx(&number);
    return int(Index(number.Group, number.Number));
}

// Per logical processor (group 0): idle and total time, 100 ns units.
struct Times {
    std::vector<std::uint64_t> idle, total;
};

Times ReadTimes() {
    struct Entry { // SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION
        LARGE_INTEGER idle, kernel, user, dpc, interrupt;
        ULONG interrupts;
    };
    using Query = LONG(WINAPI*)(int, void*, ULONG, ULONG*);
    static const Query query = [] {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<Query>(
                           reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQuerySystemInformation")))
                     : nullptr;
    }();
    Times t;
    if (!query) {
        return t;
    }
    std::vector<Entry> entries(64);
    ULONG returned = 0;
    if (query(8 /* SystemProcessorPerformanceInformation */, entries.data(),
              ULONG(entries.size() * sizeof(Entry)), &returned) != 0) {
        return t;
    }
    entries.resize(returned / sizeof(Entry));
    for (const auto& e : entries) {
        // Kernel time includes idle time.
        t.idle.push_back(std::uint64_t(e.idle.QuadPart));
        t.total.push_back(std::uint64_t(e.kernel.QuadPart + e.user.QuadPart));
    }
    return t;
}
#else
// "0-15" or "0-3,8-11": the logical processors in a sysfs list.
std::vector<unsigned> ReadList(const char* path) {
    std::vector<unsigned> out;
    std::ifstream file{path};
    std::string text;
    if (!std::getline(file, text)) {
        return out;
    }
    std::stringstream parts{text};
    for (std::string part; std::getline(parts, part, ',');) {
        unsigned first = 0, last = 0;
        const int read = std::sscanf(part.c_str(), "%u-%u", &first, &last);
        if (read < 1) {
            continue;
        }
        if (read == 1) {
            last = first;
        }
        for (unsigned cpu = first; cpu <= last && cpu < MaxLogical; ++cpu) {
            out.push_back(cpu);
        }
    }
    return out;
}

Layout ReadLayout() {
    Layout l;
    for (auto& f : l.fast) {
        f = -1;
    }
    // Intel hybrid CPUs on Linux: one PMU per core type.
    const auto fast = ReadList("/sys/devices/cpu_core/cpus");
    const auto slow = ReadList("/sys/devices/cpu_atom/cpus");
    if (fast.empty() || slow.empty()) {
        return l;
    }
    l.hybrid = true;
    for (const unsigned cpu : fast) {
        l.fast[cpu] = 1;
        ++l.fast_count;
    }
    for (const unsigned cpu : slow) {
        l.fast[cpu] = 0;
        ++l.slow_count;
    }
    return l;
}

int CurrentLogical() {
    return sched_getcpu();
}

struct Times {
    std::vector<std::uint64_t> idle, total;
};

Times ReadTimes() {
    Times t;
    std::ifstream file{"/proc/stat"};
    for (std::string line; std::getline(file, line);) {
        // Per-CPU lines only ("cpu0 ..."), not the "cpu  ..." total.
        if (line.size() < 4 || line.compare(0, 3, "cpu") != 0 || line[3] < '0' || line[3] > '9') {
            continue;
        }
        unsigned cpu = 0;
        unsigned long long v[8] = {};
        // cpuN user nice system idle iowait irq softirq steal
        if (std::sscanf(line.c_str(), "cpu%u %llu %llu %llu %llu %llu %llu %llu %llu", &cpu, &v[0],
                        &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) < 5) {
            continue;
        }
        if (cpu >= MaxLogical) {
            continue;
        }
        if (t.idle.size() <= cpu) {
            t.idle.resize(cpu + 1);
            t.total.resize(cpu + 1);
        }
        t.idle[cpu] = v[3] + v[4];
        t.total[cpu] = v[0] + v[1] + v[2] + v[3] + v[4] + v[5] + v[6] + v[7];
    }
    return t;
}
#endif

const Layout layout = ReadLayout();

} // namespace

void Sample(Role role) {
    if (!layout.hybrid) {
        return;
    }
    thread_local unsigned calls = 0;
    if (calls++ & 7) {
        return;
    }
    const int logical = CurrentLogical();
    if (logical < 0 || logical >= int(MaxLogical) || layout.fast[logical] < 0) {
        return;
    }
    samples[role].fetch_add(1, std::memory_order_relaxed);
    if (layout.fast[logical] > 0) {
        fast_samples[role].fetch_add(1, std::memory_order_relaxed);
    }
}

std::string TakeWindowLine() {
    if (!layout.hybrid) {
        return {};
    }
    std::string out;
    char part[256];
    static bool first = true;
    if (first) {
        first = false;
        std::snprintf(part, sizeof(part),
                      "CPU core types: %u logical processors on performance cores, %u on "
                      "efficiency cores; Windows/Linux places our threads (none pinned)\n",
                      layout.fast_count, layout.slow_count);
        out += part;
    }
    out += "CPU core types: on performance cores:";
    for (unsigned r = 0; r < RoleCount; ++r) {
        const std::uint64_t n = samples[r].exchange(0, std::memory_order_relaxed);
        const std::uint64_t fast = fast_samples[r].exchange(0, std::memory_order_relaxed);
        if (n) {
            std::snprintf(part, sizeof(part), "%s %s %.0f%% (%llu samples)", r ? "," : "",
                          RoleNames[r], fast * 100.0 / n, static_cast<unsigned long long>(n));
        } else {
            std::snprintf(part, sizeof(part), "%s %s n/a", r ? "," : "", RoleNames[r]);
        }
        out += part;
    }
    // System-wide busy share per core type since the last window (other programs included).
    static Times last;
    Times now = ReadTimes();
    double busy[2] = {}, total[2] = {};
    const bool comparable = layout.single_group && !last.total.empty() &&
                            last.total.size() == now.total.size();
    if (comparable) {
        for (size_t cpu = 0; cpu < now.total.size() && cpu < MaxLogical; ++cpu) {
            const int fast = layout.fast[cpu];
            if (fast < 0 || now.total[cpu] < last.total[cpu] || now.idle[cpu] < last.idle[cpu]) {
                continue;
            }
            const double all = double(now.total[cpu] - last.total[cpu]);
            const double idle = double(now.idle[cpu] - last.idle[cpu]);
            total[fast] += all;
            busy[fast] += all > idle ? all - idle : 0.0;
        }
    }
    if (total[0] > 0.0 && total[1] > 0.0) {
        std::snprintf(part, sizeof(part),
                      "; system busy: performance cores %.0f%%, efficiency cores %.0f%%",
                      busy[1] * 100.0 / total[1], busy[0] * 100.0 / total[0]);
        out += part;
    }
    last = std::move(now);
    return out;
}

} // namespace TlgCoreTypes
