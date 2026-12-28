// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A18 step 2: the address range of address-less textures (see native_a18_phantom.h).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include "native/native_win32_memory_posix.h"
#endif

#include <algorithm>
#include <vector>
#include <atomic>
#include <cstdlib>
#include <map>
#include <mutex>
#include <unordered_map>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_a18_phantom.h"
#include "native/native_c_path.h"
#include "native/shadps4/core/guest_heap.h"

extern "C" void* runtime_texture_window(size_t* size); // src/runtime_memory.c

namespace VkbVulkan::GpuPool {
void* CommitArena(u64 at, u64 bytes); // vk_host_import.cpp: the arena as our GPU memory where the guest pool is (Linux GPU pool); null elsewhere
}

namespace Core::A18 {
namespace {

constexpr u64 RangeBytes = 32ull << 30; // 32 GB of address space, nothing committed
std::once_flag reserve_once;
u64 range_base = 0, range_end = 0;
std::mutex mutex;
std::map<u64, u64> free_blocks;             // address -> size
std::unordered_map<u64, u64> live_blocks;   // address -> size
u64 live_bytes = 0, peak_bytes = 0;
std::atomic<u64> c_allocs{0}, c_frees{0}, c_full{0}, c_memsets{0}, c_payloads{0}, c_payload_bytes{0}, c_payload_short{0}, c_uploads{0},
    c_unmatched{0}, c_refused{0};
std::atomic<u64> c_stage[5]{};
std::atomic<u64> c_reason[11]{};
constexpr const char* ReasonNames[11] = {"array", "cube", "samples", "uav_bind", "external", "initial_data", "volume_or_1d", "array_or_cube_taken", "volume_taken", "target_taken", "buffer_taken"};
thread_local bool t_file_texture = false;
thread_local bool t_phantom_next = false;
thread_local bool t_phantom_target = false;
thread_local bool t_phantom_buffer = false;
std::atomic<u64> c_buffer_loads{0}, c_buffer_load_bytes{0}, c_buffer_load_failed{0}, c_buffer_load_missed{0}, c_reads_sync{0}, c_reads_async{0}, c_reads_bytes{0};

} // namespace
int NoGuestLevel();
namespace {
u64 arena_base = 0, arena_end = 0;
std::map<u64, u64> arena_free;           // address -> size
std::unordered_map<u64, u64> arena_live; // address -> size
u64 arena_live_bytes = 0, arena_peak_bytes = 0;
std::atomic<u64> c_arena_allocs{0}, c_arena_frees{0}, c_arena_full{0};
constexpr u64 ArenaMaxBytes = 2ull << 30;

/// Reserves the range below 1 TB (a T# base holds 40 bits): the free hole the process has there (VirtualQuery) with the highest start, up to 32 GB of it
/// (at least 4 GB, else the largest hole of 1 GB or more). The emulator reserves most of the guest space, so fixed bases are not free.
bool TryReserve(u64& best_base, u64& best_size) {
    best_base = 0, best_size = 0;
    u64 big_base = 0, big_size = 0;
    MEMORY_BASIC_INFORMATION info{};
    for (u64 at = 0x10000; at < (1ull << 40) && VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof(info)) != 0;
         at = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize) {
        if (info.State != MEM_FREE) {
            continue;
        }
        const u64 start = (reinterpret_cast<u64>(info.BaseAddress) + 0xffff) & ~u64{0xffff};
        const u64 end = std::min<u64>(reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize, 1ull << 40) & ~u64{0xffff};
        if (end > start && end - start >= (4ull << 30)) {
            best_base = start, best_size = end - start; // the last (highest) hole wins
        }
        if (end > start && end - start >= (1ull << 30) && end - start > big_size) {
            big_base = start, big_size = end - start; // else the largest of 1 GB or more (2026-12-01: this build leaves no 4 GB hole; the largest is ~3.8 GB)
        }
    }
    if (best_size == 0) {
        best_base = big_base, best_size = big_size;
    }
    // Windows: the runtime set the range aside at the start (runtime_memory.c); the search is for Linux and for a window already in use
    size_t window_size = 0;
    void* const window = runtime_texture_window(&window_size);
    if (window != nullptr || best_size != 0) {
        const u64 size = window != nullptr ? window_size : std::min(best_size, RangeBytes);
        const u64 base = best_base + best_size - size; // the top of the hole
        if (void* p = window != nullptr ? window : VirtualAlloc(reinterpret_cast<void*>(base), size, MEM_RESERVE, PAGE_NOACCESS); p != nullptr) {
            range_base = reinterpret_cast<u64>(p);
            range_end = range_base + size;
            free_blocks[range_base] = range_end - range_base;
            if (NoGuestLevel() >= 5) {
                // level 5 / 6: the arena (host memory we own, committed) in the largest free hole left below 1 TB, up to 2 GB
                u64 hole_base = 0, hole_size = 0;
                for (u64 at = 0x10000; at < (1ull << 40) && VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof(info)) != 0;
                     at = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize) {
                    if (info.State != MEM_FREE) {
                        continue;
                    }
                    const u64 hs = (reinterpret_cast<u64>(info.BaseAddress) + 0xffff) & ~u64{0xffff};
                    const u64 he = std::min<u64>(reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize, 1ull << 40) & ~u64{0xffff};
                    if (he > hs && he - hs > hole_size) {
                        hole_base = hs, hole_size = he - hs;
                    }
                }
                const u64 arena = std::min<u64>(ArenaMaxBytes, hole_size) & ~u64{0xffff};
                if (arena >= (256ull << 20)) {
                    // where the guest pool is GPU memory (Linux GPU pool) the arena must be too: the GPU reads it through windows into its own memory
                    void* a = VkbVulkan::GpuPool::CommitArena(hole_base, arena);
                    if (a == nullptr) {
                        a = VirtualAlloc(reinterpret_cast<void*>(hole_base), arena, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                    }
                    if (a != nullptr) {
                        arena_base = reinterpret_cast<u64>(a);
                        arena_end = arena_base + arena;
                        arena_free[arena_base] = arena;
                        // engine memory now: the backend's pointer checks (guest_heap.h) accept it (level 7 puts shader blocks and engine objects here)
                        Core::g_guest_heap.own_low = arena_base;
                        Core::g_guest_heap.own_high = arena_end;
                        LOG_INFO(Render_Vulkan, "A18: arena {:#x}..{:#x} committed ({} MB)", arena_base, arena_end, arena >> 20);
                    }
                }
            }
            LOG_INFO(Render_Vulkan, "A18: address-less texture range {:#x}..{:#x} reserved (nothing committed)", range_base, range_end);
            return true;
        }
    }
    return false;
}
/// The range (and the arena): tried again with a fresh scan when the reservation fails (at level 7 the first allocation comes early in the start, while
/// other threads still reserve address space: a hole seen free can be gone a moment later)
void Reserve() {
    u64 best_base = 0, best_size = 0;
    for (int attempt = 0; attempt < 16; ++attempt) {
        if (TryReserve(best_base, best_size)) {
            return;
        }
        Sleep(2);
    }
    MEMORY_BASIC_INFORMATION info{};
    TLG_RARE("a18_no_range", "no free hole of 4 GB below 1 TB: textures keep their guest memory");
    LOG_ERROR(Render_Vulkan, "A18: no free hole of 4 GB or more below 1 TB (largest high hole {:#x} + {:#x}): textures keep their guest memory", best_base, best_size);
    // the free holes below 1 TB, largest first (debug: why the range could not be had)
    std::vector<std::pair<u64, u64>> holes;
    for (u64 at = 0x10000; at < (1ull << 40) && VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof(info)) != 0;
         at = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize) {
        if (info.State == MEM_FREE && info.RegionSize >= (64ull << 20)) {
            holes.push_back({info.RegionSize, reinterpret_cast<u64>(info.BaseAddress)});
        }
    }
    std::sort(holes.rbegin(), holes.rend());
    for (size_t i = 0; i < holes.size() && i < 8; ++i) {
        LOG_ERROR(Render_Vulkan, "A18: free hole {:#x} + {:#x} ({} MB)", holes[i].second, holes[i].first, holes[i].first >> 20);
    }
}

} // namespace

