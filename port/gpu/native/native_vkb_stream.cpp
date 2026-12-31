// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_answer_trace.h"
#include "native/native_vkb_objects.h"
#include "native/native_debug_server.h" // RareEvents::OpenItem
#include "native/native_flight.h"
#include "native/native_timeline.h"
#include "native/native_framewalk.h"
#include "native/native_vkb_stream.h"
#include "native/native_vkb_upload.h"
#include "native/native_vkb_aa.h"
#include "native/vkb_core/vkb_reflex.h"
#include "native/native_test_delay.h"
#include "native/native_vkb.h"
#include "native/native_content.h"

#include <set>
#include <tuple>
#include <map>
#include <algorithm>
#include <array>
#include <atomic>
#include <immintrin.h>
#include <cstdlib>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_scheduler.h"

#include <vk_mem_alloc.h>
#ifdef _WIN32
#include <windows.h> // QueryPerformanceFrequency: the timeline capture's GPU clock calibration
#endif

namespace Core::NativeDraw {
nlohmann::json MapCopyReport(); // (native_draw.cpp; late check)
bool MapCopiesWaiting();        // (native_draw.cpp)
}
namespace Core::Vkb::Stream {
namespace {
std::atomic<bool> frame_capture{false};    ///< note 91: draws made now belong to the frame capture
std::atomic<u64> capture_jobs_left{0};      ///< note 91: captured draws not yet recorded
std::atomic<u32> capture_passes{0};         ///< note 91: passes of the capture
std::mutex capture_mutex;                   ///< note 91: the capture's tables
nlohmann::json capture_rows = nlohmann::json::array();
std::map<std::tuple<VkBuffer, u64, u64>, u32> capture_buffer_index;
std::unordered_map<u64, double> capture_draw_ms; ///< draw id -> GPU ms
u64 capture_buffer_bytes = 0;
constexpr u64 CaptureBufferLimit = 2048ull << 20, CaptureBufferMax = 128ull << 20;
u64 SteadyNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace
bool StampsForcedFull();

namespace {

const VkbVulkan::Instance* instance = nullptr;
std::mutex mutex; ///< the command buffer, the pool and the ring
vk::Semaphore timeline{};
std::atomic<u64> recording_generation{0}; ///< note 60: one per command buffer begun (a recycled handle is a new recording)
std::atomic<u64> next_value{0}; ///< R4a: the last timeline value handed out (a submission closed); last_value: the last one submitted
std::atomic<u64> last_value{0};

struct OwnedBuffer {
    VkBuffer buffer{};
    VmaAllocation allocation{};
    void* mapped{};
};
OwnedBuffer ring_buffer, gds_buffer, null_buffer, scratch_buffer, tick_copy_buffer;
u64 TickCopyBytes() {
    static const u64 b = [] { const char* e = std::getenv("TLG_VKB_TEST_TICK_COPY_MB"); return e != nullptr ? std::strtoull(e, nullptr, 10) << 20 : 0ull; }();
    return b;
}
std::atomic<u64> c_tick_copies{0};
// V4h staging: a device ring the submissions' read-only in-place ranges are copied into
OwnedBuffer stage_buffer;
constexpr u64 StageBytes = 512ull << 20, StageMaxRange = 8ull << 20;
u64 stage_head = 0;
struct StageKey {
    u64 handle, offset, size;
    bool operator==(const StageKey&) const = default;
};
struct StageKeyHash {
    size_t operator()(const StageKey& k) const noexcept {
        return std::hash<u64>{}(k.handle * 0x9E3779B97F4A7C15ull ^ k.offset * 0xC2B2AE3D27D4EB4Full ^ k.size);
    }
};
struct StageRegion {
    u64 begin, end, value;
};
std::deque<StageRegion> stage_in_flight; ///< R4a: registered at the copy, in ring order, with the value of the submission that carries it
std::mutex stage_mutex; ///< R4a: the staging ring, its regions and its stamps (several recording threads)
std::atomic<u64> c_stage_ring{0}, c_stage_ring_bytes{0}; ///< R3 census: copies whose source is the frame ring
std::atomic<u64> c_stage_own_overlap{0};
std::atomic<u64> c_staged{0}, c_staged_bytes{0}, c_stage_reused{0}, c_stage_written{0}, c_stage_too_big{0}, c_stage_waits{0};
std::atomic<u64> c_stage_covered{0}, c_stage_merged{0}, c_stage_merge_too_big{0}; ///< issue 111: reads inside a staged region, copies that took in overlapping regions, unions over the size limit
// V5b occlusion queries
constexpr u32 QuerySlots = 2048;
vk::QueryPool occlusion_pool{};
struct QuerySlot {
    u64 address{};
    u64 value{}; ///< the timeline value of the submission that ended it
    bool pending{};
    bool cut{};     ///< D4-10: ended at a submission's end while the engine's query goes on (its count is part of the interval's)
    bool chained{}; ///< D4-10: begun at the next submission's start to carry an interval on (its answer adds the earlier parts)
};
/// D4-10 (open-items.md): the engine's occlusion query counts every draw between its begin and its end, whatever is submitted in between (on PS4 the Z pass
/// counters are dumped at both ends, across submits). A Vulkan query lives in one command buffer, so an interval cut by a submission goes on in a new query at
/// the next submission's start; the block is "seen" when any part was. LEGACY(query_cut): TLG_LEGACY_QUERY_CUT=1 ends the query at the submit (a part count).
bool QueryCarryOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_QUERY_CUT"); return !(e != nullptr && e[0] == '1'); }();
    return on;
}
std::unordered_map<u64, bool> query_chain_seen; ///< D4-10: per block, "seen" so far over the cut parts of its open interval (blocks_mutex)
std::atomic<u64> c_q_carried{0}, c_q_chained_answers{0};
std::array<std::atomic<u64>, 3> c_q_carried_by{}; ///< D4-10: submissions closed inside a query, by who asked for the submit (other, graphics, async compute)
std::array<QuerySlot, QuerySlots> query_slots{};
u32 query_next = 0;
struct QueryBlock {
    u64 base{};
    u32 pairs{8};
    bool answered{};
};
std::mutex blocks_mutex;
std::unordered_map<u64, QueryBlock> query_blocks;
std::atomic<u64> c_q_begun{0}, c_q_ended{0}, c_q_seen{0}, c_q_hidden{0}, c_q_nested{0}, c_q_dropped{0}, c_q_cut_by_submit{0}, c_q_first{0}, c_q_unmatched_end{0};
constexpr u64 QueryValidBit = 1ull << 63, PlainlyVisible = 0x2FFFFFFull;
void WriteAnswerLocked(u64 address, bool seen) {
    QueryBlock& block = query_blocks[address];
    block.base += 2 * PlainlyVisible;
    auto* words = reinterpret_cast<u64*>(address);
    for (u32 pair = 0; pair < block.pairs; ++pair) {
        words[2 * pair + 1] = ((block.base + (seen ? PlainlyVisible : 0)) & ~QueryValidBit) | QueryValidBit;
    }
    for (u32 pair = 0; pair < block.pairs; ++pair) {
        words[2 * pair] = (block.base & ~QueryValidBit) | QueryValidBit;
    }
}
bool StageOn() {
    // default on since 2026-11-14 (gameplay 58.6 -> 84.2 fps); =0 LEGACY(vkb_stage): read in place over the bus
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_STAGE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
/// Issue 111: a staged read reuses this submission's copy of the memory around it, not only a copy of the very same range. All copies of a submission run in front
/// of it, so a covering copy holds the same bytes as a copy of its own. =0 LEGACY(vkb_stage_merge): a copy is reused only for the same offset and size.
bool StageMergeOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_STAGE_MERGE"); return e == nullptr || e[0] != '0'; }();
    return on;
}
bool HostScratchOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_HOST_SCRATCH"); return e != nullptr && e[0] == '1'; }();
    return on;
}
} // namespace
bool HostCacheOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_HOST_CACHE"); return e != nullptr && e[0] == '1'; }();
    return on;
}
namespace {
OwnedBuffer cache_arena;
bool NoPassBarrier() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_NO_PASS_BARRIER"); return e != nullptr && e[0] == '1'; }();
    return on;
}
constexpr u64 RingBytes = 64ull << 20;
u64 ring_head = 0;
u64 frame_ring_bytes = 0;
/// V4d: what the commands since the last barrier wrote and read, by handle (ranges; more than 32 ranges of one handle merge into one)
struct Range {
    u64 b, e;
    u8 cls; ///< V4h: the kinds of work (Agent bits) that touched it
};
/// Handle -> the ranges noted for it. A flat table: noting, asking and clearing allocate nothing once it has grown
class RangeSet {
public:
    using Ranges = boost::container::small_vector<Range, 2>;
    [[nodiscard]] const Ranges* Find(u64 handle) const {
        const size_t mask = slots.size() - 1;
        for (size_t i = Hash(handle) & mask; slots[i].turn == turn; i = (i + 1) & mask) {
            if (slots[i].handle == handle) {
                return &entries[slots[i].entry].ranges;
            }
        }
        return nullptr;
    }
    Ranges& operator[](u64 handle) {
        const size_t mask = slots.size() - 1;
        size_t i = Hash(handle) & mask;
        for (; slots[i].turn == turn; i = (i + 1) & mask) {
            if (slots[i].handle == handle) {
                Entry& e = entries[slots[i].entry];
                if (!e.live) {
                    e.live = true, live.push_back(slots[i].entry);
                }
                return e.ranges;
            }
        }
        if (2 * (used + 1) > slots.size()) {
            Grow();
            return (*this)[handle];
        }
        if (used == entries.size()) {
            entries.emplace_back();
        }
        Entry& e = entries[used];
        e.ranges.clear(), e.live = true;
        slots[i] = {handle, turn, static_cast<u32>(used)};
        live.push_back(static_cast<u32>(used));
        ++used;
        return e.ranges;
    }
    void clear() {
        if (used != 0) {
            used = 0, live.clear();
            if (++turn == 0) { // (the count went round)
                std::ranges::fill(slots, Slot{});
                turn = 1;
            }
        }
    }
    /// Every handle's ranges go through `f`; the ones it leaves empty are not visited again until something is noted for them
    template <class F>
    void Filter(F&& f) {
        for (size_t i = 0; i < live.size();) {
            Entry& e = entries[live[i]];
            f(e.ranges);
            if (e.ranges.empty()) {
                e.live = false;
                live[i] = live.back();
                live.pop_back();
            } else {
                ++i;
            }
        }
    }

private:
    struct Slot {
        u64 handle = 0;
        u32 turn = 0, entry = 0; ///< a slot of an older turn is empty
    };
    struct Entry {
        Ranges ranges;
        bool live = false;
    };
    static size_t Hash(u64 handle) {
        return static_cast<size_t>((handle >> 4 ^ handle >> 36) * 0x9e3779b97f4a7c15ull >> 32);
    }
    void Grow() {
        std::vector<Slot> old(slots.size() * 2);
        old.swap(slots);
        const size_t mask = slots.size() - 1;
        for (const Slot& o : old) {
            if (o.turn == turn) {
                size_t i = Hash(o.handle) & mask;
                while (slots[i].turn == turn) {
                    i = (i + 1) & mask;
                }
                slots[i] = o;
            }
        }
    }
    std::vector<Slot> slots = std::vector<Slot>(256);
    std::deque<Entry> entries;
    std::vector<u32> live;
    size_t used = 0;
    u32 turn = 1;
};
RangeSet frame_written; ///< V4i: engine memory our GPU work wrote in place this frame
std::mutex frame_written_mutex; ///< R4a: noted by the recording threads
std::mutex ring_mutex; ///< V4g: the host ring (filled where calls are resolved, reset at the submit)
thread_local std::vector<Transition> pending_transitions;
thread_local Splice* t_sink = nullptr; ///< P1: this thread's jobs go into a placeholder
std::atomic<u64> c_splices{0}, c_splice_jobs{0}, c_splice_waits{0}, c_splice_wait_us{0};
std::array<std::atomic<u64>, 16> c_splice_wait_us_by{}, c_splice_by{}; ///< census: the wait and the placeholders by Splice::label
/// note 60: the hand-over from the engine's threads to the recording thread is a lock-free multi-producer queue (Vyukov's intrusive MPSC: a producer links its job
/// with one atomic exchange, call order kept); the recorder is woken only when it sleeps, and the flip's Drain waits on an idle counter. Before: a mutex, a deque and
/// two condition variables, locked and notified per job by both threads (note 59: about 9 % of the render thread in lock waits and SRW locks).
struct StubJob final : Job {
    void Run(vk::CommandBuffer) override {}
};
StubJob queue_stub;
// each on a cache line of its own: the producers write the head and the size and read the sleeping flag at every job, the resolver writes the tail and the
// running flag at every job; on one line every such write made the other side fetch it again
alignas(64) std::atomic<Job*> queue_head{&queue_stub}; ///< producers: the newest job
alignas(64) Job* queue_tail = &queue_stub;             ///< the recorder only: the oldest
alignas(64) std::atomic<u64> queue_size{0};
alignas(64) std::atomic<bool> recorder_sleeping{false};
alignas(64) std::atomic<bool> job_running{false};
std::atomic<u64> recorder_idle_gen{0};
void QueuePush(Job* j) {
    j->queue_next.store(nullptr, std::memory_order_relaxed);
    Job* prev = queue_head.exchange(j, std::memory_order_acq_rel);
    prev->queue_next.store(j, std::memory_order_release);
}
/// The recorder: the oldest job, or null (empty, or a producer between its exchange and its link: the caller tries again)
Job* QueuePop() {
    Job* tail = queue_tail;
    Job* next = tail->queue_next.load(std::memory_order_acquire);
    if (tail == &queue_stub) {
        if (next == nullptr) {
            return nullptr;
        }
        queue_tail = next;
        tail = next;
        next = next->queue_next.load(std::memory_order_acquire);
    }
    if (next != nullptr) {
        queue_tail = next;
        return tail;
    }
    if (tail != queue_head.load(std::memory_order_acquire)) {
        return nullptr; // a producer is linking
    }
    QueuePush(&queue_stub);
    next = tail->queue_next.load(std::memory_order_acquire);
    if (next != nullptr) {
        queue_tail = next;
        return tail;
    }
    return nullptr;
}
thread_local bool on_recorder = false;
thread_local Job* t_preparing = nullptr; ///< issue 111: the job whose Prepare runs now on the resolver (CopyInStream goes with it)
thread_local bool t_in_locked_run = false; ///< issue 111: a locked job's Run on this recording thread (its lock held, its command buffer begun)
std::atomic<u64> c_copies_first{0}, c_copies_first_mb{0}, c_copies_first_in_run{0}, c_copies_first_own_job{0};
std::atomic<u64> c_jobs{0}, c_job_waits_full{0}, c_drains{0}, c_drain_us{0}, c_jobs_most{0};
/// note 45: the recording thread's time: running jobs by kind (unlocked jobs = submits under "submit"), asleep on an empty queue, and the producers' enqueue
std::atomic<u64> c_rec_run_ns[static_cast<u32>(Work::Count) + 1]{}, c_rec_run_n[static_cast<u32>(Work::Count) + 1]{}, c_rec_sleep_ns{0}, c_rec_sleeps{0}, c_enqueue_ns{0};
std::atomic<u64> c_rec_spin_hits{0}; ///< note 82: jobs that arrived while the resolver spun (no sleep, no wake-up)
bool RecTimesOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_TIMES"); return e != nullptr && e[0] == '1'; }(); return on; } ///< TLG_VKB_TIMES=1 only
u64 RecNs() { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
constexpr size_t MaxJobs = 16384;
std::atomic<u64> c_hazard_checks{0}, c_hazard_barriers{0}, c_begin_barriers{0};
/// what made a barrier: [the command's kind][0 read after write, 1 write after write, 2 write after read][0 GDS, 1 null buffer, 2 other buffer, 3 image]
std::atomic<u64> c_hazard_cause[6][3][4];
bool LegacyBarriers() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_VKB_BARRIERS"); return e != nullptr && e[0] == '1'; }(); // LEGACY(vkb_barriers)
    return on;
}
/// The kinds of work that touched a range overlapping `u` (0: none)
u8 Touches(const RangeSet& set, const Use& u) {
    const RangeSet::Ranges* const ranges = set.Find(u.handle);
    if (ranges == nullptr) {
        return 0;
    }
    u8 cls = 0;
    for (const Range& r : *ranges) {
        if (u.begin < r.e && r.b < u.end) {
            cls |= r.cls;
        }
    }
    return cls;
}
void Note(RangeSet& set, const Use& u, u8 cls) {
    auto& ranges = set[u.handle];
    for (Range& r : ranges) {
        if (r.b <= u.begin && u.end <= r.e) {
            r.cls |= cls;
            return;
        }
    }
    if (ranges.size() >= 32) {
        u64 b = u.begin, e = u.end;
        u8 all = cls;
        for (const Range& r : ranges) {
            b = std::min(b, r.b), e = std::max(e, r.e), all |= r.cls;
        }
        ranges.clear();
        ranges.push_back(Range{b, e, all});
        return;
    }
    ranges.push_back(Range{u.begin, u.end, cls});
}
/// After a barrier that waited for the kinds `covered`: what only they touched is synchronized
void Release(RangeSet& set, u8 covered) {
    set.Filter([covered](RangeSet::Ranges& ranges) {
        for (Range& r : ranges) {
            r.cls &= static_cast<u8>(~covered);
        }
        ranges.erase(std::remove_if(ranges.begin(), ranges.end(), [](const Range& r) { return r.cls == 0; }), ranges.end());
    });
}
vk::PipelineStageFlags2 StagesOf(u8 cls) {
    vk::PipelineStageFlags2 stages{};
    if (cls & 1) {
        stages |= vk::PipelineStageFlagBits2::eAllGraphics;
    }
    if (cls & 2) {
        stages |= vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eDrawIndirect;
    }
    if (cls & 4) {
        stages |= vk::PipelineStageFlagBits2::eAllTransfer;
    }
    return stages;
}
bool FullBarriers() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_FULL_BARRIERS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> c_barrier_src[8]{}; ///< barriers by the kinds they waited for
std::atomic<u64> c_passes{0}; ///< used since the last submit (the frame before it has finished: SubmitGraphics waits for it)
VkImage null_image{};
VmaAllocation null_allocation{};
vk::ImageView null_view{};
constexpr u32 MaxStamps = 4096, StampPools = 48; // V4g: split submits keep many in flight
std::array<vk::QueryPool, StampPools> stamp_pools{};
std::array<bool, StampPools> pool_busy{}; ///< submitted and not yet read
/// R5 TLG_VKB_PASS_STATS=1: one pipeline statistics query around each timed render pass (vertex shader invocations, clipping primitives, fragment shader invocations)
constexpr u32 MaxPassStats = 1024;
std::array<vk::QueryPool, StampPools> stat_pools{};
bool PassStatsOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_PASS_STATS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> generations{0}; ///< R4a: command buffers begun (each recording thread takes the next one: its stamp pool)
std::mutex stamp_mutex; ///< R4a: the stamp pools in use and the stamped submissions
struct Segment {
    u32 stamp;
    Work work;
};
/// note 91: debugger mode: a timestamp after every draw; the draw's GPU time runs from the stamp before it in the same command buffer
struct DrawStamp {
    u32 stamp, prev;
    u64 id, vs, ps;
    u32 count, instances;
};
/// R5 meter: one render pass of the command buffer, between its two timestamps (begin before beginRendering, end after endRendering)
struct PassStamp {
    u32 begin{~0u}, end{~0u};
    u32 width{}, height{};
    u32 draws{};
    u8 kind{}; ///< 0 depth only, 1 color (1 to 3 targets), 2 g-buffer (4 or more)
    u32 flags{}, format{};
    u64 ps{};
    u32 colors{};
    vk::Viewport viewport{};
    vk::Rect2D scissor{};
    u32 stat{~0u}; ///< R5 TLG_VKB_PASS_STATS=1: its pipeline statistics query in the pool of its command buffer
};
/// One use of memory the question uses too, by job number `job` of its command buffer
struct Met {
    Use use;
    u32 job;
    Work work;
    u8 queue;
};
/// R4a (note 65): what one recording thread records into: its command pool, the command buffer of the submission it records, that buffer's pass, barrier tracking,
/// stamps, staging copies and open query. The single recorder (and every thread before the recorder starts) shares one; each R4a recording thread has its own.
// ---- the list of a picture's steps (issue 91, a tool): /step_list?ms=60 notes every job of some pictures: what it is, its time marks on the card, the wait in front of it and all memory it uses ----
namespace StepTrace {
constexpr u32 Marks = 8192;
struct Step {
    u8 work = 0, queue = 0, waits = 0, colors = 0, depth = 0;
    u32 weight = 0, flags = 0, pass = 0, width = 0, height = 0;
    u64 tag = 0;                              ///< the compute or pixel shader
    u32 first = ~0u, free = ~0u, last = ~0u;  ///< marks: the card reaches it; behind the wait; it and all before it are done
    std::vector<Use> uses;
};
struct Part {
    u64 value;
    bool lane;
    vk::QueryPool pool;
    u32 marks;
    std::vector<Step> steps;
    u64 sent = 0, after = 0;
    u32 side = 0; ///< when it went to the queue (processor's clock); what it waits for there: a parcel (main lane), a submission (side lane)
};
std::atomic<bool> on{false}, every{false}; ///< every: marks around each job (slows runs of tiny ones)
std::mutex m;
std::vector<Part> parts;
} // namespace StepTrace
struct Rec {
    vk::CommandPool pool{};
    vk::CommandBuffer current{};
    bool current_has_work = false;
    std::deque<std::pair<u64, vk::CommandBuffer>> in_flight;
    vk::CommandBuffer stage_cmd{}; ///< the copies for `current`, submitted in front of it
    std::unordered_map<StageKey, u64, StageKeyHash> stage_map; ///< this submission's copies
    /// issue 111 (TLG_VKB_STAGE_MERGE): this submission's copies as regions that do not overlap: (buffer handle, start in it) -> (end, offset in the ring)
    std::map<std::pair<u64, u64>, std::pair<u64, u64>> stage_regions;
    u32 stage_stamp_open = ~0u;
    bool query_open = false;
    u32 query_open_index = 0;
    u64 query_open_address = 0;
    bool pass_open = false;
    Pass open_pass{};
    RangeSet written_since, read_since; ///< V4d: what the commands since the last barrier wrote and read
    bool quiet_chain = false;           ///< every write noted since the last full release came from a QuietChain shader (lantern waits)
    std::vector<std::pair<u32, u32>> chain_records; ///< exact rule: the record ranges the chain's dispatches since the last full release wrote
    std::vector<u32> chain_slots;                  ///< exact rule: the particle slots (not 0) they wrote
    u32 wave = 0;                       ///< (a side lane, Lanes) the wave of the job being recorded, from 1; 0: its waits are found here
    bool wave_waited = false;           ///< the wait in front of the wave stands before this job
    std::vector<Use> job_uses;          ///< (waves) what this job has used so far
    RangeSet cmd_written;               ///< V4h: what this command buffer's GPU work wrote (not cleared by barriers)
    u32 stat_count = 0;
    bool stat_open = false;
    u32 stamp_count = 0;
    bool stamping = false; ///< the current command buffer has a free pool
    bool lean = true;      ///< the current command buffer's stamps are lean (decided at its begin: full with TLG_VKB_STAMPS=1 or in debugger mode, note 87)
    u64 generation = 0;
    std::vector<Segment> segments; ///< the current command buffer's: where each run of one kind of work begins (its timestamp)
    Work current_work = Work::Count;
    std::vector<PassStamp> pass_stamps; ///< the current command buffer's
    std::vector<DrawStamp> draw_stamps; ///< note 91: the current command buffer's (debugger mode)
    u32 last_stamp = ~0u;               ///< note 91: the newest stamp written in the current command buffer
    std::vector<vk::Image> pass_images; ///< note 91: the open pass's attachments (colours, then depth)
    u32 capture_pass = ~0u;             ///< note 91: the open pass's index in the frame capture (~0: no captured draw in it yet)
    std::vector<std::tuple<vk::Buffer, u64, u64, u32>> capture_buffers; ///< note 91: buffer ranges of captured draws, copied at the pass end (with their file index)
    u32 jobs_in_cmd = 0;
    bool express = false;                ///< the physics question's own parcel: goes to the queue out of the values' order, with a timeline of its own
    bool lane = false;                   ///< (with express) its command buffers go to the question's own queue
    u64 need = 0;                        ///< (lane) the submission of the stream it waits for on the card
    u64 express_value = 0;               ///< its value there
    bool aside = false;                  ///< the picture effects' recorder (Aside below): its command buffers go to the effects' queue
    u64 aside_number = 0;                ///< (aside) the parcel being recorded
    u32 side = 0;                        ///< (aside) which side lane
    std::vector<Use> check_uses;         ///< (check of the effects' queue) what this submission's commands read and write
    std::vector<std::pair<u64, u32>> check_who; ///< with each: the shader and the kind of work
    std::vector<Use> question_uses;      ///< what it uses (the counters' memory left out)
    std::vector<Met> met;                ///< (not the question) what this command buffer does with memory physics work uses
    u32 ran = 0;                         ///< jobs given to this command buffer so far, as the resolver counts them
    vk::QueryPool step_pool{};           ///< (/step_list) the current command buffer's time marks; null: it is not listed
    u32 step_marks = 0, step_pass = 0;
    std::vector<StepTrace::Step> steps;  ///< (/step_list) the current command buffer's
    Core::AnswerTrace::Asked* asked = nullptr;
    u32 uploads = 0;                     ///< first uploads and initial data in this command buffer
    struct LateCopy {
        vk::Buffer from, to;
        u64 from_offset, to_offset, bytes;
    };
    std::vector<LateCopy> late_copies;   ///< (the question, bit 8192) copies of hit lists not recorded yet
    bool ready = false;                  ///< (the question) `current` was opened ahead, with no barrier at its front, and nothing is in it yet
    bool quiet_front = false;            ///< (the question) nothing on the card has to be over before this command buffer begins
    std::vector<Core::AnswerTrace::JobNote> job_notes;
    struct GroupWrite {
        u64 handle, begin, end, shader;
    };
    struct AnswerPart {
        vk::Buffer from, to;
        u64 from_offset, to_offset, bytes, now; ///< `now`: copied with the parcel
        u64 host, counter, stride;              ///< where the game reads it; where it reads its count, and the size of a hit (0: always whole)
        bool is_counter;
    };
    std::vector<AnswerPart> answer_parts; ///< (the question) its copies to the processor
    u64 last_counter = 0;
    bool second_run = false;              ///< (check) the question once more, one job after another
    std::vector<GroupWrite> group_writes; ///< (the question) what its dispatches wrote since the last wait for dispatches, and which shader
    std::vector<Core::AnswerTrace::Used> trace_uses;
    u32 trace_unit = ~0u, trace_jobs = 0, trace_before = 0; ///< answer trace: the stamp at this command buffer's first physics job
    std::unordered_set<u64> census_touched; ///< census: handles the current command buffer's commands touched
    std::vector<std::pair<u64, u64>> touched; ///< U1: (handle, generation) of what the current command buffer's commands touched (open addressing, reset by generation)
    u64 census_generation = 0;
    u64 value = 0; ///< R4a: the timeline value of the submission this thread records (0: the shared recorder, which takes the next value at its submit)
};
Rec shared_rec;
thread_local Rec* t_rec = &shared_rec;

// ---- the physics question goes first (issue 86, 29 December 2026) ----
// Each step the game asks the card about rays and boxes against Trico's moved body, and the next step waits for the answer. On the console that work ran on a compute queue of its own beside
// the picture. Here it stood in line: measured on the RTX 4090 in Trico's cave 1.35 ms from the question to the answer, of which the question itself is 0.4; the rest was the recording of
// some 160 picture jobs in front of it, and the card doing those first. Now its jobs are recorded by a thread of their own into a parcel of their own, which goes to the queue at once, in front
// of the picture work that is still being recorded; the same thread waits for it and tells the game.
// What it may pass: the game's other queues, as on the console (no order between queues but by a wait mark). What it may not: older physics work, a wait mark of its own queue, and work of ours the
// console does not have, the first upload of a buffer's data. With any of that not on the queue yet it goes the usual way (counted). In 1,800 questions of two scenes it shared no memory with
// anything but physics work. That is checked for every question (Overtaken): what the jobs it passed read and write, against what it uses. Should they ever meet, the log says so and the next 600
// go the usual way.
// Lifetimes: the parcel counts as part of submission `cover`, the one that is open now or comes next; that one waits until the parcel is on the queue, so when it is done the parcel is too.
constexpr u8 QuestionQueue = 1;

// ---- the picture effects beside the drawing (30 December 2026, a test: TLG_VKB_POST_QUEUE) ----
// The first post stage of a picture (glow, depth of field, the last picture effects of the picture before) is made on the console's async compute queue: it runs there beside the depth passes
// and the G-buffer of the new picture, and the graphics queue waits for two or three labels. Our stream had it all in one row. Here its jobs go into parcels of their own, recorded by a thread
// of their own, onto a second compute queue of the card; a parcel ends at each label the game signals. What waits for what, all by semaphores on the card:
//   a parcel      for everything the stream had in front of the stage (`need`), and for the parcels before it (one queue, a full barrier at each front);
//   the stream    at the game's own wait for a label: what comes behind it for the parcel that label ended.
// Work of no game queue in the middle (uploads, layouts of new images) is put in between with a wait on both sides (`breaks`), so that is always in order.
// Lifetimes: a parcel counts as part of the submission `cover` that is open when it begins or comes next (aside_needs): a submission is done when it and those parcels are.
constexpr u32 AsideRing = 1024;
constexpr u32 AsideThread = 0xf0; ///< WorkerThread's index for the side lanes' threads: + the lane
constexpr u32 SideLanes = 2; ///< issue 91: 0 the picture effects / what prepares the next picture and fog, 1 particles (long, and needed late: nothing else may stand behind them). Each its own queue, thread and row of parcels
struct SideQueue {
    vk::Semaphore timeline{};
    std::array<std::atomic<u64>, AsideRing> waits{}; ///< [value of a submission] the parcel it waits for on the card (0: none)
    std::array<std::atomic<u64>, AsideRing> needs{}; ///< [value of a submission] the newest parcel that counts as part of it or of an earlier one
    std::atomic<u64> closed{0};                      ///< the newest parcel closed (0: the queue was never used)
    std::atomic<u64> sent{0};                        ///< the newest parcel on the queue
    vk::QueryPool stamps{};
    std::atomic<u64> gpu_ns{0}, gpu_timed{0}, parcels{0};
};
std::array<SideQueue, SideLanes> sides;
bool SideUsed() {
    return sides[0].closed.load(std::memory_order_relaxed) != 0 || sides[1].closed.load(std::memory_order_relaxed) != 0;
}
constexpr u32 AsideStampPairs = 64;
std::atomic<u64> c_aside_stages{0}, c_aside_jobs{0}, c_aside_parcels{0}, c_aside_waits{0}, c_aside_breaks{0}, c_aside_refused_upload{0}, c_aside_refused_held{0}, c_aside_late_waits{0},
    c_aside_unknown_labels{0}, c_aside_cpu_wait_ns{0};
std::atomic<u64> c_aside_checked{0}, c_aside_conflicts{0};
std::array<std::atomic<u64>, static_cast<size_t>(Work::Count)> c_aside_break_kinds{}; ///< breaks by the kind of work that made them
std::atomic<u64> aside_last_break{0}, aside_last_break_writes{0}; ///< the last one: jobs of the stage before it, its queue, layout changes, recorded; what it writes
std::atomic<u64> express_opened_ns{0}; ///< when the parcel that is open was opened
std::atomic<u64> express_cover{0}; ///< a parcel is taken and not on the queue yet: submissions from this value on wait for it (0: none)
vk::Semaphore express_timeline{}, lane_timeline{}; ///< the question's parcels: on the graphics queue; on a queue of their own (QuestionLane)
std::atomic<u64> lane_sent{0};                    ///< the newest parcel on that queue: the next submission waits for it on the card
std::atomic<u64> uploads_last{0}; ///< the newest submission on the queue with such a job in it
std::atomic<u64> uploads_made{0}, uploads_sent{0}; ///< jobs that bring a buffer's first data: made; on the queue
u64 question_after_physics = 0, question_after_wait = 0; ///< (resolver) the newest submission with physics work in it / with a wait mark of the physics queue behind it
std::atomic<u32> question_shy{0};
enum class First : u32 { Went, Off, StillOpen, PhysicsAhead, UploadAhead, WaitMark, OtherKind, Nothing, Shy, Unmarked, Count };
std::array<std::atomic<u64>, static_cast<size_t>(First::Count)> c_first{};
std::atomic<u64> c_first_jobs{0}, c_watched_hits{0}, c_overtaken{0}, c_unchecked{0};
std::array<std::atomic<u64>, 3> c_passed_uses{}; ///< uses of passed jobs looked at; of them in a buffer the question uses too (another part of it, or both only read); behind the question
constexpr bool BringsFirstData(Work w) {
    return w == Work::Upload || w == Work::UploadInitial;
}
/// A question that went first: it passes the submissions between `from` and `cover`, and of `cover` the first `jobs` jobs
struct Went {
    u64 from = 0, cover = 0;
    u32 jobs = 0;
    u32 pass = 0; ///< its go went past an open run: where what stood in front of it ends is in pass_end (0: cover and jobs say it)
    std::vector<Use> uses;
};
struct Overtaken { ///< under its lock: what the last submissions did with memory physics work uses, by their value
    std::mutex m;
    struct Submission {
        u64 value = 0;
        std::vector<Met> met;
    };
    std::array<Submission, 64> last;
} overtaken;
/// Which buffers physics work has used so far (a filter: the ranges are compared later)
std::array<std::atomic<u64>, 64> question_buffers{};
u32 QuestionBit(u64 handle) {
    return static_cast<u32>((handle * 0x9E3779B97F4A7C15ull) >> 52);
}
/// the timeline value the command buffer being recorded will signal
u64 RecValue() {
    return t_rec->value != 0 ? t_rec->value : next_value.load(std::memory_order_relaxed) + 1;
}
void FullBarrierLocked(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                     .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    t_rec->written_since.clear();
    t_rec->read_since.clear();
    t_rec->quiet_chain = true; // nothing is outstanding
    t_rec->chain_records.clear();
    t_rec->chain_slots.clear();
}
struct PassKey {
    u8 kind;
    u32 width, height;
    bool operator==(const PassKey&) const = default;
};
struct PassKeyHash {
    size_t operator()(const PassKey& k) const noexcept {
        return (static_cast<size_t>(k.kind) << 40) ^ (static_cast<size_t>(k.width) << 20) ^ k.height;
    }
};
struct PassTotal {
    u64 ns{}, passes{}, draws{};
    u64 vs{}, prims{}, fs{}, counted{}; ///< TLG_VKB_PASS_STATS=1: vertex shader invocations, primitives that reached the rasterizer, fragment shader invocations; passes counted
};
std::unordered_map<PassKey, PassTotal, PassKeyHash> pass_totals; ///< finished passes by kind and size (under the stream lock)
struct Submitted {
    u64 value, generation;
    u32 pool, count;
    std::vector<Segment> segments; ///< closed by the stamp at index count - 1 (written at the submit)
    std::vector<PassStamp> passes;
    bool lean = true;
    std::vector<DrawStamp> draws;
    u32 unit{~0u}, jobs{0}, jobs_before_unit{0}; ///< answer trace: the stamp at the first physics job
    Core::AnswerTrace::Asked* asked{};
    std::vector<Core::AnswerTrace::JobNote> job_notes{};
};
constexpr u32 WorkKinds = static_cast<u32>(Work::Count);
constexpr const char* WorkNames[WorkKinds] = {"draws", "dispatches", "copies_texture", "clears", "other", "uploads_first_bind", "copies_buffer", "copies_gds", "fills",
                                              "uploads_initial", "uploads_unmap"};
std::array<std::atomic<u64>, WorkKinds> work_bytes{}, work_jobs{};
bool IsCopyKind(Work w) {
    return w == Work::Copy || w == Work::CopyBuffer || w == Work::CopyGds || w == Work::Fill;
}
bool IsUploadKind(Work w) {
    return w == Work::Upload || w == Work::UploadInitial || w == Work::UploadCpuWritten;
}
constexpr u64 WorkWindow = 500; ///< finished submissions per window of the per-kind report
std::array<u64, WorkKinds> work_ns{}, work_window_ns{}, work_last_window_ns{};
u64 work_window_first_ns = 0, work_window_last_ns = 0, work_last_window_span_ns = 0; ///< GPU clock: the window's first stamp and last end
u64 work_total_ns = 0, work_window_total_ns = 0, work_last_window_total_ns = 0, work_submits = 0, work_window_submits = 0, work_window_max_ns = 0, work_last_window_max_ns = 0;
std::deque<Submitted> stamped;
double stamp_period_ns = 1.0;
// V4l meter: the staging command buffer's own GPU time (it is submitted in front of the stamped one, so the per-kind meter never saw it)
constexpr u32 StageStampPairs = 512;
vk::QueryPool stage_stamp_pool{};
u32 stage_stamp_next = 0;
struct StageStamped {
    u64 value;
    u32 index;
};
std::deque<StageStamped> stage_stamped;
u64 stage_gpu_ns_total = 0, stage_gpu_timed = 0;

std::atomic<u64> c_submits{0}, c_empty_submits{0}, c_waits{0}, c_wait_us_total{0}, c_ring_bytes{0}, c_ring_wraps{0}, c_ring_overrun{0}, c_wait_ms_max{0};

bool MakeBuffer(u64 size, VkBufferUsageFlags usage, bool host, OwnedBuffer& out) {
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage, .sharingMode = instance->BufferSharing(), .queueFamilyIndexCount = instance->BufferFamilyCount(), .pQueueFamilyIndices = instance->BufferFamilies()};
    VmaAllocationCreateInfo alloc{};
    alloc.usage = host ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (host) {
        alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance->GetAllocator(), &ci, &alloc, &out.buffer, &out.allocation, &info) != VK_SUCCESS) {
        return false;
    }
    out.mapped = info.pMappedData;
    return true;
}

u64 SubmitLocked();
void MakePool() {
    if (!t_rec->pool) {
        t_rec->pool = instance->GetDevice().createCommandPool({.flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer, .queueFamilyIndex = t_rec->lane || t_rec->aside ? instance->GetQuestionFamily() : instance->GetGraphicsQueueFamilyIndex()}).value;
    }
}
vk::CommandBuffer Begin() {
    if (!t_rec->current) {
        MakePool();
        const vk::CommandBufferAllocateInfo ai{.commandPool = t_rec->pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1};
        t_rec->current = instance->GetDevice().allocateCommandBuffers(ai).value[0];
        (void)t_rec->current.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        recording_generation.fetch_add(1, std::memory_order_relaxed); // note 60: the draw state cache starts over
        t_rec->generation = generations.fetch_add(1, std::memory_order_relaxed) + 1;
        const u32 pool = static_cast<u32>(t_rec->generation % StampPools);
        static const bool no_stamps = [] { const char* e = std::getenv("TLG_VKB_NO_STAMPS"); return e != nullptr && e[0] == '1'; }(); // kill-experiment: no GPU timestamps
        {
            std::scoped_lock stamp_lock{stamp_mutex};
            t_rec->stamping = !no_stamps && !t_rec->ready && !t_rec->aside && stamp_pools[pool] && !pool_busy[pool]; // (one opened ahead holds no pool for a step)
            if (t_rec->stamping) {
                pool_busy[pool] = true; // R4a: taken now (a second recording thread must not begin in it); its stamps are read after the submission
            }
        }
        if (t_rec->stamping) {
            t_rec->current.resetQueryPool(stamp_pools[pool], 0, MaxStamps);
            if (stat_pools[pool]) {
                t_rec->current.resetQueryPool(stat_pools[pool], 0, MaxPassStats);
            }
        }
        t_rec->lean = !StampsForcedFull() && !Core::FrameWalk::DebuggerMode(); // note 87: debugger mode records full GPU stamps (one relaxed load otherwise)
        t_rec->stamp_count = 0;
        t_rec->stat_count = 0;
        t_rec->stat_open = false;
        t_rec->segments.clear();
        t_rec->pass_stamps.clear();
        t_rec->draw_stamps.clear();
        t_rec->last_stamp = ~0u;
        t_rec->trace_unit = ~0u, t_rec->trace_jobs = 0, t_rec->trace_before = 0;
        t_rec->current_work = Work::Count;
        t_rec->cmd_written.clear();
        t_rec->group_writes.clear();
        // V4d: what earlier submissions (the upload batch, the frame before) wrote is visible to this one
        if (!t_rec->quiet_front) {
            FullBarrierLocked(t_rec->current);
        }
        c_begin_barriers.fetch_add(1, std::memory_order_relaxed);
        t_rec->steps.clear(), t_rec->step_pool = vk::QueryPool{}, t_rec->step_marks = 0;
        if (StepTrace::on.load(std::memory_order_acquire)) [[unlikely]] {
            t_rec->step_pool = instance->GetDevice().createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = StepTrace::Marks}).value; // (kept: some pools per listing)
            t_rec->current.resetQueryPool(t_rec->step_pool, 0, StepTrace::Marks);
        }
        if (const vk::QueryPool aside_stamps = t_rec->aside ? sides[t_rec->side].stamps : vk::QueryPool{}; aside_stamps) {
            const u32 at = 2 * static_cast<u32>(t_rec->aside_number % AsideStampPairs);
            t_rec->current.resetQueryPool(aside_stamps, at, 2);
            t_rec->current.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, aside_stamps, at);
        }
    }
    return t_rec->current;
}

u32 StepMark(vk::CommandBuffer cmd, bool done) {
    if (t_rec->step_marks >= StepTrace::Marks) {
        return ~0u;
    }
    cmd.writeTimestamp2(done ? vk::PipelineStageFlagBits2::eAllCommands : vk::PipelineStageFlagBits2::eTopOfPipe, t_rec->step_pool, t_rec->step_marks);
    return t_rec->step_marks++;
}
u32 StampLocked(vk::CommandBuffer cmd);

void MarkWork(vk::CommandBuffer cmd, Work work) {
    if (work == t_rec->current_work) {
        return;
    }
    // note 32: the kind is kept whether or not a stamp is written; Hazard takes the stages its barriers wait for from it (lean stamps left it stale: a compute
    // write could be noted as graphics, and a later barrier then waited for the graphics stages only)
    t_rec->current_work = work;
    if (!t_rec->stamping || (StampsLean() && !t_rec->segments.empty())) {
        return; // lean: the first segment runs to the submission's end stamp
    }
    const u32 stamp = StampLocked(cmd);
    if (stamp != ~0u) {
        t_rec->segments.push_back({stamp, work});
    }
}

void Collect() {
    const u64 done = instance->GetDevice().getSemaphoreCounterValue(t_rec->aside ? sides[t_rec->side].timeline : timeline).value; // (the effects' command buffers go by their parcel's number)
    while (!t_rec->in_flight.empty() && t_rec->in_flight.front().first <= done) {
        instance->GetDevice().freeCommandBuffers(t_rec->pool, t_rec->in_flight.front().second);
        t_rec->in_flight.pop_front();
    }
}

} // namespace

void Init(const VkbVulkan::Instance& instance_) {
    std::scoped_lock lock{mutex};
    if (instance != nullptr) {
        return;
    }
    instance = &instance_;
    const vk::Device device = instance->GetDevice();
    MakePool();
    const vk::SemaphoreTypeCreateInfo type{.semaphoreType = vk::SemaphoreType::eTimeline, .initialValue = 0};
    timeline = device.createSemaphore({.pNext = &type}).value;
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    MakeBuffer(RingBytes, usage, true, ring_buffer);
    MakeBuffer(64 << 10, usage, false, gds_buffer);
    MakeBuffer(64 << 10, usage, false, null_buffer);
    if (StageOn()) {
        MakeBuffer(StageBytes, usage | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false, stage_buffer);
    }
    if (HostCacheOn()) {
        MakeBuffer(HostCacheBytes, usage | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false, cache_arena);
    }
    if (TickCopyBytes() != 0) {
        MakeBuffer(2 * TickCopyBytes(), usage, false, tick_copy_buffer);
    }
    if (HostScratchOn()) {
        MakeBuffer(HostScratchBytes, usage | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, false, scratch_buffer);
    }
    // the 1x1 image for empty image slots, kept in the general layout
    const VkImageCreateInfo ici{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1, 1, 1},
                                .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo ialloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    vmaCreateImage(instance->GetAllocator(), &ici, &ialloc, &null_image, &null_allocation, nullptr);
    null_view = device.createImageView({.image = vk::Image{null_image}, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR8G8B8A8Unorm,
                                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    occlusion_pool = device.createQueryPool({.queryType = vk::QueryType::eOcclusion, .queryCount = QuerySlots}).value;
    for (auto& pool : stamp_pools) {
        pool = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = MaxStamps}).value;
    }
    if (PassStatsOn() && instance->GetPhysicalDevice().getFeatures().pipelineStatisticsQuery) {
        for (auto& pool : stat_pools) {
            pool = device.createQueryPool({.queryType = vk::QueryType::ePipelineStatistics,
                                           .queryCount = MaxPassStats,
                                           .pipelineStatistics = vk::QueryPipelineStatisticFlagBits::eVertexShaderInvocations | vk::QueryPipelineStatisticFlagBits::eClippingPrimitives |
                                                                 vk::QueryPipelineStatisticFlagBits::eFragmentShaderInvocations})
                       .value;
        }
    }
    stage_stamp_pool = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = 2 * StageStampPairs}).value;
    stamp_period_ns = instance->GetPhysicalDevice().getProperties().limits.timestampPeriod;
    const vk::CommandBuffer cmd = Begin();
    cmd.fillBuffer(vk::Buffer{gds_buffer.buffer}, 0, VK_WHOLE_SIZE, 0);
    cmd.fillBuffer(vk::Buffer{null_buffer.buffer}, 0, VK_WHOLE_SIZE, 0);
    if (scratch_buffer.buffer) {
        cmd.fillBuffer(vk::Buffer{scratch_buffer.buffer}, 0, VK_WHOLE_SIZE, 0);
    }
    const vk::ImageMemoryBarrier2 to_general{.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                             .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{null_image},
                                             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
    t_rec->current_has_work = true;
    (void)SubmitLocked(); // R4a: these first commands go now (the recording threads never submit the shared state)
    LOG_INFO(Render_Vulkan, "vkb: frame stream ready (ring {} MiB)", RingBytes >> 20);
}

bool Ready() {
    return instance != nullptr;
}

/// R5 census (note 34): why open passes end, [reason][0 all, 1 shadow: depth only, 2048x2048]
namespace EndWhy {
constexpr u32 Break = 0, Barrier = 1, OtherDepth = 2, OtherSize = 3, OtherColors = 4, Submit = 5, Transition = 6, Job = 7, Count = Job + static_cast<u32>(Work::Count) + 1;
} // namespace EndWhy
std::atomic<u64> c_pass_ends[EndWhy::Count][2]{};
void EndPassLocked(u32 why = EndWhy::Break) {
    if (t_rec->pass_open && t_rec->current) {
        const bool shadow = t_rec->open_pass.color_count == 0 && t_rec->open_pass.depth && t_rec->open_pass.extent.width == 2048 && t_rec->open_pass.extent.height == 2048;
        c_pass_ends[std::min<u32>(why, EndWhy::Count - 1)][0].fetch_add(1, std::memory_order_relaxed);
        if (shadow) {
            c_pass_ends[std::min<u32>(why, EndWhy::Count - 1)][1].fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (t_rec->pass_open && t_rec->current) {
        t_rec->current.endRendering();
        if (t_rec->stat_open && !t_rec->pass_stamps.empty()) {
            t_rec->current.endQuery(stat_pools[t_rec->generation % StampPools], t_rec->pass_stamps.back().stat);
        }
        t_rec->stat_open = false;
        if (!t_rec->pass_stamps.empty() && t_rec->pass_stamps.back().end == ~0u && t_rec->pass_stamps.back().begin != ~0u) {
            t_rec->pass_stamps.back().end = StampLocked(t_rec->current);
        }
        if (t_rec->capture_pass != ~0u) { // note 91: the frame capture: this pass's targets as they are after it, and the buffers its draws read
            for (u32 a = 0; a < t_rec->pass_images.size(); ++a) {
                Core::Vkb::DumpImageHandle(t_rec->current, t_rec->pass_images[a],
                                           fmt::format("capture/pass{:04}_{}{}", t_rec->capture_pass, a < t_rec->open_pass.color_count ? "color" : "depth", a));
            }
            for (const auto& [buffer, offset, range, index] : t_rec->capture_buffers) {
                Core::Vkb::DumpBuffer(t_rec->current, buffer, offset, range, fmt::format("capture/buffers/b{:05}", index));
            }
            t_rec->capture_buffers.clear();
            t_rec->capture_pass = ~0u;
        }
    }
    t_rec->pass_open = false;
}

Recording Record(Work work) {
    Recording r{std::unique_lock{mutex}, {}};
    r.cmd = Begin();
    EndPassLocked(EndWhy::Job + static_cast<u32>(work));
    MarkWork(r.cmd, work);
    t_rec->current_has_work = true;
    return r;
}

Recording RecordDraw() {
    Recording r{std::unique_lock{mutex}, {}};
    r.cmd = Begin();
    MarkWork(r.cmd, Work::Draw);
    t_rec->current_has_work = true;
    return r;
}

void BreakPass(vk::CommandBuffer) {
    EndPassLocked(EndWhy::Break);
}

bool LegacyBarriersOn() {
    return LegacyBarriers();
}

thread_local u64 hazard_tag = 0;
namespace {
/// Late check (issue 85; TLG_VKB_LATE_CHECK=1, /late_check; test only): which work reads bytes the game writes after the call that made it. Every range of the game's
/// own memory a job reads in place is hashed when the job is recorded (the GPU can't run it earlier) and again at the game's submit of its queue. A difference: with
/// the work sent before that submit the GPU could have read old bytes. In mode 1 nothing is recorded before the submit, so the check says something in 0 and 2 only.
/// With TLG_VKB_RING_VRAM=0 the frame ring is ordinary memory: the hashes are quick enough for a whole run.
nlohmann::json LateReport(const Core::DebugServer::Params&);
bool LateCheckOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_LATE_CHECK");
        const bool v = e != nullptr && e[0] == '1';
        if (v) {
            Core::DebugServer::Register("/late_check", "TLG_VKB_LATE_CHECK=1 (issue 85): reads of game memory whose bytes changed between the call and the game's submit", LateReport);
        }
        return v;
    }();
    return on;
}
thread_local u32 t_job_queue = 0xff; ///< the game queue of the job this thread records
/// Issue 85, mode 2: a queue whose work waits for the game's submit. The renderer's own async compute context takes the queues 3, 4 and 5 in turn; its work is made by
/// the same thread, in the same way as the graphics queue's. Any other compute queue (the physics: 1) waits.
bool QueueWaits(u32 queue) {
    return queue != Core::Vkb::GraphicsQueue && !(queue >= 3 && queue <= 5) && queue <= 64;
}
struct LateRead {
    u64 handle, begin, end, hash, program;
    const u8* bytes;
    u32 size, queue; ///< size: hashed
    Work work;
};
struct LateKey {
    u32 queue, work;
    u64 program;
    u32 size;
    auto operator<=>(const LateKey&) const = default;
};
struct LateStat {
    u64 reads{}, late{}, last_offset{};
};
constexpr u32 LateMax = 256 << 10; ///< of a longer range: the first bytes only (counted)
std::mutex late_mutex;
std::vector<LateRead> late_reads; ///< (late_mutex) recorded, their queue's submit not reached
std::set<std::tuple<u64, u64, u64>> late_seen; ///< (late_mutex) the same ranges
std::map<LateKey, LateStat> late_stats;
std::map<u64, std::map<u64, u64>> late_gpu_written; ///< (late_mutex) handle -> begin -> end: what our GPU work writes in place: its changes are not the game's
void AddWritten(const Use& u) {
    auto& set = late_gpu_written[u.handle];
    u64 b = u.begin, e = u.end;
    auto it = set.upper_bound(b);
    if (it != set.begin() && std::prev(it)->second >= b) {
        --it;
    }
    while (it != set.end() && it->first <= e) {
        b = std::min(b, it->first), e = std::max(e, it->second);
        it = set.erase(it);
    }
    set[b] = e;
}
bool GpuWrote(const LateRead& r) {
    const auto h = late_gpu_written.find(r.handle);
    if (h == late_gpu_written.end()) {
        return false;
    }
    const auto it = h->second.lower_bound(r.end);
    return it != h->second.begin() && std::prev(it)->second > r.begin;
}
std::atomic<u64> c_late_reads{0}, c_late_changed{0}, c_late_cut_short{0}, c_late_not_the_games{0}, c_late_gpu{0}, c_late_submits{0}, c_late_bytes{0}, c_late_again{0};
std::array<std::atomic<u64>, static_cast<u32>(Work::Count)> c_passed_map_copy{}; ///< (issue 85) by kind: jobs made while a copy of the same thread's Map still waits. Only work that touches no mapped buffer may
/// (a recording thread) what the command about to be recorded reads and writes
void NoteLate(std::span<const Use> uses) {
    for (const Use& u : uses) {
        if (u.end == ~0ull) {
            continue; // an image, or a whole buffer of ours
        }
        const u64 bytes = Core::Vkb::RingBlockBytes(u.handle, u.begin, u.end - u.begin);
        const u8* at = Core::Vkb::InPlaceBytes(u.handle, u.begin, bytes);
        if (at == nullptr) {
            c_late_not_the_games.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (u.write) {
            std::scoped_lock lock{late_mutex};
            AddWritten(u);
            continue;
        }
        if (t_job_queue > 64 || (Core::TestDelay::ReleaseMode() == 2 && QueueWaits(t_job_queue))) {
            continue; // our copies of what the CPU wrote: taken at the call; a queue that waits for its submit: recorded after it, and the game uses the memory again
        }
        bool again = false; // the engine appends to a block (Map type 5) and records its copy again: what counts is that nothing changes after the last copy
        {
            std::scoped_lock lock{late_mutex};
            if (!late_seen.insert({u.handle, u.begin, u.end}).second) {
                if (t_rec->current_work != Work::CopyBuffer) {
                    continue; // (its first reader's hash is the stricter one)
                }
                again = true;
            }
        }
        const u32 size = static_cast<u32>(std::min<u64>(bytes, LateMax));
        if (size != bytes) {
            c_late_cut_short.fetch_add(1, std::memory_order_relaxed);
        }
        u64 hash = 0;
        if (Core::NativeContent::HashGuarded3(reinterpret_cast<u64>(at), size, hash)) {
            c_late_reads.fetch_add(1, std::memory_order_relaxed);
            c_late_bytes.fetch_add(size, std::memory_order_relaxed);
            std::scoped_lock lock{late_mutex};
            if (again) {
                const auto it = std::find_if(late_reads.rbegin(), late_reads.rend(), [&](const LateRead& r) { return r.handle == u.handle && r.begin == u.begin && r.end == u.end; });
                if (it != late_reads.rend()) {
                    it->hash = hash;
                    c_late_again.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
            late_reads.push_back({u.handle, u.begin, u.end, hash, hazard_tag, at, size, t_job_queue, t_rec->current_work});
        }
    }
}
/// (the resolver, at the game's submit of `queue`, before anything held for it goes) what changed since it was recorded. The graphics submit ends the frame: all of it.
void CompareLate(u32 queue) {
    std::vector<LateRead> now;
    {
        std::scoped_lock lock{late_mutex};
        if (queue == Core::Vkb::GraphicsQueue) {
            now.swap(late_reads);
            late_seen.clear();
        } else {
            const auto mine = std::stable_partition(late_reads.begin(), late_reads.end(), [&](const LateRead& r) { return r.queue != queue; });
            now.assign(mine, late_reads.end());
            late_reads.erase(mine, late_reads.end());
        }
    }
    c_late_submits.fetch_add(1, std::memory_order_relaxed);
    std::set<std::tuple<u64, u64, u64>> final_copied; // a block copied twice (Map type 5): two recording threads may note the copies in either order, one with the final bytes is enough
    for (const LateRead& r : now) {
        u64 hash = 0;
        if (r.work == Work::CopyBuffer && Core::NativeContent::HashGuarded3(reinterpret_cast<u64>(r.bytes), r.size, hash) && hash == r.hash) {
            final_copied.insert({r.handle, r.begin, r.end});
        }
    }
    for (const LateRead& r : now) {
        u64 hash = 0;
        if (!Core::NativeContent::HashGuarded3(reinterpret_cast<u64>(r.bytes), r.size, hash)) {
            continue;
        }
        std::scoped_lock lock{late_mutex};
        LateStat& s = late_stats[{r.queue, static_cast<u32>(r.work), r.work == Work::CopyBuffer ? 0 : r.program, r.size}];
        ++s.reads;
        if (hash == r.hash) {
            continue;
        }
        if (GpuWrote(r)) {
            c_late_gpu.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (r.work == Work::CopyBuffer && final_copied.contains({r.handle, r.begin, r.end})) {
            c_late_again.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        ++s.late;
        s.last_offset = r.begin;
        c_late_changed.fetch_add(1, std::memory_order_relaxed);
    }
}
nlohmann::json LateReport(const Core::DebugServer::Params&) {
    std::scoped_lock lock{late_mutex};
    nlohmann::json passed = nlohmann::json::array();
    for (const auto& n : c_passed_map_copy) {
        passed.push_back(n.load());
    }
    nlohmann::json late = nlohmann::json::array();
    std::map<std::pair<u32, u32>, u64> by_kind;
    for (const auto& [k, s] : late_stats) {
        by_kind[{k.queue, k.work}] += s.reads;
        if (s.late != 0 || (k.work == static_cast<u32>(Work::CopyBuffer) && k.size == 512)) {
            late.push_back({{"queue", k.queue}, {"work", k.work}, {"program", fmt::format("{:x}", k.program)}, {"bytes", k.size}, {"reads", s.reads}, {"late", s.late},
                            {"last_offset", s.last_offset}});
        }
    }
    nlohmann::json kinds = nlohmann::json::array();
    for (const auto& [k, n] : by_kind) {
        kinds.push_back({{"queue", k.first}, {"work", k.second}, {"reads", n}});
    }
    return {{"on", LateCheckOn()}, {"mode", Core::TestDelay::ReleaseMode()}, {"reads", c_late_reads.load()}, {"bytes_hashed", c_late_bytes.load()}, {"late", c_late_changed.load()},
            {"submits", c_late_submits.load()}, {"copied_again", c_late_again.load()}, {"passed_a_waiting_map_copy", passed}, {"longer_than_hashed", c_late_cut_short.load()}, {"not_the_games_memory", c_late_not_the_games.load()},
            {"changed_by_the_gpu", c_late_gpu.load()}, {"map_copies", Core::NativeDraw::MapCopyReport()}, {"reads_by_queue_and_work", kinds}, {"late_reads", late}};
}
} // namespace
void SetHazardTag(u64 tag) {
    hazard_tag = tag;
}
thread_local bool t_job_async = false;
void SetJobAsync(bool async) {
    t_job_async = async;
}
/// GPU census (TLG_VKB_OVERLAP_CENSUS=1, run with one recording thread: TLG_VKB_RECORDERS=1, so the hazard checks come in stream order):
/// (1) overlap: for each run of async compute dispatches (a batch), the ranges it writes and reads; then the graphics work after it, job by job, until the first job that
///     reads or writes what the batch wrote, or writes what it read (that job and all after it depend on the batch: the rest could run beside it on a second queue);
/// (2) uploads: a CPU-written buffer copy whose destination no earlier command of its command buffer touched could move to the front of that command buffer.
namespace OverlapCensus {
bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_OVERLAP_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
struct Span {
    u64 begin{~0ull}, end{0};
};
struct Sample {
    u32 batch_dispatches{}, draw_jobs{}, dispatch_jobs{}, other_jobs{};
    bool conflict{};
    u32 conflict_kind{}; // 0 reads a batch write, 1 writes a batch write, 2 writes a batch read
    u32 conflict_work{};
    u64 conflict_tag{};
    bool conflict_image{};
};
std::mutex m;
std::unordered_map<u64, Span> written, read;
bool in_batch = false, in_prefix = false;
Sample cur;
std::vector<Sample> samples;
u64 batches = 0, big_batches = 0, big_draw_jobs = 0, big_dispatch_jobs = 0, big_other_jobs = 0, big_conflicts = 0;
u64 up_total = 0, up_front = 0, up_bytes = 0, up_front_bytes = 0;
std::unordered_set<u64> images; // handles noted as images (ImageUse: the whole range)
void Close() {
    ++batches;
    if (cur.batch_dispatches >= 50) {
        ++big_batches;
        big_draw_jobs += cur.draw_jobs;
        big_dispatch_jobs += cur.dispatch_jobs;
        big_other_jobs += cur.other_jobs;
        big_conflicts += cur.conflict ? 1 : 0;
        if (samples.size() < 64) {
            samples.push_back(cur);
        }
    }
    in_prefix = false;
}
bool Hit(const std::unordered_map<u64, Span>& set, const Use& u) {
    const auto it = set.find(u.handle);
    return it != set.end() && u.begin < it->second.end && it->second.begin < u.end;
}
// v2: per frame, every range each side wrote (a few spans per buffer, merged); each job is checked against what the other side wrote earlier in the frame
struct Spans {
    std::vector<Span> v;
    void Add(u64 b, u64 e) {
        for (Span& x : v) {
            if (b <= x.end && x.begin <= e) {
                x.begin = std::min(x.begin, b);
                x.end = std::max(x.end, e);
                return;
            }
        }
        if (v.size() < 256) {
            v.push_back({b, e});
        } else {
            v[0].begin = std::min(v[0].begin, b), v[0].end = std::max(v[0].end, e);
        }
    }
    bool Hit(u64 b, u64 e) const {
        for (const Span& x : v) {
            if (b < x.end && x.begin < e) {
                return true;
            }
        }
        return false;
    }
};
std::unordered_map<u64, Spans> fa_written, fg_written; // this frame: async writes, graphics writes
u64 frame_seen = 0;
std::atomic<u64> frame_now{0};
u64 v2_frames = 0, g_jobs = 0, g_dep = 0, g_dep_first_job = 0, a_jobs = 0, a_dep = 0, g_jobs_this = 0, g_first_dep_this = ~0ull;
std::map<u64, u64> g_dep_by_tag, a_dep_by_tag;
void NoteV2(std::span<const Use> uses, u32 work, bool async, u64 tag) {
    const u64 f = frame_now.load(std::memory_order_relaxed);
    if (f != frame_seen) {
        frame_seen = f;
        fa_written.clear();
        fg_written.clear();
        ++v2_frames;
        if (g_first_dep_this != ~0ull) {
            g_dep_first_job += g_first_dep_this;
        }
        g_jobs_this = 0;
        g_first_dep_this = ~0ull;
    }
    auto& other = async ? fg_written : fa_written;
    bool dep = false;
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        if (const auto it = other.find(u.handle); it != other.end() && it->second.Hit(u.begin, u.end)) {
            dep = true;
            break;
        }
    }
    if (async) {
        ++a_jobs;
        if (dep) {
            ++a_dep;
            ++a_dep_by_tag[tag];
        }
    } else {
        ++g_jobs;
        ++g_jobs_this;
        if (dep) {
            ++g_dep;
            ++g_dep_by_tag[work == static_cast<u32>(Work::Dispatch) ? tag : (u64{work} << 56)];
            if (g_first_dep_this == ~0ull) {
                g_first_dep_this = g_jobs_this;
            }
        }
    }
    auto& mine = async ? fa_written : fg_written;
    for (const Use& u : uses) {
        if (u.handle != 0 && u.write) {
            mine[u.handle].Add(u.begin, u.end);
        }
    }
}
void Note(std::span<const Use> uses, u32 work, bool async, u64 tag) {
    std::scoped_lock lock{m};
    NoteV2(uses, work, async, tag);
    if (async) {
        if (!in_batch) {
            if (in_prefix) {
                Close(); // the next batch came first: everything since the last one was independent of it
            }
            written.clear();
            read.clear();
            cur = Sample{};
            in_batch = true;
        }
        ++cur.batch_dispatches;
        for (const Use& u : uses) {
            if (u.handle == 0) {
                continue;
            }
            Span& sp = (u.write ? written : read)[u.handle];
            sp.begin = std::min(sp.begin, u.begin);
            sp.end = std::max(sp.end, u.end);
        }
        return;
    }
    if (in_batch) {
        in_batch = false;
        in_prefix = true;
    }
    if (!in_prefix) {
        return;
    }
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        const bool raw = Hit(written, u);
        const bool war = u.write && Hit(read, u);
        if (raw || war) {
            cur.conflict = true;
            cur.conflict_kind = raw ? (u.write ? 1 : 0) : 2;
            cur.conflict_work = work;
            cur.conflict_tag = tag;
            cur.conflict_image = u.end == ~0ull && u.begin == 0;
            Close();
            return;
        }
    }
    (work == static_cast<u32>(Work::Draw) ? cur.draw_jobs : work == static_cast<u32>(Work::Dispatch) ? cur.dispatch_jobs : cur.other_jobs) += 1;
}
nlohmann::json Report() {
    std::scoped_lock lock{m};
    nlohmann::json list = nlohmann::json::array();
    for (const Sample& x : samples) {
        list.push_back({{"batch", x.batch_dispatches}, {"independent_draw_jobs", x.draw_jobs}, {"independent_dispatch_jobs", x.dispatch_jobs}, {"independent_other_jobs", x.other_jobs},
                        {"ended_by", x.conflict ? (x.conflict_kind == 0 ? "reads a batch write" : x.conflict_kind == 1 ? "writes a batch write" : "writes a batch read") : "next batch"},
                        {"by_work", x.conflict_work}, {"by_tag", fmt::format("{:#x}", x.conflict_tag)}, {"whole_resource", x.conflict_image}});
    }
    const auto top = [](const std::map<u64, u64>& by) {
        std::vector<std::pair<u64, u64>> v(by.begin(), by.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        nlohmann::json out = nlohmann::json::object();
        for (size_t i = 0; i < v.size() && i < 12; ++i) {
            out[fmt::format("{:#x}", v[i].first)] = v[i].second;
        }
        return out;
    };
    const double fr = static_cast<double>(std::max<u64>(v2_frames, 1));
    nlohmann::json v2 = {{"frames", v2_frames}, {"graphics_jobs_per_frame", g_jobs / fr}, {"graphics_jobs_reading_or_writing_async_writes_per_frame", g_dep / fr},
                         {"first_such_graphics_job_mean_index", g_dep_first_job / fr}, {"async_jobs_per_frame", a_jobs / fr},
                         {"async_jobs_reading_or_writing_graphics_writes_per_frame", a_dep / fr}, {"graphics_dep_by_kind_or_shader", top(g_dep_by_tag)},
                         {"async_dep_by_shader", top(a_dep_by_tag)}};
    return {{"v2", v2}, {"batches", batches}, {"big_batches", big_batches}, {"big_independent_draw_jobs", big_draw_jobs}, {"big_independent_dispatch_jobs", big_dispatch_jobs},
            {"big_independent_other_jobs", big_other_jobs}, {"big_ended_by_conflict", big_conflicts}, {"samples", list},
            {"uploads", {{"cpu_written_copies", up_total}, {"movable_to_front", up_front}, {"mb", up_bytes >> 20}, {"movable_mb", up_front_bytes >> 20}}}};
}
} // namespace OverlapCensus
void SetLanternFootprint(const LanternFootprint* footprint);
namespace {
/// Lantern waits (live issue #98): the game updates the lantern flames with ~150 tiny dispatches of these shaders per frame on the terrace
/// (s04 FA_b01). Each one writes buffers the ones before it wrote, so each got a full wait, ~2.7 ms per frame on an RTX 5090.
/// Measured 11-21: the dispatches never touch the same particle records or the per-particle side records (readback of every
/// dispatch's range, 451 submissions, 0 shared), so among themselves they need no wait. What they do need is the work before
/// them: the first one after any other command keeps its wait, made full so that only these shaders' writes stay outstanding.
/// After that, a write-after-write between two of them is skipped. TLG_VKB_LANTERN_WAITS=0 turns it off.
constexpr std::array<u64, 4> kQuietChain{0x1171c360, 0xa4f2ed2d, 0x82c47ba4, 0x7a83ef95};
bool QuietChainOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_LANTERN_WAITS"); return e == nullptr || e[0] != '0'; }();
    return on;
}
bool IsQuietChain(u64 tag) {
    return std::find(kQuietChain.begin(), kQuietChain.end(), tag) != kQuietChain.end();
}
std::atomic<u64> c_quiet_skipped{0}, c_quiet_overlap{0}, c_quiet_unknown{0};
thread_local const LanternFootprint* t_lantern = nullptr;
/// Exact rule: does this dispatch's footprint miss everything the chain wrote since its last full release?
bool LanternDisjoint(const LanternFootprint& f) {
    for (const auto& [b, e] : t_rec->chain_records) {
        if (f.record_begin < e && b < f.record_end) {
            return false;
        }
    }
    for (u32 i = 0; i < f.slot_count; ++i) {
        if (std::find(t_rec->chain_slots.begin(), t_rec->chain_slots.end(), f.slots[i]) != t_rec->chain_slots.end()) {
            return false;
        }
    }
    return true;
}
/// R5 census (note 70, `TLG_VKB_BARRIER_BY_SHADER=1`, debug only): per dispatch shader (the hazard tag), the commands checked, the barriers they got and the first cause
struct ShaderBarriers {
    u64 checked{}, barriers{};
    std::array<u64, 3> how{}; ///< read after write, write after write, write after read
};
bool BarrierByShaderOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_BARRIER_BY_SHADER"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::mutex bbs_mutex;
std::unordered_map<u64, ShaderBarriers> bbs;
} // namespace
namespace {
/// R5 census (note 32): barriers 150,000 to 150,400 of a run (gameplay), what made them
void LogHazard(std::span<const Use> uses) {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_HAZARD_LOG"); return e != nullptr && e[0] == '1'; }();
    const u64 n = c_hazard_barriers.load(std::memory_order_relaxed);
    if (!on || n < 150000 || n >= 150400) {
        return;
    }
    static const char* kinds[] = {"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds", "fill", "upload_initial", "upload_unmap", "none"};
    std::string text = fmt::format("{} {} tag {:#x}:", n, kinds[std::min<u32>(static_cast<u32>(t_rec->current_work), 11)], hazard_tag);
    const auto ranges_of = [](const RangeSet& set, const Use& u) {
        std::string t;
        if (const auto* const it = set.Find(u.handle); it != nullptr) {
            for (const Range& r : *it) {
                if (u.begin < r.e && r.b < u.end) {
                    t += fmt::format(" [{:#x},{:#x}) cls{}", r.b, r.e == ~0ull ? 0ull : r.e, r.cls);
                }
            }
        }
        return t;
    };
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        const std::string w = ranges_of(t_rec->written_since, u), r = u.write ? ranges_of(t_rec->read_since, u) : std::string{};
        if (!w.empty() || !r.empty()) {
            text += fmt::format(" | {:#x} [{:#x},{:#x}) {}{}{}{}{}", u.handle, u.begin, u.end == ~0ull ? 0ull : u.end, u.write ? "W" : "R", w.empty() ? "" : " after write", w,
                                r.empty() ? "" : " after read", r);
        }
    }
    if (FILE* f = std::fopen((Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_hazards.txt").string().c_str(), "a")) {
        std::fputs(text.c_str(), f);
        std::fputc(10, f); // newline
        std::fclose(f);
    }
}
} // namespace

void SetLanternFootprint(const LanternFootprint* footprint) {
    t_lantern = footprint;
}
bool IsLanternShader(u64 hash) {
    return IsQuietChain(hash);
}
bool HoistOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_HOIST_UPLOADS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
constexpr u64 TouchedSlots = 1u << 14;
inline void TraceUses(std::span<const Use> uses);
void WatchUses(std::span<const Use> uses);
u64 TouchHash(u64 h) {
    return ((h >> 4) * 0x9e3779b97f4a7c15ull) >> 50; // 14 bits
}
/// U1: true if the current command buffer touched `handle`; `mark` adds it
bool Touched(u64 handle, bool mark) {
    auto& t = t_rec->touched;
    if (t.empty()) {
        t.assign(TouchedSlots, {0, 0});
    }
    const u64 gen = t_rec->generation;
    for (u64 i = 0, at = TouchHash(handle); i < 16; ++i, at = (at + 1) & (TouchedSlots - 1)) {
        auto& e = t[at];
        if (e.second != gen) { // free in this command buffer
            if (mark) {
                e = {handle, gen};
            }
            return false;
        }
        if (e.first == handle) {
            return true;
        }
    }
    return true; // a full probe run: say touched (the copy stays in place: always correct)
}
void Touch(u64 handle) {
    (void)Touched(handle, true);
}
std::atomic<u64> c_hoisted{0}, c_hoisted_bytes{0}, c_hoist_in_place{0};
void EnsureStageCmd();
bool HoistCopy(vk::Buffer src, u64 src_offset, vk::Buffer dst, u64 dst_offset, u64 size) {
    if (!HoistOn() || !t_rec->current) {
        return false;
    }
    const u64 handle = reinterpret_cast<u64>(static_cast<VkBuffer>(dst));
    if (Touched(handle, false) || Touches(t_rec->cmd_written, BufferUse(src, src_offset, size, false)) != 0) { // (the source: our GPU work in this command buffer wrote it)
        c_hoist_in_place.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (LateCheckOn()) [[unlikely]] {
        const Use read = BufferUse(src, src_offset, size, false);
        NoteLate({&read, 1});
    }
    if (Core::AnswerTrace::uses_on.load(std::memory_order_relaxed)) [[unlikely]] {
        const std::array<Use, 2> u{BufferUse(src, src_offset, size, false), BufferUse(dst, dst_offset, size, true)};
        TraceUses(u);
    }
    const std::array<Use, 2> both{BufferUse(src, src_offset, size, false), BufferUse(dst, dst_offset, size, true)};
    WatchUses(both);
    EnsureStageCmd();
    t_rec->stage_cmd.copyBuffer(src, dst, vk::BufferCopy{src_offset, dst_offset, size});
    Touch(handle); // a second copy into it in this command buffer goes in place (after the first, behind the current command buffer's first barrier)
    c_hoisted.fetch_add(1, std::memory_order_relaxed);
    c_hoisted_bytes.fetch_add(size, std::memory_order_relaxed);
    return true;
}
thread_local u64 t_job_census_tag = 0, t_job_census_program = 0; ///< owner-2 census: the job being recorded on this thread
/// Notes what this command buffer does with memory that physics work uses as well
void WatchUses(std::span<const Use> uses) {
    if (!Core::TestDelay::QuestionFirst() && !t_rec->express) {
        return;
    }
    for (const Use& u : uses) {
        if (u.handle == 0 || u.handle == reinterpret_cast<u64>(gds_buffer.buffer) || u.handle == reinterpret_cast<u64>(null_buffer.buffer)) {
            continue; // (the counters' memory is declared as a whole; each user has its own word there)
        }
        const u32 bit = QuestionBit(u.handle);
        std::atomic<u64>& word = question_buffers[bit >> 6];
        const u64 mask = 1ull << (bit & 63);
        if (t_job_queue == QuestionQueue) {
            if ((word.load(std::memory_order_relaxed) & mask) == 0) {
                word.fetch_or(mask, std::memory_order_relaxed);
            }
        } else if ((word.load(std::memory_order_relaxed) & mask) == 0) {
            continue;
        }
        if (t_rec->express) {
            t_rec->question_uses.push_back(u);
        } else {
            t_rec->met.push_back({u, t_rec->ran, t_rec->current_work, static_cast<u8>(t_job_queue)});
        }
    }
}
/// (the question's thread, when the game has its answer and every submission it passed is on the queue) Does what `q` passed meet what it uses, with a write on either side?
void CheckOvertaken(const Went& q) {
    std::unordered_map<u64, std::vector<const Use*>> by_buffer;
    for (const Use& u : q.uses) {
        by_buffer[u.handle].push_back(&u);
    }
    std::vector<Met> met;
    for (u64 value = q.from + 1; value <= q.cover; ++value) {
        {
            std::scoped_lock lock{overtaken.m};
            const Overtaken::Submission& w = overtaken.last[value % overtaken.last.size()];
            if (w.value != value) {
                c_unchecked.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            met.assign(w.met.begin(), w.met.end());
        }
        u64 looked = 0, same_buffer = 0, behind = 0;
        for (const Met& m : met) {
            if (value == q.cover && m.job > q.jobs) {
                ++behind;
                continue; // (behind the question)
            }
            ++looked;
            const auto it = by_buffer.find(m.use.handle);
            if (it == by_buffer.end()) {
                continue;
            }
            ++same_buffer;
            for (const Use* u : it->second) {
                if ((!m.use.write && !u->write) || m.use.begin >= u->end || u->begin >= m.use.end) {
                    continue;
                }
                question_shy.store(600, std::memory_order_relaxed);
                if (c_watched_hits.fetch_add(1, std::memory_order_relaxed) < 8) {
                    LOG_WARNING(Render_Vulkan, "vkb: job {} (kind {}, queue {}) of submission {}, which the physics question passed ({} to {}, {} jobs), {} {} to {} of a buffer it {} ({} to {}): the next 600 questions go the usual way", m.job,
                                static_cast<u32>(m.work), m.queue, value, q.from, q.cover, q.jobs, m.use.write ? "writes" : "reads", m.use.begin, m.use.end, u->write ? "writes" : "reads", u->begin, u->end);
                }
                break;
            }
        }
        c_overtaken.fetch_add(1, std::memory_order_relaxed);
        c_passed_uses[0].fetch_add(looked, std::memory_order_relaxed), c_passed_uses[1].fetch_add(same_buffer, std::memory_order_relaxed), c_passed_uses[2].fetch_add(behind, std::memory_order_relaxed);
    }
}
/// A submission is recorded (its thread, before it goes to the queue)
void KeepMet(u64 value) {
    std::scoped_lock lock{overtaken.m};
    Overtaken::Submission& w = overtaken.last[value % overtaken.last.size()];
    w.value = value, w.met.swap(t_rec->met);
    t_rec->met.clear();
}
void TraceUses(std::span<const Use> uses) {
    for (const Use& u : uses) {
        if (u.handle != 0) {
            t_rec->trace_uses.push_back({u.handle, u.begin, u.end, hazard_tag, t_rec->trace_jobs, t_job_queue, static_cast<u8>(t_rec->current_work), u.write});
        }
    }
}
/// The question's jobs come in groups: one shader, a dispatch for every mesh, all adding their hits to one list behind one counter. The game waits after a group, not between its dispatches
/// (01c49540: Dispatch per mesh, then WaitForCompute): on the console they ran side by side and the hits lay in the list as they came. True: all that is in the way of `uses` is such writing
/// by the same shader. (The counter is added to in one piece by the card whoever else does it at the time.)
std::atomic<u64> c_together{0};
bool SameGroup(std::span<const Use> uses) {
    if (hazard_tag == 0) {
        return false;
    }
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        const u8 after_write = Touches(t_rec->written_since, u), after_read = u.write ? Touches(t_rec->read_since, u) : 0;
        if ((after_write | after_read) == 0) {
            continue;
        }
        if (!u.write || after_read != 0 || after_write != 2) {
            return false;
        }
        bool found = false;
        for (const Rec::GroupWrite& w : t_rec->group_writes) {
            if (w.handle == u.handle && w.begin < u.end && u.begin < w.end) {
                if (w.shader != hazard_tag) {
                    return false;
                }
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}
void NoteGroup(std::span<const Use> uses) {
    for (const Use& u : uses) {
        if (u.handle != 0 && u.write && std::none_of(t_rec->group_writes.begin(), t_rec->group_writes.end(), [&](const Rec::GroupWrite& w) { return w.handle == u.handle && w.begin == u.begin && w.end == u.end && w.shader == hazard_tag; })) {
            t_rec->group_writes.push_back({u.handle, u.begin, u.end, hazard_tag});
        }
    }
}
std::atomic<u64> c_late_held{0}, c_late_forced{0}, c_late_beside{0};
/// The held copies of hit lists, here: their own uses are checked and noted as any copy's, so what is still outstanding gets its barrier
void RecordLateCopies() {
    std::vector<Rec::LateCopy> copies;
    copies.swap(t_rec->late_copies); // (Hazard below finds nothing held)
    const vk::CommandBuffer cmd = Begin();
    boost::container::small_vector<Use, 16> uses;
    for (const Rec::LateCopy& c : copies) {
        uses.push_back(BufferUse(c.from, c.from_offset, c.bytes, false));
        uses.push_back(BufferUse(c.to, c.to_offset, c.bytes, true));
    }
    (void)Hazard(cmd, std::span<const Use>{uses.data(), uses.size()}, Agent::Transfer);
    for (const Rec::LateCopy& c : copies) {
        cmd.copyBuffer(c.from, c.to, vk::BufferCopy{c.from_offset, c.to_offset, c.bytes});
    }
}
/// A use of what a held copy reads (writing it) or writes: the copy has to be in front
bool MeetsLateCopy(std::span<const Use> uses) {
    for (const Use& u : uses) {
        for (const Rec::LateCopy& c : t_rec->late_copies) {
            const Use from = BufferUse(c.from, c.from_offset, c.bytes, false), to = BufferUse(c.to, c.to_offset, c.bytes, true);
            if ((u.write && u.handle == from.handle && u.begin < from.end && from.begin < u.end) || (u.handle == to.handle && u.begin < to.end && to.begin < u.end)) {
                return true;
            }
        }
    }
    return false;
}
bool CopyAnswerLater(vk::Buffer from, u64 from_offset, vk::Buffer to, u64 to_offset, u64 bytes) {
    if (!t_rec->express || t_rec->second_run || (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionLateCopies) == 0) {
        return false;
    }
    const Use both[2]{BufferUse(from, from_offset, bytes, false), BufferUse(to, to_offset, bytes, true)};
    if (MeetsLateCopy(both)) {
        RecordLateCopies();
    }
    t_rec->late_copies.push_back({from, to, from_offset, to_offset, bytes});
    c_late_held.fetch_add(1, std::memory_order_relaxed);
    return true;
}
std::atomic<u64> c_wave_checked{0}, c_wave_missing{0}; ///< (post_queue_check) commands in waves whose waits were looked for the long way as well; found missing
/// Everything of the next wave comes after everything before it
void WaveBarrier(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 barrier{.srcStageMask = StagesOf(2 | 4), .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                     .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    t_rec->written_since.clear(), t_rec->read_since.clear(); // (only noted with the check on)
    t_rec->job_uses.clear();
    t_rec->wave_waited = true;
    c_hazard_barriers.fetch_add(1, std::memory_order_relaxed);
}
/// A command of a job in a wave: the planner knows what it shares with other jobs, so only the job's own commands are compared (a copy in front of its dispatch)
bool WaveHazard(vk::CommandBuffer cmd, std::span<const Use> uses) {
    bool own = false;
    for (const Use& before : t_rec->job_uses) {
        for (const Use& u : uses) {
            own |= u.handle != 0 && u.handle == before.handle && (u.write || before.write) && u.begin < before.end && before.begin < u.end;
        }
    }
    if (own) {
        WaveBarrier(cmd);
    }
    if (Core::TestDelay::PostQueueCheck()) [[unlikely]] {
        const u64 ring = reinterpret_cast<u64>(static_cast<VkBuffer>(ring_buffer.buffer)), nothing = reinterpret_cast<u64>(static_cast<VkBuffer>(null_buffer.buffer));
        c_wave_checked.fetch_add(1, std::memory_order_relaxed);
        for (const Use& u : uses) {
            if (u.handle == 0 || u.handle == ring || u.handle == nothing) {
                continue;
            }
            if ((Touches(t_rec->written_since, u) | (u.write ? Touches(t_rec->read_since, u) : 0)) != 0 && c_wave_missing.fetch_add(1, std::memory_order_relaxed) < 20) {
                LOG_ERROR(Render_Vulkan, "vkb lanes: wave {} of parcel {}: program {:#x} (work {}) shares {:#x} [{:#x}, {:#x}) with a job of its own wave", t_rec->wave, t_rec->aside_number, hazard_tag,
                          static_cast<u32>(t_rec->current_work), u.handle, u.begin, u.end);
            }
        }
        for (const Use& u : uses) {
            if (u.handle != 0 && u.handle != ring && u.handle != nothing) {
                Note(u.write ? t_rec->written_since : t_rec->read_since, u, 2);
            }
        }
    }
    const bool waited = std::exchange(t_rec->wave_waited, false);
    if (waited && !t_rec->steps.empty() && t_rec->step_pool) [[unlikely]] {
        t_rec->steps.back().waits |= 2 | 4;
        if (StepTrace::every.load(std::memory_order_relaxed) || t_rec->steps.back().first != ~0u) {
            t_rec->steps.back().free = StepMark(cmd, false);
        }
    }
    t_rec->job_uses.insert(t_rec->job_uses.end(), uses.begin(), uses.end());
    if (StageOn()) {
        for (const Use& u : uses) {
            if (u.write && u.handle != 0) {
                Note(t_rec->cmd_written, u, 2);
            }
        }
    }
    return waited;
}
bool Hazard(vk::CommandBuffer cmd, std::span<const Use> uses, Agent agent) {
    if (!t_rec->late_copies.empty() && MeetsLateCopy(uses)) [[unlikely]] {
        c_late_forced.fetch_add(1, std::memory_order_relaxed);
        RecordLateCopies();
    }
    if (Core::AnswerTrace::uses_on.load(std::memory_order_relaxed)) [[unlikely]] {
        TraceUses(uses);
    }
    if (!t_rec->steps.empty() && t_rec->step_pool) [[unlikely]] {
        StepTrace::Step& s = t_rec->steps.back();
        if (!StepTrace::every.load(std::memory_order_relaxed) && s.uses.empty()) { // (marks only between tasks: a mark for each of some hundred tiny jobs would slow them down)
            const StepTrace::Step* const before = t_rec->steps.size() > 1 ? &t_rec->steps[t_rec->steps.size() - 2] : nullptr;
            const u64 tag = hazard_tag;
            if (before == nullptr || before->work != s.work || before->queue != s.queue || (s.work != static_cast<u8>(Work::Draw) && before->tag != tag)) {
                if (before != nullptr) {
                    t_rec->steps[t_rec->steps.size() - 2].last = StepMark(cmd, true);
                }
                s.first = StepMark(cmd, false);
            }
        }
        s.uses.insert(s.uses.end(), uses.begin(), uses.end());
    }
    if (Core::TestDelay::PostQueueCheck() && SideUsed()) [[unlikely]] {
        for (const Use& u : uses) {
            if (u.handle != 0) {
                t_rec->check_uses.push_back(u), t_rec->check_who.push_back({hazard_tag, static_cast<u32>(t_rec->current_work)});
            }
        }
    }
    WatchUses(uses);
    if (LateCheckOn()) [[unlikely]] {
        NoteLate(uses);
    }
    if (LegacyBarriers()) {
        EndPassLocked(EndWhy::Barrier);
        FullBarrierLocked(cmd); // the old rule: every command but a draw (draws call UsePass only)
        return true;
    }
    c_hazard_checks.fetch_add(1, std::memory_order_relaxed);
    if (Core::TestDelay::OwnCensusOn()) [[unlikely]] {
        for (const Use& u : uses) {
            Core::TestDelay::OwnUse(u.handle, u.begin, u.end, u.write, t_job_census_tag, t_job_census_program);
        }
    }
    if (HoistOn()) {
        for (const Use& u : uses) {
            if (u.handle != 0) {
                Touch(u.handle);
            }
        }
    }
    if (t_rec->wave != 0) {
        return WaveHazard(cmd, uses);
    }
    if (OverlapCensus::On()) [[unlikely]] {
        OverlapCensus::Note(uses, static_cast<u32>(t_rec->current_work), t_job_async, hazard_tag);
        if (t_rec->census_generation != t_rec->generation) {
            t_rec->census_generation = t_rec->generation;
            t_rec->census_touched.clear();
        }
        if (t_rec->current_work == Work::UploadCpuWritten) {
            for (const Use& u : uses) {
                if (u.write && u.handle != 0) {
                    const bool front = t_rec->census_touched.count(u.handle) == 0;
                    std::scoped_lock lock{OverlapCensus::m};
                    ++OverlapCensus::up_total;
                    OverlapCensus::up_bytes += u.end - u.begin;
                    if (front) {
                        ++OverlapCensus::up_front;
                        OverlapCensus::up_front_bytes += u.end - u.begin;
                    }
                }
            }
        }
        for (const Use& u : uses) {
            if (u.handle != 0) {
                t_rec->census_touched.insert(u.handle);
            }
        }
    }
    u8 cls = static_cast<u8>(agent);
    if (cls == 0) {
        cls = t_rec->current_work == Work::Draw ? 1 : t_rec->current_work == Work::Dispatch ? 2 : (IsCopyKind(t_rec->current_work) || t_rec->current_work == Work::Clear || IsUploadKind(t_rec->current_work)) ? 4 : 7;
    }
    u8 src = 0;
    bool counted = false;
    bool only_cs_buffer_waw = cls == 2; // note 32 bound test: the only conflict is a dispatch writing a buffer earlier dispatches wrote
    for (const Use& u : uses) {
        if (u.handle == 0) {
            continue;
        }
        const u8 after_write = Touches(t_rec->written_since, u);
        const u8 after_read = u.write ? Touches(t_rec->read_since, u) : 0;
        src |= after_write | after_read;
        if ((after_write | after_read) != 0 &&
            (after_read != 0 || !u.write || after_write != 2 || u.end == ~0ull || u.handle == reinterpret_cast<u64>(gds_buffer.buffer))) {
            only_cs_buffer_waw = false;
        }
        if ((after_write | after_read) != 0 && !counted) {
            counted = true;
            const u32 how = after_write ? (u.write ? 1 : 0) : 2;
            const u32 what = u.handle == reinterpret_cast<u64>(gds_buffer.buffer) ? 0 : u.handle == reinterpret_cast<u64>(null_buffer.buffer) ? 1 : u.end == ~0ull && u.begin == 0 ? 3 : 2;
            c_hazard_cause[std::min<u32>(static_cast<u32>(t_rec->current_work), 5)][how][what].fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (BarrierByShaderOn() && cls == 2) [[unlikely]] {
        u32 how = 3;
        for (const Use& u : uses) {
            if (u.handle != 0 && how == 3) {
                const u8 w = Touches(t_rec->written_since, u), r = u.write ? Touches(t_rec->read_since, u) : 0;
                how = w ? (u.write ? 1 : 0) : r ? 2 : 3;
            }
        }
        std::scoped_lock lock{bbs_mutex};
        ShaderBarriers& s = bbs[hazard_tag];
        ++s.checked;
        if (src != 0) {
            ++s.barriers;
            if (how < 3) {
                ++s.how[how];
            }
        }
    }
    static const bool skip_cs_waw = [] { const char* e = std::getenv("TLG_VKB_TEST_SKIP_CS_WAW"); return e != nullptr && e[0] == '1'; }(); // note 32 bound test only
    if (src != 0 && (skip_cs_waw || Core::TestDelay::NoCsWaw()) && only_cs_buffer_waw) { // (K3b: also live through /test_delay?no_cs_waw=1)
        src = 0;
    }
    const bool grouped = t_rec->express && !t_rec->second_run && cls == 2 && (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionTogether) != 0;
    if (src != 0 && grouped && SameGroup(uses)) {
        src = 0;
        c_together.fetch_add(1, std::memory_order_relaxed);
    }
    const bool quiet = cls == 2 && QuietChainOn() && IsQuietChain(hazard_tag);
    if (src != 0 && quiet && only_cs_buffer_waw && t_rec->quiet_chain) {
        // exact rule: only the earlier lantern dispatches' writes are outstanding; skip the wait when this one's records and slots (read from the engine's records
        // before it ran) miss all of theirs
        if (t_lantern == nullptr || !t_lantern->known) {
            c_quiet_unknown.fetch_add(1, std::memory_order_relaxed);
        } else if (!LanternDisjoint(*t_lantern)) {
            c_quiet_overlap.fetch_add(1, std::memory_order_relaxed);
        } else {
            src = 0;
            c_quiet_skipped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (src != 0 && quiet) {
        src = 7; // the wait it keeps releases everything, so only lantern writes stay outstanding after it
    }
    const bool released_all = src == 7;
    if (t_rec->express && (src & 2) != 0) {
        t_rec->group_writes.clear();
    }
    if (grouped) {
        NoteGroup(uses);
    }
    if (src != 0) {
        LogHazard(uses);
        EndPassLocked(EndWhy::Barrier);
        if (FullBarriers()) {
            FullBarrierLocked(cmd);
        } else {
            // V4h: wait for the kinds of work that touched it; everything after sees their writes
            // note 70 bound test only (TLG_VKB_TEST_NARROW_DST=1): the barrier waits only in the stages of the command that conflicts, so later work of other kinds can
            // overlap; NOT correct as it stands (the release below assumes every later command saw the writes), never a default
            static const bool narrow_dst = [] { const char* e = std::getenv("TLG_VKB_TEST_NARROW_DST"); return e != nullptr && e[0] == '1'; }();
            const vk::PipelineStageFlags2 dst_stages = !narrow_dst ? vk::PipelineStageFlagBits2::eAllCommands
                                                       : cls == 2 ? vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eDrawIndirect
                                                       : cls == 1 ? vk::PipelineStageFlagBits2::eAllGraphics
                                                                  : vk::PipelineStageFlagBits2::eAllCommands;
            const vk::MemoryBarrier2 barrier{.srcStageMask = StagesOf(src), .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                             .dstStageMask = dst_stages,
                                             .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
            Release(t_rec->written_since, src);
            Release(t_rec->read_since, src);
        }
        c_barrier_src[src & 7].fetch_add(1, std::memory_order_relaxed);
        c_hazard_barriers.fetch_add(1, std::memory_order_relaxed);
        if (!t_rec->steps.empty() && t_rec->step_pool) [[unlikely]] {
            t_rec->steps.back().waits |= src;
            if (StepTrace::every.load(std::memory_order_relaxed) || t_rec->steps.back().first != ~0u) {
                t_rec->steps.back().free = StepMark(cmd, false);
            }
        }
    }
    t_rec->quiet_chain = quiet && (t_rec->quiet_chain || released_all) && t_lantern != nullptr && t_lantern->known;
    if (released_all) { // the full release: only this dispatch's writes are outstanding now
        t_rec->chain_records.clear();
        t_rec->chain_slots.clear();
    }
    if (t_rec->quiet_chain) {
        t_rec->chain_records.push_back({t_lantern->record_begin, t_lantern->record_end});
        t_rec->chain_slots.insert(t_rec->chain_slots.end(), t_lantern->slots.begin(), t_lantern->slots.begin() + t_lantern->slot_count);
    } else {
        t_rec->chain_records.clear();
        t_rec->chain_slots.clear();
    }
    // bit 8192: right behind a dispatch's barrier the held copies run beside its group (before this dispatch is noted: a barrier of theirs must not release its writes)
    if (cls == 2 && src != 0 && !t_rec->late_copies.empty()) [[unlikely]] {
        c_late_beside.fetch_add(1, std::memory_order_relaxed);
        const auto group = t_rec->group_writes; // (this dispatch's stay: the next of its group must still find them)
        RecordLateCopies();
        t_rec->group_writes = group;
    }
    for (const Use& u : uses) {
        if (u.handle != 0) {
            Note(u.write ? t_rec->written_since : t_rec->read_since, u, cls);
            if (u.write && (StageOn() || HoistOn())) {
                Note(t_rec->cmd_written, u, cls);
            }
        }
    }
    return src != 0;
}

void NotePassDraw(u32 flags, u64 ps_hash, u32 format, const vk::Viewport& viewport, const vk::Rect2D& scissor) {
    if (!t_rec->steps.empty() && t_rec->step_pool) [[unlikely]] {
        t_rec->steps.back().flags |= flags, t_rec->steps.back().tag = ps_hash;
    }
    if (!t_rec->pass_open || t_rec->pass_stamps.empty() || t_rec->pass_stamps.back().end != ~0u) {
        return;
    }
    PassStamp& p = t_rec->pass_stamps.back();
    p.flags |= flags;
    if (p.ps == 0) {
        p.ps = ps_hash, p.format = format, p.viewport = viewport, p.scissor = scissor;
    }
}

bool UsePass(vk::CommandBuffer cmd, const Pass& pass, std::span<const Use> attachments) {
    if (t_rec->pass_open && t_rec->open_pass == pass) {
        if (!t_rec->pass_stamps.empty() && t_rec->pass_stamps.back().end == ~0u) {
            ++t_rec->pass_stamps.back().draws;
        }
        return false;
    }
    EndPassLocked(!t_rec->pass_open ? EndWhy::Barrier : t_rec->open_pass.depth != pass.depth ? EndWhy::OtherDepth : t_rec->open_pass.extent != pass.extent || t_rec->open_pass.layers != pass.layers ? EndWhy::OtherSize : EndWhy::OtherColors);
    if (LegacyBarriers()) {
        if (!NoPassBarrier()) {
            FullBarrierLocked(cmd);
        }
    } else {
        (void)Hazard(cmd, attachments); // the pass's draws write its attachments: only an earlier read or write of them since the last barrier needs one
    }
    std::array<vk::RenderingAttachmentInfo, 8> colors{};
    for (u32 i = 0; i < pass.color_count; ++i) {
        colors[i] = {.imageView = pass.colors[i], .imageLayout = vk::ImageLayout::eGeneral, .loadOp = vk::AttachmentLoadOp::eLoad, .storeOp = vk::AttachmentStoreOp::eStore};
    }
    const vk::RenderingAttachmentInfo depth{.imageView = pass.depth, .imageLayout = vk::ImageLayout::eGeneral, .loadOp = vk::AttachmentLoadOp::eLoad,
                                            .storeOp = vk::AttachmentStoreOp::eStore};
    const vk::RenderingInfo info{.renderArea = {{0, 0}, pass.extent},
                                 .layerCount = std::max(pass.layers, 1u),
                                 .colorAttachmentCount = pass.color_count,
                                 .pColorAttachments = colors.data(),
                                 .pDepthAttachment = pass.depth ? &depth : nullptr,
                                 .pStencilAttachment = pass.depth && pass.depth_has_stencil ? &depth : nullptr};
    if (t_rec->stamping && !StampsLean() && t_rec->stamp_count + 8 < MaxStamps) {
        PassStamp ps;
        ps.begin = StampLocked(cmd);
        ps.width = pass.extent.width, ps.height = pass.extent.height, ps.draws = 1;
        ps.kind = pass.color_count == 0 ? 0 : pass.color_count >= 4 ? 2 : 1;
        ps.colors = pass.color_count;
        if (ps.begin != ~0u) {
            if (const vk::QueryPool sp = stat_pools[t_rec->generation % StampPools]; sp && t_rec->stat_count < MaxPassStats) {
                ps.stat = t_rec->stat_count++;
                cmd.beginQuery(sp, ps.stat, {});
                t_rec->stat_open = true;
            }
            t_rec->pass_stamps.push_back(ps);
        }
    }
    if (t_rec->step_pool && t_rec->steps.size() > 1 && !StepTrace::every.load(std::memory_order_relaxed)) [[unlikely]] { // (a pass is a task of its own)
        StepTrace::Step &s = t_rec->steps.back(), &before = t_rec->steps[t_rec->steps.size() - 2];
        before.last = before.last != ~0u ? before.last : StepMark(cmd, true), s.first = s.first != ~0u ? s.first : StepMark(cmd, false);
    }
    cmd.beginRendering(info);
    ++t_rec->step_pass;
    // F2b: a pass that writes the AA's motion image (the G-buffer passes): the frame has motion even without a sky draw (Aa::MotionImageHandle)
    if (const u64 motion = Core::Vkb::Aa::MotionImageHandle(); motion != 0) {
        for (const Use& u : attachments) {
            if (u.handle == motion) {
                Core::Vkb::Aa::NoteMotionWritten();
                break;
            }
        }
    }
    t_rec->pass_open = true;
    t_rec->open_pass = pass;
    t_rec->pass_images.clear();
    t_rec->capture_pass = ~0u;
    if (frame_capture.load(std::memory_order_relaxed) || capture_jobs_left.load(std::memory_order_relaxed) != 0) { // note 91
        for (const Use& u : attachments) {
            t_rec->pass_images.push_back(vk::Image{reinterpret_cast<VkImage>(u.handle)});
        }
    }
    c_passes.fetch_add(1, std::memory_order_relaxed);
    return true;
}

namespace {
u64 SubmitLocked();
u32 Recorders();
u64 CloseSubmission();
std::atomic<u64> c_splits{0};
/// V4g: TLG_VKB_SPLIT=N (0 off): the recording thread submits what it has recorded after N jobs, so the GPU starts on the frame while the game still makes it.
/// V4l: default 512 (was 128): about 5 submissions a frame instead of 16; each submission's staging costs GPU time of its own (note 26). 0 lost the device (note 25).
u32 SplitJobs() {
    static const u32 n = [] { const char* e = std::getenv("TLG_VKB_SPLIT"); return e != nullptr && e[0] != 0 ? static_cast<u32>(std::atoi(e)) : 512u; }();
    return RecorderOn() ? n : 0u;
}
} // namespace

namespace {
std::vector<std::unique_ptr<Job>> TakeReleased(u32 queue);
void AddToSubmission(std::unique_ptr<Job> job);
void RunJob(Job& job, bool lock_held = false);
void CoverParcels();
} // namespace

extern std::atomic<void (*)(u32)> g_before_enqueue; // R3b (defined at Enqueue)
namespace {
/// Issue 371: a frame stream mark for the timeline capture (stages 11-14 of native_timeline.h); nothing is recorded while no capture runs
void StreamMark(u32 stage, u64 value, u64 low = 0) {
    if (FrameTimeline::capture_active.load(std::memory_order_relaxed)) [[unlikely]] {
        FrameTimeline::Record(FrameTimeline::StageSpan, (static_cast<u64>(stage) << 56) | low, FrameTimeline::Now(), value);
    }
}
} // namespace
thread_local u32 t_submit_source = 0;
thread_local u32 t_mark_source = 0; ///< issue 371: the game submit (1 graphics, 2 async compute) whose CloseSubmission call runs now; 0: a split ///< D4-10 counts: who asked for the submit being closed (Submit's `source`)
namespace {
struct Snapshot;
void FillSnapshot(Snapshot* out);
u64 SubmitImpl(u32 queue, Snapshot* snap) {
    t_submit_source = queue == 0 ? 1u : (queue <= 64 ? 2u : 0u); // D4-10 counts: 1 graphics submit, 2 async compute submit, 0 other
    if (auto* hook = g_before_enqueue.load(std::memory_order_acquire)) {
        hook(~0u); // R3b: the open batch belongs to this submission
    }
    if (LateCheckOn()) [[unlikely]] {
        CompareLate(queue);
    }
    if (Recorders() > 1 && on_recorder && t_rec == &shared_rec) {
        for (std::unique_ptr<Job>& job : TakeReleased(queue)) { // issue 74: the queue's held jobs, in stream order (their Prepare ran in stream order)
            AddToSubmission(std::move(job));
        }
        if (snap != nullptr) {
            FillSnapshot(snap);
        }
        t_mark_source = t_submit_source; // marked by CloseSubmission when it closes a submission (a submit with nothing to close marks nothing)
        CoverParcels();
        const u64 value = CloseSubmission(); // R4a: on the resolver (the engine's submit job)
        t_mark_source = 0;
        return value;
    }
    std::scoped_lock lock{mutex};
    for (std::unique_ptr<Job>& job : TakeReleased(queue)) { // issue 74: the single recorder / the direct path: recorded now, in stream order
        RunJob(*job, true);
    }
    if (snap != nullptr) {
        FillSnapshot(snap);
    }
    const u32 source = t_submit_source;
    const u64 before = next_value.load(std::memory_order_relaxed);
    const u64 value = SubmitLocked();
    if (value > before) { // (an empty submit returns the last value, 0 without an instance: not marked)
        StreamMark(FrameTimeline::StageStreamClosedByGame, value, source);
    }
    return value;
}
} // namespace

u64 Submit(u32 queue) {
    return SubmitImpl(queue, nullptr);
}

namespace {
/// A submission of the stream that waits for a parcel goes to the queue behind it (no queue ever gets a wait for something that is not sent yet)
void AwaitSideSent(u32 lane, u64 parcel) {
    std::atomic<u64>& on_queue = sides[lane].sent;
    u64 sent = on_queue.load(std::memory_order_acquire);
    if (sent >= parcel) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (; sent < parcel; sent = on_queue.load(std::memory_order_acquire)) {
        on_queue.wait(sent, std::memory_order_acquire);
    }
    c_aside_cpu_wait_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
}
// The check (/test_delay?post_queue_check=1): what a parcel reads and writes against what the stream's submissions that ran beside it do: those behind its `need` and before the first that waits
// for it. Two that meet, one of them writing, are a missing wait.
struct AsideCheck {
    struct Unit {
        u64 value = 0, need = 0, other = 0; ///< of the stream: its value; a parcel: its number, the submission and the parcel of the other side lane it waits for
        std::vector<Use> uses;
        std::vector<std::pair<u64, u32>> who;
    };
    std::mutex m;
    std::deque<Unit> stream;
    std::array<std::deque<Unit>, SideLanes> parcels, past; ///< not yet waited for by the stream; the last ones (for the other side lane)
    u32 told = 0;
} aside_check;
void TakeCheckUses(AsideCheck::Unit& to) {
    to.uses.swap(t_rec->check_uses), to.who.swap(t_rec->check_who);
    t_rec->check_uses.clear(), t_rec->check_who.clear();
}
void CompareUnits(const char* what, const AsideCheck::Unit& p, const AsideCheck::Unit& s) {
    c_aside_checked.fetch_add(1, std::memory_order_relaxed);
    std::unordered_multimap<u64, size_t> by_handle;
    for (size_t i = 0; i < s.uses.size(); ++i) {
        by_handle.emplace(s.uses[i].handle, i);
    }
    for (size_t i = 0; i < p.uses.size(); ++i) {
        const Use& a = p.uses[i];
        for (auto [it, end] = by_handle.equal_range(a.handle); it != end; ++it) {
            const Use& b = s.uses[it->second];
            if ((!a.write && !b.write) || a.begin >= b.end || b.begin >= a.end || a.handle == reinterpret_cast<u64>(static_cast<VkBuffer>(null_buffer.buffer))) {
                continue;
            }
            c_aside_conflicts.fetch_add(1, std::memory_order_relaxed);
            if (aside_check.told < 60) {
                ++aside_check.told;
                LOG_ERROR(Render_Vulkan, "effects' queue: parcel {} (needs {}) shader {:#x} {} {:#x} [{:#x}, {:#x}); beside it {} {} shader {:#x} work {} {} [{:#x}, {:#x})", p.value, p.need, p.who[i].first,
                          a.write ? "writes" : "reads", a.handle, a.begin, a.end, what, s.value, s.who[it->second].first, s.who[it->second].second, b.write ? "writes" : "reads", b.begin, b.end);
            }
        }
    }
}
void AsideCheckParcel(u32 lane, u64 number, u64 need, u64 other) {
    if (!Core::TestDelay::PostQueueCheck()) {
        t_rec->check_uses.clear(), t_rec->check_who.clear();
        return;
    }
    AsideCheck::Unit unit{.value = number, .need = need, .other = other};
    TakeCheckUses(unit);
    std::scoped_lock lock{aside_check.m};
    for (const AsideCheck::Unit& s : aside_check.past[lane ^ 1]) { // the other side lane: neither of the two waits for the other
        if (s.value > other && number > s.other && s.need <= need + 12) {
            CompareUnits("parcel of the other side lane", unit, s);
        }
    }
    aside_check.past[lane].push_back(unit);
    while (aside_check.past[lane].size() > 6) {
        aside_check.past[lane].pop_front();
    }
    aside_check.parcels[lane].push_back(std::move(unit));
}
void AsideCheckStream(u64 value) {
    if (!Core::TestDelay::PostQueueCheck()) {
        if (!t_rec->check_uses.empty() || !aside_check.stream.empty()) {
            t_rec->check_uses.clear(), t_rec->check_who.clear();
            std::scoped_lock lock{aside_check.m};
            aside_check.stream.clear();
            for (u32 l = 0; l < SideLanes; ++l) {
                aside_check.parcels[l].clear(), aside_check.past[l].clear();
            }
        }
        return;
    }
    AsideCheck::Unit unit{.value = value};
    TakeCheckUses(unit);
    std::scoped_lock lock{aside_check.m};
    for (u32 l = 0; l < SideLanes; ++l) {
        const u64 waited = sides[l].waits[value % AsideRing].load(std::memory_order_acquire); // (what it waits for is on the queue: its parcel is in the list)
        while (waited != 0 && !aside_check.parcels[l].empty() && aside_check.parcels[l].front().value <= waited) {
            const AsideCheck::Unit& parcel = aside_check.parcels[l].front();
            for (const AsideCheck::Unit& s : aside_check.stream) {
                if (s.value > parcel.need) {
                    CompareUnits("submission", parcel, s);
                }
            }
            aside_check.parcels[l].pop_front();
        }
    }
    aside_check.stream.push_back(std::move(unit));
    while (aside_check.stream.size() > 48) {
        aside_check.stream.pop_front();
    }
}
/// The effects' thread: the parcel is recorded, to the card with it
void SubmitAside(u64 number, u64 need, u64 other) {
    SideQueue& q = sides[t_rec->side];
    SideQueue& beside = sides[t_rec->side ^ 1];
    const vk::QueryPool aside_stamps = q.stamps;
    Collect();
    std::array<vk::CommandBufferSubmitInfo, 2> cmd_infos{};
    u32 cmd_count = 0;
    if (t_rec->stage_cmd) {
        if (t_rec->stage_stamp_open != ~0u) {
            t_rec->stage_cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, stage_stamp_pool, t_rec->stage_stamp_open + 1);
            std::scoped_lock stage_lock{stage_mutex};
            stage_stamped.push_back({t_rec->value, t_rec->stage_stamp_open});
        }
        t_rec->stage_stamp_open = ~0u;
        (void)t_rec->stage_cmd.end();
        cmd_infos[cmd_count++] = vk::CommandBufferSubmitInfo{.commandBuffer = t_rec->stage_cmd};
        t_rec->in_flight.emplace_back(number, t_rec->stage_cmd);
        t_rec->stage_map.clear();
        t_rec->stage_regions.clear();
        t_rec->stage_cmd = vk::CommandBuffer{};
    }
    if (t_rec->current) {
        if (aside_stamps) {
            t_rec->current.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, aside_stamps, 2 * static_cast<u32>(number % AsideStampPairs) + 1);
        }
        if (t_rec->step_pool && !t_rec->steps.empty() && t_rec->steps.back().last == ~0u) [[unlikely]] {
            t_rec->steps.back().last = StepMark(t_rec->current, true);
        }
        (void)t_rec->current.end();
        cmd_infos[cmd_count++] = vk::CommandBufferSubmitInfo{.commandBuffer = t_rec->current};
        t_rec->in_flight.emplace_back(number, t_rec->current);
    }
    for (u64 last = last_value.load(std::memory_order_acquire); last < need; last = last_value.load(std::memory_order_acquire)) {
        last_value.wait(last, std::memory_order_acquire);
    }
    if (other != 0) {
        AwaitSideSent(t_rec->side ^ 1, other);
    }
    AsideCheckParcel(t_rec->side, number, need, other);
    std::array<vk::SemaphoreSubmitInfo, 2> wait_for{};
    u32 wait_count = 0;
    if (need != 0) {
        wait_for[wait_count++] = vk::SemaphoreSubmitInfo{.semaphore = timeline, .value = need, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    }
    if (other != 0) {
        wait_for[wait_count++] = vk::SemaphoreSubmitInfo{.semaphore = beside.timeline, .value = other, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    }
    const vk::SemaphoreSubmitInfo signal{.semaphore = q.timeline, .value = number, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    const vk::SubmitInfo2 submit{.waitSemaphoreInfoCount = wait_count, .pWaitSemaphoreInfos = wait_for.data(), .commandBufferInfoCount = cmd_count, .pCommandBufferInfos = cmd_infos.data(),
                                 .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal};
    if (const vk::Result result = instance->GetEffectsQueue(t_rec->side).submit2(submit); result != vk::Result::eSuccess) { // (only this thread uses the queue: no lock)
        LOG_ERROR(Render_Vulkan, "vkb: the picture effects' submit failed: {}", vk::to_string(result));
    }
    q.sent.store(number, std::memory_order_release);
    q.sent.notify_all();
    if (t_rec->step_pool) [[unlikely]] {
        const std::scoped_lock steps_lock{StepTrace::m};
        StepTrace::parts.push_back({t_rec->value, true, t_rec->step_pool, t_rec->step_marks, std::move(t_rec->steps), FrameTimeline::Now(), need, t_rec->side});
        t_rec->steps.clear(), t_rec->step_pool = vk::QueryPool{};
    }
    t_rec->current = vk::CommandBuffer{};
    t_rec->current_has_work = false;
    t_rec->segments.clear(), t_rec->pass_stamps.clear(), t_rec->draw_stamps.clear();
    t_rec->met.clear(), t_rec->trace_uses.clear();
    t_rec->uploads = 0;
    static thread_local u64 timed = 0; // (the newest parcel whose stamps were read)
    for (const u64 done = instance->GetDevice().getSemaphoreCounterValue(q.timeline).value; aside_stamps && timed < done;) {
        ++timed;
        std::array<u64, 2> t{};
        if (timed + AsideStampPairs > number && instance->GetDevice().getQueryPoolResults(aside_stamps, 2 * static_cast<u32>(timed % AsideStampPairs), 2, sizeof(t), t.data(), sizeof(u64),
                                                                                          vk::QueryResultFlagBits::e64) == vk::Result::eSuccess && t[1] >= t[0]) {
            q.gpu_ns.fetch_add(static_cast<u64>(static_cast<double>(t[1] - t[0]) * stamp_period_ns), std::memory_order_relaxed);
            q.gpu_timed.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
/// Submissions of the stream that go to the card as one (issue 91): each one more costs it about 25 us of standing still. Only when the next one is recorded and waits for its turn already,
/// so nothing is held up, and never one that somebody waits for by its number (a side lane, the game)
struct OneGo {
    std::array<vk::CommandBufferSubmitInfo, 16> cmds;
    std::array<vk::SemaphoreSubmitInfo, 1 + SideLanes> waits;
    u32 cmd_count = 0, wait_count = 0, pieces = 0;
    u64 value = 0; ///< the newest one's
};
OneGo one_go; ///< under Scheduler::submit_mutex
std::array<std::atomic<u64>, AsideRing> turn_ready{};  ///< [value] recorded, waits for its turn
std::array<std::atomic<u64>, AsideRing> value_wanted{}; ///< [value] a side lane's parcel or the game waits for exactly this one
std::atomic<u64> held_from{0}; ///< the oldest one kept back (0: none); written under Scheduler::submit_mutex
std::atomic<u64> c_one_go{0}, c_held_for_wait{0};
void WantValue(u64 value) {
    value_wanted[value % AsideRing].store(value, std::memory_order_release);
}
void SendHeldLocked() {
    if (one_go.pieces == 0) {
        return;
    }
    const vk::SemaphoreSubmitInfo signal{.semaphore = timeline, .value = one_go.value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    const vk::SubmitInfo2 submit{.waitSemaphoreInfoCount = one_go.wait_count, .pWaitSemaphoreInfos = one_go.waits.data(), .commandBufferInfoCount = one_go.cmd_count,
                                 .pCommandBufferInfos = one_go.cmds.data(), .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal};
    Core::Flight::Add(Core::Flight::Kind::QueueSubmit, 0, one_go.value, 0);
    if (const vk::Result result = instance->GetGraphicsQueue().submit2(submit); result != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "vkb: frame stream submit failed: {}", vk::to_string(result));
    }
    c_one_go.fetch_add(one_go.pieces - 1, std::memory_order_relaxed);
    one_go.cmd_count = one_go.wait_count = one_go.pieces = 0;
    held_from.store(0, std::memory_order_release);
}
/// Whoever waits for the card's end of `value` sends what is kept back up to there itself. last_value counts a submission that is kept back, and the one whose turn would send it may need
/// something the waiting thread has: HostRing's lock (the game stood still for good), or the physics question's parcel in front of it (express_cover)
void SendHeldFor(u64 value) {
    if (const u64 from = held_from.load(std::memory_order_acquire); from == 0 || from > value) {
        return;
    }
    std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
    if (one_go.pieces != 0) {
        SendHeldLocked();
        c_held_for_wait.fetch_add(1, std::memory_order_relaxed);
    }
}
u64 SubmitLocked() {
    t_rec->jobs_in_cmd = 0;
    if (instance == nullptr) {
        return 0;
    }
    Core::AnswerTrace::Asked* const traced = t_rec->express ? t_rec->asked : nullptr;
    const auto mark = [traced](std::atomic<u64> Core::AnswerTrace::Asked::*at) {
        if (traced != nullptr) [[unlikely]] {
            (traced->*at).store(Core::AnswerTrace::NowNs());
        }
    };
    mark(&Core::AnswerTrace::Asked::sub_in);
    const bool free_late = t_rec->express && (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionFreeLate) != 0;
    if (!free_late) {
        Collect();
    }
    mark(&Core::AnswerTrace::Asked::sub_freed);
    const bool worker = t_rec->value != 0; // R4a: a recording thread's submission (its value handed out when the resolver closed it)
    if (!worker && (!t_rec->current || !t_rec->current_has_work)) {
        c_empty_submits.fetch_add(1, std::memory_order_relaxed);
        return next_value.load(std::memory_order_relaxed);
    }
    const u64 value = worker ? t_rec->value : next_value.load(std::memory_order_relaxed) + 1;
    const bool express = t_rec->express;
    const u32 traced_unit = t_rec->trace_unit != ~0u ? t_rec->trace_before : ~0u;
    if (!worker) {
        StreamMark(FrameTimeline::StageStreamClosed, value); // (R4a: CloseSubmission marks it on the resolver)
    }
    if (t_rec->current) {
        EndPassLocked(EndWhy::Submit);
        if (t_rec->step_pool && !t_rec->steps.empty() && t_rec->steps.back().last == ~0u) [[unlikely]] {
            t_rec->steps.back().last = StepMark(t_rec->current, true);
        }
        if (t_rec->query_open) {
            t_rec->current.endQuery(occlusion_pool, t_rec->query_open_index); // the engine submitted inside the query: it counts what this command buffer drew
            {
                std::scoped_lock blocks_lock{blocks_mutex};
                query_slots[t_rec->query_open_index].pending = true;
                query_slots[t_rec->query_open_index].value = value;
            }
            t_rec->query_open = false;
            c_q_cut_by_submit.fetch_add(1, std::memory_order_relaxed);
            // open item D4-10: the engine's query interval goes on past this submit; our Vulkan query counts only what this command buffer drew
            Core::RareEvents::OpenItem("D4-10", fmt::format("an explicit submit inside an occlusion query (block {:#x}): the query ended at the submit",
                                                            t_rec->query_open_address));
        }
        if (t_rec->stamping && !t_rec->segments.empty()) {
            (void)StampLocked(t_rec->current); // closes the last segment
        }
        (void)t_rec->current.end();
    }
    if (t_rec->stage_cmd) {
        if (t_rec->quiet_front) { // (the command buffer behind it begins without a wait: the copies are over before anything reads them)
            const vk::MemoryBarrier2 copied{.srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                            .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
            t_rec->stage_cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &copied});
        }
        if (t_rec->stage_stamp_open != ~0u) {
            t_rec->stage_cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, stage_stamp_pool, t_rec->stage_stamp_open + 1);
        }
        (void)t_rec->stage_cmd.end();
    }
    mark(&Core::AnswerTrace::Asked::sub_ended);
    if (Core::TestDelay::QuestionFirst() && !express) {
        KeepMet(value);
    }
    if (express) {
        ++t_rec->express_value; // (at once: that is what it is for)
    } else if (worker) {
        // R4a: the submissions go to the queue in value order (each one's first barrier covers the ones before it)
        turn_ready[value % AsideRing].store(value, std::memory_order_release);
        for (u64 last = last_value.load(std::memory_order_acquire); last + 1 != value; last = last_value.load(std::memory_order_acquire)) {
            last_value.wait(last, std::memory_order_acquire);
        }
        for (u64 cover = express_cover.load(std::memory_order_acquire); cover != 0 && value >= cover; cover = express_cover.load(std::memory_order_acquire)) {
            express_cover.wait(cover, std::memory_order_acquire); // (the physics question in front of this one is not on the queue yet; ExpressSleep looks at the time)
        }
    } else {
        next_value.store(value, std::memory_order_relaxed);
    }
    std::array<vk::CommandBufferSubmitInfo, 2> cmd_infos{};
    u32 cmd_count = 0;
    if (t_rec->stage_cmd) {
        if (t_rec->stage_stamp_open != ~0u) {
            std::scoped_lock stage_lock{stage_mutex};
            stage_stamped.push_back({value, t_rec->stage_stamp_open});
        }
        t_rec->stage_stamp_open = ~0u;
#if defined(__clang__)
        cmd_infos[cmd_count++] = {.commandBuffer = t_rec->stage_cmd};
#else // GCC: {..} also matches operator=(VkCommandBufferSubmitInfo const&) and is ambiguous
        cmd_infos[cmd_count++] = vk::CommandBufferSubmitInfo{.commandBuffer = t_rec->stage_cmd};
#endif
        t_rec->in_flight.emplace_back(value, t_rec->stage_cmd);
        t_rec->stage_map.clear(); // a copy serves its submission only: the CPU may add to a bound range before a later draw of the same frame
        t_rec->stage_regions.clear();
        t_rec->stage_cmd = vk::CommandBuffer{};
    }
    if (t_rec->current) {
#if defined(__clang__)
        cmd_infos[cmd_count++] = {.commandBuffer = t_rec->current};
#else // GCC: {..} also matches operator=(VkCommandBufferSubmitInfo const&) and is ambiguous
        cmd_infos[cmd_count++] = vk::CommandBufferSubmitInfo{.commandBuffer = t_rec->current};
#endif
    }
    // The question's own queue: the parcel waits for the submissions it needs (Express::need), the next submission of the stream waits for the parcel (it may use what the parcel wrote,
    // and its end means that the parcel is over too)
    static u64 lane_waited = 0; // (the stream's submissions come one at a time here)
    std::array<vk::SemaphoreSubmitInfo, 1 + SideLanes> waits{};
    u32 wait_count = 0;
    vk::SemaphoreSubmitInfo wait_for{.stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    if (t_rec->lane) {
        if (t_rec->need != 0) {
            wait_for.semaphore = timeline, wait_for.value = std::exchange(t_rec->need, 0ull);
        }
    } else if (!express) {
        if (const u64 sent = lane_sent.load(std::memory_order_acquire); sent > lane_waited) {
            wait_for.semaphore = lane_timeline, wait_for.value = sent, lane_waited = sent;
        }
    }
    if (wait_for.semaphore) {
        waits[wait_count++] = wait_for;
    }
    if (worker && !express && (wait_count != 0 || std::ranges::any_of(sides, [value](const SideQueue& q) { return q.waits[value % AsideRing].load(std::memory_order_acquire) != 0; }))) {
        std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex}; // (what is held goes first: a parcel this one waits for may wait for it)
        SendHeldLocked();
    }
    if (worker && !express) { // the picture effects' queue: the game waits here for a label of that work
        for (u32 l = 0; l < SideLanes; ++l) {
            if (const u64 parcel = sides[l].waits[value % AsideRing].load(std::memory_order_acquire); parcel != 0) {
                AwaitSideSent(l, parcel);
                waits[wait_count++] = vk::SemaphoreSubmitInfo{.semaphore = sides[l].timeline, .value = parcel, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
            }
        }
        AsideCheckStream(value);
    }
    const vk::SemaphoreSubmitInfo signal{.semaphore = t_rec->lane ? lane_timeline : express ? express_timeline : timeline, .value = express ? t_rec->express_value : value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
    // F2b G4b: the work goes with the Reflex id of the frame the render thread is on (none unless Reflex runs)
    const VkLatencySubmissionPresentIdNV latency{.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV, .pNext = nullptr, .presentID = VkbVulkan::Reflex::SubmitId()};
    const vk::SubmitInfo2 submit{.pNext = latency.presentID != 0 ? &latency : nullptr, .waitSemaphoreInfoCount = wait_count, .pWaitSemaphoreInfos = waits.data(),
                                 .commandBufferInfoCount = cmd_count, .pCommandBufferInfos = cmd_infos.data(),
                                 .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal};
    if (traced != nullptr) [[unlikely]] {
        traced->sub_waits.store(wait_count);
    }
    mark(&Core::AnswerTrace::Asked::sub_call);
    if (t_rec->lane) { // (only the question's thread uses this queue: no lock)
        if (const vk::Result result = instance->GetQuestionQueue().submit2(submit); result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "vkb: the physics question's submit failed: {}", vk::to_string(result));
        }
        lane_sent.store(t_rec->express_value, std::memory_order_release);
    } else {
        const u64 lock_from = FrameTimeline::capture_active.load(std::memory_order_relaxed) ? FrameTimeline::Now() : 0;
        std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
        if (lock_from != 0) {
            StreamMark(FrameTimeline::StageStreamLockWait, value, FrameTimeline::Now() - lock_from);
        }
        const bool hold = worker && !express && (Core::TestDelay::CardParts() & 16) != 0 && Core::TestDelay::CardLanes() && instance->HasQuestionQueue() && latency.presentID == 0 &&
                          one_go.pieces < 6 && turn_ready[(value + 1) % AsideRing].load(std::memory_order_acquire) == value + 1 && value_wanted[value % AsideRing].load(std::memory_order_acquire) != value;
        const bool joins = worker && !express && latency.presentID == 0 && (hold || one_go.pieces != 0);
        if (joins) {
            for (u32 i = 0; i < cmd_count; ++i) {
                one_go.cmds[one_go.cmd_count++] = cmd_infos[i];
            }
            for (u32 i = 0; i < wait_count; ++i) { // (only the first of them has any)
                one_go.waits[one_go.wait_count++] = waits[i];
            }
            one_go.value = value;
            if (++one_go.pieces == 1) {
                held_from.store(value, std::memory_order_release); // (before last_value counts it)
            }
        }
        if (!hold) {
            SendHeldLocked();
        }
        Core::Flight::Add(Core::Flight::Kind::QueueSubmit, 0, value, 0); // flight recorder: the frame stream's submission (timeline value)
        if (joins) {
        } else if (const vk::Result result = instance->GetGraphicsQueue().submit2(submit); result != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "vkb: frame stream submit failed: {}", vk::to_string(result));
        }
    }
    mark(&Core::AnswerTrace::Asked::sub_called);
    StreamMark(FrameTimeline::StageStreamQueueSubmit, value);
    if (t_rec->current) {
        t_rec->in_flight.emplace_back(value, t_rec->current);
    }
    {
        std::scoped_lock ring_lock{ring_mutex};
        frame_ring_bytes = 0;
    }
    if (t_rec->stamping) {
        const u32 pool = static_cast<u32>(t_rec->generation % StampPools);
        std::scoped_lock stamp_lock{stamp_mutex};
        if (t_rec->stamp_count != 0) {
            stamped.push_back({value, t_rec->generation, pool, t_rec->stamp_count, std::move(t_rec->segments), std::move(t_rec->pass_stamps), t_rec->lean, std::move(t_rec->draw_stamps), t_rec->trace_unit, t_rec->trace_jobs, t_rec->trace_before, t_rec->asked, std::move(t_rec->job_notes)}); // its pool is freed once read
        } else {
            pool_busy[pool] = false;
        }
        t_rec->segments.clear();
        t_rec->pass_stamps.clear();
        t_rec->draw_stamps.clear();
        t_rec->last_stamp = ~0u;
    }
    t_rec->stamping = false;
    if (t_rec->step_pool) [[unlikely]] {
        const std::scoped_lock steps_lock{StepTrace::m};
        StepTrace::parts.push_back({value, express, t_rec->step_pool, t_rec->step_marks, std::move(t_rec->steps), FrameTimeline::Now(), express ? 0ull : sides[0].waits[value % AsideRing].load(std::memory_order_relaxed) * 100000 + sides[1].waits[value % AsideRing].load(std::memory_order_relaxed) % 100000});
        t_rec->steps.clear(), t_rec->step_pool = vk::QueryPool{};
    }
    t_rec->current = vk::CommandBuffer{};
    t_rec->current_has_work = false;
    if (t_rec->uploads != 0) {
        uploads_last.store(value, std::memory_order_release);
        uploads_sent.fetch_add(std::exchange(t_rec->uploads, 0u), std::memory_order_release);
    }
    if (express) {
        if (t_rec->asked != nullptr) {
            t_rec->asked->sent.store(Core::AnswerTrace::NowNs());
        }
        t_rec->trace_uses.clear();
        express_cover.store(0, std::memory_order_release);
        express_cover.notify_all();
        if (free_late) {
            Collect();
        }
        c_submits.fetch_add(1, std::memory_order_relaxed);
        return value;
    }
    if (Core::AnswerTrace::On()) [[unlikely]] {
        Core::AnswerTrace::NoteSent(value, cmd_count);
        if (Core::AnswerTrace::uses_on.load(std::memory_order_relaxed)) {
            Core::AnswerTrace::NoteUses(value, traced_unit, std::move(t_rec->trace_uses));
        }
        t_rec->trace_uses.clear();
    }
    last_value.store(value, std::memory_order_release);
    last_value.notify_all();
    c_submits.fetch_add(1, std::memory_order_relaxed);
    return value;
}
} // namespace

u64 LastValue() {
    return last_value.load(std::memory_order_relaxed);
}
u64 RecordingValue() {
    return RecValue();
}
bool WaitEarlierRecorded() {
    // safe: a worker holds no shared lock while it records, the submissions before this one are closed already, and each one's submit waits only for
    // the ones before it. Runners are left out (the resolver waits for their Prepare).
    const u64 value = t_rec->value;
    if (value == 0 || RunnerSeq() != 0) {
        return false;
    }
    bool waited = false;
    for (u64 last = last_value.load(std::memory_order_acquire); last + 1 < value; last = last_value.load(std::memory_order_acquire)) {
        waited = true;
        last_value.wait(last, std::memory_order_acquire);
    }
    return waited;
}

u64 CompletedValue() {
    if (instance == nullptr) {
        return 0;
    }
    u64 done = instance->GetDevice().getSemaphoreCounterValue(timeline).value;
    for (SideQueue& q : sides) { // (the side lanes' parcels count as part of the submissions)
        static std::array<std::atomic<u64>, SideLanes> parcels_done{};
        std::atomic<u64>& known = parcels_done[&q - sides.data()];
        if (const u64 closed = q.closed.load(std::memory_order_acquire); closed != 0 && known.load(std::memory_order_relaxed) < closed) {
            const u64 parcels = instance->GetDevice().getSemaphoreCounterValue(q.timeline).value;
            known.store(parcels, std::memory_order_relaxed);
            for (u32 i = 0; i < AsideRing && done != 0 && q.needs[done % AsideRing].load(std::memory_order_acquire) > parcels; ++i) {
                --done;
            }
        }
    }
    return done;
}

void PendTransition(vk::Image image, vk::ImageLayout old_layout, vk::ImageAspectFlags aspect) {
    pending_transitions.push_back({image, old_layout, aspect});
}

bool RecorderOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_RECORDER");
        const char* o = std::getenv("TLG_VKB_OVERLAP");
        return (e == nullptr || e[0] != '0') && (o == nullptr || o[0] != '0');
    }();
    return on;
}

bool OnRecorder() {
    return on_recorder || !RecorderOn();
}

namespace {
/// issue 111 (CopyInStream): lock held (the recording's), outside a pass, with the stream's hazard barriers as any copy job
void RecordCopiesLocked(vk::CommandBuffer cmd, std::span<const Job::Copy> copies) {
    EndPassLocked(EndWhy::Job + static_cast<u32>(Work::Upload));
    MarkWork(cmd, Work::Upload);
    t_rec->current_has_work = true;
    for (const Job::Copy& c : copies) {
        if (c.source) {
            (void)Hazard(cmd, {BufferUse(c.source, c.source_offset, c.bytes, false), BufferUse(c.destination, 0, c.bytes, true)});
            cmd.copyBuffer(c.source, c.destination, vk::BufferCopy{c.source_offset, 0, c.bytes});
        } else {
            (void)Hazard(cmd, {BufferUse(c.destination, 0, c.bytes, true)});
            cmd.fillBuffer(c.destination, 0, VK_WHOLE_SIZE, 0);
        }
        c_copies_first.fetch_add(1, std::memory_order_relaxed);
        c_copies_first_mb.fetch_add(c.bytes, std::memory_order_relaxed);
    }
}
} // namespace

void CopyInStream(vk::Buffer source, u64 source_offset, vk::Buffer destination, u64 bytes) {
    const Job::Copy c{source, source_offset, destination, bytes};
    if (t_preparing != nullptr) {
        t_preparing->copies_first.push_back(c);
        return;
    }
    if (on_recorder && RecorderOn() && t_in_locked_run && t_rec != nullptr && t_rec->current) {
        const Work was = t_rec->current_work; // a job's Run (the single recorder): its lock is held, its command buffer begun; its own kind is back after
        RecordCopiesLocked(t_rec->current, std::span<const Job::Copy>{&c, 1});
        MarkWork(t_rec->current, was);
        c_copies_first_in_run.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    c_copies_first_own_job.fetch_add(1, std::memory_order_relaxed); // (not from a job's Prepare or Run: a job of its own, behind what is queued)
    DeferSaid(Work::Upload, {BufferUse(c.source, c.source_offset, c.bytes, false), BufferUse(c.destination, 0, c.bytes, true)}, [c](vk::CommandBuffer cmd) { RecordCopiesLocked(cmd, std::span<const Job::Copy>{&c, 1}); });
}

namespace {
std::atomic<u64> c_held_at_split{0};
size_t HeldCount();
void RunJob(Job& job, bool lock_held) {
    t_job_census_tag = job.census_tag, t_job_census_program = job.census_program;
    t_job_queue = job.queue; // (late check)
    t_rec->job_uses.clear();
    if (job.locked || !job.transitions.empty()) {
        const bool shared = t_rec == &shared_rec; // R4a: a recording thread's state is its own (no lock; its submission is cut by the resolver)
        std::unique_lock lock{mutex, std::defer_lock};
        if (shared && !lock_held) {
            lock.lock();
        }
        const vk::CommandBuffer cmd = Begin();
        if (!job.transitions.empty()) {
            EndPassLocked(EndWhy::Transition); // a barrier: outside a render pass
            std::vector<vk::ImageMemoryBarrier2> barriers;
            barriers.reserve(job.transitions.size());
            for (const Transition& t : job.transitions) {
                barriers.push_back({.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                    .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                    .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                    .oldLayout = t.old_layout,
                                    .newLayout = vk::ImageLayout::eGeneral,
                                    .image = t.image,
                                    .subresourceRange = {t.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}});
            }
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(barriers.size()), .pImageMemoryBarriers = barriers.data()});
            t_rec->current_has_work = true;
        }
        if (job.locked) {
            if (!job.copies_first.empty()) {
                RecordCopiesLocked(cmd, job.copies_first); // issue 111: in front of the job that asked for them
            }
            if (job.work != Work::Draw) {
                EndPassLocked(EndWhy::Job + static_cast<u32>(job.work));
            }
            MarkWork(cmd, job.work);
            t_rec->current_has_work = true;
            t_rec->uploads += BringsFirstData(job.work) ? 1u : 0u;
            if (Core::AnswerTrace::On()) [[unlikely]] {
                if (job.queue == 1 && t_rec->trace_unit == ~0u) {
                    t_rec->trace_unit = StampLocked(cmd), t_rec->trace_before = t_rec->trace_jobs;
                }
                ++t_rec->trace_jobs;
            }
            const bool noted = t_rec->express && Core::AnswerTrace::jobs_on.load(std::memory_order_relaxed);
            const u64 waits = c_hazard_barriers.load(std::memory_order_relaxed);
            const u32 stamp = noted ? StampLocked(cmd) : ~0u;
            if (noted) {
                hazard_tag = 0;
            }
            const bool listed = t_rec->step_pool && t_rec->step_marks + 4 < StepTrace::Marks;
            if (listed) [[unlikely]] {
                StepTrace::Step& s = t_rec->steps.emplace_back();
                s.work = static_cast<u8>(job.work), s.queue = job.queue, s.weight = job.weight;
                if (StepTrace::every.load(std::memory_order_relaxed)) {
                    s.first = StepMark(cmd, false);
                }
                hazard_tag = 0;
            }
            t_in_locked_run = true;
            job.Run(cmd);
            t_in_locked_run = false;
            if (listed) [[unlikely]] {
                StepTrace::Step& s = t_rec->steps.back();
                s.tag = s.tag != 0 ? s.tag : hazard_tag, s.pass = t_rec->pass_open ? t_rec->step_pass : 0;
                if (StepTrace::every.load(std::memory_order_relaxed)) {
                    s.last = StepMark(cmd, true);
                }
                if (t_rec->pass_open) {
                    s.width = t_rec->open_pass.extent.width, s.height = t_rec->open_pass.extent.height, s.colors = t_rec->open_pass.color_count, s.depth = t_rec->open_pass.depth ? 1 : 0;
                }
            }
            if (stamp != ~0u) {
                t_rec->job_notes.push_back({hazard_tag, static_cast<u32>(job.work), c_hazard_barriers.load(std::memory_order_relaxed) != waits ? 1u : 0u, stamp});
            }
            if (const u32 split = SplitJobs(); shared && split != 0 && (t_rec->jobs_in_cmd += job.weight) >= split && !t_rec->query_open) {
                (void)SubmitLocked(); // its records (none: the engine's fences go with the engine's submits) need nothing
                c_splits.fetch_add(1, std::memory_order_relaxed);
                c_held_at_split.fetch_add(HeldCount(), std::memory_order_relaxed); // issue 74: held work stays out of a split (the mutex is held)
            }
            return;
        }
    }
    job.Run(vk::CommandBuffer{});
}

/// R4a (note 65): TLG_VKB_RECORDERS=N (default 2; N=1: the single recorder). The recorder thread becomes the resolver: it runs the
/// unlocked jobs (submits, deletions, the objects tick) and each job's Prepare (a draw's late buffers) in order, and cuts the stream into submissions (at the engine's
/// submits and every TLG_VKB_SPLIT jobs, never inside an occlusion query). Each submission is recorded whole by one of N recording threads, in turn, into its own
/// command buffer (each begins with a full barrier and ends its pass, as every submission did) and goes to the queue in value order.
u32 Recorders() {
    static const u32 n = [] {
        const char* e = std::getenv("TLG_VKB_RECORDERS");
        return e != nullptr && e[0] != 0 ? std::clamp(static_cast<u32>(std::atoi(e)), 1u, 4u) : 2u;
    }();
    return RecorderOn() ? n : 1u;
}
/// A submission is opened on a recording thread at its first job (its timeline value handed out then) and streamed to it in batches while the resolver
/// works on, so the recording runs beside the engine as it did on the single recorder; the close only marks its end.
struct Item {
    Job* job; ///< null: the end of the submission `value`
    u64 value;
    u64 parcel = 0, need = 0; ///< (a side lane's thread) the parcel, and the submission of the stream it waits for
    u64 other = 0;            ///< ... and the parcel of the other side lane
    u32 wave = 0;             ///< (Lanes) its wave in the parcel, from 1; 0: the thread finds the waits itself
};
struct Worker {
    std::mutex m;
    std::condition_variable cv;
    std::vector<Item> items;
    bool waiting = false;
    std::atomic<bool> has_items{false}; ///< (written under m) something is handed over and not yet taken: the resolver need not hand more over
    Rec rec;
};
std::array<Worker, 4> workers;
std::array<Worker, SideLanes> aside_workers; ///< the side lanes' (Aside)
std::atomic<u64> closed_value{0}; ///< the last submission the resolver closed (Drain waits until it is on the queue)
// run-ahead placeholders (2026-12-02, TLG_VKB_SPLICE_AHEAD): runners that prepare and record a worker pass's submission while the resolver goes on
std::atomic<u32> g_ahead_open{0};   ///< runners still preparing (the resolver's in-order jobs wait until 0)
std::atomic<u64> g_ahead_seq{0};    ///< the newest runner's number
thread_local u64 t_ahead_seq = 0;   ///< a runner: its number
std::atomic<u64> c_ahead_splices{0}, c_ahead_no_runner{0}, c_ahead_query_open{0}, c_ahead_held_jobs{0}, c_ahead_held_us{0}, c_ahead_runner_wait_us{0},
    c_ahead_jobs{0}, c_ahead_unlocked{0}, c_ahead_held_work{0};
Worker* open_worker = nullptr;    ///< the resolver's open submission (none: null)
u64 open_value = 0;
u32 open_items = 0; ///< everything put into it so far
u32 open_jobs = 0;
bool open_query = false;
u64 open_query_address = 0; ///< D4-10: the block of the open query
bool resume_query = false;  ///< D4-10: a submission closed inside a query: the next one begins with its continuation
std::vector<Item> batch; ///< items for open_worker not handed over yet
std::atomic<u64> c_r4a_submissions{0}, c_r4a_jobs{0}, c_r4a_transition_jobs{0}, c_r4a_worker_waits{0}, c_r4a_batches{0};
struct TransitionJob final : Job {
    void Run(vk::CommandBuffer) override {}
};

/// Issue 74 (TLG_VKB_RELEASE_AT_SUBMIT, default on; =0: every cut sends all work made so far, as before). The stream is one list of jobs in call order, cut into GPU
/// submissions at the game's submits of its queues and every TLG_VKB_SPLIT jobs. Before, every cut sent all of it: an async compute submit (or a split) also sent
/// device context work the game had not submitted yet, and the GPU read data the game still writes between its call and its graphics submit (the still walls' light
/// list, issue 74). Now a job of a game queue (Job::queue) is held until the game's submit of that queue, then goes in stream order; work of no queue goes at the
/// next cut. The game's GPU waits between its queues are kept: a queue's held work behind a wait for a label (NoteWait) whose signal (NoteSignal, earlier in the
/// stream) is still held stays held until that signal has gone, as the console's queue stops at the wait. A split cuts only released work. Each held job's Prepare
/// (its late buffer lookups) still runs in stream order, where it is made: our tables follow the engine's deletions in that order (R2a). Its layout changes go into
/// the stream at once (images keep one layout: later work of another queue may use the image). Nothing of ours waits on held work: a held job has no timeline value
/// until it is in a submission. The R4a path: the resolver's (no lock). The single recorder and the direct path: under `mutex`.
///
/// Issue 85 (mode 2, call order): holding everything leaves the GPU without work until the frame's end. The late check (above) says what the hold is needed for: of
/// the frame's reads of game memory only two kinds change after their call. The copy inside the engine's Map (0247f990), recorded before the caller fills its block:
/// it is made once the block is full (NativeDraw::TakeMapCopies), a copy from another thread than the engine's render thread keeps the hold (Job::late_data). And the
/// physics' own compute queue, whose rays and boxes are filled up to its submit. So in mode 2 the stream goes in call order, as in mode 0, up to the first job that
/// must wait for its submit; nothing passes it. The physics jobs of a frame are made and submitted within about 0.1 ms.
bool ReleaseAtSubmitOn() {
    return Core::TestDelay::ReleaseMode() != 0;
}
bool CallOrder() {
    return Core::TestDelay::ReleaseMode() == 2;
}
bool WaitsForSubmit(const Job& job) {
    return job.late_data || QueueWaits(job.queue);
}
constexpr u8 MarkSignal = 1, MarkWait = 2;
constexpr u8 MarkAsideBegin = 3, MarkAsideEnd = 4, MarkAsideWait = 5; ///< the picture effects' stage begins, ends; the graphics queue waits for a label
struct MarkJob final : Job {
    void Run(vk::CommandBuffer) override {}
    u64 label{};
};
u64 LabelOf(const Job& job) {
    return static_cast<const MarkJob&>(job).label;
}
struct Held {
    std::unique_ptr<Job> job;
    u64 graphics_cut; ///< the graphics submits that released before it was held
    u64 seq;          ///< the game's submit of its queue that released it (its number, per queue); 0: not yet
};
std::deque<Held> held;
std::array<u32, 65> held_count{};          ///< held entries per queue
std::unordered_map<u64, u32> held_signals; ///< held signal marks per label
u32 held_question = 0;                     ///< (while the question's parcel is open) jobs of it that go the usual way
/// question_ways 16384: a go that went past an open run has the run's work (and what stood behind the run) still to resolve. For the overtaken check the resolver
/// says where that ends, once it is there: (submission value << 24) | jobs in it, 0 not yet
std::array<std::atomic<u64>, 8> pass_end{};
u32 passes = 0, passes_ended = 0;          ///< (resolver)
bool going_past = false, went_past = false; ///< (resolver) PassRun is at the go; Go sent the parcel from there
std::array<u64, 65> submit_seq{};          ///< the game's submits per queue
/// After a cut: per queue, the oldest submit whose work is still held (behind a wait; ~0: none), and the number of the submit just made
struct Snapshot {
    std::array<u64, 65> oldest_waiting;
    u64 seq;
};
Snapshot snapshot{};
u64 graphics_cuts = 0;
/// A compute queue's job still held at the second graphics submit after it was held goes then (our objects are destroyed three graphics submits after their delete);
/// more than MaxHeld held jobs: all go at once. Both are counted (released_early) and should never happen.
constexpr size_t MaxHeld = 1u << 17;
std::atomic<u64> c_held{0}, c_held_most{0}, c_released{0}, c_held_at_compute_cut{0}, c_held_at_graphics_cut{0}, c_released_early{0}, c_submit_no_queue{0};
std::atomic<u64> c_signals_held{0}, c_waits_held{0}, c_wait_blocks{0}, c_done_later{0}, c_done_later_most_jobs{0}, c_wait_before_signal{0}, c_flip_graphics_waiting{0};
std::atomic<bool> graphics_waiting{false}; ///< after the last cut: submitted device context work is still held behind a wait
std::array<std::atomic<u64>, 65> c_held_by_queue{};
size_t HeldCount() {
    return held.size();
}
std::atomic<u64> c_in_call_order{0}; ///< mode 2: jobs that did not wait
bool Holds(const Job& job) {
    return ReleaseAtSubmitOn() && (job.locked || job.mark != 0) && job.queue <= 64;
}
void WarnEarly(const char* why) {
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        LOG_WARNING(Render_Vulkan, "vkb: held work of a game queue went to the GPU before that queue's submit ({}; counted: stream.release_at_submit.released_early)", why);
    }
}
void Forget(const Job& job) {
    --held_count[job.queue];
    if (job.mark == MarkSignal) {
        if (const auto it = held_signals.find(LabelOf(job)); it != held_signals.end() && --it->second == 0) {
            held_signals.erase(it);
        }
    }
}
/// The jobs to send now, in stream order: every submitted job whose queue is not stopped at a wait for a label with a held signal before it
std::vector<std::unique_ptr<Job>> Pump() {
    std::vector<std::unique_ptr<Job>> out;
    for (;;) {
        std::array<bool, 65> stopped{};
        std::unordered_map<u64, u32> signals_before; ///< held signals passed so far in this walk
        bool signal_went = false, wait_stopped = false;
        std::deque<Held> keep;
        for (Held& h : held) {
            const Job& j = *h.job;
            const u8 q = j.queue;
            if (!stopped[q] && h.seq != 0) {
                if (j.mark == MarkWait) {
                    if (!signals_before.contains(LabelOf(j))) {
                        if (held_signals.contains(LabelOf(j))) {
                            c_wait_before_signal.fetch_add(1, std::memory_order_relaxed); // the label's held signal was made after the wait (not modelled: counted)
                        }
                        Forget(j); // its signal has gone: the wait is met
                        continue;
                    }
                    stopped[q] = true;
                    wait_stopped = true;
                    c_wait_blocks.fetch_add(1, std::memory_order_relaxed);
                } else {
                    Forget(j);
                    if (j.mark == MarkSignal) {
                        signal_went = true;
                    } else {
                        out.push_back(std::move(h.job));
                        c_released.fetch_add(1, std::memory_order_relaxed);
                    }
                    continue;
                }
            }
            stopped[q] = true; // the queue's later work keeps its place behind this
            if (h.job->mark == MarkSignal) {
                ++signals_before[LabelOf(*h.job)];
            }
            keep.push_back(std::move(h));
        }
        held.swap(keep);
        if (!signal_went || !wait_stopped) {
            return out;
        }
    }
}
/// At the game's submit of `queue`: its held work (and a compute queue's work held over a graphics submit, at the next one) is submitted; what can go, in order
/// Mode 2: the held jobs that go now, in call order, up to the first whose submit has not come. A mark is met: everything before it is in the stream.
void PumpInOrder(std::vector<std::unique_ptr<Job>>& out) {
    while (!held.empty()) {
        Held& h = held.front();
        if (h.job->mark == 0 && h.seq == 0 && WaitsForSubmit(*h.job)) {
            return;
        }
        Forget(*h.job);
        if (h.job->mark == 0) {
            out.push_back(std::move(h.job));
            c_released.fetch_add(1, std::memory_order_relaxed);
        }
        held.pop_front();
    }
}
std::vector<std::unique_ptr<Job>> TakeReleased(u32 queue) {
    if (queue > 64) {
        c_submit_no_queue.fetch_add(1, std::memory_order_relaxed); // a cut that is no game submit releases nothing
        return {};
    }
    const bool graphics = queue == Core::Vkb::GraphicsQueue;
    if (graphics) {
        ++graphics_cuts;
    }
    snapshot.seq = ++submit_seq[queue];
    snapshot.oldest_waiting.fill(~0ull);
    if (held.empty()) {
        graphics_waiting.store(false, std::memory_order_release);
        return {};
    }
    u64 left = 0;
    for (Held& h : held) {
        if (h.seq != 0) {
            continue;
        }
        if (h.job->queue == queue) {
            h.seq = snapshot.seq;
        } else if (graphics && graphics_cuts - h.graphics_cut >= 2) {
            h.seq = ++submit_seq[h.job->queue]; // as if its queue had submitted
            c_released_early.fetch_add(1, std::memory_order_relaxed);
            WarnEarly("a compute queue's work held over a graphics submit");
        } else {
            ++left;
        }
    }
    (graphics ? c_held_at_graphics_cut : c_held_at_compute_cut).fetch_add(left, std::memory_order_relaxed);
    std::vector<std::unique_ptr<Job>> out;
    if (CallOrder()) {
        PumpInOrder(out);
    }
    if (!held.empty()) { // (mode 2: a submit made while work before it still waits for its own: this submit's work goes as in mode 1)
        std::vector<std::unique_ptr<Job>> more = Pump();
        std::move(more.begin(), more.end(), std::back_inserter(out));
    }
    for (const Held& h : held) {
        if (h.seq != 0) {
            snapshot.oldest_waiting[h.job->queue] = std::min(snapshot.oldest_waiting[h.job->queue], h.seq);
        }
    }
    graphics_waiting.store(snapshot.oldest_waiting[Core::Vkb::GraphicsQueue] != ~0ull, std::memory_order_release);
    return out;
}
bool ExpressOpen();
/// Holds `job` (work or a mark); true: taken. `emit` sends a job now (the layout changes of a held job, and everything when too much is held).
template <class Emit>
bool Hold(std::unique_ptr<Job>& job, Emit&& emit) {
    if (!Holds(*job)) {
        return false;
    }
    const bool of_the_parcel = job->mark == MarkSignal && job->queue == QuestionQueue && ExpressOpen(); // (what it tells of is not on the card yet)
    if (CallOrder() && held.empty() && !of_the_parcel && (job->mark != 0 || !WaitsForSubmit(*job))) {
        if (job->mark != 0) {
            job.reset(); // everything before it is in the stream
            return true;
        }
        c_in_call_order.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!job->transitions.empty()) {
        auto t = std::make_unique<TransitionJob>();
        t->locked = false;
        t->transitions.swap(job->transitions);
        emit(std::move(t));
    }
    const u8 q = job->queue;
    if (job->mark == MarkSignal) {
        if (held_count[q] == 0 && !of_the_parcel) {
            job.reset(); // the queue's work before it has gone: the signal has too
            return true;
        }
        ++held_signals[LabelOf(*job)];
        c_signals_held.fetch_add(1, std::memory_order_relaxed);
    } else if (job->mark == MarkWait) {
        if (!held_signals.contains(LabelOf(*job))) {
            job.reset(); // no signal of the label is held: met at once
            return true;
        }
        c_waits_held.fetch_add(1, std::memory_order_relaxed);
    } else {
        c_held_by_queue[q].fetch_add(1, std::memory_order_relaxed);
        c_held.fetch_add(1, std::memory_order_relaxed);
    }
    ++held_count[q];
    held.push_back({std::move(job), graphics_cuts, 0});
    if (held.size() > c_held_most.load(std::memory_order_relaxed)) {
        c_held_most.store(held.size(), std::memory_order_relaxed);
    }
    if (held.size() >= MaxHeld) {
        WarnEarly("too much held work");
        std::deque<Held> all;
        all.swap(held);
        held_count.fill(0);
        held_signals.clear();
        for (Held& h : all) {
            c_released_early.fetch_add(1, std::memory_order_relaxed); // a job sent, or a signal / wait mark given up
            if (h.job->mark == 0) {
                emit(std::move(h.job));
            }
        }
    }
    return true;
}
void FillSnapshot(Snapshot* out) {
    *out = snapshot;
}
/// The single recorder and the direct path
bool HoldDirect(std::unique_ptr<Job>& job) {
    if (!Holds(*job)) {
        if (job->mark != 0) {
            job.reset(); // a mark with the switch off: nothing (its layout changes: none, marks are made outside the engine's calls that set them)
            return true;
        }
        return false;
    }
    std::scoped_lock lock{mutex};
    return Hold(job, [](std::unique_ptr<Job> j) { RunJob(*j, true); });
}
void FlushBatch() {
    if (batch.empty() || open_worker == nullptr) {
        return;
    }
    Worker& w = *open_worker;
    bool wake = false;
    {
        std::scoped_lock lock{w.m};
        w.items.insert(w.items.end(), batch.begin(), batch.end());
        w.has_items.store(true, std::memory_order_relaxed);
        wake = w.waiting;
    }
    batch.clear();
    if (wake) {
        w.cv.notify_one();
    }
    c_r4a_batches.fetch_add(1, std::memory_order_relaxed);
}
void RaiseClosed(u64 value) {
    for (u64 c = closed_value.load(std::memory_order_acquire); c < value && !closed_value.compare_exchange_weak(c, value, std::memory_order_acq_rel);) {
    }
}
/// The resolver, before a job that must stay in stream order with every Prepare (unlocked jobs: deletes, the objects tick, the engine's submits; layout changes):
/// what runners still prepare goes first
void HoldForRunners() {
    if (g_ahead_open.load(std::memory_order_acquire) == 0) {
        return;
    }
    FlushBatch();
    const u64 t0 = RecNs();
    Core::AnswerTrace::resolver_in.store(3, std::memory_order_relaxed);
    for (u32 n = g_ahead_open.load(std::memory_order_acquire); n != 0; n = g_ahead_open.load(std::memory_order_acquire)) {
        g_ahead_open.wait(n, std::memory_order_acquire);
    }
    Core::AnswerTrace::resolver_in.store(0, std::memory_order_relaxed);
    c_ahead_held_jobs.fetch_add(1, std::memory_order_relaxed);
    c_ahead_held_us.fetch_add((RecNs() - t0) / 1000, std::memory_order_relaxed);
}
void WorkerThread(u32 index);
namespace Lanes {
bool On();
}
// ---- (the resolver) the picture effects' stage ----
/// What the jobs of a side lane's parcel use
struct Said {
    u64 number = 0;
    std::vector<Use> uses;
};
struct AsideStage {
    bool open = false;                 ///< between the stage's marks: its jobs go aside
    bool parcel = false;               ///< a parcel is open on the effects' thread
    bool behind = false;               ///< something went into the stream since the last parcel that the next one has to wait for
    u32 jobs = 0;                      ///< of this stage so far
    u64 number = 0;                    ///< the newest parcel
    u64 value = 0;                     ///< the submission it counts as part of
    u64 need = 0;                      ///< what the stage's parcels wait for
    u64 other = 0;                     ///< the parcel of the other side lane they wait for
    u64 counted = 0;                   ///< the newest parcel that counts as part of a submission already closed
    u64 waited = 0;                    ///< the newest parcel a submission of the stream waits for
    u64 pending = 0;                   ///< the next submission waits for this one (0: none)
    std::unordered_map<u64, u64> ends; ///< the parcel each label ended
    struct Kept {
        u32 wave, kind;
        u64 program;
        Item item;
    };
    std::shared_ptr<Said> saying;      ///< (Lanes) what the open parcel's jobs use
    std::deque<std::shared_ptr<const Said>> said; ///< (Lanes) ... and the closed ones', as long as the drawing lane has not waited for them
    bool waves = false;                ///< (Lanes) the open parcel's jobs go in waves
    std::vector<Kept> kept;            ///< (Lanes) the open parcel's jobs: they go to the lane's thread in waves when it is closed
};
std::array<AsideStage, SideLanes> asides;
AsideStage& aside = asides[0]; ///< the picture effects' stage uses the first
/// The side lanes' queues, threads and timelines, once
void StartSides() {
    static std::once_flag started;
    std::call_once(started, [] {
        for (u32 l = 0; l < SideLanes; ++l) {
            const vk::SemaphoreTypeCreateInfo type{.semaphoreType = vk::SemaphoreType::eTimeline, .initialValue = 0};
            sides[l].timeline = instance->GetDevice().createSemaphore({.pNext = &type}).value;
            sides[l].stamps = instance->GetDevice().createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = 2 * AsideStampPairs}).value;
            std::thread{WorkerThread, AsideThread + l}.detach();
        }
    });
}
/// A submission of the stream has its value: what it waits for
void AsideOpened(u64 value) {
    for (u32 l = 0; l < SideLanes; ++l) {
        sides[l].waits[value % AsideRing].store(std::exchange(asides[l].pending, 0ull), std::memory_order_release);
    }
}
void GiveAside(Item item, u32 lane = 0) {
    Worker& aside_worker = aside_workers[lane];
    bool wake = false;
    {
        std::scoped_lock lock{aside_worker.m};
        aside_worker.items.push_back(item);
        wake = aside_worker.waiting;
    }
    if (wake) {
        aside_worker.cv.notify_one();
    }
}
std::atomic<u64> c_waves{0};
/// The kept jobs of a side lane go to its thread, all at once: one lock and at most one wake-up
void HandOver(u32 lane) {
    AsideStage& a = asides[lane];
    Worker& w = aside_workers[lane];
    bool wake = false;
    {
        std::scoped_lock lock{w.m};
        for (const AsideStage::Kept& k : a.kept) {
            w.items.push_back(k.item);
        }
        wake = w.waiting;
    }
    a.kept.clear();
    if (wake) {
        w.cv.notify_one();
    }
}
void CloseParcel(u32 lane = 0) {
    AsideStage& a = asides[lane];
    if (!a.parcel) {
        return;
    }
    a.parcel = false;
    if (a.saying) {
        a.said.push_back(std::move(a.saying));
        a.saying.reset();
        if (a.said.size() > 128) { // (nobody looks back)
            a.said.pop_front();
        }
    }
    if (a.waves && !a.kept.empty()) { // what does not need each other stands together: a wave of jobs, one wait, the next wave
        std::stable_sort(a.kept.begin(), a.kept.end(), [](const AsideStage::Kept& x, const AsideStage::Kept& y) { return std::tie(x.wave, x.kind, x.program) < std::tie(y.wave, y.kind, y.program); });
        c_waves.fetch_add(a.kept.back().wave + 1, std::memory_order_relaxed);
        for (AsideStage::Kept& k : a.kept) {
            k.item.wave = k.wave + 1;
        }
    }
    a.kept.push_back({0, 0, 0, {nullptr, a.value, a.number, a.need, a.other}});
    HandOver(lane);
    sides[lane].closed.store(a.number, std::memory_order_release);
    sides[lane].parcels.fetch_add(1, std::memory_order_relaxed);
    c_aside_parcels.fetch_add(1, std::memory_order_relaxed);
}
/// ... and is closed: every parcel begun before now counts as part of it
void AsideClosed(u64 value) {
    for (u32 l = 0; l < SideLanes; ++l) {
        CloseParcel(l);
        asides[l].counted = asides[l].number;
        sides[l].needs[value % AsideRing].store(asides[l].number, std::memory_order_release);
    }
}
void AddToSubmission(std::unique_ptr<Job> job);
void WorkerThread(u32 index);
/// At a submit of the game: parcels made since the last submission of the stream count as part of one that is not there yet. It is made, empty: whoever waits for this submit waits for them too
void CoverParcels() {
    if (open_worker != nullptr || (asides[0].number <= asides[0].counted && asides[1].number <= asides[1].counted)) {
        return;
    }
    auto nothing = std::make_unique<TransitionJob>();
    nothing->locked = false;
    const bool open = std::exchange(aside.open, false);
    AddToSubmission(std::move(nothing));
    aside.open = open;
}
u64 CloseSubmission();
void AsideWaitFor(u64 parcel, u32 lane = 0) {
    if (parcel <= asides[lane].waited) {
        return;
    }
    (void)CloseSubmission(); // (what is drawn so far goes, beside the effects)
    asides[lane].pending = asides[lane].waited = parcel;
    c_aside_waits.fetch_add(1, std::memory_order_relaxed);
}
void AsideAdd(std::unique_ptr<Job> job) {
    if (!job->transitions.empty()) { // (a new image's one layout: any queue may use it next)
        auto t = std::make_unique<TransitionJob>();
        t->locked = false;
        t->transitions.swap(job->transitions);
        AddToSubmission(std::move(t));
    }
    if (aside.behind) {
        aside.behind = false;
        aside.need = CloseSubmission();
    }
    if (!aside.parcel) {
        aside.parcel = true;
        ++aside.number;
        aside.value = open_worker != nullptr ? open_value : next_value.load(std::memory_order_relaxed) + 1;
    }
    GiveAside({job.release(), aside.value, aside.number, aside.need});
    ++aside.jobs;
    c_aside_jobs.fetch_add(1, std::memory_order_relaxed);
}
/// Does the job go aside? Work of the stream in the middle of the stage is put between the parcels: behind those before it, in front of those after it
bool GoesAside(const Job& job) {
    const Work w = job.work;
    if (job.locked && job.queue > QuestionQueue && job.queue <= 64 && (w == Work::Dispatch || w == Work::CopyBuffer || w == Work::CopyGds || w == Work::Fill)) {
        return true;
    }
    if (job.queue != QuestionQueue && !aside.behind) {
        aside.behind = true;
        CloseParcel();
        AsideWaitFor(aside.number);
        c_aside_breaks.fetch_add(1, std::memory_order_relaxed);
        c_aside_break_kinds[std::min<u32>(static_cast<u32>(w), static_cast<u32>(Work::Count) - 1)].fetch_add(1, std::memory_order_relaxed);
        aside_last_break.store(u64{aside.jobs} << 32 | u64{job.queue} << 16 | u64{job.transitions.size()} << 8 | (job.locked ? 1u : 0u), std::memory_order_relaxed);
        aside_last_break_writes.store(job.writes, std::memory_order_relaxed);
    }
    return false;
}
void AsideMark(u8 mark, u64 label) {
    if (mark == MarkAsideWait) {
        if (Core::TestDelay::PostQueueNoLabels()) { // (a bound, the picture may be wrong: nobody waits before the next stage)
            return;
        }
        if (const auto it = aside.ends.find(label); it != aside.ends.end()) {
            CloseParcel();
            AsideWaitFor(it->second);
        }
        return;
    }
    if (mark == MarkAsideEnd) {
        CloseParcel();
        aside.open = false;
        return;
    }
    if (Lanes::On()) {
        return; // (the planner decides)
    }
    if (aside.number > aside.waited) { // (nobody waited for the last stage's end: the next submission does)
        c_aside_late_waits.fetch_add(1, std::memory_order_relaxed);
        AsideWaitFor(aside.number);
    }
    if (!Upload::Done()) { // (first contents of a picture still on their way in the upload batch: that one has no number of the stream, the graphics queue's order is needed)
        c_aside_refused_upload.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!held.empty()) { // (work that waits for the game's submit stands in front: nothing passes it)
        c_aside_refused_held.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    static std::once_flag started;
    std::call_once(started, [] {
        StartSides();
        LOG_INFO(Render_Vulkan, "vkb: the picture effects run on a compute queue of their own, beside the drawing");
    });
    aside.need = CloseSubmission();
    aside.open = true, aside.behind = false, aside.jobs = 0;
    aside.ends.clear();
    c_aside_stages.fetch_add(1, std::memory_order_relaxed);
}
// ---- two lanes on the card (issue 91, 30 December 2026, TLG_CARD_LANES=1, off by default) ----
// One picture is 58 tasks in one row on the card. 24 of them need each other; the other 34 stand in that row for no reason, and the light ones (skinning, normals, water, leaves, plants,
// particles, fog, wetness: 15 to 50 % of the card's units) leave the card half empty while the next one waits. So the card gets two lanes: the main lane (the graphics queue) with the needed
// row, and the side lane (a compute queue) with the light tasks beside it. The planner is here, on the resolver, which sees every job in the order of the calls: it picks the lane by the
// program, looks up what the job reads and writes against what the other lane did with the same memory, and lets a lane wait only then. Inside a lane the barriers are what they were (Hazard).
//   side after main   the parcel waits on the card for the submission that used the memory; the side lane is free to work on the next picture while the main lane still ends the last one
//   main after side   the submission of the main lane is cut, the next one waits for the parcel
//   passes recorded by a runner are not known when they are placed: they wait for all parcels in front of them, and a side job behind one waits for it when the main lane used the memory at all
//   in the last pictures
// The parcels are those of the picture effects' queue above (one thread records them, one timeline).
namespace Lanes {
constexpr std::pair<u64, u32> LightPrograms[] = {
#include "native/native_card_lane_shaders.inc"
};
struct Touch {
    u64 begin, end, at; ///< `at`: the submission's value (main), the parcel's number (a side lane)
    bool write;
    u32 wave = 0;       ///< (a side lane) which wave of that parcel
};
struct Memory {
    std::array<u64, 1 + SideLanes> last{}, wrote{}; ///< the newest use and the newest write of each lane (0 main, 1 and 2 the side lanes): most questions end here
    u64 kinds_used = 0, kinds_wrote = 0;            ///< the kinds of pass (a bit each) that have ever used it, written it
    u64 born = 0;                                   ///< the newest submission when it was first met
    u64 handle = 0, seen = 0;                       ///< `seen`: the newest submission when it was used at all (0: never before)
    boost::container::small_vector<Touch, 2> lane[1 + SideLanes];
};
/// Handle -> Memory: open addressing, the records stay where they are
struct MemoryTable {
    struct Slot {
        u64 key;
        Memory* memory;
    };
    std::vector<Slot> slots = std::vector<Slot>(1 << 14);
    std::deque<Memory> store;
    std::vector<Memory*> free;
    size_t used = 0;
    static size_t Hash(u64 key) {
        return static_cast<size_t>((key >> 4 ^ key >> 36) * 0x9e3779b97f4a7c15ull >> 32);
    }
    Memory& operator[](u64 key) {
        const size_t mask = slots.size() - 1;
        size_t i = Hash(key) & mask;
        for (; slots[i].key != 0; i = (i + 1) & mask) {
            if (slots[i].key == key) {
                return *slots[i].memory;
            }
        }
        if (2 * (used + 1) > slots.size()) {
            Rebuild(slots.size() * 2);
            return (*this)[key];
        }
        Memory* m = nullptr;
        if (!free.empty()) {
            m = free.back(), free.pop_back();
            *m = Memory{};
        } else {
            m = &store.emplace_back();
        }
        m->handle = key, m->born = next_value.load(std::memory_order_relaxed);
        slots[i] = {key, m};
        ++used;
        return *m;
    }
    void Rebuild(size_t size) {
        std::vector<Slot> old(size);
        old.swap(slots);
        const size_t mask = slots.size() - 1;
        for (const Slot& s : old) {
            if (s.key != 0) {
                size_t i = Hash(s.key) & mask;
                while (slots[i].key != 0) {
                    i = (i + 1) & mask;
                }
                slots[i] = s;
            }
        }
    }
    template <class F>
    void EraseIf(F&& gone) {
        for (Slot& s : slots) {
            if (s.key != 0 && gone(*s.memory)) {
                free.push_back(s.memory);
                s = {};
                --used;
            }
        }
        Rebuild(slots.size()); // (the rows of slots behind the erased ones close up)
    }
    void clear() {
        EraseIf([](const Memory&) { return true; });
    }
};
struct Placed { ///< a pass a runner records, whose memory is not known yet
    u64 value;
    u32 label;
};
struct Finished {
    u64 value;
    u32 label;
    std::vector<Use> uses;
    std::array<u64, SideLanes> sides{}; ///< the newest parcel in front of it
};
constexpr u64 Young = 60; ///< submissions (some four pictures): as long, a new memory counts for every pass that is still being recorded
std::atomic<u64> c_new_kind{0};
MemoryTable memory;
constexpr u64 Remembered = 800; ///< submissions (some hundred pictures) the main lane's uses count for a pass that is still being recorded
std::vector<Placed> placed;
std::mutex finished_mutex;
std::vector<Finished> finished;
std::atomic<bool> any_finished{false};
std::vector<Use> uses;         ///< of the job being placed
std::vector<Memory*> where;    ///< with each: what is known of that memory (null: Ignored)
bool note = false;             ///< it goes to the main lane: noted when its submission is open
bool was_on = false;
u64 wall = 0;                  ///< a side job waits for this submission whatever it uses (work that did not say what it touches)
bool wall_here = false;        ///< the job being placed is such work
std::array<u64, SideLanes> over_side{}; ///< parcels whose uses are forgotten (Prune): whoever comes next waits for them all the same, which is free: they are over
constexpr u32 Kinds = static_cast<u32>(Work::Count);
std::atomic<u64> c_side[Kinds]{}, c_main[Kinds]{}, c_cuts_main{0}, c_cuts_side{0}, c_unsaid{0}, c_uploads{0}, c_passes_wait{0}, c_unknown_pass{0}, c_ns{0};
struct Why {
    u64 n = 0;
};
std::mutex why_mutex;
/// (counters with one writer: no locked instruction)
void Count(std::atomic<u64>& c, u64 n = 1) {
    c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
}
std::map<std::tuple<u32, u64, u64>, u64> why; ///< (what waited: 0 main for side, 1 side for main; the job's program or kind of work; the memory) -> times

bool On() {
    return Core::TestDelay::CardLanes() && instance != nullptr && instance->HasEffectsQueue() && Recorders() > 1;
}
/// The side lane of a compute program, 0: the main lane
u32 LaneOf(u64 program) {
    static const std::unordered_map<u64, u32> map(std::begin(LightPrograms), std::end(LightPrograms));
    const auto it = map.find(program);
    return it != map.end() ? it->second : 0u;
}
void Note(Memory& known, u32 lane, const Use& u, u64 at, u32 wave = 0) {
    known.seen = lane == 0 ? std::max(known.seen, at) : std::max<u64>(next_value.load(std::memory_order_relaxed), 1);
    known.last[lane] = std::max(known.last[lane], at), known.wrote[lane] = u.write ? std::max(known.wrote[lane], at) : known.wrote[lane];
    auto& list = known.lane[lane];
    if (list.size() == 1 && list[0].begin == u.begin && list[0].end == u.end && list[0].write == u.write) { // (the usual case)
        list[0].wave = list[0].at == at ? std::max(list[0].wave, wave) : wave; // (reads of one parcel in several waves: a later write comes after the last)
        list[0].at = std::max(list[0].at, at); // (a runner's pass is noted when it is finished: newer jobs may be there already)
        return;
    }
    for (size_t i = 0; i < list.size();) { // (a later use of the same lane stands for an earlier one it covers: a lane is one row)
        if (u.begin <= list[i].begin && list[i].end <= u.end && (u.write || !list[i].write)) {
            wave = list[i].at == at ? std::max(wave, list[i].wave) : wave, at = std::max(at, list[i].at);
            list[i] = list.back();
            list.pop_back();
        } else {
            ++i;
        }
    }
    if (list.size() >= 48) { // one touch for all of them (more waits than needed, never fewer)
        Touch all{~0ull, 0, 0, false, 0};
        for (const Touch& t : list) {
            all.begin = std::min(all.begin, t.begin), all.end = std::max(all.end, t.end), all.wave = t.at > all.at ? t.wave : t.at == all.at ? std::max(all.wave, t.wave) : all.wave, all.at = std::max(all.at, t.at), all.write |= t.write;
        }
        list.clear();
        list.push_back(all);
    }
    list.push_back({u.begin, u.end, at, u.write, wave});
}
/// The newest use of `lane` that the job has to come after, when that is newer than `floor` (what is waited for anyway); else `floor`
u64 After(u32 lane, u64 floor, u64* by) {
    u64 at = floor;
    for (size_t i = 0; i < uses.size(); ++i) {
        const Memory* const m = where[i];
        const Use& u = uses[i];
        if (m != nullptr && (u.write ? m->last[lane] : m->wrote[lane]) > at) {
            for (const Touch& t : m->lane[lane]) {
                if (t.at > at && (u.write || t.write) && t.begin < u.end && u.begin < t.end) {
                    at = t.at, *by = u.handle;
                }
            }
        }
    }
    if (lane != 0) {
        return at;
    }
    for (const Placed& p : placed) { // what these use is not known yet: memory the main lane used in the last pictures counts, and memory nobody has used before
        for (size_t i = 0; p.value > at && i < uses.size(); ++i) {
            const Memory* const m = where[i];
            if (m == nullptr) {
                continue;
            }
            const u64 last_used = uses[i].write ? m->last[0] : m->wrote[0], kinds = uses[i].write ? m->kinds_used : m->kinds_wrote;
            const bool known = (Core::TestDelay::CardParts() & 32) != 0 && m->born + Young < p.value;
            if (m->seen == 0 || (known ? (kinds >> (p.label & 63) & 1) != 0 : last_used != 0 && last_used + Remembered > p.value)) {
                at = p.value, *by = uses[i].handle;
            }
        }
    }
    return at;
}
/// The wave of the open parcel `number` the job belongs to: one behind the last job of the parcel it shares memory with
u32 WaveOf(u32 lane, u64 number) {
    u32 wave = 0;
    for (size_t i = 0; i < uses.size(); ++i) {
        if (where[i] == nullptr || where[i]->last[lane] != number) {
            continue;
        }
        for (const Touch& t : where[i]->lane[lane]) {
            if (t.at == number && t.wave >= wave && (uses[i].write || t.write) && t.begin < uses[i].end && uses[i].begin < t.end) {
                wave = t.wave + 1;
            }
        }
    }
    return wave;
}
void Because(u32 what, const Job& job, u64 by) {
    const u64 program = job.Program();
    std::scoped_lock lock{why_mutex};
    ++why[{what, program != 0 ? program : static_cast<u64>(job.work), by}];
}
/// What the runners have recorded meanwhile
void TakeFinished() {
    if (!any_finished.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<Finished> take;
    {
        std::scoped_lock lock{finished_mutex};
        take.swap(finished);
        any_finished.store(false, std::memory_order_relaxed);
    }
    for (const Finished& f : take) {
        for (const Use& u : f.uses) {
            Memory& m = memory[u.handle];
            const u64 kind = 1ull << (f.label & 63);
            if ((m.kinds_used & kind) == 0 && m.born + Young < f.value) { // a kind of pass that never used it: did a parcel behind the pass go without waiting for it?
                for (u32 l = 0; l < SideLanes; ++l) {
                    for (const Touch& t : m.lane[1 + l]) {
                        if ((u.write || t.write) && t.begin < u.end && u.begin < t.end && t.at > f.sides[l]) {
                            c_new_kind.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
            m.kinds_used |= kind, m.kinds_wrote |= u.write ? kind : 0;
            Note(m, 0, u, f.value);
        }
        std::erase_if(placed, [&](const Placed& p) { return p.value == f.value; });
    }
}
void Prune() {
    const u64 done = CompletedValue();
    const std::array<u64, 1 + SideLanes> over{done, sides[0].timeline ? instance->GetDevice().getSemaphoreCounterValue(sides[0].timeline).value : 0,
                                              sides[1].timeline ? instance->GetDevice().getSemaphoreCounterValue(sides[1].timeline).value : 0};
    wall = std::max(wall, done);
    for (u32 l = 0; l < SideLanes; ++l) {
        over_side[l] = std::max(over_side[l], over[1 + l]);
        if (over[1 + l] > asides[l].waited) {
            asides[l].pending = asides[l].waited = over[1 + l];
        }
    }
    memory.EraseIf([&](Memory& e) {
        bool empty = true;
        for (u32 l = 0; l < over.size(); ++l) {
            auto& list = e.lane[l];
            list.erase(std::remove_if(list.begin(), list.end(), [&](const Touch& t) { return t.at <= over[l]; }), list.end());
            empty &= list.empty();
        }
        return empty && e.seen + Remembered < done;
    });
}
/// The main lane, or side lane `from`, comes after everything the side lanes have so far
void AfterAllSides() {
    for (u32 l = 0; l < SideLanes; ++l) {
        CloseParcel(l);
        AsideWaitFor(asides[l].number, l);
    }
}
/// A job of the stream, in the order of the calls. True: it went to the side lane. False: it goes to the main lane, whose submission is cut and waits where it has to
bool Place(std::unique_ptr<Job>& job) {
    const bool on = On();
    if (!on) {
        if (was_on) { // switched off: the main lane waits for what the side lane still has
            was_on = false;
            AfterAllSides();
            memory.clear(), placed.clear();
        }
        return false;
    }
    if (!was_on) { // from here on: what the main lane did before now counts as touching everything
        StartSides();
        was_on = true, memory.clear(), placed.clear();
        wall = open_worker != nullptr ? open_value : next_value.load(std::memory_order_relaxed);
    }
    static u32 timed = 0;
    const u64 t0 = (++timed & 15) == 0 ? SteadyNs() : 0; // (one job in 16 is timed)
    const auto took = [t0] {
        if (t0 != 0) {
            Count(c_ns, 16 * (SteadyNs() - t0));
        }
    };
    TakeFinished();
    static u32 since_prune = 0;
    if (++since_prune >= 8192 && open_worker == nullptr) { // (between two submissions of the main lane: the next one waits for what is forgotten)
        since_prune = 0;
        Prune();
    }
    uses.clear(), where.clear(), note = false;
    const bool says = !job->locked || job->Says(uses);
    for (const Job::Copy& copy : job->copies_first) {
        uses.push_back(BufferUse(copy.source, copy.source_offset, copy.bytes, false));
        uses.push_back(BufferUse(copy.destination, 0, copy.source ? copy.bytes : VK_WHOLE_SIZE, true));
    }
    for (const Transition& t : job->transitions) {
        uses.push_back(ImageUse(t.image, true));
    }
    u64 by_main = 0;
    std::array<u64, SideLanes> by_side{};
    const Work w = job->work;
    const u32 kind = std::min<u32>(static_cast<u32>(w), Kinds - 1);
    if (!says) {
        c_unsaid.fetch_add(1, std::memory_order_relaxed);
        AfterAllSides();
        wall_here = true;
        Count(c_main[kind]);
        took();
        return false;
    }
    const u64 ring = reinterpret_cast<u64>(static_cast<VkBuffer>(ring_buffer.buffer)), nothing = reinterpret_cast<u64>(static_cast<VkBuffer>(null_buffer.buffer));
    for (const Use& u : uses) {
        where.push_back(u.handle == 0 || u.handle == ring || u.handle == nothing ? nullptr : &memory[u.handle]);
    }
    u32 lane = 0;
    if (job->locked && job->query == 0 && !job->graphics_only && job->queue != QuestionQueue) {
        if (w == Work::Dispatch) {
            lane = LaneOf(job->Program());
            lane = (Core::TestDelay::CardParts() & 1 << lane) != 0 ? lane : 0;
        } else if (w == Work::Copy || w == Work::CopyBuffer || w == Work::CopyGds || w == Work::Fill || w == Work::UploadCpuWritten) { // a copy goes where its memory is used
            lane = After(1, 0, &by_side[0]) != 0 ? 1 : After(2, 0, &by_side[1]) != 0 ? 2 : 0;
            if (lane != 0 && open_worker != nullptr && After(0, 0, &by_main) == open_value) { // (its other end is in the open submission of the main lane: there)
                lane = 0;
            }
        }
        if (lane != 0 && !Upload::Done()) { // (first contents still on their way in the upload batch, which has no number of the stream)
            lane = 0;
            c_uploads.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (lane != 0) {
        const u32 l = lane - 1, o = l ^ 1;
        AsideStage& a = asides[l];
        const u64 after_main = After(0, std::max(a.need, wall), &by_main), after_other = After(1 + o, std::max(a.other, over_side[o]), &by_side[o]);
        if (after_main > a.need || after_other > a.other) {
            CloseParcel(l);
            if (after_other > a.other && asides[o].parcel && after_other == asides[o].number) {
                CloseParcel(o);
                Because(2, *job, by_side[o]);
            }
            if (open_worker != nullptr && after_main >= open_value) {
                Because(1, *job, by_main);
                c_cuts_main.fetch_add(1, std::memory_order_relaxed);
                (void)CloseSubmission();
            }
            c_cuts_side.fetch_add(1, std::memory_order_relaxed);
            a.need = std::max(a.need, after_main), a.other = std::max(a.other, after_other);
            WantValue(a.need);
        }
        if (!a.parcel) {
            a.parcel = true;
            ++a.number;
            a.waves = l == 0 && Core::TestDelay::CardWaves();
            if ((Core::TestDelay::CardParts() & 8) != 0) {
                a.saying = std::make_shared<Said>();
                a.saying->number = a.number;
            }
            a.value = open_worker != nullptr ? open_value : next_value.load(std::memory_order_relaxed) + 1;
        }
        const bool waves = a.waves; // (the particles know better than their memory says which of them meet: LanternDisjoint, in their own order)
        const u32 wave = waves ? WaveOf(lane, a.number) : 0;
        for (size_t i = 0; i < uses.size(); ++i) {
            if (where[i] != nullptr) {
                Note(*where[i], lane, uses[i], a.number, wave);
                if (a.saying) {
                    a.saying->uses.push_back(uses[i]);
                }
            }
        }
        ++a.jobs;
        Count(c_side[kind]);
        const u64 program = job->Program();
        const Item item{job.release(), a.value, a.number, a.need, a.other};
        a.kept.push_back({wave, kind, program, item});
        if (!waves && a.kept.size() >= 64) { // (their order is the calls': what is there can be recorded already)
            HandOver(l);
        }
        Count(c_aside_jobs);
        took();
        return true;
    }
    for (u32 l = 0; l < SideLanes; ++l) {
        if (const u64 after_side = After(1 + l, asides[l].waited, &by_side[l]); after_side > asides[l].waited) {
            if (asides[l].parcel && after_side == asides[l].number) {
                CloseParcel(l);
            }
            Because(0, *job, by_side[l]);
            AsideWaitFor(after_side, l);
        }
    }
    note = true;
    Count(c_main[kind]);
    took();
    return false;
}
/// ... and its submission is open
void Opened(u64 value) {
    if (!was_on) {
        return;
    }
    if (std::exchange(wall_here, false)) {
        wall = value;
    }
    for (size_t i = 0; note && i < uses.size(); ++i) {
        if (where[i] != nullptr) {
            Note(*where[i], 0, uses[i], value);
        }
    }
    note = false;
}
/// What a pass's runner has to look at when it knows what the pass uses: the parcels in front of it that the drawing lane has not waited for
struct PassLook {
    u32 place = 0;                      ///< which pass of the picture it is
    std::array<u64, SideLanes> newest{}; ///< the newest parcel in front of it (0: none to look at)
    std::array<u64, SideLanes> front{};  ///< ... in every case
    std::array<std::vector<std::shared_ptr<const Said>>, SideLanes> parcels;
};
constexpr u8 NoneNeeded = 255;
std::array<std::array<std::atomic<u8>, SideLanes>, 64> forecast{}; ///< [pass of the picture][lane] how many parcels before the newest one it needed last time (0 at first: all)
u32 pass_place = 0;
std::atomic<u64> c_looked{0}, c_late_wait{0}, c_saved_wait{0};
/// A pass goes to a runner: nobody knows yet what it uses. It waits for what it needed in the last picture; its runner looks at the rest (LookBack)
void PassPlaced(PassLook& look) {
    look = {};
    if (!was_on) {
        return;
    }
    const u32 place = std::min<u32>(pass_place++, 63);
    for (u32 l = 0; l < SideLanes; ++l) {
        CloseParcel(l);
        AsideStage& a = asides[l];
        look.front[l] = a.number;
        if ((Core::TestDelay::CardParts() & 8) != 0 && (a.said.empty() ? 0 : a.said.back()->number) == a.number) {
            while (!a.said.empty() && a.said.front()->number <= a.waited) {
                a.said.pop_front();
            }
            if (a.said.empty() || a.said.front()->number != a.waited + 1) { // (nothing new, or parcels nobody noted: as below)
                if (a.said.empty()) {
                    continue;
                }
            } else {
                look.place = place, look.newest[l] = a.number;
                look.parcels[l].assign(a.said.begin(), a.said.end());
                const u8 back = forecast[place][l].load(std::memory_order_relaxed);
                if (const u64 sure = back == NoneNeeded || back >= a.number ? 0 : a.number - back; sure > a.waited) {
                    a.pending = a.waited = sure;
                    c_passes_wait.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
        }
        if (asides[l].number > asides[l].waited) {
            asides[l].pending = asides[l].waited = asides[l].number;
            c_passes_wait.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
/// (the runner) what its jobs use, by handle
struct Gather {
    bool on = false;
    std::vector<Use> scratch, all;
    struct Slot {
        u64 key;
        u32 turn, index;
    };
    std::vector<Slot> slots = std::vector<Slot>(1 << 13);
    u32 turn = 1; ///< (a slot of an older turn is empty)
    bool unsure = false; ///< a job that does not say what it uses
    /// Does the pass share memory with the parcel, with a write on either side?
    [[nodiscard]] bool Meets(const Said& parcel) const {
        if (unsure) {
            return true;
        }
        const size_t mask = slots.size() - 1;
        for (const Use& u : parcel.uses) {
            for (u64 write = 0; write < 2; ++write) {
                if (write == 0 && !u.write) {
                    continue;
                }
                const u64 key = u.handle << 1 | write;
                for (size_t i = MemoryTable::Hash(key << 3) & mask; slots[i].turn == turn; i = (i + 1) & mask) {
                    if (slots[i].key == key) {
                        const Use& mine = all[slots[i].index];
                        if (mine.begin < u.end && u.begin < mine.end) {
                            return true;
                        }
                        break;
                    }
                }
            }
        }
        return false;
    }
    /// The runner, before its pass goes to the card: what it waits for of the parcels in front of it
    void LookBack(const PassLook& look, u64 value) {
        for (u32 l = 0; on && l < SideLanes; ++l) {
            if (look.newest[l] == 0) {
                continue;
            }
            u64 found = 0;
            for (auto it = look.parcels[l].rbegin(); it != look.parcels[l].rend() && found == 0; ++it) {
                found = Meets(**it) ? (*it)->number : 0;
            }
            forecast[look.place][l].store(found != 0 ? static_cast<u8>(std::min<u64>(look.newest[l] - found, NoneNeeded - 1)) : NoneNeeded, std::memory_order_relaxed);
            std::atomic<u64>& waits = sides[l].waits[value % AsideRing];
            c_looked.fetch_add(1, std::memory_order_relaxed);
            if (found > waits.load(std::memory_order_relaxed)) {
                waits.store(found, std::memory_order_release);
                c_late_wait.fetch_add(1, std::memory_order_relaxed);
            } else if (waits.load(std::memory_order_relaxed) < look.newest[l]) {
                c_saved_wait.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    void Add(const Job& job) {
        if (!on) {
            return;
        }
        scratch.clear();
        unsure |= !job.Says(scratch) && job.locked;
        for (const Job::Copy& copy : job.copies_first) {
            scratch.push_back(BufferUse(copy.source, copy.source_offset, copy.bytes, false));
            scratch.push_back(BufferUse(copy.destination, 0, VK_WHOLE_SIZE, true));
        }
        for (const Transition& t : job.transitions) {
            scratch.push_back(ImageUse(t.image, true));
        }
        const u64 ring = reinterpret_cast<u64>(static_cast<VkBuffer>(ring_buffer.buffer)), nothing = reinterpret_cast<u64>(static_cast<VkBuffer>(null_buffer.buffer));
        for (const Use& u : scratch) {
            if (u.handle == 0 || u.handle == ring || u.handle == nothing) {
                continue;
            }
            const u64 key = u.handle << 1 | (u.write ? 1 : 0);
            const size_t mask = slots.size() - 1;
            size_t i = MemoryTable::Hash(key << 3) & mask;
            while (slots[i].turn == turn && slots[i].key != key) {
                i = (i + 1) & mask;
            }
            if (slots[i].turn != turn) {
                slots[i] = {key, turn, static_cast<u32>(all.size())};
                all.push_back(u);
                if (2 * all.size() > slots.size()) {
                    std::vector<Slot> more(slots.size() * 2);
                    more.swap(slots);
                    for (const Slot& s : more) {
                        if (s.turn == turn) {
                            size_t k = MemoryTable::Hash(s.key << 3) & (slots.size() - 1);
                            while (slots[k].turn == turn) {
                                k = (k + 1) & (slots.size() - 1);
                            }
                            slots[k] = s;
                        }
                    }
                }
            } else {
                Use& known = all[slots[i].index];
                known.begin = std::min(known.begin, u.begin), known.end = std::max(known.end, u.end);
            }
        }
    }
    void Finish(u64 value, u32 label, const std::array<u64, SideLanes>& front) {
        if (!on) {
            return;
        }
        Finished f{value, label, std::move(all), front};
        all.clear();
        unsure = false;
        ++turn;
        std::scoped_lock lock{finished_mutex};
        finished.push_back(std::move(f));
        any_finished.store(true, std::memory_order_release);
    }
};
} // namespace Lanes
/// The effects' queue signals `label` here: what stands before it is a parcel
void AsideSignal(u64 label) {
    CloseParcel();
    aside.ends[label] = aside.number;
}
u64 CloseSubmission() {
    if (open_worker == nullptr) {
        c_empty_submits.fetch_add(1, std::memory_order_relaxed);
        return std::max(closed_value.load(std::memory_order_relaxed), last_value.load(std::memory_order_relaxed));
    }
    const u64 value = open_value;
    if (open_query && QueryCarryOn()) {
        // D4-10: the engine submits inside an occlusion query: this submission's part of it ends here, the next submission carries it on
        struct CutQuery {
            void operator()(vk::CommandBuffer cmd) const {
                QueryCut(cmd);
            }
        };
        auto cut = std::make_unique<FnJob<CutQuery>>(CutQuery{});
        cut->work = Work::Other;
        batch.push_back({cut.release(), value});
        resume_query = true;
        const u32 source = std::min<u32>(t_submit_source, 2);
        if (c_q_carried_by[source].fetch_add(1, std::memory_order_relaxed) < 5) {
            static constexpr const char* names[] = {"other", "the engine's graphics submit", "the engine's async compute submit"};
            LOG_WARNING(Render_Vulkan, "D4-10: {} closed a submission inside the occlusion query of block {:#x}; the next submission carries it on", names[source],
                    open_query_address);
        }
    }
    AsideClosed(value);
    batch.push_back({nullptr, value});
    StreamMark(FrameTimeline::StageStreamClosed, value);
    if (t_mark_source != 0) {
        StreamMark(FrameTimeline::StageStreamClosedByGame, value, t_mark_source);
    }
    FlushBatch();
    closed_value.store(value, std::memory_order_release);
    open_worker = nullptr;
    open_jobs = 0;
    c_r4a_submissions.fetch_add(1, std::memory_order_relaxed);
    return value;
}
void AddToSubmission(std::unique_ptr<Job> job) {
    if (aside.open && GoesAside(*job)) {
        AsideAdd(std::move(job));
        return;
    }
    if (!aside.open && Lanes::Place(job)) {
        return;
    }
    if (open_worker == nullptr) {
        open_value = next_value.fetch_add(1, std::memory_order_relaxed) + 1;
        AsideOpened(open_value);
        open_worker = &workers[open_value % Recorders()];
        open_items = 0;
        if (resume_query) { // D4-10: the query cut at the last submission goes on first thing in this one
            resume_query = false;
            if (open_query) {
                struct ResumeQuery {
                    u64 address;
                    void operator()(vk::CommandBuffer cmd) const {
                        QueryBegin(cmd, address, true);
                    }
                };
                auto resume = std::make_unique<FnJob<ResumeQuery>>(ResumeQuery{open_query_address});
                resume->work = Work::Other;
                batch.push_back({resume.release(), open_value});
                ++open_items;
            }
        }
    }
    Lanes::Opened(open_value);
    if (job->query != 0) {
        open_query = job->query > 0;
        if (open_query) {
            open_query_address = job->query_address;
        }
    }
    const bool counts = job->locked;
    const u32 weight = job->weight;
    if (job->queue == QuestionQueue && counts) {
        question_after_physics = open_value;
    }
    batch.push_back({job.release(), open_value});
    ++open_items;
    c_r4a_jobs.fetch_add(1, std::memory_order_relaxed);
    if (const u32 split = SplitJobs(); counts && split != 0 && (open_jobs += weight) >= split && !open_query) {
        (void)CloseSubmission();
        c_splits.fetch_add(1, std::memory_order_relaxed);
        c_held_at_split.fetch_add(held.size(), std::memory_order_relaxed); // issue 74: held work stays out of a split
    } else if (batch.size() >= 32) {
        FlushBatch();
    }
}
bool TakeEarly(std::unique_ptr<Job>& job);
void EarlyTooLong();
void Resolve(std::unique_ptr<Job> job) {
    if (static u32 n = 0; (++n & 1023) == 0) {
        EarlyTooLong();
    }
    if (job->mark >= MarkAsideBegin) {
        AsideMark(job->mark, LabelOf(*job));
        return;
    }
    if (job->mark != 0) { // issue 74: a signal or wait of a game queue (no GPU work)
        if (aside.open && job->mark == MarkSignal && job->queue > QuestionQueue) {
            AsideSignal(LabelOf(*job));
        }
        if (job->mark == MarkWait && job->queue == QuestionQueue) {
            question_after_wait = open_worker != nullptr ? open_value : next_value.load(std::memory_order_relaxed);
        }
        (void)Hold(job, [](std::unique_ptr<Job> j) {
            if (j->locked || !j->transitions.empty()) {
                AddToSubmission(std::move(j));
            }
        });
        return;
    }
    if ((!job->locked && !job->past_runners) || !job->transitions.empty()) {
        HoldForRunners();
    }
    if (!job->locked && job->transitions.empty()) {
        FlushBatch(); // (an unlocked job may wait for the GPU: what is resolved goes to its recording thread first)
        job->Run(vk::CommandBuffer{});
        return;
    }
    if (!job->locked) { // an unlocked job with layout changes: they go into the stream, the job runs here
        auto t = std::make_unique<TransitionJob>();
        t->locked = false;
        t->transitions.swap(job->transitions);
        AddToSubmission(std::move(t));
        c_r4a_transition_jobs.fetch_add(1, std::memory_order_relaxed);
        FlushBatch();
        job->Run(vk::CommandBuffer{});
        return;
    }
    t_preparing = job.get();
    job->Prepare();
    t_preparing = nullptr;
    if (job->queue == QuestionQueue && TakeEarly(job)) {
        return; // (recorded now, sent with the game's submit)
    }
    if (Hold(job, [](std::unique_ptr<Job> j) {
            if (!j->locked && j->transitions.empty()) {
                return;
            }
            if (!j->locked) {
                c_r4a_transition_jobs.fetch_add(1, std::memory_order_relaxed);
            }
            AddToSubmission(std::move(j));
        })) {
        return; // issue 74: until the game's submit of its queue
    }
    AddToSubmission(std::move(job));
}
void WorkerThread(u32 index) {
    Common::SetCurrentThreadName(index == AsideThread ? "vkb:Side1" : index == AsideThread + 1 ? "vkb:Side2" : index == 0 ? "vkb:Record1" : index == 1 ? "vkb:Record2" : index == 2 ? "vkb:Record3" : "vkb:Record4");
    on_recorder = true;
    Worker& w = index >= AsideThread ? aside_workers[index - AsideThread] : workers[index];
    t_rec = &w.rec;
    t_rec->aside = index >= AsideThread, t_rec->side = index >= AsideThread ? index - AsideThread : 0;
    std::vector<Item> mine;
    for (;;) {
        {
            std::unique_lock lock{w.m};
            if (w.items.empty()) {
                c_r4a_worker_waits.fetch_add(1, std::memory_order_relaxed);
                w.waiting = true;
                w.cv.wait(lock, [&] { return !w.items.empty(); });
                w.waiting = false;
            }
            mine.swap(w.items);
            w.has_items.store(false, std::memory_order_relaxed);
        }
        for (const Item& item : mine) {
            t_rec->value = item.value, t_rec->aside_number = item.parcel;
            const bool next_wave = item.wave > 1 && item.wave != t_rec->wave; // (the first one has the parcel's own wait in front of it)
            t_rec->wave = item.wave;
            if (next_wave) {
                WaveBarrier(Begin());
            }
            if (item.job == nullptr && item.parcel != 0) {
                SubmitAside(item.parcel, item.need, item.other);
                t_rec->ran = 0;
            } else if (item.job != nullptr) {
                ++t_rec->ran;
                RunJob(*item.job);
                delete item.job;
            } else {
                (void)SubmitLocked();
                t_rec->ran = 0;
            }
        }
        mine.clear();
    }
}

/// Run-ahead placeholders: a runner takes a worker pass's placeholder the resolver met before the pass was made, with a submission value of its own. It
/// prepares and records each job as the worker makes it (in the pass's order, into its own command buffer, which begins with a full barrier like every
/// submission), then submits in value order. The resolver goes on with what follows in later submissions; its in-order jobs wait for the runners' Prepare.
struct Runner {
    std::mutex m;
    std::condition_variable cv;
    Splice* sp = nullptr; ///< (under m) the placeholder handed over; null: free
    u64 value = 0, seq = 0;
    u32 label = 0;      ///< the kind of pass
    bool lanes = false; ///< two lanes (Lanes): what it uses is noted
    Lanes::PassLook look; ///< ... and compared with these
    std::atomic<bool> busy{false};
    Rec rec;
};
std::array<Runner, 4> runners;
void RunnerThread(u32 index) {
    Common::SetCurrentThreadName(index == 0 ? "vkb:Ahead1" : index == 1 ? "vkb:Ahead2" : index == 2 ? "vkb:Ahead3" : "vkb:Ahead4");
    on_recorder = true;
    Runner& r = runners[index];
    t_rec = &r.rec;
    Lanes::Gather gather;
    Lanes::PassLook look;
    u32 label = 0;
    for (;;) {
        Splice* sp = nullptr;
        {
            std::unique_lock lock{r.m};
            r.cv.wait(lock, [&] { return r.sp != nullptr; });
            sp = r.sp;
            gather.on = r.lanes, label = r.label;
            look = std::move(r.look);
            t_rec->value = r.value;
            t_ahead_seq = r.seq;
        }
        size_t next = 0;
        for (;;) {
            const u32 state = sp->pushed.load(std::memory_order_acquire);
            const u32 count = state & 0x7fffffffu;
            if (next < count) {
                std::vector<std::unique_ptr<Job>> take;
                {
                    std::scoped_lock lock{sp->m};
                    for (; next < sp->jobs.size(); ++next) {
                        take.push_back(std::move(sp->jobs[next]));
                    }
                }
                c_splice_jobs.fetch_add(take.size(), std::memory_order_relaxed);
                c_ahead_jobs.fetch_add(take.size(), std::memory_order_relaxed);
                for (auto& inner : take) {
                    if (!inner->locked) { // (in the pass's order; its layout changes recorded first)
                        gather.Add(*inner);
                        if (!inner->transitions.empty()) {
                            TransitionJob t;
                            t.transitions.swap(inner->transitions);
                            RunJob(t);
                        }
                        inner->Run(vk::CommandBuffer{});
                        c_ahead_unlocked.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    t_preparing = inner.get();
                    inner->Prepare();
                    t_preparing = nullptr;
                    gather.Add(*inner);
                    RunJob(*inner);
                }
                continue;
            }
            if ((state & 0x80000000u) != 0) {
                break;
            }
            const u64 w0 = RecNs();
            sp->pushed.wait(state, std::memory_order_acquire);
            c_ahead_runner_wait_us.fetch_add((RecNs() - w0) / 1000, std::memory_order_relaxed);
        }
        if (sp->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) { // (the resolver's reference, handed over)
            delete sp;
        }
        t_ahead_seq = 0;
        gather.LookBack(look, t_rec->value);
        gather.Finish(t_rec->value, label, look.front);
        look = {};
        g_ahead_open.fetch_sub(1, std::memory_order_acq_rel); // its Prepare is done: the resolver's in-order jobs may go
        g_ahead_open.notify_all();
        (void)SubmitLocked(); // in value order (an empty one only signals its value)
        t_rec->value = 0;
        {
            std::scoped_lock lock{r.m};
            r.sp = nullptr;
        }
        r.busy.store(false, std::memory_order_release);
    }
}
/// The resolver: hands `sp` (not closed yet) to a free runner with a submission of its own; false: none free (the resolver waits at it as before)
bool HandToRunner(Splice* sp) {
    for (u32 i = 0; i < runners.size(); ++i) {
        Runner& r = runners[i];
        bool expected = false;
        if (!r.busy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            continue;
        }
        (void)CloseSubmission(); // what came before goes first
        Lanes::PassLook look;
        Lanes::PassPlaced(look);
        const u64 value = next_value.fetch_add(1, std::memory_order_relaxed) + 1;
        if (Lanes::was_on) {
            Lanes::placed.push_back({value, sp->label});
        }
        r.lanes = Lanes::was_on, r.label = sp->label;
        AsideOpened(value);
        AsideClosed(value);
        RaiseClosed(value); // (Drain waits until it is on the queue)
        const u64 seq = g_ahead_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
        g_ahead_open.fetch_add(1, std::memory_order_acq_rel);
        {
            std::scoped_lock lock{r.m};
            r.value = value;
            r.seq = seq;
            r.look = std::move(look);
            r.sp = sp;
        }
        r.cv.notify_one();
        c_ahead_splices.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    c_ahead_no_runner.fetch_add(1, std::memory_order_relaxed);
    return false;
}

/// question_ways 16384: while the resolver waits for an open run of the compute thread, the question's jobs and its go behind it go past (PassRun). The run is the
/// picture's own work, which the parcel passes anyway once it is held
std::deque<Job*> ahead; ///< (resolver) taken from the queue past an open run and not resolved yet, in stream order; still counted in queue_size
/// (the resolver, at an open run) Looks from entry `at` of what stands behind it, and takes what is the question's. `stopped`: something that keeps its place
void PassRun(const Splice& run, size_t& at, bool& stopped);

void RecorderThread() {
    Common::SetCurrentThreadName("vkb:Recorder");
    on_recorder = true;
    if (Recorders() > 1) {
        for (u32 i = 0; i < Recorders(); ++i) {
            std::thread{WorkerThread, i}.detach();
        }
    }
    if (Recorders() > 1) {
        for (u32 i = 0; i < runners.size(); ++i) {
            std::thread{RunnerThread, i}.detach();
        }
    }
    for (;;) {
        std::unique_ptr<Job> job;
        job_running.store(true, std::memory_order_seq_cst);
        if (!ahead.empty() && ahead.front() == nullptr) { // all that stood in front of a go that passed it is resolved: the check may look up to here
            ahead.pop_front();
            const u64 end = open_worker != nullptr ? (open_value << 24) | std::min<u64>(open_items, 0xffffff) : (next_value.load(std::memory_order_relaxed) + 1) << 24;
            while (passes_ended != passes) {
                pass_end[++passes_ended % pass_end.size()].store(end, std::memory_order_release);
            }
            continue;
        } else if (!ahead.empty()) { // (what a passed run left in front of the queue)
            job.reset(ahead.front());
            ahead.pop_front();
            queue_size.fetch_sub(1, std::memory_order_seq_cst);
        } else if (Job* j = QueuePop(); j != nullptr) {
            job.reset(j);
            queue_size.fetch_sub(1, std::memory_order_seq_cst);
        } else if (queue_size.load(std::memory_order_seq_cst) != 0) {
            std::this_thread::yield(); // a producer is between its exchange and its link
            continue;
        } else {
            job_running.store(false, std::memory_order_seq_cst);
            recorder_idle_gen.fetch_add(1, std::memory_order_seq_cst);
            recorder_idle_gen.notify_all();
            // note 82: a short spin on the queue (pause instructions, no clock reads) before sleeping. The render thread is the slower side, so the queue runs
            // empty between draws; a sleeping resolver costs the render thread a wake-up system call at its next hand-over (ZwAlertThreadByThreadIdEx, 2.4 % of
            // it). TLG_VKB_RESOLVER_SPIN=<pause iterations> (default 2000, 0 off), live: /test_delay?resolver_spin=
            const u32 spin = Core::TestDelay::ResolverSpin();
            bool arrived = false;
            for (u32 i = 0; i < spin; ++i) {
                if (queue_size.load(std::memory_order_relaxed) != 0) {
                    arrived = true;
                    break;
                }
                // the open submission's recording thread has nothing handed over: it gets what is resolved now. While it still has, more waits here
                // (a hand-over per job otherwise: 770 a picture, one lock each)
                if (!batch.empty() && !open_worker->has_items.load(std::memory_order_relaxed)) {
                    FlushBatch();
                }
                _mm_pause();
            }
            if (arrived) {
                c_rec_spin_hits.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            FlushBatch(); // R4a: nothing resolved waits while the resolver sleeps (does nothing with one recording thread)
            recorder_sleeping.store(true, std::memory_order_seq_cst);
            if (queue_size.load(std::memory_order_seq_cst) == 0) {
                const u64 s0 = RecNs();
                recorder_sleeping.wait(true, std::memory_order_seq_cst);
                c_rec_sleep_ns.fetch_add(RecNs() - s0, std::memory_order_relaxed);
                c_rec_sleeps.fetch_add(1, std::memory_order_relaxed);
            }
            recorder_sleeping.store(false, std::memory_order_seq_cst);
            continue;
        }
        // sensitivity experiment: TLG_VKB_RECORDER_SPIN_NS=N spends N ns more per draw job on the recording thread (is it on the frame's critical path)
        static const u64 spin_ns = [] { const char* e = std::getenv("TLG_VKB_RECORDER_SPIN_NS"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull; }();
        if (spin_ns != 0 && job->work == Work::Draw) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::nanoseconds(spin_ns);
            while (std::chrono::steady_clock::now() < until) {
            }
        }
        if (job->splice) { // P1 / P2: the pass made on another thread, its jobs in this place, each as soon as it is made
            if (Core::AnswerTrace::On()) [[unlikely]] {
                Core::AnswerTrace::resolver_since.store(Core::AnswerTrace::NowNs(), std::memory_order_relaxed), Core::AnswerTrace::resolver_doing.store(60, std::memory_order_relaxed);
            }
            c_splice_by[static_cast<Splice*>(job.get())->label & 15].fetch_add(1, std::memory_order_relaxed);
            auto* sp = static_cast<Splice*>(job.get());
            c_splices.fetch_add(1, std::memory_order_relaxed);
            if (!job->transitions.empty()) { // the layout changes the engine's thread decided before the placeholder (they ride on its next job: this one)
                auto t = std::make_unique<TransitionJob>();
                t->transitions.swap(job->transitions);
                if (Recorders() > 1) {
                    Resolve(std::move(t));
                } else {
                    RunJob(*t);
                }
            }
            if (Recorders() > 1 && !sp->short_run && Core::TestDelay::SpliceAhead() && (sp->pushed.load(std::memory_order_acquire) & 0x80000000u) == 0) {
                if (open_query) {
                    c_ahead_query_open.fetch_add(1, std::memory_order_relaxed); // (a query open across it: in order as before)
                } else if (ReleaseAtSubmitOn() && !held.empty()) {
                    // issue 74: a runner submits the pass at once, past the hold: it would reach the GPU before the held work made before it (lost geometry on AMD)
                    c_ahead_held_work.fetch_add(1, std::memory_order_relaxed);
                } else if (HandToRunner(sp)) {
                    job.release(); // the runner holds the resolver's reference now
                    continue;
                }
            }
            size_t next = 0, passed_to = 0;
            bool stopped = false;
            for (;;) {
                const u32 state = sp->pushed.load(std::memory_order_acquire);
                const u32 count = state & 0x7fffffffu;
                if (next < count) {
                    std::vector<std::unique_ptr<Job>> take;
                    {
                        std::scoped_lock lock{sp->m};
                        for (; next < sp->jobs.size(); ++next) {
                            take.push_back(std::move(sp->jobs[next]));
                        }
                    }
                    c_splice_jobs.fetch_add(take.size(), std::memory_order_relaxed);
                    for (auto& inner : take) {
                        if (Recorders() > 1) {
                            Resolve(std::move(inner));
                        } else if (!HoldDirect(inner)) { // issue 74: held until the game's submit of its queue
                            RunJob(*inner);
                        }
                    }
                    continue;
                }
                if ((state & 0x80000000u) != 0) {
                    break;
                }
                c_splice_waits.fetch_add(1, std::memory_order_relaxed);
                const u64 w0 = RecNs();
                if (Recorders() > 1) {
                    FlushBatch(); // what is resolved so far goes to its recording thread while we wait
                }
                Core::AnswerTrace::resolver_in.store(2, std::memory_order_relaxed);
                if (Recorders() > 1 && sp->short_run && (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionPastRuns) != 0) {
                    // the question may come while we wait: watch the run and the queue instead of sleeping (bounded: a run is short)
                    for (u32 n = 0; !stopped && sp->pushed.load(std::memory_order_acquire) == state && ((++n & 63) != 0 || RecNs() - w0 < 500'000); _mm_pause()) {
                        PassRun(*sp, passed_to, stopped);
                    }
                    FlushBatch();
                }
                sp->pushed.wait(state, std::memory_order_acquire);
                Core::AnswerTrace::resolver_in.store(0, std::memory_order_relaxed);
                c_splice_wait_us.fetch_add((RecNs() - w0) / 1000, std::memory_order_relaxed);
                c_splice_wait_us_by[sp->label & 15].fetch_add((RecNs() - w0) / 1000, std::memory_order_relaxed);
            }
            job.release();
            if (sp->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                delete sp;
            }
            continue;
        }
        const u32 kind = job->locked ? static_cast<u32>(job->work) : static_cast<u32>(Work::Count);
        if (Recorders() > 1) {
            if (Core::AnswerTrace::On()) [[unlikely]] {
                namespace A = Core::AnswerTrace;
                const u32 what = job->locked ? static_cast<u32>(job->work) + 1 : 50;
                const u64 from = A::NowNs();
                A::resolver_since.store(from, std::memory_order_relaxed), A::resolver_doing.store(what, std::memory_order_relaxed);
                Resolve(std::move(job));
                A::resolver_doing.store(0, std::memory_order_relaxed);
                const u64 took = A::NowNs() - from;
                ++A::before.jobs;
                if (took > A::before.longest) {
                    A::before.longest = took, A::before.kind = what;
                }
                continue;
            }
            Resolve(std::move(job));
            continue;
        }
        if (HoldDirect(job)) {
            continue; // issue 74: until the game's submit of its queue
        }
        if (!RecTimesOn()) {
            RunJob(*job);
            continue;
        }
        const u64 r0 = RecNs();
        RunJob(*job);
        c_rec_run_ns[kind].fetch_add(RecNs() - r0, std::memory_order_relaxed);
        c_rec_run_n[kind].fetch_add(1, std::memory_order_relaxed);
    }
}
} // namespace

u64 AheadSeqNow() {
    return g_ahead_open.load(std::memory_order_acquire) != 0 ? g_ahead_seq.load(std::memory_order_acquire) : 0;
}
u64 RunnerSeq() {
    return t_ahead_seq;
}
u64 RecordingGeneration() {
    return t_rec->generation; // R4a: this thread's command buffer (each one begun takes a new number)
}
bool JobPoolOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_JOB_POOL"); return e == nullptr || e[0] != '0'; }();
    return on;
}
void EnqueueImpl(std::unique_ptr<Job> job);
std::atomic<void (*)(u32)> g_before_enqueue{nullptr};
void SetBeforeEnqueue(void (*hook)(u32)) {
    g_before_enqueue.store(hook, std::memory_order_release);
}
thread_local bool t_mover = false; ///< issue 130: this thread runs the engine's heap mover
thread_local void (*t_before_next)() = nullptr;
void CallBeforeNextJob(void (*call)()) {
    t_before_next = call;
}
void RunBeforeNextJob() {
    if (auto* const call = t_before_next; call != nullptr) [[unlikely]] {
        t_before_next = nullptr;
        const bool mover = std::exchange(t_mover, false); // (what was put aside is none of the mover's copies)
        call();
        t_mover = mover;
    }
}
void CloseDrawBatch(Work work) {
    if (auto* hook = g_before_enqueue.load(std::memory_order_acquire)) {
        hook(static_cast<u32>(work));
    }
}
void EnqueueNoHook(std::unique_ptr<Job> job) {
    RunBeforeNextJob();
    EnqueueImpl(std::move(job));
}
void Enqueue(std::unique_ptr<Job> job) {
    RunBeforeNextJob(); // (before the hook: what is put aside is older than the open batch of draws)
    if (LateCheckOn() && Core::NativeDraw::MapCopiesWaiting()) [[unlikely]] {
        c_passed_map_copy[std::min<u32>(static_cast<u32>(job->work), static_cast<u32>(Work::Count) - 1)].fetch_add(1, std::memory_order_relaxed);
    }
    if (auto* hook = g_before_enqueue.load(std::memory_order_acquire)) {
        hook(static_cast<u32>(job->work));
    }
    if (!RecTimesOn()) {
        EnqueueImpl(std::move(job));
        return;
    }
    const u64 e0 = RecNs();
    EnqueueImpl(std::move(job));
    c_enqueue_ns.fetch_add(RecNs() - e0, std::memory_order_relaxed);
}
std::atomic<u64> g_order_serial{1};
std::atomic<u32> g_open_splices{0};
thread_local u64 t_thread_jobs = 0;
u64 ThreadJobs() {
    return t_thread_jobs;
}
u64 OrderSerial() {
    return g_order_serial.fetch_add(1, std::memory_order_acq_rel);
}
u64 SinkOpenSerial() {
    return t_sink != nullptr ? t_sink->open_serial : 0;
}
u32 OpenSplices() {
    return g_open_splices.load(std::memory_order_acquire);
}
std::mutex open_splices_mutex;
std::vector<Splice*> open_splices; ///< (open_splices_mutex) placeholders not yet closed, in stream order
std::atomic<u64> c_mover_into_splice{0}, c_mover_into_stream{0};
bool MoverSinkBegin() {
    static const bool legacy = [] { const char* e = std::getenv("TLG_LEGACY_MOVER_IN_STREAM"); return e != nullptr && e[0] == '1'; }();
    if (legacy || t_sink != nullptr || t_mover) {
        return false;
    }
    t_mover = true;
    return true;
}
bool MoverIntoSplice() {
    return t_mover && g_open_splices.load(std::memory_order_acquire) != 0;
}
void MoverSinkEnd(bool begun) {
    if (begun) {
        t_mover = false;
    }
}
/// A heap mover job into the oldest placeholder still open (under the registry lock, so the placeholder cannot be freed meanwhile; under its own lock, so it is not
/// closed meanwhile); false: none open
bool PushToOldestSplice(std::unique_ptr<Job>& job) {
    std::scoped_lock lock{open_splices_mutex};
    for (Splice* s : open_splices) {
        std::scoped_lock splice_lock{s->m};
        if (s->closed.load(std::memory_order_acquire) != 0) {
            continue;
        }
        s->keep_order.store(true, std::memory_order_relaxed);
        s->jobs.push_back(std::move(job));
        s->pushed.fetch_add(1, std::memory_order_acq_rel);
        s->pushed.notify_all();
        return true;
    }
    return false;
}
namespace {
template <class Put>
Splice* OpenSpliceWith(Put&& put) {
    auto job = std::make_unique<Splice>();
    job->work = Work::Draw;
    job->open_serial = OrderSerial();
    g_open_splices.fetch_add(1, std::memory_order_acq_rel);
    {
        std::scoped_lock lock{open_splices_mutex};
        open_splices.push_back(job.get());
    }
    Splice* p = job.get();
    put(std::move(job));
    return p;
}
} // namespace
Splice* OpenSplice() {
    return OpenSpliceWith([](std::unique_ptr<Job> job) { Enqueue(std::move(job)); });
}
Splice* OpenSpliceNoHook(bool keep_order) {
    return OpenSpliceWith([keep_order](std::unique_ptr<Job> job) {
        static_cast<Splice*>(job.get())->short_run = true;
        static_cast<Splice*>(job.get())->keep_order.store(keep_order, std::memory_order_relaxed);
        EnqueueNoHook(std::move(job));
    });
}
void SinkTo(Splice* splice) {
    t_sink = splice;
}
void CloseSplice(Splice* splice) {
    {
        std::scoped_lock lock{open_splices_mutex};
        std::erase(open_splices, splice);
    }
    g_open_splices.fetch_sub(1, std::memory_order_acq_rel);
    {
        std::scoped_lock splice_lock{splice->m}; // (a heap mover job pushed under this lock is counted before the close)
        splice->closed.store(1, std::memory_order_release);
        splice->pushed.fetch_or(0x80000000u, std::memory_order_acq_rel);
    }
    splice->pushed.notify_all();
    if (splice->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete splice;
    }
}
namespace {
/// Issue 74: the kinds of work only a game queue's call makes (a draw, dispatch, copy, clear, fill or query); made outside such a call, it is counted
std::array<std::atomic<u64>, static_cast<u32>(Work::Count) + 1> c_untagged{}; ///< [Count]: a query
std::atomic<u64> c_unknown_queue{0};
bool QueueWork(const Job& job) {
    switch (job.work) {
    case Work::Draw: case Work::Dispatch: case Work::Copy: case Work::Clear: case Work::CopyBuffer: case Work::CopyGds: case Work::Fill:
        return true;
    default:
        return job.query != 0;
    }
}
/// The job's queue: the one whose call made it. Unlocked jobs (submits, deletions, the objects tick) and our copies of what the CPU wrote have none.
/// The queue was taken where the job was made (Job::queue): a draw batch made at its first draw and enqueued at a later call keeps its draws' queue.
void TagQueue(Job& job) {
    if (job.mark != 0 || job.splice || !ReleaseAtSubmitOn()) {
        return; // a mark: its queue is set where it is made; a splice placeholder: its jobs carry their own; switch off: nothing is held
    }
    if (!job.locked || job.work == Work::Upload || job.work == Work::UploadInitial || job.work == Work::UploadCpuWritten) {
        job.queue = Core::Vkb::NoQueue;
        return;
    }
    const u8 q = job.queue;
    if (q <= 64) {
        return;
    }
    job.queue = Core::Vkb::NoQueue;
    if (q == Core::Vkb::UnknownQueue) {
        c_unknown_queue.fetch_add(1, std::memory_order_relaxed);
    } else if (QueueWork(job)) {
        c_untagged[job.query != 0 ? static_cast<u32>(Work::Count) : static_cast<u32>(job.work)].fetch_add(1, std::memory_order_relaxed);
    } else {
        return;
    }
    static std::atomic<bool> warned{false};
    if (!warned.exchange(true)) {
        LOG_WARNING(Render_Vulkan, "vkb: {} work made outside a hook that names its game queue goes to the GPU at the next cut (issue 74; counted: stream.release_at_submit.{})",
                    q == Core::Vkb::UnknownQueue ? "a compute context's (queue not read)" : "a draw, dispatch, copy, clear, fill or query's",
                    q == Core::Vkb::UnknownQueue ? "unknown_queue" : "untagged");
    }
}
} // namespace
void EnqueueImpl(std::unique_ptr<Job> job) {
    ++t_thread_jobs;
    if (Core::TestDelay::OwnCensusOn()) [[unlikely]] {
        job->census_tag = Core::TestDelay::OwnJobTag(), job->census_program = Core::TestDelay::OwnJobProgram();
    } else {
        job->census_tag = 0;
    }
    if (job->mark == 0) { // issue 74: a mark carries no layout change (the next job does)
        job->transitions.swap(pending_transitions);
        pending_transitions.clear();
    }
    c_jobs.fetch_add(1, std::memory_order_relaxed);
    TagQueue(*job); // issue 74 (before a splice takes it: its queue was taken where it was made)
    if (t_mover) { // issue 130: the heap mover's copies ahead of every draw made after its swap
        if (PushToOldestSplice(job)) {
            c_mover_into_splice.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        c_mover_into_stream.fetch_add(1, std::memory_order_relaxed);
    }
    if (t_sink != nullptr) { // P1: a pass made on another thread (P2: the resolver takes it now)
        if (BringsFirstData(job->work)) {
            uploads_made.fetch_add(1, std::memory_order_relaxed);
        }
        {
            std::scoped_lock lock{t_sink->m};
            t_sink->jobs.push_back(std::move(job));
        }
        t_sink->pushed.fetch_add(1, std::memory_order_acq_rel);
        t_sink->pushed.notify_all();
        return;
    }
    if (!RecorderOn()) {
        if (!HoldDirect(job)) {
            RunJob(*job);
        }
        return;
    }
    static std::once_flag started;
    std::call_once(started, [] { std::thread{RecorderThread}.detach(); });
    if (BringsFirstData(job->work)) {
        uploads_made.fetch_add(1, std::memory_order_relaxed);
    }
    if (queue_size.load(std::memory_order_relaxed) >= MaxJobs) {
        c_job_waits_full.fetch_add(1, std::memory_order_relaxed);
        while (queue_size.load(std::memory_order_relaxed) >= MaxJobs) {
            std::this_thread::yield();
        }
    }
    QueuePush(job.release());
    const u64 size = queue_size.fetch_add(1, std::memory_order_seq_cst) + 1;
    if (size > c_jobs_most.load(std::memory_order_relaxed)) {
        c_jobs_most.store(size, std::memory_order_relaxed);
    }
    if (recorder_sleeping.load(std::memory_order_seq_cst)) {
        recorder_sleeping.store(false, std::memory_order_seq_cst);
        recorder_sleeping.notify_one();
    }
}

namespace {
// ---- the lists of hits: only what is in them comes back over the bus ----
// The game copies each list whole (1.9 MB together), and reads as many hits as the counter in front says. The parcel copies the usual number twice over; should there be more, the rest
// comes with a second parcel before the game is told.
struct ListKeep {
    u32 peak = 0; ///< the most hits lately
};
std::map<u64, u64> list_sizes; ///< (the question's thread) sizes HitBytes does not know, how often
std::unordered_map<u64, ListKeep> list_keep; ///< (the question's thread) by where the game reads the list
std::atomic<u64> c_short{0}, c_short_bytes{0}, c_short_whole_bytes{0}, c_short_more{0}, c_list_unknown{0}, c_hits_most{0};
u64 HitBytes(u64 list_bytes) { // (01c4c570 reads up to 0x400 rays' hits, 0x2000 boxes' hits, 0x1000 of the followed points')
    return list_bytes == 0x400 * 0x70 ? 0x70 : list_bytes == 0x2000 * 0x90 || list_bytes == 0x1000 * 0x90 ? 0x90 : 0;
}
u32 HitsIn(const Rec::AnswerPart& part) {
    return static_cast<u32>(std::min<u64>(*reinterpret_cast<const volatile u32*>(part.counter), part.bytes / part.stride));
}
/// What the parcel left out of the lists: `all`, or as much as there are hits. False: nothing
bool CopyRest(bool all) {
    bool any = false;
    for (const Rec::AnswerPart& part : t_rec->answer_parts) {
        const u64 upto = part.stride == 0 ? 0 : all ? part.bytes : HitsIn(part) * part.stride;
        if (upto <= part.now) {
            continue;
        }
        const vk::CommandBuffer cmd = Begin();
        if (!any) {
            FullBarrierLocked(cmd);
        }
        cmd.copyBuffer(part.from, part.to, vk::BufferCopy{part.from_offset + part.now, part.to_offset + part.now, upto - part.now});
        t_rec->current_has_work = any = true;
    }
    return any;
}
// ---- check: the question worked out twice ----
OwnedBuffer check_buffer;
constexpr u64 CheckBytes = 8ull << 20;
std::atomic<u64> c_check_questions{0}, c_check_lists{0}, c_check_hits{0}, c_check_other_order{0}, c_check_wrong{0};
void CheckRunAgain(std::vector<std::unique_ptr<Job>>& jobs) {
    if (check_buffer.buffer == VK_NULL_HANDLE && !MakeBuffer(CheckBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, check_buffer)) {
        return;
    }
    const std::vector<Rec::AnswerPart> parts = t_rec->answer_parts;
    FullBarrierLocked(Begin());
    u64 at = 0;
    for (const Rec::AnswerPart& part : parts) {
        if (at + part.now <= CheckBytes) {
            Begin().copyBuffer(part.to, vk::Buffer{check_buffer.buffer}, vk::BufferCopy{part.to_offset, at, part.now});
        }
        at += (part.now + 63) & ~63ull;
    }
    t_rec->second_run = true;
    for (std::unique_ptr<Job>& job : jobs) {
        FullBarrierLocked(Begin());
        RunJob(*job);
    }
    t_rec->second_run = false;
}
void CheckCompare() {
    c_check_questions.fetch_add(1, std::memory_order_relaxed);
    u64 at = 0;
    std::unordered_map<u64, u32> counts; // the first run's
    for (const Rec::AnswerPart& part : t_rec->answer_parts) {
        const u64 mine = at;
        at += (part.now + 63) & ~63ull;
        if (at > CheckBytes || part.host == 0) {
            continue;
        }
        const u8 *first = static_cast<const u8*>(check_buffer.mapped) + mine, *second = reinterpret_cast<const u8*>(part.host);
        if (part.is_counter) {
            std::memcpy(&counts[part.host], first, 4);
            continue;
        }
        if (part.stride == 0) {
            continue; // (no count of its own: the points handed from one group to the next)
        }
        const u32 hits = HitsIn(part), before = static_cast<u32>(std::min<u64>(counts[part.counter], part.bytes / part.stride));
        c_check_lists.fetch_add(1, std::memory_order_relaxed), c_check_hits.fetch_add(hits, std::memory_order_relaxed);
        std::vector<std::string_view> a, b;
        const std::string copy(reinterpret_cast<const char*>(first), std::min<u64>(before * part.stride, part.now)); // (the mapped memory is slow to read)
        for (u64 i = 0; i + part.stride <= copy.size(); i += part.stride) {
            a.emplace_back(copy.data() + i, part.stride);
        }
        for (u32 i = 0; i < hits; ++i) {
            b.emplace_back(reinterpret_cast<const char*>(second) + i * part.stride, part.stride);
        }
        const bool same_order = a == b;
        std::sort(a.begin(), a.end()), std::sort(b.begin(), b.end());
        if (a != b && part.now >= hits * part.stride) {
            if (c_check_wrong.fetch_add(1, std::memory_order_relaxed) < 6) {
                u32 other = 0;
                for (const std::string_view& x : a) {
                    other += !std::binary_search(b.begin(), b.end(), x);
                }
                LOG_WARNING(Render_Vulkan, "vkb: the physics question worked out twice: list of {} bytes, {} hits together, {} one after another, {} of the first not in the second", part.bytes, before, hits, other);
            }
        } else if (!same_order) {
            c_check_other_order.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
/// The question's parcel. The resolver opens it, hands its jobs over one by one (Come) and sends it off (Go); the question's thread records them as they come, sends the parcel and waits for
/// the card. One at a time: the next is opened when this one is on the queue.
struct Express {
    struct Coming {
        std::unique_ptr<Job> job;
        bool wait_first; ///< work on the card has to be over before it
    };
    std::mutex m;
    std::vector<Coming> coming;
    bool go = false;
    std::function<void()> told; ///< null: the rest of the question goes the usual way, behind this parcel, and the game is told then
    Core::AnswerTrace::Asked* asked = nullptr;
    u64 value = 0, cover = 0, from = 0;
    u32 jobs_ahead = 0; ///< in `cover`, in front of the question
    u32 pass = 0;       ///< Went::pass
    std::atomic<u32> news{0};       ///< (counted under m, so that a sleeper misses none)
    std::condition_variable called; ///< news came
    Rec rec, lane_rec;              ///< for the graphics queue; for the question's own (a command pool belongs to one kind of queue)
    bool lane = false;              ///< the open parcel goes over the question's own queue
    u64 need = 0;                   ///< it waits on the card for the submissions up to this one
} express;
std::atomic<u64> c_present_gave_way{0}, c_present_gave_up{0};
std::atomic<bool> express_thread_started{false}, express_soon{false}; ///< soon: the game has begun to ask (QuestionSoon), no job of it has arrived
std::atomic<u64> c_woken_early{0}, c_ready_used{0};
std::atomic<u64> c_early_jobs{0}, c_early_waits{0}, c_early_rest{0}, c_early_whole{0}, c_early_given_up{0}, c_watched{0}, c_slept{0};
void ExpressNews() {
    {
        std::scoped_lock lock{express.m};
        express.news.fetch_add(1, std::memory_order_release);
    }
    express.called.notify_one();
}
void EarlyTooLong();
/// Until something new came: a short look, then asleep. While a parcel is open the next job is a few microseconds away; one that stays open is given up after 0.1 s here, by the
/// thread it belongs to (the resolver looks too, but sleeps when no jobs come, and none come while everybody waits for the parcel)
void ExpressSleep(u32 seen, bool open) {
    // (soon: one spin only, the flag is taken down here; a game that asks nothing costs that once)
    for (u32 i = 0, n = open || express_soon.exchange(false) ? Core::TestDelay::QuestionSpin() : 0u; i < n; ++i) {
        if (express.news.load(std::memory_order_acquire) != seen) {
            return;
        }
        _mm_pause();
    }
    std::unique_lock lock{express.m};
    const auto came = [seen] { return express.news.load(std::memory_order_acquire) != seen; };
    while (open && !came() && express_cover.load(std::memory_order_acquire) != 0) {
        // woken by the news; the time limit is for the look at the clock only. (No sleep_for of a fraction of a millisecond here: on Windows that is 1 ms and more, the answer came late)
        if (!express.called.wait_for(lock, std::chrono::milliseconds(20), came)) {
            lock.unlock();
            EarlyTooLong();
            lock.lock();
        }
    }
    express.called.wait(lock, came);
}
/// The card has done the parcel: watched for up to a millisecond (QuestionWatch), else asleep. False: the device is lost
bool ExpressDone(u64 value) {
    const vk::Device device = instance->GetDevice();
    const vk::Semaphore done = t_rec->lane ? lane_timeline : express_timeline;
    if ((Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionWatch) != 0) {
        const u64 until = RecNs() + 1'000'000;
        do {
            if (device.getSemaphoreCounterValue(done).value >= value) {
                c_watched.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            for (u32 i = 0; i < 32; ++i) {
                _mm_pause();
            }
        } while (RecNs() < until);
    }
    c_slept.fetch_add(1, std::memory_order_relaxed);
    while (device.getSemaphoreCounterValue(done).value < value) {
        const vk::SemaphoreWaitInfo wait{.semaphoreCount = 1, .pSemaphores = &done, .pValues = &value};
        if (device.waitSemaphores(wait, 100'000'000ull) == vk::Result::eErrorDeviceLost) {
            LOG_ERROR(Render_Vulkan, "vkb: device lost while waiting for the physics question");
            return false;
        }
    }
    return true;
}
void ExpressThread() {
    Common::SetCurrentThreadName("vkb:Question");
    on_recorder = true;
    t_rec = &express.rec;
    express.rec.express = express.lane_rec.express = express.lane_rec.lane = true;
    std::deque<Went> went; // checked when what they passed is on the queue
    std::vector<Express::Coming> mine;
    std::vector<std::unique_ptr<Job>> kept; // (check)
    u64 longest = 0, which = 0, n = 0, first_begin = 0;
    for (;;) {
        const u32 seen = express.news.load(std::memory_order_acquire);
        bool go = false;
        std::function<void()> told;
        Went passed;
        {
            std::scoped_lock lock{express.m};
            mine.swap(express.coming);
            if (n == 0) { // (a new parcel)
                t_rec = express.lane ? &express.lane_rec : &express.rec;
            }
            t_rec->value = express.value;
            if (express.go) { // (with the last jobs: everything is here)
                go = true, express.go = false;
                told = std::move(express.told), express.told = nullptr;
                t_rec->asked = express.asked, t_rec->need = express.need;
                passed.from = express.from, passed.cover = express.cover, passed.jobs = express.jobs_ahead, passed.pass = express.pass;
            }
        }
        if (mine.empty() && !go) {
            ExpressSleep(seen, n != 0);
            continue;
        }
        const bool timed = Core::AnswerTrace::On();
        if (go && t_rec->asked != nullptr) {
            t_rec->asked->popped.store(Core::AnswerTrace::NowNs());
        }
        if (!mine.empty()) {
            express_soon.store(false, std::memory_order_relaxed);
        }
        for (Express::Coming& c : mine) {
            const u64 t0 = timed ? Core::AnswerTrace::NowNs() : 0;
            if (n == 0) {
                t_rec->quiet_front = !c.wait_first;
                first_begin = 0;
                if (std::exchange(t_rec->ready, false)) {
                    c_ready_used.fetch_add(1, std::memory_order_relaxed);
                    if (c.wait_first) {
                        FullBarrierLocked(t_rec->current);
                    }
                } else if (t0 != 0) {
                    (void)Begin();
                    first_begin = Core::AnswerTrace::NowNs() - t0;
                }
            } else if (c.wait_first) {
                FullBarrierLocked(Begin());
                c_early_waits.fetch_add(1, std::memory_order_relaxed);
            }
            RunJob(*c.job);
            if (Core::TestDelay::QuestionCheck()) [[unlikely]] {
                kept.push_back(std::move(c.job));
            }
            if (t0 != 0) {
                if (const u64 t = Core::AnswerTrace::NowNs() - t0; t > longest) {
                    longest = t, which = n;
                }
            }
            ++n;
        }
        mine.clear();
        if (!go) {
            continue;
        }
        if (t_rec->asked != nullptr) {
            t_rec->asked->before.store(Core::AnswerTrace::NowNs()), t_rec->asked->longest.store(longest), t_rec->asked->longest_job.store(which), t_rec->asked->first_begin.store(first_begin);
        }
        const bool check = told != nullptr && !kept.empty() && kept.size() == n;
        longest = 0, which = 0, n = 0;
        if (!t_rec->late_copies.empty()) {
            RecordLateCopies(); // (the last group's, and what no barrier came for)
        }
        if (told == nullptr) {
            (void)CopyRest(true); // (nobody looks at the counts before the game reads)
        } else if (check) [[unlikely]] {
            CheckRunAgain(kept);
        }
        (void)SubmitLocked();
        t_rec->quiet_front = false;
        if (told != nullptr) {
            if (!ExpressDone(t_rec->express_value)) {
                return;
            }
            if (check) [[unlikely]] {
                CheckCompare();
            } else if (CopyRest(false)) {
                c_short_more.fetch_add(1, std::memory_order_relaxed);
                (void)SubmitLocked();
                if (!ExpressDone(t_rec->express_value)) {
                    return;
                }
            }
            for (const Rec::AnswerPart& part : t_rec->answer_parts) {
                if (part.stride != 0) {
                    const u32 hits = HitsIn(part);
                    u32& peak = list_keep[part.host].peak;
                    peak = std::max(hits, peak - (peak + 63) / 64);
                    if (hits > c_hits_most.load(std::memory_order_relaxed)) {
                        c_hits_most.store(hits, std::memory_order_relaxed);
                    }
                }
            }
            if (t_rec->asked != nullptr) {
                t_rec->asked->done.store(Core::AnswerTrace::NowNs());
            }
            told();
        }
        t_rec->asked = nullptr;
        t_rec->answer_parts.clear(), t_rec->last_counter = 0;
        kept.clear();
        passed.uses = std::move(t_rec->question_uses);
        t_rec->question_uses.clear();
        went.push_back(std::move(passed));
        if ((Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionReady) != 0 && !t_rec->current) {
            t_rec->quiet_front = true; // (the first job puts the barrier there if it has to wait)
            t_rec->ready = true;
            (void)Begin();
        }
        while (!went.empty()) {
            if (Went& q = went.front(); q.pass != 0) { // (the check looks as far as the work the go passed, run and all)
                const u64 end = pass_end[q.pass % pass_end.size()].load(std::memory_order_acquire);
                if (end == 0) {
                    break;
                }
                q.cover = end >> 24, q.jobs = static_cast<u32>(end & 0xffffff), q.pass = 0;
            }
            if (last_value.load(std::memory_order_acquire) < went.front().cover) {
                break;
            }
            CheckOvertaken(went.front());
            went.pop_front();
        }
    }
}
bool Refused(First why) {
    c_first[static_cast<size_t>(why)].fetch_add(1, std::memory_order_relaxed);
    return false;
}
} // namespace
namespace {
// (the resolver's)
bool express_open = false;  ///< a parcel takes the question's jobs while the game still makes them
bool express_lane = false;  ///< it goes over the question's own queue
std::atomic<u64> c_lane{0};
bool express_quiet = false; ///< nothing in it waits for work on the card so far
u64 express_waited = 0;     ///< its jobs from here on wait for everything up to this submission
u32 express_jobs = 0;
bool RightKind(const Job& job) {
    const Work w = job.work;
    return job.mark == 0 && job.locked && job.transitions.empty() && (w == Work::Dispatch || w == Work::CopyBuffer || w == Work::CopyGds || w == Work::Fill);
}
/// May a parcel be opened now?
First MayOpen() {
    if (!Core::TestDelay::QuestionFirst() || !on_recorder || t_rec != &shared_rec || Recorders() <= 1 || !CallOrder()) {
        return First::Off;
    }
    if (express_cover.load(std::memory_order_acquire) != 0) {
        return First::StillOpen;
    }
    const u64 last = last_value.load(std::memory_order_acquire);
    if (question_after_physics > last) {
        return First::PhysicsAhead;
    }
    if (question_after_wait > last) {
        return First::WaitMark;
    }
    if (uploads_made.load(std::memory_order_relaxed) != uploads_sent.load(std::memory_order_acquire)) {
        return First::UploadAhead;
    }
    return First::Went;
}
bool Shy() {
    if (const u32 shy = question_shy.load(std::memory_order_relaxed); shy != 0) {
        question_shy.store(shy - 1, std::memory_order_relaxed);
        return true;
    }
    return false;
}
/// The work the question needs: older physics work, the signal of a wait it made, first contents of buffers. The newest submission with any of it
u64 NeedsUpTo() {
    return std::max({question_after_physics, question_after_wait, uploads_last.load(std::memory_order_acquire)});
}
void OpenExpress() {
    static std::once_flag started;
    std::call_once(started, [] {
        const vk::SemaphoreTypeCreateInfo type{.semaphoreType = vk::SemaphoreType::eTimeline, .initialValue = 0};
        express_timeline = instance->GetDevice().createSemaphore({.pNext = &type}).value;
        lane_timeline = instance->GetDevice().createSemaphore({.pNext = &type}).value;
        std::thread{ExpressThread}.detach();
        express_thread_started.store(true, std::memory_order_release);
    });
    // it counts as part of the submission that is open now or comes next: that one waits until the parcel is on the queue, so when it is done the parcel is too
    const u64 value = open_worker != nullptr ? open_value : next_value.load(std::memory_order_relaxed) + 1; // (only this thread opens submissions)
    {
        std::scoped_lock lock{express.m};
        express.value = value;
        // (first contents still on their way in the upload batch: that one has no number of the stream, the graphics queue's order is needed)
        express.lane = express_lane = (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionLane) != 0 && instance->HasQuestionQueue() && Upload::Done();
        express.need = 0;
    }
    c_lane += express_lane;
    express_quiet = true, express_waited = 0, express_jobs = 0;
    express_opened_ns.store(RecNs(), std::memory_order_relaxed);
    express_cover.store(value, std::memory_order_release);
}
/// `job` is the next of the open parcel
void Come(std::unique_ptr<Job> job) {
    bool wait = false;
    const u64 needs = NeedsUpTo();
    if (express_lane) {
        // (a semaphore, not a barrier: Go hands `needs` over)
    } else if ((Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionNoWait) == 0) {
        wait = express_jobs == 0; // (as every command buffer: for everything on the card)
    } else if (needs > express_waited || express_jobs == 0) {
        wait = needs > CompletedValue() || (express_jobs == 0 && !Upload::Done());
        express_waited = needs;
    }
    express_quiet &= !wait;
    ++express_jobs;
    {
        std::scoped_lock lock{express.m};
        express.coming.push_back({std::move(job), wait});
    }
    ExpressNews();
}
/// The parcel goes to the card. `told` null: only a part of the question is in it
void Go(std::function<void()> told, void* asked) {
    {
        std::scoped_lock lock{express.m};
        express.need = express_lane ? NeedsUpTo() : 0;
        express.told = std::move(told), express.asked = static_cast<Core::AnswerTrace::Asked*>(asked);
        // what it passes: all that is not on the queue yet; without a wait at its front also what the card has not done yet
        express.from = express_quiet ? std::min(CompletedValue(), last_value.load(std::memory_order_acquire)) : last_value.load(std::memory_order_acquire);
        express.cover = open_worker != nullptr ? open_value : next_value.load(std::memory_order_relaxed) + 1, express.jobs_ahead = open_worker != nullptr ? open_items : 0;
        express.pass = 0;
        if (going_past) {
            express.pass = ++passes, went_past = true;
            pass_end[passes % pass_end.size()].store(0, std::memory_order_release);
        }
        express.go = true;
    }
    c_first_jobs.fetch_add(express_jobs, std::memory_order_relaxed);
    ExpressNews();
}
bool ExpressOpen() {
    return express_open;
}
/// (the resolver, a job of the question as it comes, QuestionEarly) True: it is in the parcel, being recorded. False: the usual way, held until the game's submit
bool TakeEarly(std::unique_ptr<Job>& job) {
    if (!express_open) {
        if ((Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionEarly) == 0 || held_count[QuestionQueue] != 0 || !RightKind(*job) || MayOpen() != First::Went || question_shy.load(std::memory_order_relaxed) != 0) {
            return false;
        }
        OpenExpress();
        express_open = true;
    } else if (held_question != 0 || !RightKind(*job) || uploads_made.load(std::memory_order_relaxed) != uploads_sent.load(std::memory_order_acquire) ||
               question_after_wait > last_value.load(std::memory_order_acquire)) {
        ++held_question; // this one and all behind it
        return false;
    }
    c_early_jobs.fetch_add(1, std::memory_order_relaxed);
    Come(std::move(job));
    return true;
}
std::atomic<u64> c_runs_passed_jobs{0}, c_runs_passed_goes{0}, c_runs_passed_unlocked{0}, c_runs_passed_copies{0};
/// why the look behind a run ended: [0 work of no queue that does not say what it writes, or writes what physics work uses, 1 a wait mark or a question job the parcel
/// does not take, 2 the run keeps its order]; of [0] by kind of work
std::array<std::atomic<u64>, 3> c_runs_stops{};
std::array<std::atomic<u64>, WorkKinds> c_runs_stop_kinds{};
std::atomic<u64> c_runs_stop_used{0}; ///< of [0]: it said what it writes, and physics work uses that
void PassRun(const Splice& run, size_t& at, bool& stopped) {
    const auto stop = [&](u32 why) {
        stopped = true;
        c_runs_stops[why].fetch_add(1, std::memory_order_relaxed);
    };
    while (!stopped) {
        if (at == ahead.size()) {
            Job* const j = QueuePop();
            if (j == nullptr) {
                return;
            }
            ahead.push_back(j);
        }
        Job* const j = ahead[at];
        if (j == nullptr) {
            ++at;
            continue;
        }
        if (run.keep_order.load(std::memory_order_relaxed)) {
            return stop(2);
        }
        bool take = false;
        if (j->splice) { // picture work made elsewhere: it stays behind, unless it has some of the question in it
            if (static_cast<Splice*>(j)->keep_order.load(std::memory_order_relaxed)) {
                return stop(2);
            }
        } else if (j->past_runners) { // the go (question_ways 512): only when all of the question is in the parcel
            if (!express_open || held_question != 0 || !j->transitions.empty()) {
                return stop(1);
            }
            take = true;
            c_runs_passed_goes.fetch_add(1, std::memory_order_relaxed);
        } else if (j->queue == QuestionQueue && (j->locked || j->mark != 0)) {
            if (j->mark == MarkSignal && express_open) {
                take = true; // (held with the parcel: Hold)
            } else if (j->mark == 0 && RightKind(*j) &&
                       (express_open ? held_question == 0 && uploads_made.load(std::memory_order_relaxed) == uploads_sent.load(std::memory_order_acquire) &&
                                           question_after_wait <= last_value.load(std::memory_order_acquire)
                                     : (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionEarly) != 0 && held_count[QuestionQueue] == 0 && MayOpen() == First::Went &&
                                           question_shy.load(std::memory_order_relaxed) == 0)) {
                take = true;
                c_runs_passed_jobs.fetch_add(1, std::memory_order_relaxed);
            } else {
                return stop(1);
            }
        } else if (!j->locked && j->mark == 0) {
            // a delete, the objects tick, a submit of the picture: the question passes it, as its go passes what is being prepared (512). What it frees is freed later
            c_runs_passed_unlocked.fetch_add(1, std::memory_order_relaxed);
        } else if (j->mark == 0 && !Holds(*j)) {
            // a copy of no queue: the question passes it where it goes to memory physics work does not use (the parcel is in front of the unsent copy either way)
            const u32 bit = j->writes != 0 ? QuestionBit(j->writes) : 0;
            const bool used = j->writes != 0 && (question_buffers[bit >> 6].load(std::memory_order_relaxed) & (1ull << (bit & 63))) != 0;
            if (j->writes == 0 || used) {
                c_runs_stop_kinds[std::min<u32>(static_cast<u32>(j->work), static_cast<u32>(Work::Count) - 1)].fetch_add(1, std::memory_order_relaxed);
                c_runs_stop_used.fetch_add(used ? 1 : 0, std::memory_order_relaxed);
                return stop(0);
            }
            c_runs_passed_copies.fetch_add(1, std::memory_order_relaxed);
        } // (else: a game queue's work or mark, held or in line: the parcel is in front of it anyway)
        if (!take) {
            ++at;
            continue;
        }
        ahead.erase(ahead.begin() + static_cast<std::ptrdiff_t>(at));
        queue_size.fetch_sub(1, std::memory_order_seq_cst);
        const bool go = j->past_runners;
        going_past = go, went_past = false;
        Resolve(std::unique_ptr<Job>{j});
        going_past = false;
        if (std::exchange(went_past, false)) { // what was left behind the run is in front of the go: its end is marked here
            ahead.insert(ahead.begin() + static_cast<std::ptrdiff_t>(at), nullptr);
            ++at;
        }
        stopped = go; // (behind the go nothing of this question is left)
    }
}
/// (the resolver now and then, and the parcel's own thread) The game stopped in the middle of its question: the picture does not wait for it for ever
void EarlyTooLong() {
    u64 opened = express_opened_ns.load(std::memory_order_relaxed);
    if (express_cover.load(std::memory_order_acquire) != 0 && RecNs() - opened > 100'000'000 && opened != ~0ull >> 1 && express_opened_ns.compare_exchange_strong(opened, ~0ull >> 1)) { // (one of them)
        express_cover.store(0, std::memory_order_release);
        express_cover.notify_all();
        if (c_early_given_up.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_WARNING(Render_Vulkan, "vkb: the game has not sent its physics question 0.1 s after it began it: the picture goes on");
        }
    }
}
} // namespace
bool AskGo(u32 queue, const std::function<void()>& told, void* asked) {
    if (queue != QuestionQueue || !express_open || held_question != 0) {
        return false;
    }
    express_open = false;
    Go(told, asked);
    c_early_whole.fetch_add(1, std::memory_order_relaxed), c_first[static_cast<size_t>(First::Went)].fetch_add(1, std::memory_order_relaxed);
    return true;
}
u64 QueuedJobs() {
    return queue_size.load(std::memory_order_relaxed);
}
bool AskFirst(u32 queue, std::function<void()> told, void* asked) {
    if (queue != QuestionQueue) {
        return false;
    }
    if (express_open) { // its jobs are in the parcel already, all or the first ones
        const bool whole = held_question == 0;
        express_open = false, held_question = 0;
        Go(whole ? std::move(told) : nullptr, asked);
        (whole ? c_early_whole : c_early_rest).fetch_add(1, std::memory_order_relaxed);
        if (!whole) {
            return Refused(First::OtherKind);
        }
        c_first[static_cast<size_t>(First::Went)].fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    if (const First may = MayOpen(); may != First::Went) {
        return Refused(may);
    }
    if (Shy()) {
        return Refused(First::Shy);
    }
    size_t jobs = 0;
    bool unmarked = false; // work of no game queue behind the question's first job: whose it is nobody says
    for (const Held& h : held) {
        if (h.job->queue != QuestionQueue) {
            unmarked |= h.job->queue > 64 && h.job->locked;
            continue;
        }
        if (h.job->mark == MarkWait) {
            return Refused(First::WaitMark);
        }
        if (h.job->mark != 0) {
            continue;
        }
        if (h.seq != 0 || !RightKind(*h.job)) {
            return Refused(First::OtherKind);
        }
        if (unmarked) {
            return Refused(First::Unmarked);
        }
        ++jobs;
    }
    if (jobs == 0) {
        return Refused(First::Nothing);
    }
    OpenExpress();
    std::deque<Held> keep;
    for (Held& h : held) {
        if (h.job->queue == QuestionQueue && h.job->mark == 0) {
            Forget(*h.job);
            Come(std::move(h.job));
        } else {
            keep.push_back(std::move(h));
        }
    }
    held.swap(keep);
    c_released.fetch_add(jobs, std::memory_order_relaxed);
    Go(std::move(told), asked);
    c_first[static_cast<size_t>(First::Went)].fetch_add(1, std::memory_order_relaxed);
    return true;
}
u64 AnswerCopy(bool counter, vk::Buffer from, u64 from_offset, vk::Buffer to, u64 to_offset, u64 bytes, u64 host) {
    if (!t_rec->express || t_rec->second_run) {
        return bytes;
    }
    const u64 count_at = counter ? 0 : std::exchange(t_rec->last_counter, 0);
    if (counter) {
        t_rec->last_counter = bytes == 4 ? host : 0;
    }
    const u64 stride = count_at != 0 && host != 0 ? HitBytes(bytes) : 0;
    u64 now = bytes;
    if (count_at != 0 && stride == 0) {
        c_list_unknown.fetch_add(1, std::memory_order_relaxed);
        list_sizes[bytes] += 1;
    }
    if (stride != 0 && (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionShort) != 0) {
        now = std::min(bytes, stride * std::max(256u, 2 * list_keep[host].peak));
        c_short.fetch_add(1, std::memory_order_relaxed), c_short_bytes.fetch_add(now, std::memory_order_relaxed), c_short_whole_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    t_rec->answer_parts.push_back({from, to, from_offset, to_offset, bytes, now, host, count_at, stride, counter});
    return now;
}
void QuestionSoon() {
    if ((Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionWake) == 0 || !express_thread_started.load(std::memory_order_acquire) || !Core::TestDelay::QuestionFirst() ||
        express_cover.load(std::memory_order_acquire) != 0) {
        return;
    }
    express_soon.store(true);
    c_woken_early.fetch_add(1, std::memory_order_relaxed);
    ExpressNews();
}
void LetQuestionGo() {
    if (express_cover.load(std::memory_order_acquire) == 0 || (Core::TestDelay::QuestionWays() & Core::TestDelay::PresentGivesWay) == 0) {
        return;
    }
    const u64 until = RecNs() + 300'000;
    while (express_cover.load(std::memory_order_acquire) != 0) {
        if (RecNs() > until) {
            c_present_gave_up.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        _mm_pause();
    }
    c_present_gave_way.fetch_add(1, std::memory_order_relaxed);
}
nlohmann::json QuestionReport() {
    constexpr const char* Names[] = {"went_first", "switch_off", "one_before_still_open", "physics_work_ahead", "first_upload_ahead", "wait_mark", "other_kind_of_work", "no_physics_work", "after_a_shared_write", "work_without_a_queue_between"};
    nlohmann::json j = nlohmann::json::object();
    for (size_t i = 0; i < c_first.size(); ++i) {
        j[Names[i]] = c_first[i].load();
    }
    j["short_copies"] = {{"lists", c_short.load()}, {"bytes", c_short_bytes.load()}, {"whole", c_short_whole_bytes.load()}, {"had_to_fetch_more", c_short_more.load()}, {"lists_of_unknown_size", c_list_unknown.load()}, {"most_hits", c_hits_most.load()}};
    for (const auto& [bytes, n] : std::map<u64, u64>(list_sizes)) { // (a debug look at another thread's list: it stops growing after the first questions)
        j["short_copies"]["unknown"][std::to_string(bytes)] = n;
    }
    j["check"] = {{"questions", c_check_questions.load()}, {"lists", c_check_lists.load()}, {"hits", c_check_hits.load()}, {"other_order", c_check_other_order.load()}, {"wrong", c_check_wrong.load()}};
    j["ran_together"] = c_together.load(), j["present_gave_way"] = c_present_gave_way.load(), j["present_gave_up"] = c_present_gave_up.load();
    j["over_its_own_queue"] = c_lane.load(), j["woken_early"] = c_woken_early.load(), j["late_copies"] = {{"held", c_late_held.load()}, {"beside_a_group", c_late_beside.load()}, {"forced", c_late_forced.load()}}, j["opened_ahead"] = c_ready_used.load();
    j["early"] = {{"jobs", c_early_jobs.load()}, {"whole_questions", c_early_whole.load()}, {"part_of_a_question", c_early_rest.load()}, {"waits_inside", c_early_waits.load()}, {"given_up", c_early_given_up.load()}, {"watched", c_watched.load()}, {"slept", c_slept.load()}};
    j["past_runs"] = {{"jobs", c_runs_passed_jobs.load()}, {"goes", c_runs_passed_goes.load()}, {"unlocked_passed", c_runs_passed_unlocked.load()}, {"copies_passed", c_runs_passed_copies.load()},
                      {"stopped_at_copy_or_no_queue", c_runs_stops[0].load()}, {"of_them_physics_uses_it", c_runs_stop_used.load()},
                      {"stopped_at_question_work", c_runs_stops[1].load()}, {"stopped_at_a_run_to_keep", c_runs_stops[2].load()}};
    for (size_t k = 0; k < WorkKinds; ++k) {
        if (const u64 n = c_runs_stop_kinds[k].load(); n != 0) {
            j["past_runs"]["stopped_at"][WorkNames[k]] = n;
        }
    }
    j["jobs"] = c_first_jobs.load(), j["submissions_passed_and_checked"] = c_overtaken.load(), j["shared_memory_found"] = c_watched_hits.load(), j["submissions_not_checked"] = c_unchecked.load(), j["uses_compared"] = c_passed_uses[0].load(), j["in_the_same_buffer"] = c_passed_uses[1].load(), j["uses_behind_the_question"] = c_passed_uses[2].load(), j["first_uploads"] = {uploads_made.load(), uploads_sent.load()};
    return j;
}
namespace {
struct PendingDone {
    u32 queue;
    u64 seq;
    std::function<void(u64)> done;
};
std::mutex done_mutex;
std::deque<PendingDone> pending_dones; ///< in the order of their submits
/// The `done`s run one at a time: they touch the submit bookkeeping of native_vkb.cpp, which the game's submits ran on one thread before. On the recorder paths every
/// submit runs on the resolver (or the single recorder); on the direct path (TLG_VKB_RECORDER=0) a deferred one can run on another engine thread's submit.
std::mutex done_run_mutex;
} // namespace
void SubmitQueue(u32 queue, std::function<void(u64)> done) {
    if (queue > 64 || (!ReleaseAtSubmitOn() && [] { // (the switch went to 0 live: a submit that still waits is completed below, or nothing ever would)
            std::scoped_lock lock{done_mutex};
            return pending_dones.empty();
        }())) {
        done(Submit(queue));
        return;
    }
    Snapshot snap{};
    if (Recorders() > 1 && open_worker != nullptr) {
        WantValue(open_value); // (the game hears of its end)
    }
    const u64 value = SubmitImpl(queue, &snap);
    std::vector<std::function<void(u64)>> ready;
    {
        std::scoped_lock lock{done_mutex};
        pending_dones.push_back({queue, snap.seq, std::move(done)});
        for (auto it = pending_dones.begin(); it != pending_dones.end();) {
            if (it->seq >= snap.oldest_waiting[it->queue]) { // part of that submit's work still waits behind another queue's signal
                ++it;
                continue;
            }
            ready.push_back(std::move(it->done));
            it = pending_dones.erase(it);
        }
        if (!pending_dones.empty() && pending_dones.back().queue == queue && pending_dones.back().seq == snap.seq) {
            c_done_later.fetch_add(1, std::memory_order_relaxed);
        }
        if (pending_dones.size() > c_done_later_most_jobs.load(std::memory_order_relaxed)) {
            c_done_later_most_jobs.store(pending_dones.size(), std::memory_order_relaxed);
        }
    }
    std::scoped_lock run_lock{done_run_mutex};
    for (std::function<void(u64)>& d : ready) {
        d(value);
    }
}
namespace {
void NoteMark(u32 queue, u64 label, u8 mark) {
    if (!ReleaseAtSubmitOn() || !Ready() || queue > 64 || label == 0) {
        return;
    }
    auto job = std::make_unique<MarkJob>();
    job->locked = false;
    job->queue = static_cast<u8>(queue);
    job->mark = mark;
    job->label = label & 0xfffffffffffcull; // the label's dword pair (as the async census keys it)
    Enqueue(std::move(job));
}
} // namespace
std::pair<double, double> StepClock();
nlohmann::json StepList(u32 ms, bool every) {
    {
        const std::scoped_lock lock{StepTrace::m};
        StepTrace::parts.clear();
    }
    StepTrace::every.store(every, std::memory_order_relaxed);
    StepTrace::on.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp(ms, 10u, 500u)));
    StepTrace::on.store(false, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(400)); // (open command buffers end, the card is done)
    const std::pair<double, double> clock = StepClock(); // (the card's and the processor's clock at one moment, us)
    const std::scoped_lock lock{StepTrace::m};
    nlohmann::json out = nlohmann::json::array();
    std::set<u64> handles;
    for (StepTrace::Part& p : StepTrace::parts) {
        std::vector<u64> t(p.marks);
        const bool read = p.marks == 0 || instance->GetDevice().getQueryPoolResults(p.pool, 0, p.marks, t.size() * 8, t.data(), 8, vk::QueryResultFlagBits::e64) == vk::Result::eSuccess;
        const auto at = [&](u32 i) { return read && i < t.size() ? static_cast<double>(t[i]) * stamp_period_ns / 1000.0 : -1.0; };
        nlohmann::json steps = nlohmann::json::array();
        for (const StepTrace::Step& s : p.steps) {
            nlohmann::json uses = nlohmann::json::array();
            for (const Use& u : s.uses) {
                if (u.handle != 0) {
                    uses.push_back({u.handle, u.begin, u.end == ~0ull ? 0ull : u.end, u.write});
                    handles.insert(u.handle);
                }
            }
            steps.push_back({s.work, s.queue, s.waits, fmt::format("{:x}", s.tag), s.weight, s.flags, s.pass, s.width, s.height, s.colors, s.depth, at(s.first), at(s.free), at(s.last), uses});
        }
        out.push_back({{"value", p.value}, {"lane", p.lane}, {"read", read}, {"sent", clock.first + static_cast<double>(p.sent) / 1000.0 - clock.second}, {"after", p.after}, {"side", p.side}, {"steps", std::move(steps)}});
        instance->GetDevice().destroyQueryPool(p.pool);
    }
    StepTrace::parts.clear();
    nlohmann::json names = nlohmann::json::object();
    for (const u64 h : handles) {
        names[fmt::format("{}", h)] = h == reinterpret_cast<u64>(ring_buffer.buffer)   ? std::string("upload ring")
                                      : h == reinterpret_cast<u64>(gds_buffer.buffer)  ? std::string("counters (GDS)")
                                      : h == reinterpret_cast<u64>(null_buffer.buffer) ? std::string("nothing (null)")
                                                                                        : Core::Vkb::DescribeHandle(h);
    }
    return {{"step", "work queue waits shader weight flags pass width height colors depth first free last uses[handle begin end write]"}, {"parts", std::move(out)}, {"names", std::move(names)}};
}
void NoteSignal(u32 queue, u64 label) {
    NoteMark(queue, label, MarkSignal);
}
void NoteWait(u32 queue, u64 label) {
    NoteMark(queue, label, MarkWait);
}
namespace {
void AsideNote(u8 mark, u64 label) {
    auto job = std::make_unique<MarkJob>();
    job->locked = false;
    job->queue = Core::Vkb::NoQueue;
    job->mark = mark;
    job->label = label & 0xfffffffffffcull;
    Enqueue(std::move(job));
}
} // namespace
bool EffectsBegin() {
    if (!Core::TestDelay::PostQueue() || !Ready() || !instance->HasEffectsQueue() || Recorders() <= 1 || !CallOrder() || Core::Vkb::Aa::On() || Core::Vkb::Aa::FgInputsWanted() || Core::Vkb::Aa::SwitchDue()) {
        return false; // (the anti-aliasing and the upscalers run in the middle of this stage, on the graphics queue)
    }
    AsideNote(MarkAsideBegin, 0);
    return true;
}
void EffectsEnd() {
    AsideNote(MarkAsideEnd, 0);
}
void EffectsWait(u64 label) {
    if (SideUsed() || Core::TestDelay::PostQueue()) {
        AsideNote(MarkAsideWait, label);
    }
}
nlohmann::json EffectsReport() {
    return {{"on", Core::TestDelay::PostQueue()}, {"queue", instance != nullptr && instance->HasEffectsQueue()}, {"stages", c_aside_stages.load()}, {"jobs", c_aside_jobs.load()}, {"parcels", c_aside_parcels.load()},
            {"waits", c_aside_waits.load()}, {"breaks", c_aside_breaks.load()}, {"break_kinds", [] { nlohmann::json j = nlohmann::json::array(); for (const auto& n : c_aside_break_kinds) { j.push_back(n.load()); } return j; }()},
            {"last_break_jobs_before_queue_layouts_recorded_writes", {aside_last_break.load() >> 32, aside_last_break.load() >> 16 & 0xffff, aside_last_break.load() >> 8 & 0xff, aside_last_break.load() & 0xff, aside_last_break_writes.load()}}, {"refused", {{"upload_on_its_way", c_aside_refused_upload.load()}, {"held_work_in_front", c_aside_refused_held.load()}}},
            {"nobody_waited", c_aside_late_waits.load()}, {"card_ms", static_cast<double>(sides[0].gpu_ns.load()) / 1e6}, {"card_timed_parcels", sides[0].gpu_timed.load()},
            {"recorder_waited_ms", static_cast<double>(c_aside_cpu_wait_ns.load()) / 1e6}, {"check", {{"on", Core::TestDelay::PostQueueCheck()}, {"pairs", c_aside_checked.load()}, {"meet", c_aside_conflicts.load()}}}};
}

nlohmann::json LanesReport(bool full) {
    const auto list = [](const auto& a) {
        nlohmann::json j = nlohmann::json::array();
        for (const auto& n : a) {
            j.push_back(n.load());
        }
        return j;
    };
    nlohmann::json out{{"on", Lanes::On()}, {"choice", Core::TestDelay::CardAutoJson()}, {"side", list(Lanes::c_side)}, {"main", list(Lanes::c_main)}, {"parcels", c_aside_parcels.load()}, {"waits_main", c_aside_waits.load()},
                       {"cuts_main", Lanes::c_cuts_main.load()}, {"cuts_side", Lanes::c_cuts_side.load()}, {"unsaid", Lanes::c_unsaid.load()}, {"kept_for_uploads", Lanes::c_uploads.load()},
                       {"passes_wait", Lanes::c_passes_wait.load()}, {"looked", Lanes::c_looked.load()}, {"late_wait", Lanes::c_late_wait.load()}, {"new_kind", Lanes::c_new_kind.load()}, {"saved_wait", Lanes::c_saved_wait.load()}, {"together", c_one_go.load()}, {"wave_checked", c_wave_checked.load()}, {"wave_missing", c_wave_missing.load()}, {"planner_ms", static_cast<double>(Lanes::c_ns.load()) / 1e6}, {"side_card_ms", static_cast<double>(sides[0].gpu_ns.load() + sides[1].gpu_ns.load()) / 1e6}, {"parcels_1", sides[0].parcels.load()}, {"parcels_2", sides[1].parcels.load()}, {"waves", c_waves.load()}, {"card_ms_1", static_cast<double>(sides[0].gpu_ns.load()) / 1e6}, {"card_ms_2", static_cast<double>(sides[1].gpu_ns.load()) / 1e6},
                       {"side_card_parcels", sides[0].gpu_timed.load() + sides[1].gpu_timed.load()}, {"submissions", c_r4a_submissions.load()},
                       {"recorder_waited_ms", static_cast<double>(c_aside_cpu_wait_ns.load()) / 1e6}, {"check", {{"on", Core::TestDelay::PostQueueCheck()}, {"pairs", c_aside_checked.load()}, {"meet", c_aside_conflicts.load()}}}};
    if (full) {
        nlohmann::json rows = nlohmann::json::array();
        std::vector<std::pair<u64, std::tuple<u32, u64, u64>>> top;
        {
            std::scoped_lock lock{Lanes::why_mutex};
            for (const auto& [k, n] : Lanes::why) {
                top.push_back({n, k});
            }
            Lanes::why.clear();
        }
        std::ranges::sort(top, std::greater{});
        for (size_t i = 0; i < std::min<size_t>(top.size(), 60); ++i) {
            const auto& [what, program, handle] = top[i].second;
            rows.push_back({top[i].first, what == 0 ? "main waits for side" : what == 1 ? "side waits for main" : "side waits for the other side", fmt::format("{:x}", program), Core::Vkb::DescribeHandle(handle)});
        }
        out["why"] = std::move(rows);
    }
    return out;
}

void Drain() {
    if (!RecorderOn() || on_recorder) {
        return;
    }
    RunBeforeNextJob();
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        const u64 gen = recorder_idle_gen.load(std::memory_order_seq_cst);
        if (queue_size.load(std::memory_order_seq_cst) == 0 && !job_running.load(std::memory_order_seq_cst)) {
            break;
        }
        recorder_idle_gen.wait(gen, std::memory_order_seq_cst);
    }
    if (graphics_waiting.load(std::memory_order_acquire)) {
        c_flip_graphics_waiting.fetch_add(1, std::memory_order_relaxed); // issue 74: the flip's frame still has device context work behind a wait (counted)
    }
    if (Recorders() > 1) { // R4a: and the submissions the resolver closed are on the queue
        const u64 target = closed_value.load(std::memory_order_acquire);
        for (u64 last = last_value.load(std::memory_order_acquire); last < target; last = last_value.load(std::memory_order_acquire)) {
            last_value.wait(last, std::memory_order_acquire);
        }
        for (u32 l = 0; l < SideLanes; ++l) {
            AwaitSideSent(l, sides[l].closed.load(std::memory_order_acquire));
        }
        std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
        SendHeldLocked();
    }
    c_drains.fetch_add(1, std::memory_order_relaxed);
    c_drain_us.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
}

void SendHeld() {
    SendHeldLocked();
}

void Wait(u64 value) {
    if (instance == nullptr || value == 0) {
        return;
    }
    const vk::Device device = instance->GetDevice();
    const auto t0 = std::chrono::steady_clock::now();
    while (device.getSemaphoreCounterValue(timeline).value < value) {
        SendHeldFor(value); // (each round: it may be kept back only after this wait began)
        const vk::SemaphoreWaitInfo wait{.semaphoreCount = 1, .pSemaphores = &timeline, .pValues = &value};
        if (device.waitSemaphores(wait, 100'000'000ull) == vk::Result::eErrorDeviceLost) {
            LOG_ERROR(Render_Vulkan, "vkb: device lost while waiting for the frame stream");
            return;
        }
    }
    for (SideQueue& q : sides) {
        const u64 parcel = q.needs[value % AsideRing].load(std::memory_order_acquire);
        while (parcel != 0 && q.closed.load(std::memory_order_acquire) >= parcel && device.getSemaphoreCounterValue(q.timeline).value < parcel) { // (the parcels that count as part of it)
            const vk::SemaphoreWaitInfo wait{.semaphoreCount = 1, .pSemaphores = &q.timeline, .pValues = &parcel};
            if (device.waitSemaphores(wait, 100'000'000ull) == vk::Result::eErrorDeviceLost) {
                LOG_ERROR(Render_Vulkan, "vkb: device lost while waiting for a side lane");
                return;
            }
        }
    }
    const u64 us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    const u64 ms = us / 1000;
    if (ms > c_wait_ms_max.load(std::memory_order_relaxed)) {
        c_wait_ms_max.store(ms, std::memory_order_relaxed);
    }
    c_waits.fetch_add(1, std::memory_order_relaxed);
    c_wait_us_total.fetch_add(us, std::memory_order_relaxed);
}

std::atomic<u64> g_ring_generation{0};
u64 HostRingGeneration() {
    return g_ring_generation.load(std::memory_order_acquire);
}
Slice HostRing(u64 size, u64 alignment) {
    std::scoped_lock lock{ring_mutex};
    alignment = std::max<u64>(alignment, 16);
    u64 at = (ring_head + alignment - 1) & ~(alignment - 1);
    if (at + size > RingBytes) {
        at = 0;
        c_ring_wraps.fetch_add(1, std::memory_order_relaxed);
        g_ring_generation.fetch_add(1, std::memory_order_release); // R3c: per-thread chunks taken before the wrap are not used further
        Wait(last_value.load(std::memory_order_relaxed)); // V4f: frames may still be on the GPU; the ring's start is reused only after they are done (a wrap is rare)
    }
    frame_ring_bytes += size;
    if (frame_ring_bytes > RingBytes) {
        c_ring_overrun.fetch_add(1, std::memory_order_relaxed); // one frame used more than the ring: its own earlier data is overwritten (counted)
    }
    ring_head = at + size;
    c_ring_bytes.fetch_add(size, std::memory_order_relaxed);
    return {vk::Buffer{ring_buffer.buffer}, at, static_cast<u8*>(ring_buffer.mapped) + at};
}

const u8* HostRingAt(u64 offset) {
    return static_cast<const u8*>(ring_buffer.mapped) + offset;
}
vk::Buffer HostRingBuffer() {
    return vk::Buffer{ring_buffer.buffer};
}
vk::Buffer GdsBuffer() {
    return vk::Buffer{gds_buffer.buffer};
}
vk::Buffer HostCacheArena() {
    return vk::Buffer{cache_arena.buffer};
}
vk::Buffer HostScratch() {
    return vk::Buffer{scratch_buffer.buffer};
}
namespace {
struct TickCopyJob final : Job {
    void Run(vk::CommandBuffer cmd) override {
        const vk::Buffer b{tick_copy_buffer.buffer};
        const u64 n = TickCopyBytes();
        Hazard(cmd, {BufferUse(b, 0, n, false), BufferUse(b, n, n, true)}, Agent::Transfer);
        cmd.copyBuffer(b, b, vk::BufferCopy{0, n, n});
    }
};
} // namespace
void TestTickCopy() {
    if (TickCopyBytes() == 0 || !tick_copy_buffer.buffer) {
        return;
    }
    auto job = std::make_unique<TickCopyJob>();
    job->work = Work::CopyBuffer;
    Enqueue(std::move(job));
    c_tick_copies.fetch_add(1, std::memory_order_relaxed);
}
/// Issue 91: the scratch the normals of one body are summed up in. The game has one for all bodies, so they stand in line for it; here each body in turn gets one of these
vk::Buffer NormalsScratch(u32 body, u64 size) {
    static std::mutex m;
    static std::array<OwnedBuffer, NormalsScratches> own{};
    static u64 made = 0;
    std::scoped_lock lock{m};
    if (made == 0) {
        made = size;
        for (OwnedBuffer& b : own) {
            if (!MakeBuffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, false, b)) {
                made = ~0ull;
                break;
            }
        }
    }
    return made == size ? vk::Buffer{own[body % NormalsScratches].buffer} : vk::Buffer{};
}
vk::Buffer NullBuffer() {
    return vk::Buffer{null_buffer.buffer};
}
vk::ImageView NullImageView(bool) {
    return null_view;
}

void NoteBytes(Work work, u64 bytes) {
    const u32 k = static_cast<u32>(work);
    if (k < WorkKinds) {
        work_bytes[k].fetch_add(bytes, std::memory_order_relaxed);
        work_jobs[k].fetch_add(1, std::memory_order_relaxed);
    }
}

u32 Stamp(vk::CommandBuffer cmd) {
    return StampsLean() ? ~0u : StampLocked(cmd);
}
bool StampsForcedFull() {
    // R5 (note 31): lean by default; the detailed meters (per kind, per pass, per dispatch) cost about 0.9 ms of GPU a frame (+9 fps without them).
    // TLG_VKB_STAMPS=1 (or TLG_VKB_PASS_STATS=1 / TLG_VKB_PASS_DUMP=1, which need them) turns them on for the whole run.
    static const bool on = [] {
        for (const char* name : {"TLG_VKB_STAMPS", "TLG_VKB_PASS_STATS", "TLG_VKB_PASS_DUMP"}) {
            if (const char* e = std::getenv(name); e != nullptr && e[0] == '1') {
                return true;
            }
        }
        return false;
    }();
    return on;
}
bool StampsLean() {
    // note 87: decided per command buffer at its begin (full with TLG_VKB_STAMPS=1, and while debugger mode records)
    return t_rec->lean;
}

void NoteInPlaceWrite(vk::Buffer buffer, u64 offset, u64 size) {
    if (StageOn()) {
        std::scoped_lock written_lock{frame_written_mutex};
        Note(frame_written, BufferUse(buffer, offset, size, true), 4);
    }
}

void NewFrame() {
    Lanes::pass_place = 0;
    OverlapCensus::frame_now.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock lock{mutex};
    t_rec->stage_map.clear();
    t_rec->stage_regions.clear();
    std::scoped_lock written_lock{frame_written_mutex};
    frame_written.clear();
}

void FirstAnswer(u64 address, u32 pairs) {
    std::scoped_lock lock{blocks_mutex};
    QueryBlock& block = query_blocks[address];
    block.pairs = pairs;
    if (!block.answered) {
        block.answered = true;
        WriteAnswerLocked(address, true); // nothing measured for this block yet: "visible" until the first real answer
        c_q_first.fetch_add(1, std::memory_order_relaxed);
    }
}

void QueryBegin(vk::CommandBuffer cmd, u64 address, bool chained) {
    if (!occlusion_pool) {
        return;
    }
    if (t_rec->query_open) {
        c_q_nested.fetch_add(1, std::memory_order_relaxed); // (the game does not nest them) the new block keeps its last answer
        return;
    }
    u32 index = 0;
    {
        std::scoped_lock blocks_lock{blocks_mutex}; // R4a: the slots are shared by the recording threads and the poll
        index = query_next;
        query_next = (query_next + 1) % QuerySlots;
        if (query_slots[index].pending) {
            c_q_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        query_slots[index] = {address, 0, false, false, chained};
    }
    cmd.resetQueryPool(occlusion_pool, index, 1);
    cmd.beginQuery(occlusion_pool, index, {});
    t_rec->query_open = true;
    t_rec->query_open_index = index;
    t_rec->query_open_address = address;
    if (!chained) {
        c_q_begun.fetch_add(1, std::memory_order_relaxed);
    }
}

void QueryCut(vk::CommandBuffer cmd) {
    if (!t_rec->query_open) {
        return;
    }
    cmd.endQuery(occlusion_pool, t_rec->query_open_index);
    {
        std::scoped_lock blocks_lock{blocks_mutex};
        QuerySlot& slot = query_slots[t_rec->query_open_index];
        slot.pending = true;
        slot.cut = true;
        slot.value = RecValue(); // this command buffer's
    }
    t_rec->query_open = false;
    c_q_carried.fetch_add(1, std::memory_order_relaxed);
}

void QueryEnd(vk::CommandBuffer cmd, u64 address) {
    if (!t_rec->query_open || t_rec->query_open_address != address) {
        c_q_unmatched_end.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    cmd.endQuery(occlusion_pool, t_rec->query_open_index);
    {
        std::scoped_lock blocks_lock{blocks_mutex};
        query_slots[t_rec->query_open_index].pending = true;
        query_slots[t_rec->query_open_index].value = RecValue(); // this command buffer's
    }
    t_rec->query_open = false;
    c_q_ended.fetch_add(1, std::memory_order_relaxed);
}

void PollQueries() {
    if (!occlusion_pool) {
        return;
    }
    std::scoped_lock lock{mutex};
    const u64 done = CompletedValue();
    std::scoped_lock blocks_lock{blocks_mutex};
    // in issue order: from the oldest slot (the next one to be handed out) around the ring, so a newer answer for the same block is written last
    // (api-contract review B4: index order wrote an older answer over a newer one across the wrap)
    const u32 oldest = query_next;
    for (u32 k = 0; k < QuerySlots; ++k) {
        const u32 index = (oldest + k) % QuerySlots;
        QuerySlot& slot = query_slots[index];
        if (!slot.pending || slot.value > done) {
            continue;
        }
        std::array<u64, 2> result{}; // the sample count, its availability
        const vk::Result status = instance->GetDevice().getQueryPoolResults(occlusion_pool, index, 1, sizeof(result), result.data(), sizeof(result),
                                                                           vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        if (status != vk::Result::eSuccess || result[1] == 0) {
            continue;
        }
        slot.pending = false;
        bool seen = result[0] != 0;
        if (slot.chained) { // D4-10: the earlier parts of this interval (the GPU finishes submissions in order, and this loop goes in issue order)
            if (const auto it = query_chain_seen.find(slot.address); it != query_chain_seen.end()) {
                seen = seen || it->second;
                query_chain_seen.erase(it);
            }
            c_q_chained_answers.fetch_add(1, std::memory_order_relaxed);
        }
        if (slot.cut) {
            query_chain_seen[slot.address] = seen; // the interval goes on in a chained query: no answer yet
            continue;
        }
        (seen ? c_q_seen : c_q_hidden).fetch_add(1, std::memory_order_relaxed);
        WriteAnswerLocked(slot.address, seen);
    }
}

bool StageRead(vk::Buffer& buffer, u64& offset, u64 size) {
    if (t_rec->second_run) {
        return false; // (check: the job has its copy from the first run)
    }
    if (!StageOn() || !stage_buffer.buffer || size == 0) {
        return false;
    }
    if (size > StageMaxRange) {
        c_stage_too_big.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const Use u = BufferUse(buffer, offset, size, false);
    if (LateCheckOn()) [[unlikely]] {
        NoteLate({&u, 1}); // (the draw reads a copy the GPU makes at the start of the submission: the game's memory is read then)
    }
    if (Touches(t_rec->cmd_written, u) != 0) { // (a write in an earlier submission is before the copy in queue order)
        c_stage_written.fetch_add(1, std::memory_order_relaxed); // our GPU work wrote it earlier in this submission: the copy in front would miss that
        return false;
    }
    const StageKey key{u.handle, offset, size};
    const bool merge = StageMergeOn();
    if (!merge) {
        if (const auto it = t_rec->stage_map.find(key); it != t_rec->stage_map.end()) {
            buffer = vk::Buffer{stage_buffer.buffer};
            offset = it->second;
            c_stage_reused.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    // issue 111: what is copied. Without merging: the read itself. With it: from the read's start rounded down to 256 bytes (the ring offset keeps the read's
    // offset modulo 256, so every alignment the draw met still holds), widened over the regions of this submission it overlaps; a region that holds the read
    // already is used as it is. Before: draws reading the same buffer with a different end (an index range up to the draw's last index) copied it once each.
    u64 copy_from = offset, copy_size = size;
    bool keep = false; // the copy is kept as a region of this submission
    if (merge) {
        auto& regions = t_rec->stage_regions;
        u64 lo = offset & ~255ull, hi = offset + size;
        auto next = regions.upper_bound({u.handle, offset});
        auto first = next;
        if (next != regions.begin()) {
            const auto before = std::prev(next);
            if (before->first.first == u.handle && before->second.first > lo) {
                if (before->second.first >= offset + size) {
                    buffer = vk::Buffer{stage_buffer.buffer};
                    offset = before->second.second + (offset - before->first.second);
                    c_stage_covered.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
                first = before;
                lo = std::min(lo, before->first.second);
            }
        }
        auto last = next;
        while (last != regions.end() && last->first.first == u.handle && last->first.second < hi) {
            hi = std::max(hi, last->second.first);
            ++last;
        }
        if (hi - lo <= StageMaxRange) {
            if (first != last) {
                c_stage_merged.fetch_add(1, std::memory_order_relaxed);
            }
            copy_from = lo, copy_size = hi - lo, keep = true;
            regions.erase(first, last); // the union takes their place (draws recorded before keep their own copies)
        } else {
            c_stage_merge_too_big.fetch_add(1, std::memory_order_relaxed); // the union would pass the size limit: the read alone, not kept as a region
        }
    }
    size = copy_size; // the ring space and the copy below are for the copied range
    std::unique_lock stage_lock{stage_mutex}; // R4a: the ring, its regions and its stamps are shared by the recording threads
    const u64 mine = RecValue();
    u64 at = (stage_head + 255) & ~255ull;
    if (at + size > StageBytes) {
        at = 0;
        t_rec->stage_map.clear(); // (copies of this frame before the wrap are not reused after it)
        t_rec->stage_regions.clear();
    }
    // the region is free once the submissions that used it are done on the GPU: the ring is used in order, so only its oldest regions can be in the way
    u64 wait_for = 0;
    while (!stage_in_flight.empty()) {
        const StageRegion& r = stage_in_flight.front();
        if (!(at < r.end && r.begin < at + size)) {
            break;
        }
        if (r.value >= mine) {
            c_stage_own_overlap.fetch_add(1, std::memory_order_relaxed); // R4a: this submission's own (or a later one's): never waited for (a wrap within it)
            break;
        }
        wait_for = std::max(wait_for, r.value);
        stage_in_flight.pop_front();
    }
    stage_head = at + size;
    stage_in_flight.push_back({at, at + size, mine}); // reserved now; the wait below runs without the lock (the submission it waits for may be another recording thread's)
    stage_lock.unlock();
    if (wait_for != 0 && CompletedValue() < wait_for) {
        Wait(wait_for);
        c_stage_waits.fetch_add(1, std::memory_order_relaxed);
    }
    EnsureStageCmd();
    t_rec->stage_cmd.copyBuffer(buffer, vk::Buffer{stage_buffer.buffer}, vk::BufferCopy{copy_from, at, size});
    if (keep) {
        t_rec->stage_regions.insert_or_assign({u.handle, copy_from}, std::pair<u64, u64>{copy_from + size, at});
    } else if (!merge) {
        t_rec->stage_map.emplace(key, at);
    }
    if (u64 rh = 0, rb = 0, re = 0; Core::Vkb::FrameRingInPlace(rh, rb, re) && rh == u.handle && copy_from >= rb && copy_from + size <= re) {
        c_stage_ring.fetch_add(1, std::memory_order_relaxed);
        c_stage_ring_bytes.fetch_add(size, std::memory_order_relaxed);
    }
    buffer = vk::Buffer{stage_buffer.buffer};
    offset = at + (offset - copy_from);
    c_staged.fetch_add(1, std::memory_order_relaxed);
    c_staged_bytes.fetch_add(size, std::memory_order_relaxed);
    return true;
}
/// The command buffer in front of the current one (V4h copies, U1 hoisted uploads): made at its first use, with its barrier
void EnsureStageCmd() {
    if (!t_rec->stage_cmd) {
        MakePool();
        const vk::CommandBufferAllocateInfo ai{.commandPool = t_rec->pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1};
        t_rec->stage_cmd = instance->GetDevice().allocateCommandBuffers(ai).value[0];
        (void)t_rec->stage_cmd.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
                                         .dstAccessMask = vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite};
        if (!t_rec->quiet_front) {
            t_rec->stage_cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
        }
        t_rec->stage_stamp_open = ~0u;
        bool stamp = false;
        {
            std::scoped_lock stamp_lock{stage_mutex};
            stamp = stage_stamp_pool && stage_stamped.size() < StageStampPairs;
            if (stamp) {
                t_rec->stage_stamp_open = 2 * (stage_stamp_next++ % StageStampPairs);
            }
        }
        if (stamp) {
            t_rec->stage_cmd.resetQueryPool(stage_stamp_pool, t_rec->stage_stamp_open, 2);
            t_rec->stage_cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, stage_stamp_pool, t_rec->stage_stamp_open);
        }
    }
}

namespace {
u32 StampLocked(vk::CommandBuffer cmd) {
    // mutex held by the caller (Record)
    if (!t_rec->stamping || t_rec->stamp_count >= MaxStamps) {
        return ~0u;
    }
    cmd.writeTimestamp2(vk::PipelineStageFlagBits2::eAllCommands, stamp_pools[t_rec->generation % StampPools], t_rec->stamp_count);
    t_rec->last_stamp = t_rec->stamp_count;
    return t_rec->stamp_count++;
}
} // namespace

u64 Generation() {
    return t_rec->generation;
}

namespace {
// The frame timeline capture (F9 frame profiler, F8 stall profiler, timeline_report.py): the GPU time of our submissions, as the old PS4 path's
// GpuTimeline wrote it. Our stamps are in the GPU clock; VK_EXT_calibrated_timestamps maps them to the CPU clock of FrameTimeline::Now (QPC on Windows).
// Recorded only while a capture runs, from the stamps FinishedStamps reads anyway.
struct GpuClock {
    u64 gpu_ns = 0, cpu_ns = 0, taken_ns = 0;
    bool valid = false;
};
GpuClock gpu_clock; ///< under the stream lock
void CalibrateGpuClockLocked() {
    const u64 now = FrameTimeline::Now();
    if (gpu_clock.valid && now - gpu_clock.taken_ns < 500'000'000ull) {
        return;
    }
    gpu_clock.taken_ns = now;
#ifdef _WIN32
    if (!instance->IsCalibratedTimestampsSupported()) {
        return;
    }
    static const long long frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<long long>(f.QuadPart);
    }();
    const std::array<vk::CalibratedTimestampInfoEXT, 2> infos = {vk::CalibratedTimestampInfoEXT{.timeDomain = vk::TimeDomainEXT::eDevice},
                                                                 vk::CalibratedTimestampInfoEXT{.timeDomain = vk::TimeDomainEXT::eQueryPerformanceCounter}};
    std::array<u64, 2> stamps{};
    u64 deviation = 0;
    if (frequency <= 0 ||
        instance->GetDevice().getCalibratedTimestampsEXT(static_cast<u32>(infos.size()), infos.data(), stamps.data(), &deviation) != vk::Result::eSuccess) {
        return;
    }
    gpu_clock.gpu_ns = static_cast<u64>(static_cast<double>(stamps[0]) * stamp_period_ns); // the same conversion as the stamps (FinishedStamps)
    gpu_clock.cpu_ns = static_cast<u64>(static_cast<double>(stamps[1]) * 1e9 / static_cast<double>(frequency));
    gpu_clock.valid = true;
    FrameTimeline::Record(FrameTimeline::GpuClockSync, stamps[0], gpu_clock.cpu_ns, static_cast<u64>(stamp_period_ns * 1000.0));
#else
    // Linux (issue 371: the capture had no GPU work there): FrameTimeline::Now() is std::chrono::steady_clock, which is CLOCK_MONOTONIC on Linux; the
    // device clock is calibrated against that same domain (keep the two equal: a change of Now() needs a change here)
    static const bool monotonic = [] {
        if (!instance->IsCalibratedTimestampsSupported()) {
            LOG_INFO(Render_Vulkan, "vkb timeline: no calibrated timestamps on this device; captures hold no GPU work");
            return false;
        }
        const auto [result, domains] = instance->GetPhysicalDevice().getCalibrateableTimeDomainsEXT();
        const bool found = result == vk::Result::eSuccess && std::find(domains.cbegin(), domains.cend(), vk::TimeDomainEXT::eClockMonotonic) != domains.cend();
        if (!found) {
            LOG_INFO(Render_Vulkan, "vkb timeline: the device offers no CLOCK_MONOTONIC calibration; captures hold no GPU work");
        }
        return found;
    }();
    if (!monotonic) {
        return;
    }
    const std::array<vk::CalibratedTimestampInfoEXT, 2> infos = {vk::CalibratedTimestampInfoEXT{.timeDomain = vk::TimeDomainEXT::eDevice},
                                                                 vk::CalibratedTimestampInfoEXT{.timeDomain = vk::TimeDomainEXT::eClockMonotonic}};
    std::array<u64, 2> stamps{};
    u64 deviation = 0;
    if (instance->GetDevice().getCalibratedTimestampsEXT(static_cast<u32>(infos.size()), infos.data(), stamps.data(), &deviation) != vk::Result::eSuccess) {
        return;
    }
    gpu_clock.gpu_ns = static_cast<u64>(static_cast<double>(stamps[0]) * stamp_period_ns); // the same conversion as the stamps (FinishedStamps)
    gpu_clock.cpu_ns = stamps[1];
    gpu_clock.valid = true;
    FrameTimeline::Record(FrameTimeline::GpuClockSync, stamps[0], gpu_clock.cpu_ns, static_cast<u64>(stamp_period_ns * 1000.0));
#endif
}
u64 GpuToCpuNs(u64 gpu_ns) {
    return gpu_clock.cpu_ns + static_cast<u64>(static_cast<s64>(gpu_ns - gpu_clock.gpu_ns));
}
/// GPU pass kinds of the timeline (timeline_report.py PASS_KIND): 0x11 depth only, 0x12 color, 0x13 g-buffer, 0x21 dispatch (the full stamps of TLG_VKB_STAMPS=1);
/// 0x30 a whole submission (lean stamps, the default: begin to end, every kind of work), 0x31 the staging copies submitted in front of a submission.
constexpr u64 GpuKindSubmission = 0x30, GpuKindStaging = 0x31;
void TimelineGpuPass(u64 kind, u64 begin, u64 end, u64 detail) {
    if (end >= begin) {
        FrameTimeline::Record(FrameTimeline::GpuPass, (end - begin) | (kind << 56), GpuToCpuNs(end), detail);
    }
}
/// note 87: GPU passes in debugger mode (Shift+F5 until the freeze). Every command buffer begun then has full stamps (per pass, per dispatch run; about 0.9 ms of
/// GPU a frame, accepted while recording), so the freeze's timeline holds every pass, and this keeps per submission its GPU time, its slowest passes and its
/// dispatch time: the newest RecentSubmissions and the WorstSubmissions slowest since debugger mode started. The freeze writes them (gpu_passes.json).
/// Off debugger mode nothing here runs: the stamps stay lean.
constexpr size_t RecentSubmissions = 600, WorstSubmissions = 16, PassesKept = 8;
struct GpuPass {
    double ms;
    u8 kind;
    u32 width, height, draws, colors, format, flags;
    u64 ps;
};
struct GpuDraw {
    double ms;
    u64 id, vs, ps;
    u32 count, instances;
};
struct GpuSubmission {
    u64 at_ns, value;
    double ms, dispatch_ms;
    u32 passes, dispatch_runs;
    std::vector<GpuPass> top;
    std::vector<GpuDraw> top_draws; ///< note 91: the slowest draws (debugger mode)
};
std::deque<GpuSubmission> gpu_recent;  ///< newest last (under the stamp lock)
std::vector<GpuSubmission> gpu_worst;  ///< slowest first
u64 gpu_noted = 0;
bool gpu_was_debugging = false;
/// note 90: pixel shaders of slow passes waiting for their dump, and the ones already dumped in this recording (under arm_mutex)
std::mutex arm_mutex;
std::vector<u64> armed_ps, dumped_ps;
std::atomic<u32> armed_count{0};
constexpr double SlowPassArmMs = 20.0;

void NoteGpuPassesLocked(const Submitted& s, const std::vector<u64>& ns) {
    const bool on = Core::FrameWalk::DebuggerMode();
    if (on != gpu_was_debugging) {
        gpu_was_debugging = on;
        if (on) {
            gpu_recent.clear(), gpu_worst.clear(), gpu_noted = 0; // a new recording starts empty
            std::scoped_lock arm_lock{arm_mutex};
            armed_ps.clear(), dumped_ps.clear();
            armed_count.store(0, std::memory_order_relaxed);
        }
    }
    if (!on || s.lean || s.count == 0 || s.segments.empty() || s.count > ns.size()) {
        return;
    }
    const u64 first = ns[s.segments.front().stamp], end = ns[s.count - 1];
    if (end < first) {
        return;
    }
    GpuSubmission rec{.at_ns = SteadyNs(), .value = s.value, .ms = static_cast<double>(end - first) / 1e6, .dispatch_ms = 0, .passes = static_cast<u32>(s.passes.size()),
                      .dispatch_runs = 0, .top = {}};
    for (size_t i = 0; i < s.segments.size(); ++i) {
        if (s.segments[i].work == Work::Dispatch) {
            const u64 a = ns[s.segments[i].stamp], b = i + 1 < s.segments.size() ? ns[s.segments[i + 1].stamp] : end;
            if (b >= a) {
                rec.dispatch_ms += static_cast<double>(b - a) / 1e6;
                ++rec.dispatch_runs;
            }
        }
    }
    for (const PassStamp& p : s.passes) {
        if (p.begin < s.count && p.end < s.count && ns[p.end] >= ns[p.begin]) {
            rec.top.push_back({static_cast<double>(ns[p.end] - ns[p.begin]) / 1e6, p.kind, p.width, p.height, p.draws, p.colors, p.format, p.flags, p.ps});
        }
    }
    std::sort(rec.top.begin(), rec.top.end(), [](const GpuPass& a, const GpuPass& b) { return a.ms > b.ms; });
    for (const GpuPass& p : rec.top) { // note 90: arm the slow passes' pixel shaders for a full draw dump
        if (p.ms >= SlowPassArmMs && p.ps != 0) {
            std::scoped_lock arm_lock{arm_mutex};
            if (std::ranges::find(armed_ps, p.ps) == armed_ps.end() && std::ranges::find(dumped_ps, p.ps) == dumped_ps.end()) {
                armed_ps.push_back(p.ps);
                armed_count.fetch_add(1, std::memory_order_relaxed);
                LOG_WARNING(Render_Vulkan, "vkb: debugger mode: pass of {:.1f} ms, pixel shader {:#x} armed: its next draw dumps its images and buffers", p.ms, p.ps);
            }
        }
    }
    for (const DrawStamp& d : s.draws) { // note 91
        if (d.stamp < s.count && d.prev < s.count && ns[d.stamp] >= ns[d.prev]) {
            const double dms = static_cast<double>(ns[d.stamp] - ns[d.prev]) / 1e6;
            rec.top_draws.push_back({dms, d.id, d.vs, d.ps, d.count, d.instances});
            std::scoped_lock cap_lock{capture_mutex};
            if (!capture_rows.empty() || frame_capture.load(std::memory_order_relaxed)) {
                capture_draw_ms[d.id] = dms;
            }
        }
    }
    std::sort(rec.top_draws.begin(), rec.top_draws.end(), [](const GpuDraw& a, const GpuDraw& b) { return a.ms > b.ms; });
    if (rec.top_draws.size() > 16) {
        rec.top_draws.resize(16);
    }
    if (rec.top.size() > PassesKept) {
        rec.top.resize(PassesKept);
    }
    ++gpu_noted;
    if (gpu_worst.size() < WorstSubmissions || rec.ms > gpu_worst.back().ms) {
        gpu_worst.push_back(rec);
        std::sort(gpu_worst.begin(), gpu_worst.end(), [](const GpuSubmission& a, const GpuSubmission& b) { return a.ms > b.ms; });
        if (gpu_worst.size() > WorstSubmissions) {
            gpu_worst.pop_back();
        }
    }
    gpu_recent.push_back(std::move(rec));
    if (gpu_recent.size() > RecentSubmissions) {
        gpu_recent.pop_front();
    }
}

void TimelineSubmissionLocked(const Submitted& s, const std::vector<u64>& ns) {
    if (!gpu_clock.valid || s.count == 0 || s.segments.empty() || s.count > ns.size()) {
        return;
    }
    const u64 first = ns[s.segments.front().stamp];
    const u64 end = ns[s.count - 1];
    if (end < first) {
        return;
    }
    FrameTimeline::Record(FrameTimeline::GpuCommandBuffer, end - first, GpuToCpuNs(end), s.value);
    if (s.lean) {
        TimelineGpuPass(GpuKindSubmission, first, end, s.value);
        return;
    }
    for (const PassStamp& p : s.passes) {
        if (p.begin < s.count && p.end < s.count) {
            TimelineGpuPass(0x11 + p.kind, ns[p.begin], ns[p.end], (p.draws & 0xffffffu) | (u64(p.width & 0xfffffu) << 24) | (u64(p.height) << 44));
        }
    }
    for (size_t i = 0; i < s.segments.size(); ++i) {
        if (s.segments[i].work == Work::Dispatch) {
            TimelineGpuPass(0x21, ns[s.segments[i].stamp], i + 1 < s.segments.size() ? ns[s.segments[i + 1].stamp] : end, 0);
        }
    }
}
} // namespace

std::pair<double, double> StepClock() {
    std::scoped_lock lock{mutex};
    CalibrateGpuClockLocked();
    return {static_cast<double>(gpu_clock.gpu_ns) / 1000.0, static_cast<double>(gpu_clock.cpu_ns) / 1000.0};
}
void SetFrameCapture(bool on) {
    if (on) {
        std::scoped_lock lock{capture_mutex};
        capture_rows = nlohmann::json::array();
        capture_buffer_index.clear();
        capture_draw_ms.clear();
        capture_buffer_bytes = 0;
        capture_passes.store(0);
    }
    frame_capture.store(on, std::memory_order_relaxed);
}
bool FrameCaptureOn() {
    return frame_capture.load(std::memory_order_relaxed);
}
void CaptureDrawQueued() {
    capture_jobs_left.fetch_add(1, std::memory_order_relaxed);
}
u64 CaptureJobsLeft() {
    return capture_jobs_left.load(std::memory_order_relaxed);
}

u32 NoteCapturedDraw(nlohmann::json row, std::span<const vk::DescriptorBufferInfo> buffers) {
    if (t_rec->capture_pass == ~0u) {
        t_rec->capture_pass = capture_passes.fetch_add(1, std::memory_order_relaxed);
    }
    nlohmann::json files = nlohmann::json::array();
    {
        std::scoped_lock lock{capture_mutex};
        for (const vk::DescriptorBufferInfo& b : buffers) {
            if (!b.buffer || b.range == VK_WHOLE_SIZE || b.range == 0) {
                files.push_back(nullptr);
                continue;
            }
            const auto key = std::make_tuple(static_cast<VkBuffer>(b.buffer), static_cast<u64>(b.offset), static_cast<u64>(b.range));
            auto it = capture_buffer_index.find(key);
            if (it == capture_buffer_index.end()) {
                if (b.range > CaptureBufferMax || capture_buffer_bytes + b.range > CaptureBufferLimit) {
                    files.push_back("skipped (size limit)");
                    continue;
                }
                const u32 index = static_cast<u32>(capture_buffer_index.size());
                it = capture_buffer_index.emplace(key, index).first;
                capture_buffer_bytes += b.range;
                t_rec->capture_buffers.emplace_back(b.buffer, b.offset, b.range, index);
            }
            files.push_back(fmt::format("buffers/b{:05}_{}B.gpu", it->second, b.range));
        }
        row["pass"] = t_rec->capture_pass;
        row["buffer_files"] = std::move(files);
        capture_rows.push_back(std::move(row));
    }
    capture_jobs_left.fetch_sub(1, std::memory_order_relaxed);
    return t_rec->capture_pass;
}

void StampDraw(u64 id, u64 vs, u64 ps, u32 count, u32 instances) {
    if (!t_rec->stamping || t_rec->lean || t_rec->stamp_count + 8 >= MaxStamps) {
        return;
    }
    const u32 prev = t_rec->last_stamp;
    const u32 stamp = StampLocked(t_rec->current);
    if (stamp != ~0u && prev != ~0u) {
        t_rec->draw_stamps.push_back({stamp, prev, id, vs, ps, count, instances});
    }
}

nlohmann::json CaptureReport() {
    std::scoped_lock lock{capture_mutex};
    nlohmann::json rows = capture_rows;
    for (auto& r : rows) {
        if (const auto it = capture_draw_ms.find(r.value("id", 0ull)); it != capture_draw_ms.end()) {
            r["gpu_ms"] = it->second;
        }
    }
    return {{"note", "frame capture (note 91): every draw of one frame, in the order the game made them; pass = the passNNNN_* files (each attachment after that pass, "
                     "full size, raw texels: vkb_dump_png.py); buffer_files = the ranges the draw read as the GPU had them after its pass (buffers/); gpu_ms = the draw's GPU "
                     "time (from the stamp before it in its command buffer); images = the draw's image views (handles)"},
            {"passes", capture_passes.load()}, {"buffers_written", capture_buffer_index.size()}, {"buffer_mb", static_cast<double>(capture_buffer_bytes) / (1 << 20)},
            {"draws", rows}};
}

bool TakeSlowPsArm(u64 ps_hash) {
    if (armed_count.load(std::memory_order_relaxed) == 0) {
        return false;
    }
    std::scoped_lock lock{arm_mutex};
    const auto it = std::ranges::find(armed_ps, ps_hash);
    if (it == armed_ps.end()) {
        return false;
    }
    armed_ps.erase(it);
    armed_count.fetch_sub(1, std::memory_order_relaxed);
    dumped_ps.push_back(ps_hash);
    return true;
}

nlohmann::json GpuPassReport() {
    std::scoped_lock lock{stamp_mutex};
    const u64 now = SteadyNs();
    const auto one = [&](const GpuSubmission& r) {
        nlohmann::json passes = nlohmann::json::array();
        for (const GpuPass& p : r.top) {
            passes.push_back({{"ms", p.ms}, {"kind", p.kind == 0 ? "depth" : p.kind == 1 ? "color" : "gbuffer"}, {"size", fmt::format("{}x{}", p.width, p.height)},
                              {"draws", p.draws}, {"colors", p.colors}, {"format", p.format}, {"flags", p.flags}, {"ps", fmt::format("{:016x}", p.ps)}});
        }
        nlohmann::json draws = nlohmann::json::array();
        for (const GpuDraw& d : r.top_draws) {
            draws.push_back({{"ms", d.ms}, {"draw_id", d.id}, {"vs", fmt::format("{:016x}", d.vs)}, {"ps", fmt::format("{:016x}", d.ps)}, {"count", d.count},
                             {"instances", d.instances}});
        }
        return nlohmann::json{{"seconds_before_the_report", static_cast<double>(now - r.at_ns) / 1e9}, {"timeline_value", r.value}, {"gpu_ms", r.ms}, {"passes", r.passes},
                              {"dispatch_ms", r.dispatch_ms}, {"dispatch_runs", r.dispatch_runs}, {"slowest_passes", passes}, {"slowest_draws", draws}};
    };
    nlohmann::json worst = nlohmann::json::array(), recent = nlohmann::json::array();
    for (const GpuSubmission& r : gpu_worst) {
        worst.push_back(one(r));
    }
    for (const GpuSubmission& r : gpu_recent) {
        recent.push_back(one(r));
    }
    return {{"note", "debugger mode (Shift+F5 .. freeze): every submission of the frame stream with full GPU stamps; worst = the slowest since debugger mode started, "
                     "recent = the newest (oldest first). Per submission its GPU ms, dispatch time and its slowest passes (kind, size, draws, ps = pixel shader hash; "
                     "flags: 1 depth, 2 stencil, 4 depth test, 8 stencil test, 16 depth bounds, 32 depth write). The timeline of the freeze has every pass as well."},
            {"submissions_noted", gpu_noted}, {"worst", worst}, {"recent", recent}};
}

std::vector<Stamps> FinishedStamps() {
    std::scoped_lock lock{mutex};
    std::vector<Stamps> out;
    if (instance == nullptr) {
        return out;
    }
    const u64 done = CompletedValue();
    const bool capture = FrameTimeline::capture_active.load(std::memory_order_relaxed);
    if (capture) {
        CalibrateGpuClockLocked();
    }
    std::unique_lock stage_lock{stage_mutex};
    while (!stage_stamped.empty() && stage_stamped.front().value <= done) {
        std::array<u64, 2> t{};
        if (instance->GetDevice().getQueryPoolResults(stage_stamp_pool, stage_stamped.front().index, 2, sizeof(t), t.data(), sizeof(u64), vk::QueryResultFlagBits::e64) ==
                vk::Result::eSuccess &&
            t[1] >= t[0]) {
            stage_gpu_ns_total += static_cast<u64>(static_cast<double>(t[1] - t[0]) * stamp_period_ns);
            ++stage_gpu_timed;
            if (capture && gpu_clock.valid) {
                TimelineGpuPass(GpuKindStaging, static_cast<u64>(static_cast<double>(t[0]) * stamp_period_ns), static_cast<u64>(static_cast<double>(t[1]) * stamp_period_ns),
                                stage_stamped.front().value);
            }
        }
        if (Core::AnswerTrace::On()) [[unlikely]] {
            Core::AnswerTrace::NoteStage(stage_stamped.front().value, static_cast<u64>(static_cast<double>(t[0]) * stamp_period_ns), static_cast<u64>(static_cast<double>(t[1]) * stamp_period_ns));
        }
        stage_stamped.pop_front();
    }
    stage_lock.unlock();
    std::scoped_lock stamp_lock{stamp_mutex};
    while (!stamped.empty() && stamped.front().value <= done) {
        const Submitted& s = stamped.front();
        Stamps& r = out.emplace_back();
        r.generation = s.generation;
        r.ns.resize(s.count);
        (void)instance->GetDevice().getQueryPoolResults(stamp_pools[s.pool], 0, s.count, r.ns.size() * sizeof(u64), r.ns.data(), sizeof(u64), vk::QueryResultFlagBits::e64);
        for (u64& t : r.ns) {
            t = static_cast<u64>(static_cast<double>(t) * stamp_period_ns);
        }
        if (capture) {
            TimelineSubmissionLocked(s, r.ns);
        }
        if (s.asked != nullptr && !s.segments.empty() && s.count != 0) [[unlikely]] {
            s.asked->card_first.store(r.ns[s.segments.front().stamp]), s.asked->card_unit.store(s.unit < s.count ? r.ns[s.unit] : 0), s.asked->jobs.store(s.jobs), s.asked->card_end.store(r.ns[s.count - 1]);
        } else if (Core::AnswerTrace::On() && !s.segments.empty() && s.count != 0) [[unlikely]] {
            Core::AnswerTrace::NoteCard(s.value, r.ns[s.segments.front().stamp], s.unit < s.count ? r.ns[s.unit] : 0, r.ns[s.count - 1], s.jobs, s.jobs_before_unit);
        }
        if (!s.job_notes.empty()) [[unlikely]] {
            const std::scoped_lock jobs_lock{Core::AnswerTrace::jobs_mutex};
            auto& all = Core::AnswerTrace::card_jobs;
            for (size_t i = 0; i < s.job_notes.size() && i < 256; ++i) {
                const Core::AnswerTrace::JobNote& n = s.job_notes[i];
                if (const u32 end = i + 1 < s.job_notes.size() ? s.job_notes[i + 1].stamp : s.count - 1; n.stamp < s.count && end < s.count) {
                    if (all.size() <= i) {
                        all.resize(i + 1);
                    }
                    all[i].tag = n.tag, all[i].work = n.work, all[i].waits += n.waits, all[i].ns += r.ns[end] - r.ns[n.stamp], ++all[i].seen;
                }
            }
        }
        NoteGpuPassesLocked(s, r.ns);
        static const bool dump = [] { const char* e = std::getenv("TLG_VKB_PASS_DUMP"); return e != nullptr && e[0] == '1'; }();
        static u64 dump_seen = 0;
        static u32 dump_left = 6; // the submissions of about one frame, after 9,000 timed ones (gameplay)
        static FILE* dump_file = nullptr;
        if (dump && ++dump_seen > 9000 && dump_left != 0) {
            if (dump_file == nullptr) {
                dump_file = std::fopen((Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_pass_dump.txt").string().c_str(), "w");
            }
            if (dump_file != nullptr) {
                std::fprintf(dump_file, "submission (timeline value %llu): %zu passes\n", static_cast<unsigned long long>(s.value), s.passes.size());
                for (const PassStamp& p : s.passes) {
                    const double ms = p.begin < s.count && p.end < s.count && r.ns[p.end] >= r.ns[p.begin] ? static_cast<double>(r.ns[p.end] - r.ns[p.begin]) / 1e6 : -1.0;
                    std::array<u64, 3> st{};
                    if (p.stat != ~0u && stat_pools[s.pool]) {
                        (void)instance->GetDevice().getQueryPoolResults(stat_pools[s.pool], p.stat, 1, sizeof(st), st.data(), sizeof(st), vk::QueryResultFlagBits::e64);
                    }
                    std::fprintf(dump_file, "    counts: vs %llu  prims %llu  fs %llu\n", static_cast<unsigned long long>(st[0]), static_cast<unsigned long long>(st[1]),
                                 static_cast<unsigned long long>(st[2]));
                    std::fprintf(dump_file, "  %-7s %4ux%-4u colors %u fmt %3u  %7.3f ms  draws %4u  flags%s%s%s%s%s%s  ps %016llx  vp %.0f,%.0f %.0fx%.0f  sc %d,%d %ux%u\n", p.kind == 0 ? "depth" : p.kind == 1 ? "color" : "gbuffer",
                                 p.width, p.height, p.colors, p.format, ms, p.draws, (p.flags & 1) ? " D" : "", (p.flags & 2) ? " S" : "", (p.flags & 4) ? " dtest" : "",
                                 (p.flags & 8) ? " stest" : "", (p.flags & 16) ? " dbounds" : "", (p.flags & 32) ? " dwrite" : "", static_cast<unsigned long long>(p.ps),
                                 p.viewport.x, p.viewport.y, p.viewport.width, p.viewport.height, p.scissor.offset.x, p.scissor.offset.y, p.scissor.extent.width,
                                 p.scissor.extent.height);
                }
                if (--dump_left == 0) {
                    std::fclose(dump_file);
                    dump_file = nullptr;
                }
            }
        }
        for (const PassStamp& p : s.passes) {
            if (p.begin < s.count && p.end < s.count && r.ns[p.end] >= r.ns[p.begin]) {
                PassTotal& t = pass_totals[PassKey{p.kind, p.width, p.height}];
                t.ns += r.ns[p.end] - r.ns[p.begin];
                ++t.passes;
                t.draws += p.draws;
                std::array<u64, 3> st{};
                if (p.stat != ~0u && stat_pools[s.pool] &&
                    instance->GetDevice().getQueryPoolResults(stat_pools[s.pool], p.stat, 1, sizeof(st), st.data(), sizeof(st), vk::QueryResultFlagBits::e64) == vk::Result::eSuccess) {
                    t.vs += st[0], t.prims += st[1], t.fs += st[2];
                    ++t.counted;
                }
            }
        }
        if (!s.segments.empty() && s.count != 0) {
            // GPU time per kind of work: from each kind change to the next (the last to the stamp at the submit)
            const u64 end = r.ns[s.count - 1];
            const u64 first = r.ns[s.segments.front().stamp];
            for (size_t i = 0; i < s.segments.size(); ++i) {
                const u64 a = r.ns[s.segments[i].stamp];
                const u64 b = i + 1 < s.segments.size() ? r.ns[s.segments[i + 1].stamp] : end;
                if (b >= a) {
                    work_ns[static_cast<u32>(s.segments[i].work)] += b - a;
                    work_window_ns[static_cast<u32>(s.segments[i].work)] += b - a;
                }
            }
            if (work_window_first_ns == 0 || first < work_window_first_ns) {
                work_window_first_ns = first;
            }
            work_window_last_ns = std::max(work_window_last_ns, end);
            if (end >= first) {
                work_total_ns += end - first;
                work_window_total_ns += end - first;
                work_window_max_ns = std::max(work_window_max_ns, end - first);
            }
            ++work_submits;
            if (++work_window_submits == WorkWindow) {
                work_last_window_ns = work_window_ns;
                work_last_window_total_ns = work_window_total_ns;
                work_last_window_max_ns = work_window_max_ns;
                work_last_window_span_ns = work_window_last_ns > work_window_first_ns ? work_window_last_ns - work_window_first_ns : 0;
                work_window_first_ns = work_window_last_ns = 0;
                work_window_ns = {};
                work_window_total_ns = work_window_max_ns = work_window_submits = 0;
            }
        }
        pool_busy[s.pool] = false;
        stamped.pop_front();
    }
    return out;
}

namespace {
/// Issue 74: stats.json `stream.release_at_submit`
nlohmann::json ReleaseReport() {
    static constexpr std::array<const char*, static_cast<u32>(Work::Count) + 1> kinds{"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds",
                                                                                     "fill", "upload_initial", "upload_cpu_written", "query"};
    nlohmann::json untagged = nlohmann::json::object();
    for (u32 i = 0; i < kinds.size(); ++i) {
        if (const u64 n = c_untagged[i].load(); n != 0) {
            untagged[kinds[i]] = n;
        }
    }
    nlohmann::json by_queue = nlohmann::json::object();
    for (u32 q = 0; q < c_held_by_queue.size(); ++q) {
        if (const u64 n = c_held_by_queue[q].load(); n != 0) {
            by_queue[q == 0 ? std::string{"graphics"} : fmt::format("compute_{}", q)] = n;
        }
    }
    return {{"on", ReleaseAtSubmitOn()}, {"mode", Core::TestDelay::ReleaseMode()}, {"sent_in_call_order", c_in_call_order.load()},
            {"what", "a job of a game queue goes to the GPU only after the game's submit of that queue (TLG_VKB_RELEASE_AT_SUBMIT, =0 off)"},
            {"held", c_held.load()},
            {"held_by_queue", std::move(by_queue)},
            {"released_at_its_submit", c_released.load()},
            {"most_held_at_once", c_held_most.load()},
            {"held_jobs_left_at_compute_submits", c_held_at_compute_cut.load()},
            {"held_jobs_left_at_graphics_submits", c_held_at_graphics_cut.load()},
            {"held_jobs_left_at_splits", c_held_at_split.load()},
            {"released_early", c_released_early.load()},
            {"cross_queue", {{"what", "the game's GPU waits between its queues (a queue's work behind a wait for a held signal stays held)"},
                             {"signals_held", c_signals_held.load()},
                             {"waits_held", c_waits_held.load()},
                             {"times_a_queue_stopped_at_a_wait", c_wait_blocks.load()},
                             {"submits_done_later", c_done_later.load()},
                             {"waits_made_before_their_held_signal", c_wait_before_signal.load()},
                             {"flips_with_device_work_still_waiting", c_flip_graphics_waiting.load()},
                             {"most_submits_waiting_at_once", c_done_later_most_jobs.load()}}},
            {"untagged", std::move(untagged)},
            {"unknown_queue", c_unknown_queue.load()},
            {"submits_of_no_queue", c_submit_no_queue.load()}};
}
} // namespace

nlohmann::json Report() {
    nlohmann::json work = nlohmann::json::object();
    {
        std::scoped_lock lock{mutex};
        nlohmann::json all = nlohmann::json::object(), last = nlohmann::json::object();
        for (u32 k = 0; k < WorkKinds; ++k) {
            all[WorkNames[k]] = work_submits ? static_cast<double>(work_ns[k]) / 1e6 / static_cast<double>(work_submits) : 0.0;
            last[WorkNames[k]] = static_cast<double>(work_last_window_ns[k]) / 1e6 / static_cast<double>(WorkWindow);
        }
        double all_copies = 0, all_uploads = 0, last_copies = 0, last_uploads = 0;
        nlohmann::json bytes = nlohmann::json::object();
        for (u32 k = 0; k < WorkKinds; ++k) {
            const Work w = static_cast<Work>(k);
            if (IsCopyKind(w)) {
                all_copies += all[WorkNames[k]].get<double>(), last_copies += last[WorkNames[k]].get<double>();
            } else if (IsUploadKind(w)) {
                all_uploads += all[WorkNames[k]].get<double>(), last_uploads += last[WorkNames[k]].get<double>();
            }
            if (work_jobs[k].load() != 0) {
                bytes[WorkNames[k]] = {{"jobs", work_jobs[k].load()}, {"mb", work_bytes[k].load() >> 20}};
            }
        }
        all["copies"] = all_copies, all["uploads"] = all_uploads, last["copies"] = last_copies, last["uploads"] = last_uploads; // the sums (older scripts read these)
        work["bytes_by_kind"] = bytes;
        all["total"] = work_submits ? static_cast<double>(work_total_ns) / 1e6 / static_cast<double>(work_submits) : 0.0;
        last["total"] = static_cast<double>(work_last_window_total_ns) / 1e6 / static_cast<double>(WorkWindow);
        last["worst_submission"] = static_cast<double>(work_last_window_max_ns) / 1e6;
        last["gpu_busy_pct_of_the_window"] = work_last_window_span_ns ? 100.0 * static_cast<double>(work_last_window_total_ns) / static_cast<double>(work_last_window_span_ns) : 0.0;
        last["window_ms"] = static_cast<double>(work_last_window_span_ns) / 1e6;
        work["note"] = "GPU ms per timed submission of the frame stream, by kind of work (timestamps where the kind changes); last_window: the newest 500 finished submissions";
        work["stamps"] = StampsForcedFull() ? "full (TLG_VKB_STAMPS=1)" : Core::FrameWalk::DebuggerMode() ? "full (debugger mode)" : "lean: the total and busy share are right; the whole submission counts as its first kind (TLG_VKB_STAMPS=1 or debugger mode for the split by kind)";
        work["timed_submissions"] = work_submits, work["whole_run"] = all, work["last_window"] = last;
    }
    return {{"occlusion", {{"begun", c_q_begun.load()}, {"ended", c_q_ended.load()}, {"seen", c_q_seen.load()}, {"hidden", c_q_hidden.load()},
                           {"first_answers_visible", c_q_first.load()}, {"nested_ignored", c_q_nested.load()}, {"dropped_unanswered", c_q_dropped.load()},
                           {"ended_by_a_submit", c_q_cut_by_submit.load()}, {"end_without_begin", c_q_unmatched_end.load()},
                           {"carried_across_a_submit", c_q_carried.load()}, {"chained_answers", c_q_chained_answers.load()},
                           {"carry_by_submit", {{"other", c_q_carried_by[0].load()}, {"graphics", c_q_carried_by[1].load()}, {"async_compute", c_q_carried_by[2].load()}}}}},
            {"copies_in_front_of_a_job", {{"copies", c_copies_first.load()}, {"mb", c_copies_first_mb.load() >> 20}, {"recorded_in_a_run", c_copies_first_in_run.load()}, {"as_a_job_of_their_own", c_copies_first_own_job.load()}}},
            {"staging", {{"on", StageOn()}, {"copies", c_staged.load()}, {"mb_copied", c_staged_bytes.load() >> 20}, {"reused_in_a_submission", c_stage_reused.load()}, {"merge", StageMergeOn()}, {"reads_inside_a_staged_region", c_stage_covered.load()},
                          {"copies_that_took_in_overlapping_regions", c_stage_merged.load()}, {"unions_over_the_size_limit", c_stage_merge_too_big.load()}, {"copies_from_the_frame_ring", c_stage_ring.load()},
                         {"mb_from_the_frame_ring", c_stage_ring_bytes.load() >> 20},
                         {"left_in_place_gpu_written", c_stage_written.load()}, {"left_in_place_too_big", c_stage_too_big.load()}, {"waits_for_the_ring", c_stage_waits.load()}}},
            {"recorder", {{"on", RecorderOn()}, {"jobs", c_jobs.load()},
                          {"time_ms_total", [] {
                               static constexpr const char* names[] = {"draw", "dispatch", "copy", "clear", "other", "upload", "copy_buffer", "copy_gds", "fill", "upload_initial", "upload_cpu_written", "submit"};
                               nlohmann::json t = nlohmann::json::object();
                               for (u32 i = 0; i <= static_cast<u32>(Work::Count); ++i) {
                                   t[names[i]] = {c_rec_run_ns[i].load() / 1000000, c_rec_run_n[i].load()};
                               }
                               t["asleep"] = {c_rec_sleep_ns.load() / 1000000, c_rec_sleeps.load()};
                               t["spin_hits"] = c_rec_spin_hits.load();
                               t["enqueue_on_producers"] = c_enqueue_ns.load() / 1000000;
                               return t;
                           }()}, {"most_queued", c_jobs_most.load()}, {"producer_waits_queue_full", c_job_waits_full.load()},
                          {"overlap_census", OverlapCensus::On() ? OverlapCensus::Report() : nlohmann::json{}}, {"hoisted_uploads", {{"on", HoistOn()}, {"hoisted", c_hoisted.load()}, {"mb", c_hoisted_bytes.load() >> 20}, {"in_place", c_hoist_in_place.load()}}}, {"drains", c_drains.load()}, {"splices", c_splices.load()}, {"splice_jobs", c_splice_jobs.load()}, {"splice_waits", c_splice_waits.load()}, {"splice_wait_us", c_splice_wait_us.load()}, {"ahead", {{"on", Core::TestDelay::SpliceAhead()}, {"splices", c_ahead_splices.load()}, {"no_runner", c_ahead_no_runner.load()}, {"query_open", c_ahead_query_open.load()}, {"held_work", c_ahead_held_work.load()}, {"held_jobs", c_ahead_held_jobs.load()}, {"held_us", c_ahead_held_us.load()}, {"runner_wait_us", c_ahead_runner_wait_us.load()}, {"jobs", c_ahead_jobs.load()}, {"unlocked", c_ahead_unlocked.load()}}}, {"splice_wait_us_by_label", [] { nlohmann::json j = nlohmann::json::array(); for (u32 i = 0; i < 16; ++i) { j.push_back({c_splice_by[i].load(), c_splice_wait_us_by[i].load()}); } return j; }()}, {"split_submits", c_splits.load()},
                          {"release_at_submit", ReleaseReport()}, {"effects_queue", EffectsReport()}, {"card_lanes", LanesReport(false)},
                          {"r4a_recorders_submissions_jobs_transition_jobs_worker_waits_batches", {Recorders(), c_r4a_submissions.load(), c_r4a_jobs.load(), c_r4a_transition_jobs.load(), c_r4a_worker_waits.load(), c_r4a_batches.load()}},
                          {"stage_own_overlap", c_stage_own_overlap.load()},
                          {"drain_wait_ms_mean", c_drains.load() ? static_cast<double>(c_drain_us.load()) / 1e3 / static_cast<double>(c_drains.load()) : 0.0}}},
            {"gpu_ms_by_work", work},
            {"gpu_by_pass", [] {
                 std::scoped_lock lock{mutex};
                 nlohmann::json out = nlohmann::json::array();
                 for (const auto& [k, t] : pass_totals) {
                     out.push_back({{"kind", k.kind == 0 ? "depth" : k.kind == 1 ? "color" : "gbuffer"}, {"width", k.width}, {"height", k.height}, {"ms_total", static_cast<double>(t.ns) / 1e6},
                                    {"passes", t.passes}, {"draws", t.draws}, {"counted", t.counted}, {"vs", t.vs}, {"prims", t.prims}, {"fs", t.fs}});
                 }
                 return out;
             }()},
            {"staging_gpu", {{"note", "the staging command buffer's GPU time (after its barrier): not part of gpu_ms_by_work"},
                             {"ms_total", static_cast<double>(stage_gpu_ns_total) / 1e6}, {"timed_submissions", stage_gpu_timed}}},
            {"test_tick_copies", c_tick_copies.load()},
            {"barrier_causes", [] {
                 nlohmann::json j = nlohmann::json::object();
                 const char* kinds[6] = {"draw", "dispatch", "copy", "clear", "other", "none"};
                 const char* hows[3] = {"read_after_write", "write_after_write", "write_after_read"};
                 const char* whats[4] = {"gds", "null_buffer", "buffer", "image"};
                 for (u32 k = 0; k < 6; ++k)
                     for (u32 h = 0; h < 3; ++h)
                         for (u32 w = 0; w < 4; ++w)
                             if (const u64 n = c_hazard_cause[k][h][w].load(); n != 0) {
                                 j[std::string(kinds[k]) + "." + hows[h] + "." + whats[w]] = n;
                             }
                 return j;
             }()},
            {"barriers_by_shader", [] {
                 nlohmann::json j = nlohmann::json::array();
                 if (!BarrierByShaderOn()) {
                     return j;
                 }
                 std::scoped_lock lock{bbs_mutex};
                 for (const auto& [tag, s] : bbs) {
                     j.push_back({{"shader", fmt::format("{:#x}", tag)}, {"checked", s.checked}, {"barriers", s.barriers}, {"raw", s.how[0]}, {"waw", s.how[1]}, {"war", s.how[2]}});
                 }
                 return j;
             }()},
            {"barriers_by_what_they_waited_for", [] {
                 nlohmann::json j = nlohmann::json::object();
                 for (u32 k = 1; k < 8; ++k) {
                     j[std::string((k & 1) ? "graphics" : "") + ((k & 2) ? "+compute" : "") + ((k & 4) ? "+transfer" : "")] = c_barrier_src[k].load();
                 }
                 return j;
             }()},
            {"barriers", {{"legacy_rule", LegacyBarriers()}, {"full_barriers", FullBarriers()}, {"commands_checked", c_hazard_checks.load()}, {"barriers_for_a_hazard", c_hazard_barriers.load()}, {"lantern_waits_skipped_overlap_unknown", {c_quiet_skipped.load(), c_quiet_overlap.load(), c_quiet_unknown.load()}},
                          {"barriers_at_command_buffer_begin", c_begin_barriers.load()}}},
            {"submits", c_submits.load()},
            {"submits_with_nothing_recorded", c_empty_submits.load()},
            {"render_passes", c_passes.load()},
            {"pass_ends", [] {
                 static const char* names[] = {"break", "barrier", "other_depth", "other_size", "other_colors", "submit", "transition", "job_draw", "job_dispatch", "job_copy",
                                               "job_clear", "job_other", "job_upload", "job_copy_buffer", "job_copy_gds", "job_fill", "job_upload_initial", "job_upload_unmap", "job_none"};
                 nlohmann::json j, shadow;
                 for (u32 k = 0; k < EndWhy::Count; ++k) {
                     if (const u64 v = c_pass_ends[k][0].load()) {
                         j[names[k]] = v;
                     }
                     if (const u64 v = c_pass_ends[k][1].load()) {
                         shadow[names[k]] = v;
                     }
                 }
                 return nlohmann::json{{"all", j}, {"shadow_2048_depth_only", shadow}};
             }()},
            {"waits", c_waits.load()},
            {"longest_wait_ms", c_wait_ms_max.load()},
            {"wait_ms_mean", c_waits.load() ? static_cast<double>(c_wait_us_total.load()) / 1e3 / static_cast<double>(c_waits.load()) : 0.0},
            {"host_ring_mb_used", c_ring_bytes.load() >> 20},
            {"host_ring_wraps", c_ring_wraps.load()},
            {"held_sent_for_a_wait", c_held_for_wait.load()},
            {"host_ring_overruns", c_ring_overrun.load()}};
}

} // namespace Core::Vkb::Stream

namespace Core::Vkb {
namespace {
thread_local u8 t_queue = NoQueue; ///< issue 74: the queue of the jobs this thread makes now
} // namespace
QueueScope::QueueScope(u32 queue) : saved(t_queue) {
    t_queue = queue <= 64 || queue == UnknownQueue ? static_cast<u8>(queue) : NoQueue;
}
QueueScope::~QueueScope() {
    t_queue = saved;
}
u8 CurrentQueue() {
    return t_queue;
}
namespace {
thread_local u32 t_late_data = 0; ///< issue 85
}
LateDataScope::LateDataScope() {
    ++t_late_data;
}
LateDataScope::~LateDataScope() {
    --t_late_data;
}
bool LateDataNow() {
    return t_late_data != 0;
}
bool ReleaseAtSubmit() {
    return Stream::ReleaseAtSubmitOn();
}
} // namespace Core::Vkb
