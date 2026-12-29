// SPDX-License-Identifier: GPL-2.0-or-later
// Linux (and other POSIX hosts): the few Win32 address-space calls native_a18_phantom.cpp uses, so that file builds unchanged on every
// host. Included only when _WIN32 is not defined; Windows keeps <windows.h>. Only what the A18 range/arena code needs is here:
//   VirtualQuery  - the region that holds an address: free (MEM_FREE) or taken (MEM_RESERVE for PROT_NONE mappings, else MEM_COMMIT),
//                   read from /proc/self/maps. One snapshot per forward scan: a query at or below the previous one on the same thread
//                   starts a new scan and reads the map again. A hole seen free can be gone a moment later, as on Windows; the caller
//                   already retries when the VirtualAlloc that follows fails.
//   VirtualAlloc  - MEM_RESERVE + PAGE_NOACCESS (address space only) or MEM_RESERVE | MEM_COMMIT + PAGE_READWRITE, at the given address
//                   and only there (MAP_FIXED_NOREPLACE): nullptr when any part of the range is taken. Other combinations return nullptr.
//   Sleep         - milliseconds.

#pragma once

#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define MEM_COMMIT 0x00001000u
#define MEM_RESERVE 0x00002000u
#define MEM_FREE 0x00010000u
#define PAGE_NOACCESS 0x01u
#define PAGE_READWRITE 0x04u

struct MEMORY_BASIC_INFORMATION {
    void* BaseAddress;
    void* AllocationBase;
    uint32_t AllocationProtect;
    size_t RegionSize;
    uint32_t State;
    uint32_t Protect;
    uint32_t Type;
};

namespace NativeWin32MemoryPosix {
struct Region {
    uint64_t start, end;
    bool reserved_only; // PROT_NONE ("---p"): address space without access
};
struct Snapshot {
    std::vector<Region> regions;
    uint64_t last_query = ~uint64_t{0};
};
inline Snapshot& ThreadSnapshot() {
    static thread_local Snapshot snapshot;
    return snapshot;
}
inline void ReadMaps(std::vector<Region>& regions) {
    regions.clear();
    if (std::FILE* f = std::fopen("/proc/self/maps", "r")) {
        char line[512];
        unsigned long long start = 0, end = 0;
        char perms[8] = {};
        while (std::fgets(line, sizeof(line), f) != nullptr) {
            if (std::sscanf(line, "%llx-%llx %7s", &start, &end, perms) == 3) {
                regions.push_back({start, end, perms[0] == '-' && perms[1] == '-' && perms[2] == '-'});
            }
        }
        std::fclose(f);
    }
}
} // namespace NativeWin32MemoryPosix

/// The region holding `address` (see the top of this file). 0 above the 47-bit user range, as Windows returns 0 past its user range.
inline size_t VirtualQuery(const void* address, MEMORY_BASIC_INFORMATION* info, size_t) {
    constexpr uint64_t UserEnd = 1ull << 47;
    const uint64_t at = reinterpret_cast<uint64_t>(address) & ~uint64_t{0xfff};
    if (at >= UserEnd) {
        return 0;
    }
    auto& snapshot = NativeWin32MemoryPosix::ThreadSnapshot();
    if (at <= snapshot.last_query || snapshot.regions.empty()) {
        NativeWin32MemoryPosix::ReadMaps(snapshot.regions);
    }
    snapshot.last_query = at;
    *info = {};
    uint64_t next_taken = UserEnd;
    for (const auto& region : snapshot.regions) {
        if (at < region.start) {
            next_taken = region.start;
            break;
        }
        if (at < region.end) {
            info->BaseAddress = info->AllocationBase = reinterpret_cast<void*>(region.start);
            info->RegionSize = region.end - region.start;
            info->State = region.reserved_only ? MEM_RESERVE : MEM_COMMIT;
            info->Protect = info->AllocationProtect = region.reserved_only ? PAGE_NOACCESS : PAGE_READWRITE;
            return sizeof(*info);
        }
    }
    info->BaseAddress = reinterpret_cast<void*>(at);
    info->RegionSize = next_taken - at;
    info->State = MEM_FREE;
    info->Protect = PAGE_NOACCESS;
    return sizeof(*info);
}

/// Address space at exactly `address` (see the top of this file); nullptr when it is not free or the request is not one of the two forms.
inline void* VirtualAlloc(void* address, size_t size, uint32_t type, uint32_t protect) {
    int prot = 0, flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    if (type == MEM_RESERVE && protect == PAGE_NOACCESS) {
        prot = PROT_NONE, flags |= MAP_NORESERVE;
    } else if (type == (MEM_RESERVE | MEM_COMMIT) && protect == PAGE_READWRITE) {
        prot = PROT_READ | PROT_WRITE;
    } else {
        return nullptr;
    }
    void* result = mmap(address, size, prot, flags, -1, 0);
    if (result == MAP_FAILED) {
        return nullptr;
    }
    if (address != nullptr && result != address) { // a kernel older than 4.17 takes MAP_FIXED_NOREPLACE as a hint only
        munmap(result, size);
        return nullptr;
    }
    return result;
}

inline void Sleep(uint32_t milliseconds) {
    usleep(static_cast<useconds_t>(milliseconds) * 1000);
}
