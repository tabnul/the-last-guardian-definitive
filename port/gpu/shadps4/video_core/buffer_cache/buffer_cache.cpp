// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "tlg_freeze.h"
#include <chrono>
#include <array>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <magic_enum/magic_enum.hpp>
#include "tlg_copy.h"
#include "tlg_perf_stats.h"
#include "tlg_settings.h"
#include "tlg_toggles.h"
#include "tlg_command_diag.h"
#include "tlg_readback_reuse.h"
#include "tlg_dirty_page_diag.h"
#include "tlg_readback_window.h"
#include "common/alignment.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#include <vk_mem_alloc.h>

extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);

namespace VideoCore {

// tlg: TLG_WRITE_ATTRIB=1 measures how much of a readback the GPU really changed. A range is
// marked GPU-modified because a shader may write it, not because it did, so part of every
// download reads back byte for byte what guest memory already held. The gap between the bytes
// we copy and the bytes that differ is the ceiling for skipping downloads altogether
// (companion to the stale skip below). Measured only on the requested copies, not the hot
// prefetch ones, which are written page by page under the region lock.
static void NoteDownloadChanged(VAddr dst_addr, const u8* src, u64 size) {
    if (!TlgStats::write_attrib) {
        return;
    }
    static thread_local std::vector<u8> before;
    before.resize(size);
    if (!runtime_memory_read_backing(dst_addr, before.data(), size)) {
        return;
    }
    u64 changed = 0;
    for (u64 i = 0; i < size; ++i) {
        changed += before[i] != src[i];
    }
    TlgStats::download_compared_bytes.fetch_add(size, std::memory_order_relaxed);
    TlgStats::download_changed_bytes.fetch_add(changed, std::memory_order_relaxed);
}

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
static constexpr size_t STREAM_BUFFER_SIZE = 128_MB;

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)},
      stream_buffer{instance, scheduler, MemoryType::Stream, STREAM_BUFFER_SIZE},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance} {
    // tlg: the batch limit is the graphics setting readback_batch (default off: since the fence
    // flushes and the side queue, batching costs 2-5 FPS, 2026-10-23); this variable forces a size.
    if (const char* forced = std::getenv("TLG_BUFFER_READBACK_BATCH_MB")) {
        char* end{};
        const u64 mib = std::strtoull(forced, &end, 10);
        if (end != forced && *end == '\0' && mib != 0) {
            readback_batch_limit = std::clamp<u64>(mib, 1, 256) * 1_MB;
        }
        readback_batch_forced = true;
    }
    if (const char* diag = std::getenv("TLG_BUFFER_READBACK_STATS")) {
        readback_stats_enabled = *diag == '1';
    }
    // tlg: the changed-byte measurement is printed by ReportReadbackStats, and the readback
    // counters are what it has to be read against, so write attribution turns them on too.
    if (TlgStats::write_attrib) {
        readback_stats_enabled = true;
    }
    if (const char* hot = std::getenv("TLG_RB_HOT")) {
        hot_readbacks_enabled = *hot != '0';
    }
    if (const char* gather = std::getenv("TLG_RB_WRITEGATHER")) {
        const u64 kib = std::strtoull(gather, nullptr, 10);
        write_gather_window = kib ? std::bit_ceil(std::clamp<u64>(kib, 64, 8192)) * 1024 : 0;
    }
    if (readback_batch_limit || readback_stats_enabled) {
        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        readback_report_ns.store(static_cast<u64>(now_ns), std::memory_order_relaxed);
        std::printf("GPU: coherent buffer readback batching %s (limit %llu MiB)%s\n",
                    readback_batch_limit ? "enabled" : "disabled",
                    static_cast<unsigned long long>(readback_batch_limit >> 20),
                    readback_stats_enabled ? "; statistics enabled" : "");
    }

    // tlg (issue #79): Debug > Flags "Group buffer memory" (TLG_RESIDENCY_GRANULE_MB, 0 = off).
    if (const char* v = std::getenv("TLG_RESIDENCY_GRANULE_MB")) {
        residency_granule_bytes = std::strtoull(v, nullptr, 10) << 20;
    }
    std::printf("GPU: buffer memory made resident in %llu MiB granules%s\n",
                static_cast<unsigned long long>(residency_granule_bytes >> 20),
                residency_granule_bytes ? "" : " (off, per block)");
    TlgPerfStats::SetMemoryReportInstance(&instance);
    // tlg: TLG_MAX_BUFFER_MB lowers the driver's buffer size limit as the arenas see it
    // (diagnostics: reproduces AMD on Windows 2048, RADV 4095 on any GPU).
    u64 max_buffer = instance.GetMaxBufferSize();
    if (const char* forced = std::getenv("TLG_MAX_BUFFER_MB")) {
        if (const u64 mb = std::strtoull(forced, nullptr, 10)) {
            max_buffer = std::min<u64>(max_buffer, mb << 20);
        }
    }
    // tlg: with a limit under two full pages (AMD on Windows 2 GiB, RADV ~4 GiB, Intel), pages
    // are the smallest size and an arena joins as many as the limit allows: one inFAMOUS request
    // of ~2.4 GiB (the cutscene before the graffiti) crossed three 1 GiB pages and stopped the
    // game ("cannot span more than two VA arena pages", iss_pc #18).
    if ((u64{2} << arena_page_bits) > max_buffer) {
        arena_page_bits = MIN_ARENA_PAGE_BITS;
    }
    arena_page_size = u64{1} << arena_page_bits;
    max_arena_pages = std::clamp<u64>(max_buffer >> arena_page_bits, 2, 16);
    num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
    std::printf("GPU: buffer arenas of %llu MiB, up to %llu pages (driver buffer limit %llu MiB)\n",
                static_cast<unsigned long long>(arena_page_size >> 20),
                static_cast<unsigned long long>(max_arena_pages),
                static_cast<unsigned long long>(max_buffer >> 20));
    const vk::BufferCreateInfo probe_ci = {
        .flags =
            vk::BufferCreateFlagBits::eSparseBinding | vk::BufferCreateFlagBits::eSparseResidency,
        .size = arena_page_size,
        .usage = ARENA_USAGE,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto device = instance.GetDevice();
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = arena_page_size / block_size;
    blocks_per_arena_page_shift = arena_page_bits - block_shift;
    arena_memory_type_index =
        FindMemoryType(instance.GetMemoryProperties(), vk::MemoryPropertyFlagBits::eDeviceLocal,
                       reqs.memoryTypeBits)
            .value();
    // tlg: a memory type outside the device-local heaps for arena blocks once video memory is
    // full (from the SotC port, @AjncSystem, thanks): slower GPU access beats aborting.
    {
        const auto& memory_properties = instance.GetMemoryProperties();
        for (u32 i = 0; i < memory_properties.memoryTypeCount; ++i) {
            const auto& heap =
                memory_properties.memoryHeaps[memory_properties.memoryTypes[i].heapIndex];
            if (((reqs.memoryTypeBits >> i) & 1) != 0 &&
                !(heap.flags & vk::MemoryHeapFlagBits::eDeviceLocal)) {
                arena_fallback_memory_type_index = i;
                break;
            }
        }
    }

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * num_arena_pages) * sizeof(vk::DeviceAddress);
    // Zero-initialized; Windows commits its pages on first touch, so only ranges with written
    // bindings cost real memory.
    exact_write_pages = std::make_unique<std::atomic<u64>[]>(ExactPageWords);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * num_arena_pages);
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size, MemoryType::DeviceLocal, "BDA Page Table Buffer");
    runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
}

BufferCache::~BufferCache() = default;

// tlg phase 4, default off: the false-share skip never showed a gain beyond noise (condor,
// pulse, top-5 slowest scenes, 2026-10-29). TLG_RB_FALSESHARE=1 re-enables it for reference.
static bool TlgFalseShareOn() {
    static const bool on = [] {
        const char* env = std::getenv("TLG_RB_FALSESHARE");
        return env && env[0] == '1';
    }();
    return on;
}

void BufferCache::SetExactWritePages(VAddr addr, u64 size) {
    if (size == 0 || !TlgFalseShareOn()) {
        return;
    }
    u64 first = addr >> ExactPageShift;
    const u64 last = (addr + size - 1) >> ExactPageShift;
    while (first <= last) {
        const u64 lo = first & 63;
        const u64 hi = std::min<u64>(63, lo + (last - first));
        const u64 mask = (hi == 63 ? ~u64{0} : ((u64{1} << (hi + 1)) - 1)) & ~((u64{1} << lo) - 1);
        exact_write_pages[(first >> 6) & (ExactPageWords - 1)].fetch_or(mask);
        first += hi - lo + 1;
    }
}

void BufferCache::ClearExactWritePagesInner(VAddr addr, u64 size) {
    // Only pages fully inside the range: an edge page may share bytes with a neighboring
    // island that was not downloaded, and a stale set bit only costs a missed skip.
    u64 first = (addr + (u64{1} << ExactPageShift) - 1) >> ExactPageShift;
    const u64 end = (addr + size) >> ExactPageShift;
    while (first < end) {
        const u64 lo = first & 63;
        const u64 hi = std::min<u64>(63, lo + (end - 1 - first));
        const u64 mask = (hi == 63 ? ~u64{0} : ((u64{1} << (hi + 1)) - 1)) & ~((u64{1} << lo) - 1);
        exact_write_pages[(first >> 6) & (ExactPageWords - 1)].fetch_and(~mask);
        first += hi - lo + 1;
    }
}

bool BufferCache::AnyExactWritePage(VAddr addr, u64 size) const {
    if (size == 0) {
        return false;
    }
    u64 first = addr >> ExactPageShift;
    const u64 last = (addr + size - 1) >> ExactPageShift;
    while (first <= last) {
        const u64 lo = first & 63;
        const u64 hi = std::min<u64>(63, lo + (last - first));
        const u64 mask = (hi == 63 ? ~u64{0} : ((u64{1} << (hi + 1)) - 1)) & ~((u64{1} << lo) - 1);
        if (exact_write_pages[(first >> 6) & (ExactPageWords - 1)].load() & mask) {
            return true;
        }
        first += hi - lo + 1;
    }
    return false;
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    // tlg phase 4 (default off, TLG_RB_FALSESHARE=1 enables): a write fault whose pages hold no
    // not-yet-downloaded GPU bytes (tracker bits left over from page- or window-granular
    // marking) skips the round trip through the GPU thread. The unmark checks the exact-page
    // bitmap under the region lock, so a binding being marked right now is never lost: it
    // sets its bitmap pages before it takes that lock.
    if (TlgFalseShareOn() && !AnyExactWritePage(device_addr, size)) {
        const bool clean = memory_tracker->UnmarkGpuIfClean(
            device_addr, size,
            [this](VAddr sub_addr, u64 sub_size) { return !AnyExactWritePage(sub_addr, sub_size); });
        if (clean) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
            if (readback_stats_enabled) {
                readback_false_share_skips.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        // A written binding landed on these pages between the check and the lock: the normal
        // path below still sees its tracker bits and flushes.
    }
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, assume_locks);
    });
}

void BufferCache::DiscardForOverwrite(VAddr device_addr, u64 size) {
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
    memory_tracker->MarkRegionAsCpuModified(device_addr, size);
    if (!DiscardDropsRanges()) {
        return;
    }
    // The GPU bytes in these pages are worthless now, so are their exact ranges: dropped on the
    // recording side before anything there can download them (see buffer_cache.h).
    {
        std::scoped_lock lock{discarded_mutex};
        discarded_ranges.emplace_back(device_addr, size);
        has_discarded_ranges.store(true, std::memory_order_release);
        const u64 seq = discard_seq.load(std::memory_order_relaxed) + 1;
        recent_discards[seq % RecentDiscards] = {seq, device_addr, size};
        discard_seq.store(seq, std::memory_order_release);
    }
    // A buffer readback already in flight over these pages must neither write its copy back
    // nor, if it is recovered, list its ranges again.
    if (deferred_count.load(std::memory_order_acquire)) {
        boost::container::small_vector<std::shared_ptr<DeferredReadback>, 4> overlapping;
        {
            std::scoped_lock lock{deferred_mutex};
            for (const auto& readback : deferred_readbacks) {
                if (!readback->Done() && readback->start < device_addr + size &&
                    device_addr < readback->end) {
                    overlapping.push_back(readback);
                }
            }
        }
        for (const auto& readback : overlapping) {
            std::scoped_lock lock{readback->mutex};
            readback->discarded.emplace_back(device_addr, size);
        }
    }
}


bool BufferCache::DiscardDropsRanges() {
    static const bool on = [] {
        const char* env = std::getenv("TLG_LEGACY_DISCARD_RANGES");
        return !(env && env[0] == '1');
    }();
    return on;
}