int NoGuestLevel() {
    static const int level = [] {
        const char* e = std::getenv("TLG_VKB_A18_NO_GUEST");
        // default 7 since 2026-12-01 (owner: on by default, failures logged as rare events a18_*); TLG_VKB_A18_NO_GUEST=0 turns it off
        if (e == nullptr || e[0] == ' ') {
            return 7;
        }
        return e[0] >= '1' && e[0] <= '9' ? e[0] - '0' : 0;
    }();
    return level;
}
bool NoGuestOn() {
    return NoGuestLevel() >= 1;
}

u64 ArenaAlloc(u64 size, u64 alignment) {
    std::call_once(reserve_once, Reserve);
    if (arena_base == 0 || size == 0) {
        return 0;
    }
    const u64 align = std::max<u64>(alignment, 64);
    const u64 bytes = (size + 63) & ~u64{63};
    std::scoped_lock lock{mutex};
    for (auto it = arena_free.begin(); it != arena_free.end(); ++it) {
        const u64 start = (it->first + align - 1) & ~(align - 1);
        const u64 end = it->first + it->second;
        if (start + bytes > end) {
            continue;
        }
        const u64 block = it->first;
        arena_free.erase(it);
        if (start > block) {
            arena_free[block] = start - block;
        }
        if (start + bytes < end) {
            arena_free[start + bytes] = end - (start + bytes);
        }
        arena_live[start] = bytes;
        arena_live_bytes += bytes;
        arena_peak_bytes = std::max(arena_peak_bytes, arena_live_bytes);
        c_arena_allocs.fetch_add(1, std::memory_order_relaxed);
        return start;
    }
    c_arena_full.fetch_add(1, std::memory_order_relaxed);
    TLG_RARE("a18_arena_full", "own arena full: {:#x} bytes (align {:#x}) not placed, live {:#x}", size, alignment, arena_live_bytes);
    return 0;
}
bool ArenaFree(u64 address) {
    if (arena_base == 0 || address < arena_base || address >= arena_end) {
        return false;
    }
    std::scoped_lock lock{mutex};
    const auto live = arena_live.find(address);
    if (live == arena_live.end()) {
        return true;
    }
    u64 start = address, size = live->second;
    arena_live_bytes -= size;
    arena_live.erase(live);
    if (auto next = arena_free.find(start + size); next != arena_free.end()) {
        size += next->second;
        arena_free.erase(next);
    }
    if (auto prev = arena_free.lower_bound(start); prev != arena_free.begin()) {
        --prev;
        if (prev->first + prev->second == start) {
            start = prev->first;
            size += prev->second;
            arena_free.erase(prev);
        }
    }
    arena_free[start] = size;
    c_arena_frees.fetch_add(1, std::memory_order_relaxed);
    return true;
}
std::atomic<u64> c_arena_site[2]{};
bool ArenaSite(u64 caller) {
    switch (caller) {
    case 0x0246e2eb: case 0x0246e39e:                                                 // JsDevice_CreateBuffer (garlic / onion)
    case 0x02499438: case 0x024988b3: case 0x024988e6: case 0x0249890a: case 0x02497e98: // JsTexture2D_Initialize (garlic)
    case 0x02499463: case 0x02497ecb:                                                 // (its other garlic / onion surfaces)
    case 0x02476ff3:                                                                  // JsTexture3D_Initialize
        return true;
    default:
        return false;
    }
}
void CountArenaSite(u32 which) {
    c_arena_site[which & 1].fetch_add(1, std::memory_order_relaxed);
}
bool Level7Site(u64 caller) {
    static const std::vector<u64> skip = [] { // debug: TLG_A18_L7_SKIP=<hex>,<hex>,... callers kept in PS4 memory at level 7
        std::vector<u64> out;
        if (const char* e = std::getenv("TLG_A18_L7_SKIP")) {
            for (const char* p = e; *p != 0;) {
                char* end = nullptr;
                const u64 v = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                out.push_back(v);
                p = (*end == ',' || *end == '+') ? end + 1 : end; // '+' too: the run scripts split their switch list on commas
            }
        }
        return out;
    }();
    return std::find(skip.begin(), skip.end(), caller) == skip.end();
}
bool ArenaRange(u64& base, u64& bytes) {
    if (arena_base == 0) {
        return false;
    }
    base = arena_base;
    bytes = arena_end - arena_base;
    return true;
}

bool IsPhantom(u64 address) {
    return range_base != 0 && address >= range_base && address < range_end;
}

u64 PhantomAlloc(u64 size, u64 alignment) {
    std::call_once(reserve_once, Reserve);
    if (range_base == 0 || size == 0) {
        return 0;
    }
    const u64 align = std::max<u64>(alignment, 256);
    const u64 bytes = (size + 255) & ~u64{255};
    std::scoped_lock lock{mutex};
    for (auto it = free_blocks.begin(); it != free_blocks.end(); ++it) {
        const u64 start = (it->first + align - 1) & ~(align - 1);
        const u64 end = it->first + it->second;
        if (start + bytes > end) {
            continue;
        }
        const u64 block = it->first;
        free_blocks.erase(it);
        if (start > block) {
            free_blocks[block] = start - block;
        }
        if (start + bytes < end) {
            free_blocks[start + bytes] = end - (start + bytes);
        }
        live_blocks[start] = bytes;
        live_bytes += bytes;
        peak_bytes = std::max(peak_bytes, live_bytes);
        c_allocs.fetch_add(1, std::memory_order_relaxed);
        return start;
    }
    c_full.fetch_add(1, std::memory_order_relaxed);
    TLG_RARE("a18_texture_range_full", "address-less texture range full ({:#x} bytes asked)", size);
    return 0;
}