void BufferCache::ApplyDiscardedRanges() {
    if (!has_discarded_ranges.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{discarded_mutex};
    for (const auto& [addr, size] : discarded_ranges) {
        u64 bytes = 0;
        gpu_modified_ranges.ForEachInRange(addr, size, [&](VAddr start, VAddr end) { bytes += end - start; });
        if (bytes != 0) {
            gpu_modified_ranges.Subtract(addr, size);
            discard_drops.fetch_add(1, std::memory_order_relaxed);
            discard_drop_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
    }
    discarded_ranges.clear();
    has_discarded_ranges.store(false, std::memory_order_release);
}

// tlg: the game fills its per-frame buffers (constants, skinning output) sequentially and
// every 4 KiB page cost a protection fault (~110k/s in the test scene, a fifth of each
// render worker's time in the kernel). A fault unprotects the aligned window around it instead;
// pages marked CPU-modified without being written only cost an upload when bound.
// Item: context = BufferCache, source = guest address, destination = host pointer, size,
// extra = the Buffer whose mapping holds the destination (flushed after the copy).
void BufferCache::RunGuestCopy(const TlgCopy::Item& item) {
    auto* cache = static_cast<BufferCache*>(item.context);
    auto* dst = reinterpret_cast<u8*>(item.destination);
    cache->memory->CopySparseMemory(item.source, dst, item.size);
    auto* buffer = reinterpret_cast<Buffer*>(item.extra);
    buffer->Flush(dst - buffer->mapped_data.data(), item.size);
}

// Small guest copies run on the recording thread (it spins for work: no wakeup, and it is
// idle most of the time); PoolSmallCopies (toggle 524288) batches them for the copy threads.
void BufferCache::SmallGuestCopy(const TlgCopy::Item& item) {
    if (scheduler.IsRecordingDeferred() && !TlgToggle::Disabled(TlgToggle::PoolSmallCopies)) {
        scheduler.RecordHostCopy([item] { item.run(item); });
        return;
    }
    TlgCopy::QueueCopy(item);
}

void BufferCache::ExtendWriteFault(VAddr device_addr) {
    static const u64 window = [] {
        const char* env = std::getenv("TLG_FAULT_WINDOW");
        const u64 kib = env ? std::strtoull(env, nullptr, 10) : 256;
        return std::bit_ceil(std::clamp<u64>(kib, 4, 1024)) * 1024;
    }();
    if (window <= TRACKER_BYTES_PER_PAGE || TlgToggle::Disabled(TlgToggle::FaultWindow)) {
        return;
    }
    memory_tracker->ExtendWriteFault(Common::AlignDown(device_addr, window), window);
}

// tlg: the width is tunable; each fault pays a near-fixed sync cost, so a wider window that
// prefetches neighboring islands saves later faults (TLG_RB_WINDOW KiB).
static u64 ReadWindowSize() {
    static const u64 window_size = [] {
        const char* env = std::getenv("TLG_RB_WINDOW");
        const u64 kib = env ? std::strtoull(env, nullptr, 10) : 512;
        return std::bit_ceil(std::clamp<u64>(kib, 64, 8192)) * 1024;
    }();
    return window_size;
}

std::string BufferCache::DescribeFaultState(VAddr device_addr) {
    std::string out = memory_tracker->DescribeFaultState(device_addr);
    const u64 arena_page = (device_addr >> block_shift) >> blocks_per_arena_page_shift;
    const Buffer* arena = address_space[arena_page];
    if (!arena) {
        return out + "; no arena";
    }
    const VAddr start = std::max<VAddr>(Common::AlignDown(device_addr, TRACKER_BYTES_PER_PAGE), arena->cpu_addr);
    const u64 offset = start - arena->cpu_addr;
    const u64 last_write = arena->LastWrite(offset, TRACKER_BYTES_PER_PAGE);
    return fmt::format("{}; arena {:#x}, last GPU write tick {} (free {}), now {}, unchanged since download {}",
                       out, arena->cpu_addr, last_write, scheduler.IsFree(last_write),
                       scheduler.CurrentTick(), arena->UnchangedSinceDownload(offset, TRACKER_BYTES_PER_PAGE));
}

void BufferCache::WaitForWriter(VAddr device_addr, bool is_write) {
    // tlg: wait for the GPU here on the faulting thread. In the callback that wait stops the GPU
    // command thread and everything queued behind it. This only moves the wait: the callback runs
    // unchanged afterwards and finds the writer done. A write reaching the arena meanwhile is
    // handled there too, so a stale tick costs nothing but a shorter wait here.
    // TLG_RB_PREWAIT=0 disables.
    static const bool enabled = [] {
        const char* env = std::getenv("TLG_RB_PREWAIT");
        return !env || env[0] != '0';
    }();
    const u64 arena_page = (device_addr >> block_shift) >> blocks_per_arena_page_shift;
    const Buffer* arena = enabled ? address_space[arena_page] : nullptr;
    if (!arena) {
        return;
    }
    // The range the callback is going to wait for: reads their window, writes their page.
    const u64 range = is_write ? TRACKER_BYTES_PER_PAGE : ReadWindowSize();
    const VAddr start = std::max<VAddr>(Common::AlignDown(device_addr, range), arena->cpu_addr);
    const u64 offset = start - arena->cpu_addr;
    const u64 last_write = arena->LastWrite(offset, range);
    if (last_write == 0 || scheduler.IsFree(last_write) ||
        arena->UnchangedSinceDownload(offset, range)) {
        return;
    }
    if (last_write >= scheduler.CurrentTick()) {
        // Still recording: a short round trip submits it.
        TlgFreeze::SlowScope slow{"read pre-wait: flush trip", device_addr};
        liverpool->SendCommand<true>([this] { scheduler.Flush(); });
    }
    if (last_write < scheduler.CurrentTick()) {
        TlgFreeze::SlowScope slow{"read pre-wait: GPU wait", device_addr};
        scheduler.GetWorkSemaphore()->Wait(last_write);
    }
}

static std::atomic<u64> tlg_nd_gap_waits{0}; ///< the fault had to wait for a recording packet
namespace {
constexpr u64 EagerPageSize = 4096;
constexpr u64 EagerBufferSize = 32ull << 20; // 8192 pages
constexpr u32 EagerIdleFences = 2400;        // ~40 s at 60 fences/s
constexpr u8 EagerMaxBackoff = 7;

struct ReadbackStats {
    std::atomic<u64> count{0}, queue_ns{0}, flush_ns{0}, finish_ns{0}, bytes{0};
    std::atomic<u64> deferred{0}, joined{0}, local_joined{0}, applied{0}, stale{0}, deferred_ns{0},
        deferred_bytes{0};
    std::atomic<u64> eager_copied{0}, eager_used{0}, eager_stale{0}, eager_skipped{0};
    std::atomic<u64> guest_waits{0}, guest_wait_ns{0};
    std::atomic<s64> window_start{0};
};
ReadbackStats& Readbacks() {
    static ReadbackStats stats;
    return stats;
}
bool ReadbackStatsEnabled() {
    static const bool enabled = [] {
        const char* e = std::getenv("TLG_READBACK_STATS");
        return e && *e == '1';
    }();
    return enabled;
}
s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void ReportReadbacks() {
    auto& r = Readbacks();
    const s64 now = NowNs();
    s64 start = r.window_start.load();
    if (!start) {
        r.window_start.compare_exchange_strong(start, now);
        return;
    }
    if (now - start < 5'000'000'000 || !r.window_start.compare_exchange_strong(start, now)) {
        return;
    }
    const u64 n = r.count.exchange(0);
    std::printf(
        "Readback stats (5 s): %llu downloads, queue %.1f ms, flush %.1f ms (GPU finish %.1f ms), "
        "%.1f MB\n",
        static_cast<unsigned long long>(n), r.queue_ns.exchange(0) / 1e6,
        r.flush_ns.exchange(0) / 1e6, r.finish_ns.exchange(0) / 1e6, r.bytes.exchange(0) / 1048576.0);
    std::printf(
        "  deferred: %llu recorded, %llu joined (%llu without the GPU thread), %llu applied, "
        "%llu stale (downloaded), guest wait %.1f ms, %.1f MB; eager: %llu pages copied, "
        "%llu used, %llu stale unread, %llu skipped (backoff)\n",
        static_cast<unsigned long long>(r.deferred.exchange(0)),
        static_cast<unsigned long long>(r.joined.exchange(0)),
        static_cast<unsigned long long>(r.local_joined.exchange(0)),
        static_cast<unsigned long long>(r.applied.exchange(0)),
        static_cast<unsigned long long>(r.stale.exchange(0)), r.deferred_ns.exchange(0) / 1e6,
        r.deferred_bytes.exchange(0) / 1048576.0,
        static_cast<unsigned long long>(r.eager_copied.exchange(0)),
        static_cast<unsigned long long>(r.eager_used.exchange(0)),
        static_cast<unsigned long long>(r.eager_stale.exchange(0)),
        static_cast<unsigned long long>(r.eager_skipped.exchange(0)));
    std::printf("  waits for a readback copy: %llu, %.1f ms\n",
                static_cast<unsigned long long>(r.guest_waits.exchange(0)),
                r.guest_wait_ns.exchange(0) / 1e6);
    std::fflush(stdout);
}
} // namespace

void BufferCache::WaitReadbackTick(u64 tick) {
    const s64 started = ReadbackStatsEnabled() ? NowNs() : 0;
    scheduler.GetWorkSemaphore()->Wait(tick);
    if (started) {
        auto& r = Readbacks();
        r.guest_waits.fetch_add(1);
        r.guest_wait_ns.fetch_add(NowNs() - started);
    }
}

std::tuple<const Buffer*, VAddr, VAddr> BufferCache::GetReadbackWindow(VAddr device_addr,
                                                                       u64 size) {
    const u32 first_block = device_addr >> block_shift;
    const u32 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);

    // GPU-modified ranges come as many small scattered islands,
    // so the download is widened to a window around the request.
    static const u64 WindowSize = [] {
        const char* value = std::getenv("TLG_BUFFER_READBACK_WINDOW_KB");
        const u64 bytes = TlgReadback::WindowBytes(value);
        if (value) {
            std::printf("Buffer readback window: %llu KiB\n",
                        static_cast<unsigned long long>(bytes / 1024));
        }
        return bytes;
    }();
    const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
    const VAddr window_start =
        std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
    const VAddr window_end = std::min<VAddr>(
        std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
    return {arena, window_start, window_end};
}

// tlg async check (vk_rasterizer.cpp): faults on the watched staging list.
// [0] served by an eager copy, [1] any other path.
extern "C" volatile uint64_t tlg_async_watch_lo, tlg_async_watch_hi;
extern "C" volatile uint64_t tlg_async_watch_read[4] = {};
extern "C" volatile uint64_t tlg_async_watch_ctr;
// TEST trace (PR #170 proof): who sets and clears the GPU-written mark on the first page of the
// async reader's staging list. Unique call stacks (as offsets in the exe) with counts.
extern "C" volatile int tlg_async_gpu_last = -1;
extern "C" volatile uint64_t tlg_async_gpu_events[2] = {};
namespace {
struct TlgBitStack {
    unsigned long hash;
    int enable;
    u64 count;
    u64 frames[10];
};
TlgBitStack tlg_bit_stacks[48];
std::atomic<int> tlg_bit_lock{0};
} // namespace
extern "C" void tlg_async_note_gpu_bit(int enable, uint64_t addr, uint64_t size) {
    void* frames[10] = {};
    unsigned long hash = 0;
    const unsigned short n = RtlCaptureStackBackTrace(1, 10, frames, &hash);
    const u64 base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
    while (tlg_bit_lock.exchange(1, std::memory_order_acquire)) {
    }
    tlg_async_gpu_last = enable;
    ++tlg_async_gpu_events[enable ? 1 : 0];
    for (auto& entry : tlg_bit_stacks) {
        if (entry.count && entry.hash == hash && entry.enable == enable) {
            ++entry.count;
            break;
        }
        if (!entry.count) {
            entry.hash = hash;
            entry.enable = enable;
            entry.count = 1;
            for (unsigned short i = 0; i < 10; ++i) {
                entry.frames[i] = i < n && frames[i] ? reinterpret_cast<u64>(frames[i]) - base : 0;
            }
            break;
        }
    }
    tlg_bit_lock.store(0, std::memory_order_release);
    (void)addr;
    (void)size;
}
extern "C" void tlg_async_print_gpu_bit_stacks() {
    while (tlg_bit_lock.exchange(1, std::memory_order_acquire)) {
    }
    for (const auto& entry : tlg_bit_stacks) {
        if (!entry.count) {
            break;
        }
        std::printf("Async check: list page GPU mark %s x%llu:", entry.enable ? "SET" : "CLEARED",
                    static_cast<unsigned long long>(entry.count));
        for (const u64 f : entry.frames) {
            if (f) {
                std::printf(" %llx", static_cast<unsigned long long>(f));
            }
        }
        std::printf("\n");
    }
    tlg_bit_lock.store(0, std::memory_order_release);
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    if (TlgStats::perf_diag_enabled && TlgStats::ReadbackReuseEnabled())
        TlgStats::NoteReadbackReuse(device_addr, size, is_write);
    const bool watched = device_addr < tlg_async_watch_hi && device_addr + size > tlg_async_watch_lo;
    if (!assume_locks && TryEagerRead(device_addr, size)) {
        if (watched) {
            ++tlg_async_watch_read[0];
        }
        if (tlg_async_watch_ctr && device_addr <= tlg_async_watch_ctr && device_addr + size > tlg_async_watch_ctr) {
            ++tlg_async_watch_read[2];
        }
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModifiedUnlessGpu(device_addr, size);
        }
        return;
    }
    if (watched) {
        ++tlg_async_watch_read[1];
    }
    if (tlg_async_watch_ctr && device_addr <= tlg_async_watch_ctr && device_addr + size > tlg_async_watch_ctr) {
        ++tlg_async_watch_read[3];
    }
    const s64 queued_at = ReadbackStatsEnabled() ? NowNs() : 0;
    const bool inspect_hot_page = TlgStats::perf_diag_enabled && TlgStats::ReadbackReuseEnabled() &&
                                  is_write && tlg_fault_site_get() == 0xeeb6c5;
    const auto hot_target = inspect_hot_page ? tlg_fault_target_get() : 0;
    const auto flush_request = [this, device_addr, size, is_write, inspect_hot_page, hot_target,
                                queued_at] {
        const s64 started_at = queued_at ? NowNs() : 0;
        const auto* arena = GetArena(device_addr >> block_shift, (device_addr + size - 1) >> block_shift);

        if (inspect_hot_page) {
            u64 bytes = 0;
            bool outside = false;
            const bool known_target = hot_target == device_addr && (hot_target & 4095) <= 4096 - 160;
            gpu_modified_ranges.ForEachInRange(device_addr & ~u64{4095}, 4096,
                [&](VAddr start, VAddr end) {
                    bytes += end - start;
                    if (known_target && !TlgStats::RangeInsideBlock(start, end, hot_target, hot_target + 160))
                        outside = true;
                });
            auto* coverage = !known_target || !bytes ? &TlgStats::hot_block_unknown
                : outside ? &TlgStats::hot_block_outside : &TlgStats::hot_block_inside;
            coverage->fetch_add(1, std::memory_order_relaxed);
            using enum TlgStats::DirtyPageBucket;
            auto* count = &TlgStats::dirty_page_full;
            switch (TlgStats::ClassifyDirtyPage(bytes)) {
            case Empty: count = &TlgStats::dirty_page_empty; break;
            case AtMost16: count = &TlgStats::dirty_page_small; break;
            case Partial: count = &TlgStats::dirty_page_partial; break;
            case Full: break;
            }
            count->fetch_add(1, std::memory_order_relaxed);
        }

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request
        const u64 WindowSize = ReadWindowSize();
        // tlg phase 1 (TLG_RB_EXACTWRITE=0 disables): a write fault downloads only the GPU
        // islands overlapping the written pages, not the whole window. The CPU needs coherence
        // only there, and a narrow gather waits for the producer of those bytes instead of the
        // youngest write anywhere in the window. Read faults keep the prefetch window.
        static const bool exact_write = [] {
            const char* env = std::getenv("TLG_RB_EXACTWRITE");
            return !env || env[0] != '0';
        }();
        const u64 window_size = exact_write && is_write ? TRACKER_BYTES_PER_PAGE : WindowSize;
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, window_size), arena->cpu_addr);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + window_size,
                            Common::AlignUp(device_addr + size, TRACKER_BYTES_PER_PAGE)),
            arena_end);
        // tlg load dip: an exact write fault still offers the window around it as a gather of
        // neighbour islands whose GPU writes have already finished (see DownloadMemory).
        VAddr gather_start = 0;
        u64 gather_size = 0;
        if (exact_write && is_write && write_gather_window != 0) {
            gather_start = std::max<VAddr>(Common::AlignDown(device_addr, write_gather_window),
                                           arena->cpu_addr);
            const VAddr gather_end =
                std::min<VAddr>(gather_start + write_gather_window, arena_end);
            gather_size = gather_end - gather_start;
        }
        DownloadMemory(arena, window_start, window_end - window_start, gather_start, gather_size);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
        if (queued_at) {
            auto& r = Readbacks();
            r.count.fetch_add(1);
            r.queue_ns.fetch_add(started_at - queued_at);
            r.flush_ns.fetch_add(NowNs() - started_at);
            ReportReadbacks();
        }
    };
    if (assume_locks) {
        flush_request();
        return;
    }
    NoteReadback(device_addr, size);
    if (DeferredReadbackEnabled()) {
        std::shared_ptr<DeferredReadback> readback;
        if (LocalReadbackJoin()) {
            readback = PendingDeferredReadback(device_addr, size);
            if (readback && queued_at) {
                Readbacks().local_joined.fetch_add(1);
            }
        }
        if (!readback) {
            if (TlgStats::perf_diag_enabled)
                TlgStats::cmd_buffer_readback.fetch_add(1, std::memory_order_relaxed);
            liverpool->SendCommand<true>([&] {
                readback = StartDeferredReadback(device_addr, size);
                if (!readback && DiscardDropsRanges() &&
                    memory_tracker->IsRegionGpuModified(device_addr, size)) {
                    discard_empty_fallbacks.fetch_add(1, std::memory_order_relaxed);
                    // tlg: nothing recorded to copy back. The plain download handles that case
                    // (it clears a GPU mark that has no range left under it, which a dropped
                    // discard range can leave); keeping the mark meant the same fault forever.
                    flush_request();
                } else if (!readback && is_write) {
                    memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                }
            });
        }
        if (readback && !FinishDeferredReadback(*readback, true)) {
            if (queued_at) {
                Readbacks().stale.fetch_add(1);
            }
            liverpool->SendCommand<true>(flush_request);
        } else if (readback) {
            if (is_write) {
                memory_tracker->MarkRegionAsCpuModifiedUnlessGpu(device_addr, size);
            }
            if (queued_at) {
                Readbacks().deferred_ns.fetch_add(NowNs() - queued_at);
                Readbacks().applied.fetch_add(1);
                ReportReadbacks();
            }
        }
    } else {
        WaitForWriter(device_addr, is_write);
        {
            TlgFreeze::SlowScope slow{"buffer read trip", device_addr};
            if (!is_write && TlgFaultNoDrainOn() && tlg_pending_write_check && tlg_drain_draws &&
                tlg_between_packets) {
                // tlg #38: the queued download checks safety itself and drains only when it
                // must, instead of waiting for every queued draw first. It runs in the gap
                // between two recorded packets: the recording thread owns the caches (and
                // the readback queue, command buffer and fence of its own inline fault
                // downloads) while it runs a packet. Before this path every command callback
                // drained first, so the two threads never met; without the gap they did, and
                // the device was lost (s04_FirstAntenna, v0.7.0).
                liverpool->SendCommand<true>(
                    [this, device_addr, size, f = flush_request]() mutable {
                        bool done = false;
                        if (tlg_between_packets(
                                [&] { done = TryNoDrainDownload(device_addr, size); })) {
                            tlg_nd_gap_waits.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (done) {
                            return;
                        }
                        // The fallback drains: never while the recorder is held.
                        tlg_drain_draws();
                        f();
                    },
                    true);
            } else {
                liverpool->SendCommand<true>(std::move(flush_request));
            }
        }
    }
}

void BufferCache::ReleaseReadProtection(VAddr device_addr, u64 size) {
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
}

// tlg #38 (default OFF since v0.7.3, TLG_FAULT_NODRAIN=1 enables). A read-fault download normally waits for
// the whole queued draw pipe to be recorded first (the drain before each command callback),
// although the bytes it copies were submitted to the GPU long ago. Here the download runs
// without the drain when that is provably safe on the spot: no unrecorded draw/DMA/fence
// writes into the window (the same pending-write tracker that gates the shipped stream path),
// and every island's producer is already submitted. Everything else falls back to the manual
// drain plus the normal path. The island set is read without subtracting (the recorder may add
// concurrently; a later drained download clears leftovers), the copy runs on the readback
// queue only (the open command buffer is never touched), and the staging space is a buffer of
// this path's own, because the shared pool is not thread-safe against the recorder.
bool BufferCache::TlgFaultNoDrainOn() {
    // Parked: with this path on the GPU writes to address 0 and the device is lost within a
    // minute in s04_FirstAntenna _110_WatersideGarden_001 .. _160_FAEnd, on NVIDIA and AMD
    // (upstream #138). On the side queue and on the graphics queue alike; cause still open.
    static const bool on = [] {
        const char* env = std::getenv("TLG_FAULT_NODRAIN");
        return env && env[0] == '1';
    }();
    return on;
}

static std::atomic<u64> tlg_nd_done{0};
static std::atomic<u64> tlg_nd_kb{0};
static std::atomic<u64> tlg_nd_stale{0};
static std::atomic<u64> tlg_nd_clean{0};
static std::atomic<u64> tlg_nd_pending{0};
static std::atomic<u64> tlg_nd_unsafe{0};
static std::atomic<u64> tlg_nd_other{0};
static std::atomic<u64> tlg_nd_report_ns{0};

static void TlgNoDrainReport() {
    const u64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    u64 last_ns = tlg_nd_report_ns.load(std::memory_order_relaxed);
    if (last_ns == 0) {
        tlg_nd_report_ns.compare_exchange_strong(last_ns, now_ns, std::memory_order_relaxed);
    } else if (now_ns - last_ns >= 5'000'000'000ULL &&
               tlg_nd_report_ns.compare_exchange_strong(last_ns, now_ns,
                                                        std::memory_order_relaxed)) {
        std::printf("Fault nodrain (5 s): %llu copied (%llu KB), %llu stale, %llu clean; "
                    "drained: %llu pending write, %llu unsafe tick, %llu other; "
                    "%llu waited for a packet\n",
                    static_cast<unsigned long long>(tlg_nd_done.exchange(0)),
                    static_cast<unsigned long long>(tlg_nd_kb.exchange(0)),
                    static_cast<unsigned long long>(tlg_nd_stale.exchange(0)),
                    static_cast<unsigned long long>(tlg_nd_clean.exchange(0)),
                    static_cast<unsigned long long>(tlg_nd_pending.exchange(0)),
                    static_cast<unsigned long long>(tlg_nd_unsafe.exchange(0)),
                    static_cast<unsigned long long>(tlg_nd_other.exchange(0)),
                    static_cast<unsigned long long>(tlg_nd_gap_waits.exchange(0)));
        std::fflush(stdout);
    }
}

bool BufferCache::TryNoDrainDownload(VAddr device_addr, u64 size) {
    ApplyDiscardedRanges();
    if (async_active) {
        return false;
    }
    // The arena is looked up without creating one (as WaitForWriter does); the window is the
    // one the normal read-fault path downloads.
    const u64 arena_page = (device_addr >> block_shift) >> blocks_per_arena_page_shift;
    const Buffer* arena = address_space[arena_page];
    if (!arena) {
        return false;
    }
    const u64 window_size = ReadWindowSize();
    const VAddr arena_base = arena->cpu_addr;
    const VAddr arena_end = arena_base + arena->size_bytes;
    const VAddr window_start =
        std::max<VAddr>(Common::AlignDown(device_addr, window_size), arena_base);
    const VAddr window_end = std::min<VAddr>(
        std::max<VAddr>(window_start + window_size,
                        Common::AlignUp(device_addr + size, TRACKER_BYTES_PER_PAGE)),
        arena_end);
    if (device_addr < window_start || device_addr + size > window_end) {
        return false;
    }
    const u64 window_bytes = window_end - window_start;
    if (tlg_pending_write_check(window_start, window_bytes)) {
        // An unrecorded draw/DMA/fence still writes into the window: only the drain helps.
        tlg_nd_pending.fetch_add(1, std::memory_order_relaxed);
        TlgNoDrainReport();
        return false;
    }
    // Collect the islands. Marks are not subtracted here: the recorder may add concurrently,
    // and the leftovers only cost a later stale-skip.
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    u64 total = 0;
    u64 copied_bytes = 0;
    u64 stale_bytes = 0;
    u64 last_write = 0;
    bool unsafe = false;
    bool saw_mark = false;
    const u64 current_tick = scheduler.CurrentTick();
    memory_tracker->ForEachDownloadRange<false>(
        window_start, window_bytes, [&](u64 address, u64 range_size) {
            saw_mark = true;
            gpu_modified_ranges.ForEachInRange(address, range_size, [&](VAddr start, VAddr end) {
                const u64 offset = start - arena_base;
                const u64 island = end - start;
                if (arena->UnchangedSinceDownload(offset, island)) {
                    stale_bytes += island;
                    return;
                }
                const u64 lw = arena->LastWrite(offset, island);
                if (lw == 0 || lw >= current_tick) {
                    // Unknown producer, or one this thread would still have to submit.
                    unsafe = true;
                    return;
                }
                copies.push_back(vk::BufferCopy{
                    .srcOffset = offset,
                    .dstOffset = total,
                    .size = island,
                });
                total += Common::AlignUp(island, u64{64});
                copied_bytes += island;
                last_write = std::max(last_write, lw);
            });
        });
    if (unsafe) {
        tlg_nd_unsafe.fetch_add(1, std::memory_order_relaxed);
        TlgNoDrainReport();
        return false;
    }
    if (copies.empty()) {
        if (stale_bytes != 0) {
            // RAM already holds every byte: unprotect, as the drained path would.
            memory_tracker->UnmarkRegionAsGpuModified(window_start, window_bytes);
            ClearExactWritePagesInner(window_start, window_bytes);
            tlg_nd_stale.fetch_add(1, std::memory_order_relaxed);
            TlgNoDrainReport();
            return true;
        }
        if (saw_mark) {
            // Mark without data: the drained path decides and reports it.
            tlg_nd_other.fetch_add(1, std::memory_order_relaxed);
            TlgNoDrainReport();
            return false;
        }
        // No mark left: another download landed everything first.
        tlg_nd_clean.fetch_add(1, std::memory_order_relaxed);
        TlgNoDrainReport();
        return true;
    }
    if (!nodrain_buffer || nodrain_buffer->SizeBytes() < total) {
        nodrain_buffer = std::make_unique<Buffer>(instance, 0,
                                                  std::max<u64>(Common::AlignUp(total, 1_MB), 1_MB),
                                                  MemoryType::HostCached,
                                                  "BufferCache:NoDrainReadback");
    }
    // Every producer is submitted: wait for its tick (the fast-fault precedent), then copy on
    // the readback queue. The open command buffer stays untouched.
    scheduler.GetWorkSemaphore()->Wait(last_write);
    if (!CopyOnReadbackQueue(arena, nodrain_buffer.get(), copies, last_write)) {
        tlg_nd_other.fetch_add(1, std::memory_order_relaxed);
        TlgNoDrainReport();
        return false;
    }
    nodrain_buffer->Invalidate(0, total);
    for (const auto& copy : copies) {
        const VAddr dst_addr = arena_base + copy.srcOffset;
        const u8* src = nodrain_buffer->mapped_data.data() + copy.dstOffset;
        NoteDownloadChanged(dst_addr, src, copy.size);
        memory->TryWriteBacking(std::bit_cast<u8*>(dst_addr), src, copy.size);
    }
    memory_tracker->UnmarkRegionAsGpuModified(window_start, window_bytes);
    ClearExactWritePagesInner(window_start, window_bytes);
    arena->NoteDownloaded(window_start - arena_base, window_bytes);
    tlg_nd_done.fetch_add(1, std::memory_order_relaxed);
    tlg_nd_kb.fetch_add(copied_bytes / 1024, std::memory_order_relaxed);
    TlgNoDrainReport();
    return true;
}