bool PhantomFree(u64 address) {
    if (!IsPhantom(address)) {
        return false;
    }
    std::scoped_lock lock{mutex};
    const auto live = live_blocks.find(address);
    if (live == live_blocks.end()) {
        return true; // ours, already free (a double free is the engine's bug; nothing to undo)
    }
    u64 start = address, size = live->second;
    live_bytes -= size;
    live_blocks.erase(live);
    // coalesce with the neighbours
    if (auto next = free_blocks.find(start + size); next != free_blocks.end()) {
        size += next->second;
        free_blocks.erase(next);
    }
    if (auto prev = free_blocks.lower_bound(start); prev != free_blocks.begin()) {
        --prev;
        if (prev->first + prev->second == start) {
            start = prev->first;
            size += prev->second;
            free_blocks.erase(prev);
        }
    }
    free_blocks[start] = size;
    c_frees.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void SetFileTexture(bool on) {
    t_file_texture = on;
}
bool FileTexture() {
    return t_file_texture;
}
void SetPhantomNext(bool on) {
    t_phantom_next = on;
}
bool TakePhantomNext() {
    const bool was = t_phantom_next;
    t_phantom_next = false;
    return was;
}

void SetPhantomTargetNext(bool on) {
    t_phantom_target = on;
}
bool TakePhantomTarget(u64 caller) {
    if (!t_phantom_target || (caller != 0x02499438 && caller != 0x024988b3 && !(caller == 0x02497e98 && NoGuestLevel() >= 6))) {
        return false;
    }
    t_phantom_target = false;
    return true;
}

void SetPhantomBufferNext(bool on) {
    t_phantom_buffer = on;
}
bool TakePhantomBuffer(u64 caller) {
    if (!t_phantom_buffer || caller != 0x0246e2eb) {
        return false;
    }
    t_phantom_buffer = false;
    return true;
}
void CountBufferLoad(u64 bytes, bool ok) {
    if (bytes == 0 && !ok) {
        c_buffer_load_missed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    (ok ? c_buffer_loads : c_buffer_load_failed).fetch_add(1, std::memory_order_relaxed);
    if (!ok) {
        TLG_RARE("a18_buffer_load_failed", "file buffer load into our memory failed ({:#x} bytes)", bytes);
    }
    c_buffer_load_bytes.fetch_add(ok ? bytes : 0, std::memory_order_relaxed);
}
void CountRedirectedRead(bool async, u64 bytes) {
    (async ? c_reads_async : c_reads_sync).fetch_add(1, std::memory_order_relaxed);
    c_reads_bytes.fetch_add(bytes, std::memory_order_relaxed);
}

void CountStage(int stage) {
    c_stage[stage].fetch_add(1, std::memory_order_relaxed);
}
void CountReason(int reason) {
    c_reason[reason].fetch_add(1, std::memory_order_relaxed);
}
void CountMemsetSkipped() {
    c_memsets.fetch_add(1, std::memory_order_relaxed);
}
void CountPayload(u64 bytes, bool whole) {
    c_payloads.fetch_add(1, std::memory_order_relaxed);
    c_payload_bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (!whole) {
        c_payload_short.fetch_add(1, std::memory_order_relaxed);
    }
}
void CountUpload(bool matched) {
    (matched ? c_uploads : c_unmatched).fetch_add(1, std::memory_order_relaxed);
    if (!matched) {
        TLG_RARE("a18_upload_unmatched", "address-less texture upload with no payload");
    }
}
void CountGuestReadRefused(const std::string& what) {
    c_refused.fetch_add(1, std::memory_order_relaxed);
    TLG_RARE("a18_guest_read_refused", "a guest read of an address-less texture was refused: {}", what);
}

namespace {
struct CensusSite {
    u64 count = 0, bytes = 0, live_count = 0, live_bytes = 0;
    u32 which = 0;
    u64 types = 0;
};
std::mutex census_mutex;
std::unordered_map<u64, CensusSite> census_sites;                 // caller (ghidra address) -> totals
std::unordered_map<u64, std::pair<u64, u64>> census_live;         // address -> caller, size
bool CensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_A18_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
} // namespace

void CensusAlloc(u32 which, u64 caller, u64 address, u64 size, u64 type) {
    if (!CensusOn() || address == 0) {
        return;
    }
    std::scoped_lock lock{census_mutex};
    auto& s = census_sites[caller];
    s.which = which;
    s.count += 1, s.bytes += size, s.live_count += 1, s.live_bytes += size;
    s.types |= 1ull << (type & 63);
    census_live[address] = {caller, size};
}
void CensusRetag(u64 address, u64 key) {
    if (!CensusOn()) {
        return;
    }
    std::scoped_lock lock{census_mutex};
    if (const auto it = census_live.find(address); it != census_live.end() && it->second.first != key) {
        auto& old = census_sites[it->second.first];
        const u64 size = it->second.second;
        old.count -= 1, old.bytes -= size, old.live_count -= 1, old.live_bytes -= size;
        auto& s = census_sites[key];
        s.which = old.which;
        s.count += 1, s.bytes += size, s.live_count += 1, s.live_bytes += size;
        it->second.first = key;
    }
}
void CensusFree(u64 address) {
    if (!CensusOn()) {
        return;
    }
    std::scoped_lock lock{census_mutex};
    if (const auto it = census_live.find(address); it != census_live.end()) {
        auto& s = census_sites[it->second.first];
        s.live_count -= 1, s.live_bytes -= it->second.second;
        census_live.erase(it);
    }
}

nlohmann::json Report() {
    nlohmann::json out;
    out["on"] = NoGuestOn();
    std::scoped_lock lock{mutex};
    out["range"] = {range_base, range_end};
    out["textures"] = {{"made", c_allocs.load()}, {"freed", c_frees.load()}, {"live", live_blocks.size()}, {"range_full", c_full.load()}};
    out["guest_bytes_saved"] = {{"live", live_bytes}, {"peak", peak_bytes}};
    out["zero_fills_skipped"] = c_memsets.load();
    out["stages"] = {c_stage[0].load(), c_stage[1].load(), c_stage[2].load(), c_stage[3].load(), c_stage[4].load()};
    out["level"] = NoGuestLevel();
    for (int i = 0; i < 11; ++i) {
        out["not_plain_2d"][ReasonNames[i]] = c_reason[i].load();
    }
    out["payload_reads"] = {{"reads", c_payloads.load()}, {"bytes", c_payload_bytes.load()}, {"short", c_payload_short.load()}};
    out["uploads"] = {{"from_payload", c_uploads.load()}, {"unmatched", c_unmatched.load()}, {"guest_reads_refused", c_refused.load()}};
    out["arena"] = {{"range", {arena_base, arena_end}}, {"level6_garlic", c_arena_site[0].load()}, {"level6_onion", c_arena_site[1].load()}, {"allocs", c_arena_allocs.load()}, {"frees", c_arena_frees.load()}, {"full", c_arena_full.load()},
                    {"live_bytes", arena_live_bytes}, {"peak_bytes", arena_peak_bytes}, {"live", arena_live.size()}};
    out["buffers"] = {{"redirected_reads", {{"sync", c_reads_sync.load()}, {"async", c_reads_async.load()}, {"bytes", c_reads_bytes.load()}}},
                      {"device_loads", c_buffer_loads.load()}, {"device_load_bytes", c_buffer_load_bytes.load()}, {"load_failed", c_buffer_load_failed.load()},
                      {"reads_into_no_buffer", c_buffer_load_missed.load()}};
    if (CensusOn()) {
        std::scoped_lock census_lock{census_mutex};
        std::vector<std::pair<u64, CensusSite>> sites(census_sites.begin(), census_sites.end());
        std::sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) { return a.second.live_bytes > b.second.live_bytes; });
        u64 live[2]{}, total[2]{};
        for (const auto& [caller, s] : sites) {
            live[s.which & 1] += s.live_bytes, total[s.which & 1] += s.bytes;
        }
        out["census"]["live_bytes"] = {{"garlic", live[0]}, {"onion", live[1]}};
        out["census"]["allocated_bytes"] = {{"garlic", total[0]}, {"onion", total[1]}};
        for (size_t i = 0; i < sites.size() && i < 60; ++i) {
            const auto& [caller, s] = sites[i];
            out["census"]["sites"].push_back({{"caller", fmt::format("{:#x}", caller)}, {"heap", s.which == 0 ? "garlic" : "onion"}, {"count", s.count},
                                              {"bytes", s.bytes}, {"live_count", s.live_count}, {"live_bytes", s.live_bytes}, {"types", s.types}});
        }
    }
    return out;
}

} // namespace Core::A18