u64 BufferCache::CollectDownloads(const Buffer* arena, VAddr device_addr, u64 size,
                                  boost::container::small_vector<vk::BufferCopy, 8>& copies) {
    ApplyDiscardedRanges();
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            copies.push_back(vk::BufferCopy{
                .srcOffset = start - arena_base,
                .dstOffset = total_size_bytes,
                .size = end - start,
            });
            total_size_bytes += (end - start + 63) & ~u64{63};
        };
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });
    return total_size_bytes;
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size,
                                 VAddr gather_addr, u64 gather_size) {
    ApplyDiscardedRanges();
    SettleDeferredReadbacks(device_addr, device_addr + size);
    if (eager_count.load(std::memory_order_acquire)) {
        std::scoped_lock lock{eager_mutex};
        ApplyEagerSubtractsLocked();
    }
    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    u64 copy_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    VAddr download_addr = device_addr;
    u64 download_size = size;

    if (readback_stats_enabled) {
        readback_requests.fetch_add(1, std::memory_order_relaxed);
    }

    // tlg: land a finished background readback first. One on this same arena must land now,
    // even if that blocks: its islands are no longer in gpu_modified_ranges, so the gather
    // below would miss them and the unmark at the end would then hide stale bytes.
    if (async_active) {
        ResolveAsyncReadback(arena);
    }

    // A CPU fault must see every preceding GPU write before it resumes, so the wait itself
    // cannot be deferred. At 60 FPS, however, the first fault can download all exact dirty
    // buffer islands in this sparse arena with one submission. Later faults then find clean
    // pages instead of serializing behind the increasingly long open-scene GPU queue.
    //
    // The cap is based on exact copied bytes, not the arena's virtual size. If a title really
    // dirties more than the configured limit, retain the conservative request window rather
    // than allocate an unexpectedly large staging buffer. No dirty data is ever discarded.
    const u64 batch_limit =
        readback_batch_forced
            ? readback_batch_limit
            : u64(TlgSettings::Get().readback_batch.load(std::memory_order_relaxed)) * 1_MB;
    if (batch_limit) {
        u64 candidate_bytes = 0;
        bool over_limit = false;
        gpu_modified_ranges.ForEachInRange(arena_base, arena->size_bytes,
                                            [&](VAddr start, VAddr end) {
            if (over_limit) {
                return;
            }
            constexpr u64 align = 64;
            const u64 range_bytes = Common::AlignUp(end - start, align);
            if (range_bytes > batch_limit - candidate_bytes) {
                over_limit = true;
                return;
            }
            candidate_bytes += range_bytes;
        });
        if (!over_limit && candidate_bytes != 0) {
            download_addr = arena_base;
            download_size = arena->size_bytes;
            if (readback_stats_enabled) {
                readback_full_arena_batches.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (over_limit && readback_stats_enabled) {
            readback_limit_fallbacks.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // tlg: an island with no recorded GPU write since RAM last received its bytes would
    // download what RAM already holds (site g:c4c630: a third of its downloads), so the
    // wait and the copy are skipped. TLG_RB_STALESKIP=0 restores the old behavior.
    static const bool stale_skip = [] {
        const char* env = std::getenv("TLG_RB_STALESKIP");
        return !env || env[0] != '0';
    }();
    u64 stale_bytes = 0;
    const auto add_download = [&](VAddr start, VAddr end) {
        const u64 new_offset = start - arena_base;
        const u64 new_size = end - start;
        if (stale_skip && arena->UnchangedSinceDownload(new_offset, new_size)) {
            stale_bytes += new_size;
            return;
        }
        copies.push_back(vk::BufferCopy{
            .srcOffset = new_offset,
            .dstOffset = total_size_bytes,
            .size = new_size,
        });
        // Align up to avoid cache conflicts
        constexpr u64 align = 64ULL;
        constexpr u64 mask = ~(align - 1ULL);
        total_size_bytes += (new_size + align - 1) & mask;
        copy_size_bytes += new_size;
    };
    bool saw_gpu_mark = false;
    memory_tracker->ForEachDownloadRange<false>(download_addr, download_size,
                                                 [&](u64 address, u64 size) {
        saw_gpu_mark = true;
        gpu_modified_ranges.ForEachInRange(address, size, add_download);
        gpu_modified_ranges.Subtract(address, size);
    });

    // tlg: hot readbacks (see buffer_cache.h). A hot region skips the pages whose CPU bit is
    // set: the guest may have written them since, and its bytes are the right ones.
    const size_t requested_copies = copies.size();
    boost::container::small_vector<std::pair<VAddr, u64>, 16> hot_runs;
    if (hot_readbacks_enabled) {
        const auto now = std::chrono::steady_clock::now();
        const VAddr arena_end = arena_base + arena->size_bytes;
        boost::container::small_vector<std::pair<VAddr, u64>, MaxHotReadbacks> regions;
        bool known = false;
        for (auto& hot : hot_readbacks) {
            if (hot.addr == device_addr && hot.size == size) {
                hot.last_request = now;
                known = true;
            } else if (now - hot.last_request <= HotReadbackLifetime && hot.addr >= arena_base &&
                       hot.addr + hot.size <= arena_end) {
                regions.emplace_back(hot.addr, hot.size);
            }
        }
        if (!known) {
            if (hot_readbacks.size() < MaxHotReadbacks) {
                hot_readbacks.push_back({device_addr, size, now});
            } else {
                *std::ranges::min_element(hot_readbacks, {}, &HotReadback::last_request) = {
                    device_addr, size, now};
            }
        }
        // Only when this readback copies anyway: an empty one costs no sync to share.
        if (total_size_bytes == 0) {
            regions.clear();
        }
        for (const auto& [region_addr, region_size] : regions) {
            const size_t first_copy = copies.size();
            const u64 total_before = total_size_bytes;
            const u64 copy_before = copy_size_bytes;
            const size_t runs_before = hot_runs.size();
            u64 skipped = 0;
            memory_tracker->ForEachDownloadRange<false>(region_addr, region_size,
                                                         [&](u64 address, u64 range_size) {
                VAddr run_start = address;
                const VAddr range_end = address + range_size;
                const auto flush_run = [&](VAddr end) {
                    if (end > run_start) {
                        gpu_modified_ranges.ForEachInRange(run_start, end - run_start, add_download);
                        hot_runs.emplace_back(run_start, end - run_start);
                    }
                };
                for (VAddr page = address; page < range_end;) {
                    const VAddr next = std::min<VAddr>(
                        Common::AlignDown(page, TRACKER_BYTES_PER_PAGE) + TRACKER_BYTES_PER_PAGE,
                        range_end);
                    if (memory_tracker->IsRegionCpuModified(page, next - page)) {
                        flush_run(page);
                        run_start = next;
                        skipped += next - page;
                    }
                    page = next;
                }
                flush_run(range_end);
            });
            if (copy_size_bytes - copy_before > MaxHotBytes) {
                // Not downloaded now: its ranges stay in the modified set.
                copies.resize(first_copy);
                total_size_bytes = total_before;
                copy_size_bytes = copy_before;
                hot_runs.resize(runs_before);
                continue;
            }
            for (size_t i = runs_before; i < hot_runs.size(); ++i) {
                gpu_modified_ranges.Subtract(hot_runs[i].first, hot_runs[i].second);
            }
            if (readback_stats_enabled) {
                readback_hot_regions.fetch_add(copies.size() != first_copy,
                                               std::memory_order_relaxed);
                readback_hot_bytes.fetch_add(copy_size_bytes - copy_before,
                                             std::memory_order_relaxed);
                readback_hot_skipped.fetch_add(skipped, std::memory_order_relaxed);
            }
        }
    }
    // tlg load dip (2026-10-31): in the seconds after a load the guest fires 7000-9600 write
    // faults per second, each downloading ~6 KB whose GPU writer has long finished (99.5 %),
    // and each paying the ~70 us side-queue round trip on its own. When the must-download
    // waits for nothing, the finished islands around it ride along in the same copy: they
    // add no wait (their writes are done too), and the later faults in the region find clean
    // pages. Islands with a running or unknown writer stay behind; CPU-written pages are
    // skipped and the writeback checks them again under the region lock, as for hot runs.
    if (gather_size != 0 && requested_copies != 0) {
        u64 must_last_write = 0;
        for (const auto& copy : copies) {
            must_last_write = std::max(must_last_write, arena->LastWrite(copy.srcOffset, copy.size));
        }
        if (must_last_write != 0 && scheduler.IsFree(must_last_write)) {
            const size_t runs_before = hot_runs.size();
            const u64 copy_before = copy_size_bytes;
            u64 islands = 0;
            // TLG_RB_GATHER_PAGE=0: decide per island, as before.
            static const bool gather_per_page = [] {
                const char* env = std::getenv("TLG_RB_GATHER_PAGE");
                return !env || *env != '0';
            }();
            memory_tracker->ForEachDownloadRange<false>(gather_addr, gather_size,
                                                         [&](u64 address, u64 range_size) {
                if (!gather_per_page) {
                    gpu_modified_ranges.ForEachInRange(address, range_size,
                                                       [&](VAddr start, VAddr end) {
                        if (copy_size_bytes - copy_before >= MaxGatherBytes ||
                            islands >= MaxGatherIslands) {
                            return;
                        }
                        const u64 lw = arena->LastWrite(start - arena_base, end - start);
                        if (lw == 0 || !scheduler.IsFree(lw)) {
                            return;
                        }
                        ++islands;
                        VAddr run_start = start;
                        const auto flush_run = [&](VAddr run_end) {
                            if (run_end > run_start) {
                                gpu_modified_ranges.ForEachInRange(run_start, run_end - run_start,
                                                                   add_download);
                                hot_runs.emplace_back(run_start, run_end - run_start);
                            }
                        };
                        for (VAddr page = start; page < end;) {
                            const VAddr next = std::min<VAddr>(
                                Common::AlignDown(page, TRACKER_BYTES_PER_PAGE) +
                                    TRACKER_BYTES_PER_PAGE,
                                end);
                            if (memory_tracker->IsRegionCpuModified(page, next - page)) {
                                flush_run(page);
                                run_start = next;
                            }
                            page = next;
                        }
                        flush_run(end);
                    });
                    return;
                }
                // Decide per page: unmarking covers whole pages, and a page lies in one 64 KiB
                // write group, so its last write bounds all its bytes. Decided per island, an
                // unfinished island on a page taken along would lose its page mark and be read
                // stale.
                VAddr run_start = address;
                const VAddr range_end = address + range_size;
                const auto flush_run = [&](VAddr run_end) {
                    if (run_end > run_start) {
                        gpu_modified_ranges.ForEachInRange(run_start, run_end - run_start,
                                                           add_download);
                        hot_runs.emplace_back(run_start, run_end - run_start);
                        ++islands;
                    }
                };
                for (VAddr page = address; page < range_end;) {
                    const VAddr next = std::min<VAddr>(
                        Common::AlignDown(page, TRACKER_BYTES_PER_PAGE) + TRACKER_BYTES_PER_PAGE,
                        range_end);
                    const u64 lw = arena->LastWrite(page - arena_base, next - page);
                    if (copy_size_bytes - copy_before >= MaxGatherBytes ||
                        islands >= MaxGatherIslands || lw == 0 || !scheduler.IsFree(lw) ||
                        memory_tracker->IsRegionCpuModified(page, next - page)) {
                        flush_run(page);
                        run_start = next;
                    }
                    page = next;
                }
                flush_run(range_end);
            });
            for (size_t i = runs_before; i < hot_runs.size(); ++i) {
                gpu_modified_ranges.Subtract(hot_runs[i].first, hot_runs[i].second);
            }
            if (readback_stats_enabled) {
                readback_gather_requests.fetch_add(1, std::memory_order_relaxed);
                readback_gather_islands.fetch_add(islands, std::memory_order_relaxed);
                readback_gather_bytes.fetch_add(copy_size_bytes - copy_before,
                                                std::memory_order_relaxed);
            }
        } else if (readback_stats_enabled) {
            readback_gather_declined.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (total_size_bytes == 0) {
        // Every island was stale-skipped: RAM is already right, but the pages must still be
        // unprotected or the same fault fires forever.
        if (stale_bytes != 0) {
            memory_tracker->UnmarkRegionAsGpuModified(download_addr, download_size);
            ClearExactWritePagesInner(download_addr, download_size);
            if (readback_stats_enabled) {
                readback_stale_bytes.fetch_add(stale_bytes, std::memory_order_relaxed);
            }
        } else if (saw_gpu_mark) {
            // tlg: marked as written by the GPU with nothing recorded: there is nothing to copy, and
            // with the mark left in place the same read fault would come back forever.
            memory_tracker->UnmarkRegionAsGpuModified(download_addr, download_size);
            ClearExactWritePagesInner(download_addr, download_size);
            // tlg (#89): from here on the region reads from RAM; an image over it would be
            // re-uploaded from RAM too (texture cache "Image refresh from RAM").
            readback_mark_cleared.fetch_add(1, std::memory_order_relaxed);
            readback_mark_cleared_bytes.fetch_add(download_size, std::memory_order_relaxed);
            static std::atomic<u32> reports{0};
            if (reports.fetch_add(1, std::memory_order_relaxed) < 20) {
                std::printf("Readback: GPU mark without data at %#llx size %#llx\n",
                            static_cast<unsigned long long>(download_addr),
                            static_cast<unsigned long long>(download_size));
                std::fflush(stdout);
            }
        }
        if (readback_stats_enabled) {
            readback_empty_requests.fetch_add(1, std::memory_order_relaxed);
        }
        ReportReadbackStats();
        return;
    }
    if (readback_stats_enabled) {
        readback_gpu_completions.fetch_add(1, std::memory_order_relaxed);
        readback_copy_ranges.fetch_add(copies.size(), std::memory_order_relaxed);
        readback_copy_bytes.fetch_add(copy_size_bytes, std::memory_order_relaxed);
        readback_staging_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    }
    const auto download = staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
    for (auto& copy : copies) {
        copy.dstOffset += download.offset;
    }
    // tlg: when the last GPU write to this data has finished, the copy runs on the second
    // queue and waits only for itself. The open command buffer and every submission still in
    // flight are left alone; upstream finishes the whole GPU queue for each readback.
    u64 last_write = 0;
    for (const auto& copy : copies) {
        last_write = std::max(last_write, arena->LastWrite(copy.srcOffset, copy.size));
    }
    bool write_done = last_write != 0 && scheduler.IsFree(last_write);
    if (readback_stats_enabled) {
        if (last_write == 0) {
            readback_writes_unknown.fetch_add(1, std::memory_order_relaxed);
        } else if (write_done) {
            readback_writes_done.fetch_add(1, std::memory_order_relaxed);
        } else if (last_write < scheduler.CurrentTick()) {
            readback_writes_submitted.fetch_add(1, std::memory_order_relaxed);
        } else {
            readback_writes_recording.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const auto wait_start = std::chrono::steady_clock::now();
    // tlg: a last write that is submitted but not finished only needs a wait for its own
    // tick, not a Finish() of the whole queue behind it; after the wait the side-queue copy
    // is as safe as for a finished write. TLG_RB_TICKWAIT=0 restores the old full finish.
    static const bool tick_wait = [] {
        const char* env = std::getenv("TLG_RB_TICKWAIT");
        return !env || env[0] != '0';
    }();
    if (tick_wait && !write_done && last_write != 0 && last_write < scheduler.CurrentTick() &&
        !TlgToggle::Disabled2(TlgToggle::ReadbackSideQueue)) {
        scheduler.Wait(last_write);
        write_done = true;
    }
    const bool side = write_done && !TlgToggle::Disabled2(TlgToggle::ReadbackSideQueue) &&
                      CopyOnReadbackQueue(arena, download.buffer, copies, last_write);
    if (!side) {
        runtime.CopyBuffer(arena, download.buffer, copies);
        scheduler.Finish();
    }
    if (readback_stats_enabled) {
        const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - wait_start)
                                            .count());
        (side ? readback_side_ns : readback_finish_ns).fetch_add(ns, std::memory_order_relaxed);
        if (side) {
            readback_side_copies.fetch_add(1, std::memory_order_relaxed);
        }
    }

    download.buffer->Invalidate(download.offset, download.size);
    for (size_t i = 0; i < copies.size(); ++i) {
        const auto& copy = copies[i];
        const VAddr dst_addr = arena_base + copy.srcOffset;
        const u8* src = download.mapped + (copy.dstOffset - download.offset);
        if (i < requested_copies) {
            NoteDownloadChanged(dst_addr, src, copy.size);
            memory->TryWriteBacking(std::bit_cast<u8*>(dst_addr), src, copy.size);
            continue;
        }
        // Hot data: checked again page by page under the region lock, so a guest write since
        // the gather is neither overwritten nor raced (SotC: a size the game had just read from
        // a file, replaced by stale GPU bytes, asked for a 59 GiB allocation).
        const u64 skipped = memory_tracker->WriteUnlessCpuModified(
            dst_addr, copy.size, [&](VAddr part_addr, u64 part_size) {
                memory->TryWriteBacking(std::bit_cast<u8*>(part_addr), src + (part_addr - dst_addr),
                                        part_size);
            });
        if (skipped && readback_stats_enabled) {
            readback_hot_skipped.fetch_add(skipped, std::memory_order_relaxed);
        }
    }
    memory_tracker->UnmarkRegionAsGpuModified(download_addr, download_size);
    ClearExactWritePagesInner(download_addr, download_size);
    for (const auto& [run_addr, run_size] : hot_runs) {
        memory_tracker->UnmarkRegionAsGpuModified(run_addr, run_size);
        ClearExactWritePagesInner(run_addr, run_size);
    }
    // Every island in the window was written back (or stale-skipped), so its fully covered
    // 64 KiB groups are current at their write ticks.
    arena->NoteDownloaded(download_addr - arena_base, download_size);
    if (stale_bytes != 0 && readback_stats_enabled) {
        readback_stale_bytes.fetch_add(stale_bytes, std::memory_order_relaxed);
    }
    // tlg: prefetch the arena's remaining dirty islands in the background (TLG_RB_ASYNC=1).
    // Default OFF: measured -20% on the condor route 2026-10-29 - the copy's GPU-side wait on
    // the youngest producer tick occupies the side queue and every later readback queues
    // behind it. Kept for reference only.
    static const bool async_enabled = [] {
        const char* env = std::getenv("TLG_RB_ASYNC");
        return env && env[0] == '1';
    }();
    if (async_enabled && !async_active && !TlgToggle::Disabled2(TlgToggle::ReadbackSideQueue)) {
        IssueAsyncReadback(arena);
    }
    ReportReadbackStats();
}

bool BufferCache::CopyOnReadbackQueue(const Buffer* arena, const Buffer* dst,
                                      std::span<const vk::BufferCopy> copies, u64 last_write) {
    const vk::Queue queue = instance.GetReadbackQueue();
    if (!queue) {
        return false;
    }
    const vk::Device device = instance.GetDevice();
    if (!readback_pool) {
        auto [pool_result, pool] = device.createCommandPoolUnique({
            .flags = vk::CommandPoolCreateFlagBits::eTransient |
                     vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = instance.GetReadbackQueueFamilyIndex(),
        });
        auto [fence_result, fence] = device.createFenceUnique({});
        if (pool_result != vk::Result::eSuccess || fence_result != vk::Result::eSuccess) {
            return false;
        }
        auto [alloc_result, cmdbufs] = device.allocateCommandBuffers({
            .commandPool = *pool,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = 1,
        });
        if (alloc_result != vk::Result::eSuccess) {
            return false;
        }
        readback_pool = std::move(pool);
        readback_fence = std::move(fence);
        readback_cmdbuf = cmdbufs.front();
        LOG_INFO(Render_Vulkan, "tlg: readback cmdbuf {} on family {}",
                 static_cast<void*>(static_cast<VkCommandBuffer>(readback_cmdbuf)),
                 instance.GetReadbackQueueFamilyIndex());
    }

    const vk::CommandBufferBeginInfo begin_info{
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    if (readback_cmdbuf.begin(begin_info) != vk::Result::eSuccess) {
        return false;
    }
    readback_cmdbuf.copyBuffer(arena->Handle(), dst->Handle(), static_cast<u32>(copies.size()),
                               copies.data());
    const vk::MemoryBarrier2 host_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    readback_cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &host_barrier,
    });
    if (readback_cmdbuf.end() != vk::Result::eSuccess) {
        return false;
    }

    // The wait on the main timeline is already satisfied; it makes the writes visible here.
    const vk::Semaphore timeline = scheduler.GetWorkSemaphore()->Handle();
    const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
    const vk::TimelineSemaphoreSubmitInfo timeline_si{
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &last_write,
    };
    const vk::SubmitInfo submit_info{
        .pNext = &timeline_si,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &timeline,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &readback_cmdbuf,
    };
    const vk::Result submit_result = queue.submit(submit_info, *readback_fence);
    ASSERT_MSG(submit_result == vk::Result::eSuccess, "Readback submit failed: {}",
               vk::to_string(submit_result));
    const vk::Result wait_result =
        device.waitForFences(*readback_fence, true, std::numeric_limits<u64>::max());
    ASSERT_MSG(wait_result == vk::Result::eSuccess, "Readback fence wait failed: {}",
               vk::to_string(wait_result));
    const vk::Result reset_result = device.resetFences(*readback_fence);
    ASSERT_MSG(reset_result == vk::Result::eSuccess, "Readback fence reset failed: {}",
               vk::to_string(reset_result));
    return true;
}

void BufferCache::ResolveAsyncReadback(const Buffer* arena) {
    const vk::Device device = instance.GetDevice();
    if (arena != async_arena) {
        // Another arena faulted: only land the copy when it is already done.
        if (device.getFenceStatus(*async_fence) != vk::Result::eSuccess) {
            return;
        }
    } else {
        // The fault needs pages this copy owns, so it must land now. The producer tick was
        // submitted before the copy went out, so the fence always signals without our help.
        const vk::Result wait_result =
            device.waitForFences(*async_fence, true, std::numeric_limits<u64>::max());
        ASSERT_MSG(wait_result == vk::Result::eSuccess, "Async readback fence wait failed: {}",
                   vk::to_string(wait_result));
    }
    const vk::Result reset_result = device.resetFences(*async_fence);
    ASSERT_MSG(reset_result == vk::Result::eSuccess, "Async readback fence reset failed: {}",
               vk::to_string(reset_result));
    async_staging->Invalidate(0, AsyncStagingBytes);
    for (const auto& copy : async_copies) {
        const u8* src = async_staging->mapped_data.data() + copy.staging_offset;
        // Checked page by page: a guest write since the gather wins over the GPU bytes.
        memory_tracker->WriteUnlessCpuModified(
            copy.addr, copy.size, [&](VAddr part_addr, u64 part_size) {
                memory->TryWriteBacking(std::bit_cast<u8*>(part_addr),
                                        src + (part_addr - copy.addr), part_size);
            });
        memory_tracker->UnmarkRegionAsGpuModified(copy.addr, copy.size);
        ClearExactWritePagesInner(copy.addr, copy.size);
    }
    async_copies.clear();
    async_arena = nullptr;
    async_active = false;
}

void BufferCache::IssueAsyncReadback(const Buffer* arena) {
    ApplyDiscardedRanges();
    const vk::Queue queue = instance.GetReadbackQueue();
    if (!queue || !readback_pool) {
        // The pool exists once the synchronous side-queue path has run; until then the scene
        // has produced no side copies and a prefetch has nothing proven to gain.
        return;
    }
    // Gather the islands whose producer is already submitted. A recording tick cannot be
    // used: this thread is the one that will submit it, and the copy's GPU-side wait on it
    // would then never be satisfied once a same-arena fault blocks on the fence. An unknown
    // producer (0) stays with the synchronous path, which treats it conservatively.
    const VAddr arena_base = arena->cpu_addr;
    const u64 current_tick = scheduler.CurrentTick();
    boost::container::small_vector<vk::BufferCopy, 16> copies;
    u64 total = 0;
    u64 wait_value = 0;
    gpu_modified_ranges.ForEachInRange(arena_base, arena->size_bytes, [&](VAddr start, VAddr end) {
        constexpr u64 align = 64;
        const u64 island_size = end - start;
        const u64 aligned = Common::AlignUp(island_size, align);
        if (copies.size() >= 128 || aligned > AsyncStagingBytes - total) {
            return;
        }
        const u64 lw = arena->LastWrite(start - arena_base, island_size);
        if (lw == 0 || lw >= current_tick) {
            return;
        }
        copies.push_back(vk::BufferCopy{
            .srcOffset = start - arena_base,
            .dstOffset = total,
            .size = island_size,
        });
        wait_value = std::max(wait_value, lw);
        total += aligned;
    });
    if (copies.empty()) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    if (!async_fence) {
        auto [fence_result, fence] = device.createFenceUnique({});
        if (fence_result != vk::Result::eSuccess) {
            return;
        }
        auto [alloc_result, cmdbufs] = device.allocateCommandBuffers({
            .commandPool = *readback_pool,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = 1,
        });
        if (alloc_result != vk::Result::eSuccess) {
            return;
        }
        async_fence = std::move(fence);
        async_cmdbuf = cmdbufs.front();
        async_staging = std::make_unique<Buffer>(instance, 0, AsyncStagingBytes,
                                                 MemoryType::HostCached,
                                                 "tlg async readback staging");
    }
    const vk::CommandBufferBeginInfo begin_info{
        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
    };
    if (async_cmdbuf.begin(begin_info) != vk::Result::eSuccess) {
        return;
    }
    async_cmdbuf.copyBuffer(arena->Handle(), async_staging->Handle(),
                            static_cast<u32>(copies.size()), copies.data());
    const vk::MemoryBarrier2 host_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eCopy,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    async_cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &host_barrier,
    });
    if (async_cmdbuf.end() != vk::Result::eSuccess) {
        return;
    }
    // The producer tick is waited for on the GPU; the submit returns at once.
    const vk::Semaphore timeline = scheduler.GetWorkSemaphore()->Handle();
    const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eTransfer;
    const vk::TimelineSemaphoreSubmitInfo timeline_si{
        .waitSemaphoreValueCount = 1,
        .pWaitSemaphoreValues = &wait_value,
    };
    const vk::SubmitInfo submit_info{
        .pNext = &timeline_si,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &timeline,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &async_cmdbuf,
    };
    if (queue.submit(submit_info, *async_fence) != vk::Result::eSuccess) {
        return;
    }
    async_copies.clear();
    for (const auto& copy : copies) {
        // Out of gpu_modified_ranges so no later gather downloads it twice; the pages stay
        // tracker-protected until the writeback, so reads still fault and resolve first.
        gpu_modified_ranges.Subtract(arena_base + copy.srcOffset, copy.size);
        async_copies.push_back({arena_base + copy.srcOffset, copy.size, copy.dstOffset});
    }
    async_arena = arena;
    async_active = true;
}

void BufferCache::ReportReadbackStats() {
    if (!readback_stats_enabled) {
        return;
    }
    const u64 now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
    u64 report_ns = readback_report_ns.load(std::memory_order_relaxed);
    if (now_ns - report_ns < 5'000'000'000ULL ||
        !readback_report_ns.compare_exchange_strong(report_ns, now_ns,
                                                    std::memory_order_relaxed)) {
        return;
    }
    const u64 requests = readback_requests.exchange(0, std::memory_order_relaxed);
    const u64 empty_requests = readback_empty_requests.exchange(0, std::memory_order_relaxed);
    const u64 full_batches = readback_full_arena_batches.exchange(0, std::memory_order_relaxed);
    const u64 fallbacks = readback_limit_fallbacks.exchange(0, std::memory_order_relaxed);
    const u64 completions = readback_gpu_completions.exchange(0, std::memory_order_relaxed);
    const u64 ranges = readback_copy_ranges.exchange(0, std::memory_order_relaxed);
    const u64 copy_bytes = readback_copy_bytes.exchange(0, std::memory_order_relaxed);
    const u64 staging_bytes = readback_staging_bytes.exchange(0, std::memory_order_relaxed);
    std::printf("Buffer readbacks (5 s): requests %llu (%llu empty), full-arena batches %llu, "
                "limit fallbacks %llu, GPU completions %llu, ranges %llu, copied %.2f MiB, "
                "staging %.2f MiB; hot regions %llu (%.2f MiB, %.2f MiB CPU-written skipped)\n",
                static_cast<unsigned long long>(requests),
                static_cast<unsigned long long>(empty_requests),
                static_cast<unsigned long long>(full_batches),
                static_cast<unsigned long long>(fallbacks),
                static_cast<unsigned long long>(completions),
                static_cast<unsigned long long>(ranges), copy_bytes / 1048576.0,
                staging_bytes / 1048576.0,
                static_cast<unsigned long long>(readback_hot_regions.exchange(0)),
                readback_hot_bytes.exchange(0) / 1048576.0,
                readback_hot_skipped.exchange(0) / 1048576.0);
    if (TlgStats::write_attrib) {
        const u64 compared =
            TlgStats::download_compared_bytes.exchange(0, std::memory_order_relaxed);
        const u64 changed = TlgStats::download_changed_bytes.exchange(0, std::memory_order_relaxed);
        std::printf("Buffer readback changed bytes (5 s): %.2f MiB of %.2f MiB compared really "
                    "differed (%.1f%%)\n",
                    changed / 1048576.0, compared / 1048576.0,
                    compared ? 100.0 * changed / compared : 0.0);
    }
    std::printf("Buffer readback write gather (5 s): %llu write faults took %llu finished "
                "neighbour islands along (%.2f MiB), %llu declined (own writer not done)\n",
                static_cast<unsigned long long>(readback_gather_requests.exchange(0)),
                static_cast<unsigned long long>(readback_gather_islands.exchange(0)),
                readback_gather_bytes.exchange(0) / 1048576.0,
                static_cast<unsigned long long>(readback_gather_declined.exchange(0)));
    std::printf("Buffer discards (5 s): %llu overwritten ranges dropped GPU-written bytes the guest "
                "replaced (%.2f KiB), %.2f KiB kept out of buffer readbacks, %llu empty readbacks "
                "cleared their GPU mark, %llu ring overflows; TLG_LEGACY_DISCARD_RANGES=1 keeps them\n",
                static_cast<unsigned long long>(discard_drops.exchange(0, std::memory_order_relaxed)),
                discard_drop_bytes.exchange(0, std::memory_order_relaxed) / 1024.0,
                discard_skipped_writeback_bytes.exchange(0, std::memory_order_relaxed) / 1024.0,
                static_cast<unsigned long long>(
                    discard_empty_fallbacks.exchange(0, std::memory_order_relaxed)),
                static_cast<unsigned long long>(
                    discard_ring_overflows.exchange(0, std::memory_order_relaxed)));
    std::printf("Buffer readback stale skips (5 s): %.2f MiB not re-downloaded, %llu write "
                "faults resolved without a flush; %llu GPU marks cleared without data (%.2f MiB)\n",
                readback_stale_bytes.exchange(0, std::memory_order_relaxed) / 1048576.0,
                static_cast<unsigned long long>(
                    readback_false_share_skips.exchange(0, std::memory_order_relaxed)),
                static_cast<unsigned long long>(
                    readback_mark_cleared.exchange(0, std::memory_order_relaxed)),
                readback_mark_cleared_bytes.exchange(0, std::memory_order_relaxed) / 1048576.0);
    std::printf("Buffer readback waits (5 s): %.1f ms in Finish, %.1f ms in %llu side copies; "
                "last GPU write done %llu, submitted %llu, still "
                "recording %llu, unknown %llu; fence flushes EOP %llu, EOS %llu, WRITE_DATA %llu, "
                "RELEASE_MEM %llu, compute WRITE_DATA %llu\n",
                readback_finish_ns.exchange(0, std::memory_order_relaxed) / 1e6,
                readback_side_ns.exchange(0, std::memory_order_relaxed) / 1e6,
                static_cast<unsigned long long>(readback_side_copies.exchange(0)),
                static_cast<unsigned long long>(readback_writes_done.exchange(0)),
                static_cast<unsigned long long>(readback_writes_submitted.exchange(0)),
                static_cast<unsigned long long>(readback_writes_recording.exchange(0)),
                static_cast<unsigned long long>(readback_writes_unknown.exchange(0)),
                static_cast<unsigned long long>(
                    TlgStats::fence_flushes[TlgStats::FenceEop].exchange(0)),
                static_cast<unsigned long long>(
                    TlgStats::fence_flushes[TlgStats::FenceEos].exchange(0)),
                static_cast<unsigned long long>(
                    TlgStats::fence_flushes[TlgStats::FenceWriteData].exchange(0)),
                static_cast<unsigned long long>(
                    TlgStats::fence_flushes[TlgStats::FenceReleaseMem].exchange(0)),
                static_cast<unsigned long long>(
                    TlgStats::fence_flushes[TlgStats::FenceComputeWriteData].exchange(0)));
    std::fflush(stdout);
}

bool BufferCache::EagerEnabled() {
    return EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
}

void BufferCache::NoteReadback(VAddr addr, u64 size) {
    if (!EagerEnabled()) {
        return;
    }
    std::scoped_lock lock{eager_mutex};
    for (VAddr page = Common::AlignDown(addr, EagerPageSize); page < addr + size;
         page += EagerPageSize) {
        auto [it, inserted] = eager_pages.try_emplace(page);
        if (!inserted) {
            it->second.idle = 0;
            it->second.skip = 0;
            continue;
        }
        u64 offset;
        if (!eager_free_offsets.empty()) {
            offset = eager_free_offsets.back();
            eager_free_offsets.pop_back();
        } else if (eager_next_offset + EagerPageSize <= EagerBufferSize) {
            offset = eager_next_offset;
            eager_next_offset += EagerPageSize;
        } else {
            eager_pages.erase(it);
            break;
        }
        it->second = EagerPage{offset, 0, true, false, 0, 0, 0};
    }
    eager_count.store(static_cast<u32>(eager_pages.size()), std::memory_order_release);
}

void BufferCache::ApplyEagerSubtractsLocked() {
    for (const VAddr page : eager_subtracts) {
        gpu_modified_ranges.Subtract(page, EagerPageSize);
    }
    eager_subtracts.clear();
}

void BufferCache::MarkEagerStale(VAddr addr, u64 size) {
    if (!eager_count.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{eager_mutex};
    for (auto it = eager_pages.lower_bound(Common::AlignDown(addr, EagerPageSize));
         it != eager_pages.end() && it->first < addr + size; ++it) {
        it->second.dirty = true;
        it->second.valid = false;
    }
}

void BufferCache::NoteGpuWriteForEager(VAddr addr, u64 size) {
    MarkDeferredStale(addr, size, false);
    if (!eager_count.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{eager_mutex};
    ApplyEagerSubtractsLocked();
    for (auto it = eager_pages.lower_bound(Common::AlignDown(addr, EagerPageSize));
         it != eager_pages.end() && it->first < addr + size; ++it) {
        auto& page = it->second;
        if (page.valid) {
            page.backoff = std::min<u8>(static_cast<u8>(page.backoff * 2 + 1), EagerMaxBackoff);
            page.skip = page.backoff;
            if (ReadbackStatsEnabled()) {
                Readbacks().eager_stale.fetch_add(1);
            }
        }
        page.dirty = true;
        page.valid = false;
    }
}

void BufferCache::EagerCopyAtFence() {
    if (deferred_count.load(std::memory_order_acquire)) {
        PruneDeferredReadbacks();
    }
    if (!eager_count.load(std::memory_order_acquire)) {
        return;
    }
    if (!eager_buffer) {
        eager_buffer = std::make_unique<Buffer>(instance, 0, EagerBufferSize, MemoryType::HostCached,
                                                "tlg eager readback");
    }
    std::scoped_lock lock{eager_mutex};
    ApplyEagerSubtractsLocked();
    const Buffer* arena = nullptr;
    boost::container::small_vector<vk::BufferCopy, 64> copies;
    boost::container::small_vector<EagerPage*, 64> copied;
    u64 skipped = 0;
    const auto flush_copies = [&] {
        if (!copies.empty()) {
            runtime.CopyBuffer(arena, eager_buffer.get(), copies);
            copies.clear();
        }
    };
    for (auto it = eager_pages.begin(); it != eager_pages.end();) {
        auto& page = it->second;
        if (++page.idle > EagerIdleFences) {
            eager_free_offsets.push_back(page.offset);
            it = eager_pages.erase(it);
            continue;
        }
        if (page.dirty && page.skip > 0 &&
            memory_tracker->IsRegionGpuModified(it->first, EagerPageSize)) {
            --page.skip;
            ++skipped;
        } else if (page.dirty && memory_tracker->IsRegionGpuModified(it->first, EagerPageSize)) {
            const u64 block = it->first >> block_shift;
            const Buffer* page_arena =
                GetArena(block, (it->first + EagerPageSize - 1) >> block_shift);
            if (page_arena != arena) {
                flush_copies();
                arena = page_arena;
            }
            copies.push_back(vk::BufferCopy{.srcOffset = it->first - arena->cpu_addr,
                                            .dstOffset = page.offset,
                                            .size = EagerPageSize});
            copied.push_back(&page);
        }
        ++it;
    }
    eager_count.store(static_cast<u32>(eager_pages.size()), std::memory_order_release);
    flush_copies();
    if (ReadbackStatsEnabled()) {
        Readbacks().eager_copied.fetch_add(copied.size());
        Readbacks().eager_skipped.fetch_add(skipped);
        ReportReadbacks();
    }
    if (copied.empty()) {
        return;
    }
    const u64 tick = scheduler.CurrentTick();
    Vulkan::SubmitInfo info{};
    scheduler.Flush(info);
    for (EagerPage* page : copied) {
        page->tick = tick;
        page->dirty = false;
        page->valid = true;
    }
}

bool BufferCache::TryEagerRead(VAddr addr, u64 size) {
    if (!eager_count.load(std::memory_order_acquire)) {
        return false;
    }
    const VAddr page_addr = Common::AlignDown(addr, EagerPageSize);
    if (addr + size > page_addr + EagerPageSize || !eager_buffer) {
        return false;
    }
    u64 offset, tick;
    {
        std::scoped_lock lock{eager_mutex};
        const auto it = eager_pages.find(page_addr);
        if (it == eager_pages.end() || !it->second.valid ||
            !memory_tracker->IsRegionGpuModified(page_addr, EagerPageSize)) {
            return false;
        }
        it->second.idle = 0;
        offset = it->second.offset;
        tick = it->second.tick;
    }
    WaitReadbackTick(tick);
    std::scoped_lock lock{eager_mutex};
    const auto it = eager_pages.find(page_addr);
    if (it == eager_pages.end() || !it->second.valid || it->second.tick != tick) {
        return false;
    }
    eager_buffer->Invalidate(offset, EagerPageSize);
    const bool applied = memory_tracker->ApplyGpuCopyIf(
        page_addr, EagerPageSize, [] { return true; },
        [&](VAddr start, VAddr end) {
            memory->TryWriteBacking(
                reinterpret_cast<void*>(start),
                eager_buffer->mapped_data.data() + offset + (start - page_addr), end - start);
        });
    if (!applied) {
        return false;
    }
    eager_subtracts.push_back(page_addr);
    it->second.valid = false;
    it->second.backoff = 0;
    it->second.skip = 0;
    if (ReadbackStatsEnabled()) {
        Readbacks().eager_used.fetch_add(1);
    }
    return true;
}

bool BufferCache::DeferredReadbackEnabled() {
    return EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
}

bool BufferCache::LocalReadbackJoin() {
    return true;
}

std::shared_ptr<BufferCache::DeferredReadback> BufferCache::StartDeferredReadback(VAddr device_addr,
                                                                                  u64 size) {
    PruneDeferredReadbacks();
    const auto [arena, window_start, window_end] = GetReadbackWindow(device_addr, size);
    {
        std::scoped_lock lock{deferred_mutex};
        for (const auto& readback : deferred_readbacks) {
            if (!readback->Done() && !readback->stale && readback->start <= window_start &&
                window_end <= readback->end) {
                if (ReadbackStatsEnabled()) {
                    Readbacks().joined.fetch_add(1);
                }
                return readback;
            }
        }
    }
    SettleDeferredReadbacks(window_start, window_end);
    if (eager_count.load(std::memory_order_acquire)) {
        std::scoped_lock lock{eager_mutex};
        ApplyEagerSubtractsLocked();
    }

    auto readback = std::make_shared<DeferredReadback>();
    readback->arena_base = arena->cpu_addr;
    readback->start = window_start;
    readback->end = window_end;
    const u64 seq_at_collect = discard_seq.load(std::memory_order_acquire);
    const u64 total_size_bytes =
        CollectDownloads(arena, window_start, window_end - window_start, readback->copies);
    if (total_size_bytes == 0) {
        if (TlgStats::perf_diag_enabled)
            TlgStats::buffer_empty.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (TlgStats::perf_diag_enabled) {
        TlgStats::buffer_copies.fetch_add(1, std::memory_order_relaxed);
        TlgStats::buffer_ranges.fetch_add(readback->copies.size(), std::memory_order_relaxed);
        TlgStats::buffer_staged_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    }
    readback->staging =
        staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached, 0, true);
    for (auto& copy : readback->copies) {
        copy.dstOffset += readback->staging.offset;
    }
    runtime.CopyBuffer(arena, readback->staging.buffer, readback->copies);
    readback->tick = scheduler.CurrentTick();
    Vulkan::SubmitInfo info{};
    scheduler.Flush(info);
    {
        std::scoped_lock lock{deferred_mutex};
        deferred_readbacks.push_back(readback);
        deferred_count.store(static_cast<u32>(deferred_readbacks.size()),
                             std::memory_order_release);
    }
    // A discard since the collect may have missed this readback (it was not listed yet): its
    // ranges are added here; DiscardForOverwrite adds them from now on. Both sides take
    // discarded_mutex after their own step (listing here, counting there), so one of them
    // always sees the other.
    if (DiscardDropsRanges()) {
        std::scoped_lock lock{discarded_mutex};
        const u64 seq_now = discard_seq.load(std::memory_order_relaxed);
        if (seq_now != seq_at_collect) {
            if (seq_now - seq_at_collect > RecentDiscards) {
                // More discards than the ring keeps: the copy is not trusted (recovered, not
                // applied); counted, never seen so far.
                readback->stale.store(true);
                discard_ring_overflows.fetch_add(1, std::memory_order_relaxed);
            }
            std::scoped_lock readback_lock{readback->mutex};
            const u64 first = std::max(seq_at_collect + 1,
                                       seq_now > RecentDiscards ? seq_now - RecentDiscards + 1 : u64{1});
            for (u64 seq = first; seq <= seq_now; ++seq) {
                const auto& d = recent_discards[seq % RecentDiscards];
                if (d.seq == seq && d.addr < window_end && window_start < d.addr + d.size) {
                    readback->discarded.emplace_back(d.addr, d.size);
                }
            }
        }
    }
    if (ReadbackStatsEnabled()) {
        Readbacks().deferred.fetch_add(1);
        Readbacks().deferred_bytes.fetch_add(total_size_bytes);
    }
    return readback;
}

std::shared_ptr<BufferCache::DeferredReadback> BufferCache::PendingDeferredReadback(
    VAddr device_addr, u64 size) {
    if (!deferred_count.load(std::memory_order_acquire)) {
        return nullptr;
    }
    const auto window = GetReadbackWindow(device_addr, size);
    const VAddr window_start = std::get<1>(window);
    const VAddr window_end = std::get<2>(window);
    std::scoped_lock lock{deferred_mutex};
    for (const auto& readback : deferred_readbacks) {
        if (!readback->Done() && !readback->stale && readback->start <= window_start &&
            window_end <= readback->end) {
            return readback;
        }
    }
    return nullptr;
}

bool BufferCache::FinishDeferredReadback(DeferredReadback& readback, bool wait) {
    if (wait) {
        WaitReadbackTick(readback.tick);
    }
    std::scoped_lock lock{readback.mutex};
    if (readback.applied.load(std::memory_order_acquire)) {
        return true;
    }
    if (readback.recovered.load(std::memory_order_acquire) || readback.stale.load()) {
        return false;
    }
    readback.staging.Invalidate();
    const u8* const mapped = readback.staging.mapped - readback.staging.offset;
    const bool applied = memory_tracker->ApplyGpuCopyIf(
        readback.start, readback.end - readback.start, [&] { return !readback.stale.load(); },
        [&](VAddr start, VAddr end) {
            for (const auto& copy : readback.copies) {
                const VAddr copy_start = readback.arena_base + copy.srcOffset;
                const VAddr lo = std::max<VAddr>(copy_start, start);
                const VAddr hi = std::min<VAddr>(copy_start + copy.size, end);
                if (lo >= hi) {
                    continue;
                }
                // Parts the guest overwrote since the copy was made stay as the guest wrote them.
                VAddr at = lo;
                while (at < hi) {
                    VAddr next = hi, skip_to = at;
                    for (const auto& [d_addr, d_size] : readback.discarded) {
                        if (d_addr <= at && at < d_addr + d_size) {
                            skip_to = std::max<VAddr>(skip_to, std::min<VAddr>(d_addr + d_size, hi));
                        } else if (d_addr > at) {
                            next = std::min<VAddr>(next, d_addr);
                        }
                    }
                    if (skip_to > at) {
                        discard_skipped_writeback_bytes.fetch_add(skip_to - at,
                                                                  std::memory_order_relaxed);
                        at = skip_to;
                        continue;
                    }
                    memory->TryWriteBacking(reinterpret_cast<void*>(at),
                                            mapped + copy.dstOffset + (at - copy_start), next - at);
                    at = next;
                }
            }
        });
    if (!applied) {
        return false;
    }
    readback.applied.store(true, std::memory_order_release);
    return true;
}

void BufferCache::RecoverDeferredReadback(DeferredReadback& readback) {
    ApplyDiscardedRanges();
    std::scoped_lock lock{readback.mutex};
    if (readback.Done()) {
        return;
    }
    for (const auto& copy : readback.copies) {
        gpu_modified_ranges.Add(readback.arena_base + copy.srcOffset, copy.size);
    }
    for (const auto& [addr, size] : readback.discarded) {
        gpu_modified_ranges.Subtract(addr, size);
    }
    readback.recovered.store(true, std::memory_order_release);
}

void BufferCache::SettleDeferredReadbacks(VAddr start, VAddr end) {
    if (!deferred_count.load(std::memory_order_acquire)) {
        return;
    }
    boost::container::small_vector<std::shared_ptr<DeferredReadback>, 8> overlapping;
    {
        std::scoped_lock lock{deferred_mutex};
        for (const auto& readback : deferred_readbacks) {
            if (!readback->Done() && readback->start < end && start < readback->end) {
                overlapping.push_back(readback);
            }
        }
    }
    for (const auto& readback : overlapping) {
        if (readback->stale.load() || !FinishDeferredReadback(*readback, true)) {
            RecoverDeferredReadback(*readback);
        }
    }
}

void BufferCache::PruneDeferredReadbacks() {
    if (!deferred_count.load(std::memory_order_acquire)) {
        return;
    }
    boost::container::small_vector<std::shared_ptr<DeferredReadback>, 8> stale;
    {
        std::scoped_lock lock{deferred_mutex};
        for (const auto& readback : deferred_readbacks) {
            if (!readback->Done() && readback->stale.load()) {
                stale.push_back(readback);
            }
        }
    }
    for (const auto& readback : stale) {
        RecoverDeferredReadback(*readback);
    }
    std::scoped_lock lock{deferred_mutex};
    std::erase_if(deferred_readbacks, [this](const std::shared_ptr<DeferredReadback>& readback) {
        if (!readback->Done()) {
            return false;
        }
        staging_pool.FreeDeferred(readback->staging);
        return true;
    });
    deferred_count.store(static_cast<u32>(deferred_readbacks.size()), std::memory_order_release);
}

void BufferCache::MarkDeferredStale(VAddr addr, u64 size, bool cpu) {
    if (!deferred_count.load(std::memory_order_acquire)) {
        return;
    }
    boost::container::small_vector<std::shared_ptr<DeferredReadback>, 4> marked;
    {
        std::scoped_lock lock{deferred_mutex};
        for (const auto& readback : deferred_readbacks) {
            if (!readback->Done() && readback->start < addr + size && addr < readback->end) {
                readback->stale.store(true);
                if (cpu) {
                    marked.push_back(readback);
                }
            }
        }
    }
    for (const auto& readback : marked) {
        std::scoped_lock lock{readback->mutex};
    }
}

namespace {
// tlg: TLG_BUFFER_STATS=1 — how buffer bindings reach the GPU, by guest region (256 MiB),
// printed every 5 s: small read-only copies into the stream buffer, arena bindings, and the
// bytes those re-upload after CPU writes. Input for engine-level short paths.
struct BufferStats {
    struct Region {
        u64 stream_count{}, stream_bytes{}, arena_count{}, arena_bytes{}, upload_bytes{};
    };
    std::map<u64, Region> regions;
    /// Hot window: frame of the last binding per 64 KiB block, and the distribution of the
    /// frames between uses (1, 2, 3, 4, 5-8, 9-16, 17+): the ring's reuse distance.
    std::unordered_map<u64, u64> last_use;
    std::array<u64, 7> reuse{};
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
    u64 calls = 0;
};
/// 256 MiB regions; 1 MiB inside the hot 0x104xxxxxxx window (the engine's frame data).
BufferStats& Stats();
void NoteHotUse(VAddr address, u32 size) {
    if ((address >> 28) != 0x104) {
        return;
    }
    auto& st = Stats();
    const u64 frame = TlgStats::gpu_frames.load(std::memory_order_relaxed);
    for (u64 block = address >> 16; block <= (address + size - 1) >> 16; ++block) {
        auto [it, inserted] = st.last_use.try_emplace(block, frame);
        if (!inserted && it->second != frame) {
            const u64 d = frame - it->second;
            ++st.reuse[d <= 4 ? d - 1 : d <= 8 ? 4 : d <= 16 ? 5 : 6];
            it->second = frame;
        }
    }
}
u64 RegionKey(VAddr address) {
    return (address >> 28) == 0x104 ? (address >> 20) | (1ull << 40) : address >> 28;
}
bool BufferStatsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("TLG_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    return enabled;
}
BufferStats& Stats() {
    static BufferStats stats;
    return stats;
}
void PrintBufferStats() {
    auto& st = Stats();
    if ((++st.calls & 4095) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - st.window).count();
    if (seconds < 5.0) {
        return;
    }
    std::printf("Buffer stats (%.1f s, per second): region, stream copies/bytes, arena bindings, "
                "re-uploaded bytes\n", seconds);
    std::printf("  hot window reuse distance in frames (1,2,3,4,5-8,9-16,17+): %llu %llu %llu %llu "
                "%llu %llu %llu\n",
                (unsigned long long)st.reuse[0], (unsigned long long)st.reuse[1],
                (unsigned long long)st.reuse[2], (unsigned long long)st.reuse[3],
                (unsigned long long)st.reuse[4], (unsigned long long)st.reuse[5],
                (unsigned long long)st.reuse[6]);
    st.reuse = {};
    for (const auto& [region, r] : st.regions) {
        const u64 base = (region >> 40) ? (region & ((1ull << 40) - 1)) << 20 : region << 28;
        if ((region >> 40) && r.stream_bytes + r.upload_bytes < 1e6 * seconds) {
            continue; // quiet MiB of the hot window
        }
        std::printf("  %#012llx: %8.0f copies %8.2f MB, %8.0f arena %8.2f MB bound, %8.2f MB uploads\n",
                    static_cast<unsigned long long>(base), r.stream_count / seconds,
                    r.stream_bytes / seconds / 1e6, r.arena_count / seconds,
                    r.arena_bytes / seconds / 1e6,
                    r.upload_bytes / seconds / 1e6);
    }
    st.regions.clear();
    st.window = now;
}
} // namespace

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer) {
    if (is_written) {
        NoteGpuWriteForEager(device_addr, size);
    }
    texture_cache.ResolveReadbacks(device_addr, size, true, ReadbackSource::BufferObtain);
    const bool stats = BufferStatsEnabled();
    if (stats) {
        PrintBufferStats();
        NoteHotUse(device_addr, size);
    }
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!is_written && size <= STREAM_THRESHOLD && !IsRegionGpuModified(device_addr, size)) {
        if (stats) {
            auto& region = Stats().regions[RegionKey(device_addr)];
            ++region.stream_count;
            region.stream_bytes += size;
        }
        // tlg: the guest data is copied on a copy thread, started now; submission and
        // guest-visible fences wait for it (Scheduler::WaitHostCopies).
        if (!stream_buffer.mapped_data.empty() &&
            !TlgToggle::Disabled(TlgToggle::DeferredStreamCopies)) {
            if (const auto offset = stream_buffer.Reserve(size, instance.UniformMinAlignment())) {
                SmallGuestCopy({
                    .run = &RunGuestCopy,
                    .context = this,
                    .source = device_addr,
                    .destination = reinterpret_cast<u64>(stream_buffer.mapped_data.data() + *offset),
                    .size = size,
                    .extra = reinterpret_cast<u64>(static_cast<Buffer*>(&stream_buffer)),
                });
                return {&stream_buffer, *offset};
            }
        }
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        return {&stream_buffer, offset};
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    EnsureResident(arena, first_block, last_block);
    if (is_written) {
        // Before SynchronizeMemory flags the tracker pages: a write fault that sees a GPU
        // tracker bit must also see these bits, or it would skip the flush (phase 4).
        SetExactWritePages(device_addr, size);
    }
    const u64 uploaded_before = TlgStats::buffer_upload_bytes.load(std::memory_order_relaxed);
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    if (stats) {
        auto& region = Stats().regions[RegionKey(device_addr)];
        ++region.arena_count;
        region.arena_bytes += size;
        region.upload_bytes +=
            TlgStats::buffer_upload_bytes.load(std::memory_order_relaxed) - uploaded_before;
    }
    if (is_written) {
        ApplyDiscardedRanges();
        gpu_modified_ranges.Add(device_addr, size);
        // tlg: Runtime::AccessBuffer notes the tick the write is recorded in; this covers a
        // write that does not pass through it.
        arena->NoteWrite(arena->Offset(device_addr), size, scheduler.CurrentTick());
    }
    return {arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    texture_cache.ResolveReadbacks(device_addr, size, true, ReadbackSource::BufferForImage);
    if (IsRegionGpuModified(device_addr, size)) {
        return ObtainBuffer(device_addr, size, false);
    }
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    if (!TlgToggle::Disabled(TlgToggle::DeferredUploads)) {
        // tlg: texture data is copied on the copy threads (streaming: 100+ MB per frame);
        // the upload reads the staging only after submission, which waits for the copies.
        constexpr u64 Chunk = 1_MB;
        for (u64 offset = 0; offset < staging.size; offset += Chunk) {
            const TlgCopy::Item item{
                .run = &RunGuestCopy,
                .context = this,
                .source = device_addr + offset,
                .destination = reinterpret_cast<u64>(staging.mapped + offset),
                .size = std::min(Chunk, staging.size - offset),
                .extra = reinterpret_cast<u64>(staging.buffer),
            };
            if (staging.size < Chunk) {
                SmallGuestCopy(item);
            } else {
                TlgCopy::Async([item] { item.run(item); });
            }
        }
        return {staging.buffer, staging.offset};
    }
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionGpuModified(addr, size);
}

void BufferCache::ProcessFaultBuffer() {
    fault_manager->ProcessFaultBuffer();
}

void BufferCache::SynchronizeDmaBuffers() {
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (arena_page_bits - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    // Arenas cover contiguous runs of pages: when both ends are in the same one, so is the rest.
    if (const Buffer* arena = address_space[first_page]; arena && arena == address_space[last_page]) {
        return arena;
    }
    // tlg: the pages the new arena covers: the request plus every arena it touches (an arena may
    // join several pages, up to the driver's buffer limit).
    u64 lo = first_page, hi = last_page;
    for (u64 page = first_page; page <= last_page; ++page) {
        if (const Buffer* arena = address_space[page]) {
            lo = std::min<u64>(lo, arena->cpu_addr >> arena_page_bits);
            hi = std::max<u64>(hi, ((arena->cpu_addr + arena->size_bytes) >> arena_page_bits) - 1);
        }
    }
    const u64 num_pages = hi - lo + 1;
    // Over the driver's limit: the old code built such arenas too (two merged arenas could
    // exceed it) and drivers accepted them, so warn instead of stopping.
    if (num_pages > max_arena_pages) {
        LOG_WARNING(Render, "Arena of {} pages of {} MiB exceeds the driver buffer limit "
                    "(request {:#x}+{} MiB)", num_pages, arena_page_size >> 20,
                    first_block << block_shift,
                    ((last_block - first_block + 1) << block_shift) >> 20);
    }

    bool any_arena = false;
    for (u64 page = lo; page <= hi; ++page) {
        any_arena |= address_space[page] != nullptr;
    }
    const u64 base_addr = lo << arena_page_bits;
    const u64 total_size = num_pages << arena_page_bits;
    auto* new_arena = &arenas.emplace_back(instance, base_addr, total_size, MemoryType::Sparse);
    new_arena->PresizeWriteTicks();
    TlgStats::arena_live_count.fetch_add(1, std::memory_order_relaxed);
    TlgStats::arena_live_bytes.fetch_add(total_size, std::memory_order_relaxed);
    if (any_arena) {
        u64 arena_bytes = 0;
        for (const Buffer& arena : arenas) {
            arena_bytes += arena.SizeBytes();
        }
        // tlg: the arena total counts against the card's sparse address space (log start).
        LOG_WARNING(Render, "Migrating arena ({} pages of {} MiB); {} arenas, {} MiB in total",
                    num_pages, arena_page_size >> 20, arenas.size(), arena_bytes >> 20);
        // tlg (issue #79): the request behind it and the load on the driver so far.
        LOG_WARNING(Render,
                    "Arena growth: request {:#x}+{} KiB, {} MiB filled in {} allocations, {} "
                    "sparse binds so far",
                    u64{first_block} << block_shift,
                    (u64{last_block - first_block + 1} << block_shift) >> 10,
                    TlgStats::arena_resident_bytes.load(std::memory_order_relaxed) >> 20,
                    TlgStats::arena_backing_allocs.load(std::memory_order_relaxed),
                    TlgStats::arena_binds_total.load(std::memory_order_relaxed));
        const u64 base_block = base_addr >> block_shift;
        const u64 end_block = (base_addr + total_size) >> block_shift;
        auto* bind = BindsForArena(new_arena);
        resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
            const u64 start = std::max(base_block, backing.start);
            const u64 end = std::min(end_block, backing.end);
            bind->binds.push_back(vk::SparseMemoryBind{
                .resourceOffset = (start - base_block) << block_shift,
                .size = (end - start) << block_shift,
                .memory = backing.memory,
                .memoryOffset = backing.offset + ((start - backing.start) << block_shift),
            });
        });
    }
    for (u64 page = lo; page <= hi; ++page) {
        address_space[page] = new_arena;
    }
    return new_arena;
}

// tlg (issue #79): from iss_pc 662a787a (@HayatoG, after shadPS4-Infamous-FixBuild 4a206865 and
// 0c3fada0). Memory used to become resident a block at a time as the game streamed data in, each
// range its own driver allocation and sparse bind: ~2400 pieces made AMD's Windows driver fail a
// queue submit with ErrorOutOfHostMemory on an RX 580 with gigabytes free. The range is widened
// to aligned granules (kept inside the arena), so far fewer, larger pieces are made.
void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block) {
    if (const u64 granule_blocks = residency_granule_bytes >> block_shift; granule_blocks > 1) {
        const u64 arena_first = arena->CpuAddr() >> block_shift;
        const u64 arena_end = (arena->CpuAddr() + arena->SizeBytes()) >> block_shift;
        first_block = std::max(Common::AlignDown(first_block, granule_blocks), arena_first);
        last_block = std::min(Common::AlignUp(last_block + 1, granule_blocks), arena_end) - 1;
    }
    u32 resident_blocks{};
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1, [&](u64 start, u64 end) {
        resident_blocks += end - start;
        bind_ranges.Add({start, end});
    });

    if (bind_ranges.Empty()) {
        return;
    }
    TlgStats::Timer timer{TlgStats::t_resident};

    vk::MemoryAllocateInfo alloc_info = {
        .allocationSize = u64{resident_blocks} << block_shift,
        .memoryTypeIndex = arena_memory_type_index,
    };
    auto [alloc_result, device_memory] = instance.GetDevice().allocateMemory(alloc_info);
    if (alloc_result == vk::Result::eErrorOutOfDeviceMemory && arena_fallback_memory_type_index) {
        // tlg: from the SotC port (@AjncSystem, thanks): video memory full, the exact size from
        // system memory (slower GPU access) instead of aborting.
        static bool warned = false;
        if (!std::exchange(warned, true)) {
            LOG_WARNING(Render, "Video memory exhausted, placing new buffer memory in system RAM");
        }
        alloc_info.memoryTypeIndex = *arena_fallback_memory_type_index;
        std::tie(alloc_result, device_memory) = instance.GetDevice().allocateMemory(alloc_info);
    }
    if (alloc_result != vk::Result::eSuccess) {
        LOG_CRITICAL(Render, "Out of video and system memory for {} MiB of buffer arena memory "
                             "({} MiB resident)",
                     alloc_info.allocationSize >> 20,
                     TlgStats::arena_resident_bytes.load(std::memory_order_relaxed) >> 20);
        TlgPerfStats::MemoryStopReport();
    }
    ASSERT_CODE_MSG(alloc_result == vk::Result::eSuccess, 24,
                    "Failed to allocate buffer arena memory: {}",
               vk::to_string(alloc_result));
    TlgStats::arena_resident_bytes.fetch_add(alloc_info.allocationSize, std::memory_order_relaxed);
    TlgStats::arena_backing_allocs.fetch_add(1, std::memory_order_relaxed);
    backing_blocks[static_cast<VkDeviceMemory>(device_memory)] += resident_blocks;
    backing_bytes[static_cast<VkDeviceMemory>(device_memory)] = alloc_info.allocationSize;

    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(resident_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);

    u64 memory_offset{};
    ArenaBinds* binds = BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& range : bind_ranges) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = device_memory;
        backing.offset = memory_offset;
        resident_ranges.Add(backing);

        LOG_INFO(Render, "Making range start={}, end={} resident", backing.start, backing.end);

        const auto& bind = binds->binds.emplace_back(vk::SparseMemoryBind{
            .resourceOffset = (range.start << block_shift) - arena->cpu_addr,
            .size = (range.end - range.start) << block_shift,
            .memory = device_memory,
            .memoryOffset = memory_offset,
        });
        memory_offset += bind.size;

        for (u32 block = 0; block < bind.size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + bind.resourceOffset + block;
        }
        const u64 copy_size = (backing.end - backing.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, backing.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    const Buffer* src_buffer{};
    memory_tracker->ForEachUploadRange(
        device_addr, size, is_written,
        [&](u64 addr, u64 size) {
            copies.emplace_back(total_size_bytes, addr, size);
            total_size_bytes += size;
        },
        [&] { src_buffer = UploadCopies(arena, copies, total_size_bytes); });

    if (src_buffer) {
        runtime.CopyBuffer(src_buffer, arena, copies);
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, device_addr, size);
    }
    return false;
}

const Buffer* BufferCache::UploadCopies(const Buffer* arena, std::span<vk::BufferCopy> copies,
                                        size_t total_size_bytes) {
    if (copies.empty()) {
        return nullptr;
    }
    // Resolve before launching host copies: a copy-thread fault could deadlock submission.
    for (const auto& copy : copies) {
        texture_cache.ResolveReadbacks(copy.dstOffset, copy.size, true, ReadbackSource::BufferUpload);
    }
    TlgStats::buffer_upload_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
    // tlg: the guest memory is copied into staging on the copy threads, started now in
    // groups of about 1 MiB; submission and guest-visible fences wait for them
    // (Scheduler::WaitHostCopies).
    if (!TlgToggle::Disabled(TlgToggle::DeferredUploads) && total_size_bytes < 1_MB) {
        // Small uploads join the calling thread's batch.
        for (auto& copy : copies) {
            SmallGuestCopy({
                .run = &RunGuestCopy,
                .context = this,
                .source = copy.dstOffset,
                .destination = reinterpret_cast<u64>(staging.mapped + copy.srcOffset),
                .size = copy.size,
                .extra = reinterpret_cast<u64>(staging.buffer),
            });
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        return staging.buffer;
    }
    if (!TlgToggle::Disabled(TlgToggle::DeferredUploads)) {
        struct HostCopy {
            VAddr source;
            u8* destination;
            u64 size;
        };
        using Group = boost::container::small_vector<HostCopy, 8>;
        auto group = std::make_shared<Group>();
        u64 group_bytes = 0;
        const auto launch = [&] {
            TlgCopy::Async([group, memory = memory, staging] {
                for (const auto& copy : *group) {
                    memory->CopySparseMemory(copy.source, copy.destination, copy.size);
                }
                staging.Flush();
            });
        };
        for (auto& copy : copies) {
            group->push_back({copy.dstOffset, staging.mapped + copy.srcOffset, copy.size});
            group_bytes += copy.size;
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
            if (group_bytes >= 1_MB) {
                launch();
                group = std::make_shared<Group>();
                group_bytes = 0;
            }
        }
        if (!group->empty()) {
            launch();
        }
        return staging.buffer;
    }
    const auto copy = [&](std::size_t i) {
        memory->CopySparseMemory(copies[i].dstOffset, staging.mapped + copies[i].srcOffset,
                                 copies[i].size);
    };
    if (total_size_bytes >= 2_MB && copies.size() > 1) {
        TlgCopy::ParallelFor(copies.size(), copy);
    } else {
        for (std::size_t i = 0; i < copies.size(); ++i) {
            copy(i);
        }
    }
    for (auto& copy : copies) {
        copy.srcOffset += staging.offset;
        copy.dstOffset -= arena->cpu_addr;
    }
    staging.Flush();
    return staging.buffer;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, VAddr device_addr, u32 size) {
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            runtime.FillBuffer(arena, arena->Offset(device_addr), size, ZmaskUncompressed);
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    // tlg: most texel buffers alias no image; remember misses until images change.
    const u64 generation = texture_cache.RegistryGeneration();
    auto& miss = image_miss_cache[((device_addr >> 6) ^ size * 0x9E3779B1u) % image_miss_cache.size()];
    if (miss.address == device_addr && miss.size == size && miss.generation == generation &&
        !TlgToggle::Disabled(TlgToggle::TextureBindingMemo)) {
        return false;
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        miss = {device_addr, size, generation};
        return false;
    }
    // tlg: the lookups above only read what the texture binding helper leaves alone; the
    // copy below changes image state, so the helper finishes first.
    runtime.BeforeImageAccess();
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    const u64 arena_offset = arena->Offset(device_addr);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    auto& tile_manager = texture_cache.GetTileManager();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    return true;
}

// boost small_vector has no std::erase_if.
static void tlg_erase_if(auto& c, auto&& pred) {
    c.erase(std::remove_if(c.begin(), c.end(), pred), c.end());
}

// tlg (issue #38): the sparse arenas grew to ~2.5 GB and never gave memory back. Release on
// unmap (ReleaseMemory, @AjncSystem; default on and the device-lost fix, @Oussama268), from the
// SotC port. Thanks! Cold eviction from the same port was removed again (#38): shaders reading
// through pointers did not count as use, so evicted data could read as zeros for a few frames.
void BufferCache::ReleaseMemory(VAddr device_addr, u64 size) {
    // Only whole blocks inside the unmapped range can go; partial blocks may back neighbours.
    const u64 first_block = Common::AlignUp(device_addr, u64{block_size}) >> block_shift;
    const u64 end_block = (device_addr + size) >> block_shift;
    if (first_block >= end_block) {
        return;
    }
    boost::container::small_vector<Backing, 16> released;
    const auto collect = [&] {
        released.clear();
        resident_ranges.ForEachInRange(first_block, end_block, [&](const Backing& backing) {
            const u64 start = std::max(first_block, backing.start);
            const u64 end = std::min(end_block, backing.end);
            if (start < end) {
                released.push_back(backing.SubRange(start, end));
            }
        });
    };
    collect();
    if (released.empty()) {
        return;
    }
    // Work recorded before the unmap may still use this memory, and sparse binds are not
    // ordered against earlier submissions: finish that work before unbinding, or the GPU
    // touches unbound memory (device lost while loading). Unmaps are rare, the sync is cheap.
    // tlg: the background readback copies on its own queue: land it too.
    if (async_active) {
        ResolveAsyncReadback(async_arena);
    }
    scheduler.Finish();
    // The deferred operations Finish ran (fault buffer rebinds) may have bound more of the
    // range, and their binds must not share the unbind's sparse batch.
    collect();
    if (!pending_binds.empty()) {
        scheduler.Flush();
    }
    u64 bytes = 0;
    for (const Backing& range : released) {
        bytes += (range.end - range.start) << block_shift;
    }
    UnbindResident(released);
    TlgStats::arena_released.fetch_add(bytes, std::memory_order_relaxed);
    tlg_erase_if(hot_readbacks, [&](const HotReadback& hot) {
        return hot.addr < (end_block << block_shift) &&
               (first_block << block_shift) < hot.addr + hot.size;
    });
    resident_ranges.Subtract(first_block, end_block);
    gpu_modified_ranges.Subtract(first_block << block_shift,
                                 (end_block - first_block) << block_shift);
    // A bind of the same blocks (the guest maps them again) must not share the unbind's sparse
    // bind batch: binds of one range within a batch are not ordered.
    scheduler.Flush();
    ReportArenaRelease();
}

void BufferCache::UnbindResident(std::span<const Backing> released) {
    for (const Backing& range : released) {
        // Split at arena page boundaries, each page may belong to a different arena.
        for (u64 start = range.start; start < range.end;) {
            const u64 page = start >> blocks_per_arena_page_shift;
            const u64 end = std::min<u64>(range.end, (page + 1) << blocks_per_arena_page_shift);
            if (const Buffer* arena = address_space[page]) {
                BindsForArena(arena)->binds.push_back(vk::SparseMemoryBind{
                    .resourceOffset = (start << block_shift) - arena->cpu_addr,
                    .size = (end - start) << block_shift,
                    .memory = {},
                    .memoryOffset = 0,
                });
            }
            start = end;
        }
        // Shaders reach arena memory through the BDA page table; a null entry faults the block
        // back in (fault buffer) instead of touching unbound memory.
        runtime.FillBuffer(bda_pagetable_buffer.get(), range.start * sizeof(vk::DeviceAddress),
                           (range.end - range.start) * sizeof(vk::DeviceAddress), 0u);
        const auto memory = static_cast<VkDeviceMemory>(range.memory);
        auto it = backing_blocks.find(memory);
        if (it != backing_blocks.end()) {
            it->second -= std::min(it->second, range.end - range.start);
            if (it->second == 0) {
                backing_blocks.erase(it);
                if (auto bytes = backing_bytes.find(memory); bytes != backing_bytes.end()) {
                    TlgStats::arena_resident_bytes.fetch_sub(bytes->second,
                                                             std::memory_order_relaxed);
                    backing_bytes.erase(bytes);
                }
                TlgStats::arena_backing_allocs.fetch_sub(1, std::memory_order_relaxed);
                // The unbind is submitted before this tick's work, which waits for it.
                scheduler.DeferOperation([device = instance.GetDevice(), memory = range.memory] {
                    device.freeMemory(memory);
                });
            }
        }
    }
}

void BufferCache::ReportArenaRelease() {
    // tlg: one summary line at most every 10 s, so a user log shows the release working.
    const auto now = std::chrono::steady_clock::now();
    if (now < next_release_report) {
        return;
    }
    next_release_report = now + std::chrono::seconds(10);
    LOG_INFO(Render,
             "Buffer arenas: {} MiB resident; given back {} MiB on unmap",
             TlgStats::arena_resident_bytes.load(std::memory_order_relaxed) >> 20,
             TlgStats::arena_released.load(std::memory_order_relaxed) >> 20);
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (pending_binds.empty()) {
        return;
    }

    std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
    buffer_binds.reserve(pending_binds.size());

    for (const auto& binds : pending_binds) {
        TlgStats::arena_binds_total.fetch_add(binds.binds.size(), std::memory_order_relaxed);
        buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
            .buffer = binds.arena->Handle(),
            .bindCount = static_cast<u32>(binds.binds.size()),
            .pBinds = binds.binds.data(),
        });
    }

    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();

    const vk::TimelineSemaphoreSubmitInfo timeline_si = {
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &signal_tick,
    };

    const vk::BindSparseInfo sparse_info = {
        .pNext = &timeline_si,
        .bufferBindCount = static_cast<u32>(buffer_binds.size()),
        .pBufferBinds = buffer_binds.data(),
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &signal_sema,
    };

    info.AddWait(signal_sema, signal_tick);
    // tlg: TLG_TEST_BIND_REFUSE=<n> (test knob): every n-th batch is refused twice, as a full card.
    static const u64 refuse_every = [] {
        const char* v = std::getenv("TLG_TEST_BIND_REFUSE");
        return v ? std::strtoull(v, nullptr, 10) : 0ull;
    }();
    static u64 batches = 0;
    const bool refuse = refuse_every && ++batches % refuse_every == 0;
    auto submit_result = refuse ? vk::Result::eErrorOutOfDeviceMemory
                                : instance.GetGraphicsQueue().bindSparse(sparse_info);
    if (submit_result == vk::Result::eErrorDeviceLost) {
        instance.ReportDeviceFault("arena bind submit");
    }
    ASSERT_CODE_MSG(submit_result != vk::Result::eErrorDeviceLost, 25,
                    "Device lost during submit");
    // tlg: from the SotC port (@Madmer, thanks): out of video and system memory the driver may
    // refuse the bind; the semaphore the next submit waits for was then never signalled and the
    // game froze for good. Once more after the earlier binds are done, else the semaphore is
    // signalled from the host (the ranges stay unbound: shaders read zeros there).
    if (submit_result != vk::Result::eSuccess) {
        memory_semaphore.Wait(signal_tick - 1);
        submit_result = refuse ? vk::Result::eErrorOutOfDeviceMemory
                               : instance.GetGraphicsQueue().bindSparse(sparse_info);
        if (submit_result == vk::Result::eErrorDeviceLost) {
        instance.ReportDeviceFault("arena bind submit");
    }
    ASSERT_CODE_MSG(submit_result != vk::Result::eErrorDeviceLost, 25,
                    "Device lost during submit");
    }
    if (submit_result != vk::Result::eSuccess) {
        const vk::SemaphoreSignalInfo signal_info = {.semaphore = signal_sema,
                                                     .value = signal_tick};
        const auto signal_result = instance.GetDevice().signalSemaphore(signal_info);
        static u32 reported = 0;
        if (reported++ < 8) {
            LOG_CRITICAL(Render, "Sparse bind refused ({}), {} arenas left unbound; signal {}",
                         vk::to_string(submit_result), pending_binds.size(),
                         vk::to_string(signal_result));
        }
    }

    pending_binds.clear();
}

} // namespace VideoCore
