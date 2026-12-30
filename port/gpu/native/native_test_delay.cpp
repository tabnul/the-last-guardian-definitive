// SPDX-License-Identifier: GPL-2.0-or-later
// Sensitivity test switches: see native_test_delay.h. Test only, all off unless set.

#include "tlg_settings.h"
#include "native/native_answer_trace.h"
#include "native/picks.h"
#include "native/slot_blocks.h"
#include "native/engine_preset.h"
#include "native/trims.h"
#include "native/native_draw.h"
#include "native/native_game_time.h"
#include "native/native_test_delay.h"

#include <algorithm>
#include <array>
#include <vector>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <cstdio>
#include <deque>
#include <unordered_set>
#include <x86intrin.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_debug_server.h"
#include "native/native_vkb_stream.h"
#include "native/native_hooks.h"
#include "native/native_capture.h"
#include "common/path_util.h"
#include "native/shadps4/video_core/host_shaders/vkb_spin_comp.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include <vk_mem_alloc.h>
#include "native/shadps4/video_core/thread_usage.h"
#include "native/vkb_core/vkb_device.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef MemoryBarrier // (a Windows macro; vk::MemoryBarrier is used below)
#endif

namespace Core::TestDelay {

namespace Stream = Core::Vkb::Stream;

namespace {

u64 EnvUs(const char* name) {
    const char* e = std::getenv(name);
    return e != nullptr && *e != '\0' ? std::strtoull(e, nullptr, 10) : 0ull;
}

// the delays (us); start values from the environment, changed live by /test_delay
std::atomic<u64> d_render{EnvUs("TLG_TEST_DELAY_RENDER_US")};
std::atomic<u64> d_resolver{EnvUs("TLG_TEST_DELAY_RESOLVER_US")};
std::atomic<u64> d_record{EnvUs("TLG_TEST_DELAY_RECORD_US")};
std::atomic<u64> d_gpu{EnvUs("TLG_TEST_DELAY_GPU_US")};
std::atomic<u64> d_gpu_groups{1}; ///< issue 91: groups of that work: 1 keeps one unit of the card busy, some thousands fill all of them
std::atomic<u64> d_present{EnvUs("TLG_TEST_DELAY_PRESENT_US")};

constexpr u32 MaxTaskIds = 4096;
std::array<std::atomic<u32>, MaxTaskIds> task_us{};
std::array<std::atomic<u64>, MaxTaskIds> task_runs{};
std::mutex task_names_mutex;
std::array<std::string, MaxTaskIds> task_names; ///< every registered span (names given or not)
std::string tasks_asked = [] { const char* e = std::getenv("TLG_TEST_DELAY_TASK"); return e != nullptr ? std::string{e} : std::string{}; }();

std::atomic<u64> c_render{0}, c_resolver{0}, c_record{0}, c_gpu{0}, c_present{0}, c_gpu_skipped{0};
std::atomic<bool> armed{false};
std::atomic<bool> no_capture{false};
std::atomic<bool> no_cs_waw{false};
std::atomic<bool> sched_all{false};
std::atomic<u64> c_sched_polls{0}, c_sched_moved{0}, c_sched_multi{0}, c_sched_idle{0};
std::atomic<bool> twin_on{false};
std::atomic<bool> twin_census{false};
std::atomic<bool> publish_ids{[] { const char* e = std::getenv("TLG_PUBLISH_OBJECT_IDS"); return e != nullptr && e[0] == '1'; }()};
std::atomic<u32> twin_image{~0u};
std::mutex twin_mutex;
std::unordered_map<u64, u64> twin_first; ///< key -> hash seen in the tick's first image
struct TwinPassStats {
    u64 dsv = 0, rtv0 = 0;
    u64 reads[2]{}, draws[2]{}, ticks[2]{}, last_tick[2]{~0ull, ~0ull};
    u64 same = 0, missing = 0, moved = 0;
};
std::unordered_map<u64, TwinPassStats> twin_passes; ///< pass key -> counts over the run
u64 twin_tick = 0;
thread_local u64 t_twin_dsv = 0, t_twin_rtv0 = 0;
thread_local bool t_twin_override = false;
thread_local u32 t_twin_image = ~0u;
u32 ImageHere() {
    return t_twin_override ? t_twin_image : twin_image.load(std::memory_order_acquire);
}
std::unordered_set<u64> twin_hashes; ///< (site, hash) seen in the first image: a key missing in image 1 whose bytes image 0 had elsewhere = moved
constexpr u32 TwinSites = 12;
// cross-tick probe
std::atomic<bool> xtick_on{false};
std::atomic<bool> own_on{false};
std::atomic<bool> xcensus_on{false};
std::atomic<int> xcensus_kind{-1};
std::mutex xcensus_mutex;
std::unordered_map<u64, std::array<u64, 2>> xcensus_counts;
std::array<std::atomic<u64>, 2> xcensus_images{};
std::atomic<bool> job_times_on{false};
std::atomic<u32> xshots_extra{0}, xshots_real{0}, xshots_total{0};
std::atomic<bool> gbuf_half{false};
std::atomic<bool> gskip{false};
std::atomic<int> par_decal{-1}, par_decal_min{-1};
std::atomic<int> par_replay{-1}, par_replay_passes{-1}, par_replay_min{-1}, par_sun{-1};
std::atomic<bool> skip_list{true};
std::atomic<bool> post_queue{[] { const char* e = std::getenv("TLG_VKB_POST_QUEUE"); return e != nullptr && e[0] == '1'; }()};
std::atomic<bool> post_queue_no_labels{false};
std::atomic<bool> card_waves{true};
std::atomic<int> card_parts{31};
std::atomic<int> present_mode{0};
std::atomic<bool> card_lanes{[] { const char* e = std::getenv("TLG_CARD_LANES"); return e != nullptr && e[0] == '3'; }()};
std::atomic<bool> card_auto{[] { const char* e = std::getenv("TLG_CARD_LANES"); return e != nullptr && e[0] == '1'; }()};
std::atomic<u64> c_card_on{0}, c_card_off{0}, card_behind_pct{0};
std::atomic<bool> post_queue_check{[] { const char* e = std::getenv("TLG_VKB_POST_QUEUE_CHECK"); return e != nullptr && e[0] == '1'; }()};
std::atomic<int> compute_thread{-1};
// how long (pause instructions) a thread of ours looks for work before it sleeps
std::atomic<u32> resolver_spin{[] { const char* e = std::getenv("TLG_VKB_RESOLVER_SPIN"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 500u; }()};
std::atomic<u32> compute_spin{2000}, question_spin{20000};
std::atomic<u32> wait_nap{[] { const char* e = std::getenv("TLG_WAIT_NAP"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 1u; }()};
const u32 release_mode_default = [] { const char* e = std::getenv("TLG_VKB_RELEASE_AT_SUBMIT"); return e == nullptr || e[0] < '0' || e[0] > '2' ? 2u : static_cast<u32>(e[0] - '0'); }();
std::atomic<u32> release_mode{release_mode_default};
std::atomic<bool> question_first{[] { const char *e = std::getenv("TLG_VKB_QUESTION_FIRST"), *engine = std::getenv("TLG_NEW_ENGINE"); return e != nullptr && e[0] != 0 ? e[0] == '1' : engine != nullptr && engine[0] == '1'; }()}; // on with the new engine
std::atomic<u32> question_ways{[] { const char* e = std::getenv("TLG_VKB_QUESTION_WAYS"); return e != nullptr && e[0] != 0 ? static_cast<u32>(std::atoi(e)) : question_first.load() ? 121u + 512u + 1024u + 2048u : 0u; }()}; // (2 and 4: no gain seen at 30 FPS; 64: +5 % in spears on an RTX 4090, 30 December 2026)
std::atomic<bool> question_check{false};
std::atomic<bool> card_of_its_own{false}; ///< the dedicated engine preset is in force (QuestionCardKnown)
std::atomic<bool> freeze_sim{false}; ///< equivalence test: extra frames of the same tick until cleared (test only)
std::atomic<bool> splice_ahead{[] { const char* e = std::getenv("TLG_VKB_SPLICE_AHEAD"); return e == nullptr || e[0] != '0'; }()}; // DEFAULT since 2026-12-02 (owner)
std::atomic<u32> gchunks{[] { const char* e = std::getenv("TLG_VKB_PAR_GCHUNKS"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 2u; }()};
std::atomic<bool> gsplit{[] { const char* e = std::getenv("TLG_VKB_PAR_GSPLIT"); return e == nullptr || e[0] != '0'; }()};
std::atomic<u32> extra_objects{[] { const char* e = std::getenv("TLG_EXTRA_FRAMES_OBJECTS"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u; }()};
std::atomic<u32> extra_still{[] { const char* e = std::getenv("TLG_EXTRA_FRAMES_STILL"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u; }()};
std::atomic<u32> extra_s10{[] { const char* e = std::getenv("TLG_EXTRA_FRAMES_S10"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u; }()};
std::atomic<u32> extra_frames{[] { const char* e = std::getenv("TLG_EXTRA_FRAMES"); return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u; }()};
std::mutex own_mutex;
struct OwnHandle {
    u64 write_gen = 0, writer_program = 0, gen_written = 0, last_read_gen = 0, versioned_for = 0;
    std::vector<std::pair<u64, u64>> ranges; ///< written by tick work in write_gen
    u64 scene_reads = 0, overlap_reads = 0, overlap_bytes = 0, same_gen = 0, older_gen = 0, versioned_bytes = 0, scene_writes = 0, reader_program = 0;
    bool whole = false;
};
std::unordered_map<u64, OwnHandle> own_handles;
std::atomic<u64> c_own_whole_versions{0}, c_own_uses{0}, c_own_untagged{0}, c_own_tick_written{0}, c_own_versioned{0};
std::atomic<u64> own_first_gen{0}, own_last_gen{0};
std::mutex x_mutex;
struct XManifest {
    u64 gen = 0;
    bool sealed = false, probed = false;
    std::unordered_map<u64, std::array<u64, 5>> reads; ///< key -> {site, address, size, hash, tag}
    u64 late = 0, intra = 0;
};
std::deque<XManifest> x_manifests;
u64 x_fd[2]{}, x_fd_gen[2]{};
u64 x_gen_counter = 0, x_published = 0;
std::atomic<u64> x_cur_gen{0};
thread_local bool t_x_override = false;
thread_local u64 t_x_gen = 0;
thread_local u64 t_x_tag = 0;
std::atomic<bool> x_in_scene{false};
thread_local int t_x_scene = -1; ///< a pass worker: the scene flag of the hand-over (-1: use the render thread's)
struct XTagStats {
    u64 ranges = 0, changed = 0, bytes = 0, sites = 0;
};
std::unordered_map<u64, XTagStats> x_tags; ///< under x_mutex
std::array<std::atomic<u64>, TwinSites> c_x_probed{}, c_x_same{}, c_x_changed{}, c_x_bytes_changed{};
std::atomic<u64> c_x_probe_after_two{0}, c_x_ticks_probed{0}, c_x_outside{0}, c_x_late{0}, c_x_intra{0}, c_x_no_gen{0}, c_x_dropped{0}, c_x_probe_ns{0};
std::array<std::atomic<u64>, TwinSites> c_tw_first{}, c_tw_same{}, c_tw_differ{}, c_tw_missing{}, c_tw_moved{}, c_tw_bytes_differ{};
std::atomic<u64> c_ticks{0}, c_images{0}, c_query_gens{0}, c_flips{0};
std::atomic<u64> c_twins{0};
constexpr u32 MaxDropDeps = 8;
std::array<std::atomic<u64>, MaxDropDeps * 2> drop_deps{}; ///< pairs (task vtable, input vtable); 0 = empty
std::atomic<u32> drop_count{0};
std::array<std::atomic<u64>, MaxDropDeps> c_drop_used{};

// K7: the render side starts after the physics step
std::atomic<bool> k7_on{false};
std::atomic<u64> k7_cap_us{3000};
std::atomic<u64> k7_offset_us{0}; ///< K7b: the render thread's BeginRecording starts this much later (yielding its core), 0 = off
std::atomic<u64> c_k7_offsets{0};
std::atomic<u32> id_phys_update{~0u}, id_phys_end{~0u}, id_begin_rec{~0u};
std::atomic<bool> phys_active{false};
std::atomic<u64> c_k7_gates{0}, c_k7_waits{0}, c_k7_wait_us{0}, c_k7_capped{0};

// ---- Task profiler (/task_profile?seconds=8&hz=1000, perf-leads "profile inside the critical tasks"): every thread that runs engine task spans
// registers a slot with its current task (the innermost span); a sampler suspends each such thread, reads its instruction pointer and the slot,
// and counts (task, game-image offset). Only while a profile runs; nothing otherwise beyond a relaxed load per span.
struct TaskSlot {
    std::atomic<u32> tid{0};
    std::atomic<u32> task{~0u}; ///< innermost running span id, ~0u none
    u32 stack[16]{};
    u32 depth = 0;
};
constexpr u32 MaxTaskSlots = 64;
std::array<TaskSlot, MaxTaskSlots> task_slots;
std::atomic<u32> task_slot_count{0};
std::atomic<bool> task_profiling{false};
thread_local TaskSlot* t_slot = nullptr;
TaskSlot* MySlot() {
    if (t_slot == nullptr) {
        const u32 i = task_slot_count.fetch_add(1, std::memory_order_relaxed);
        if (i >= MaxTaskSlots) {
            static TaskSlot overflow;
            t_slot = &overflow;
            return nullptr;
        }
        t_slot = &task_slots[i];
#ifdef _WIN32
        t_slot->tid.store(GetCurrentThreadId(), std::memory_order_release);
#endif
    }
    return t_slot->tid.load(std::memory_order_relaxed) != 0 ? t_slot : nullptr;
}
void SlotPush(u32 id) {
    if (TaskSlot* sl = MySlot(); sl != nullptr) {
        if (sl->depth < 16) {
            sl->stack[sl->depth] = id;
        }
        ++sl->depth;
        sl->task.store(id, std::memory_order_relaxed);
    }
}
void SlotPop() {
    if (TaskSlot* sl = MySlot(); sl != nullptr && sl->depth > 0) {
        --sl->depth;
        sl->task.store(sl->depth > 0 && sl->depth <= 16 ? sl->stack[sl->depth - 1] : ~0u, std::memory_order_relaxed);
    }
}

} // namespace
bool TaskProfiling() {
    return task_profiling.load(std::memory_order_relaxed);
}
void ProfileJob(u32 function) {
    SlotPush(function);
}
void ProfileJobEnd() {
    SlotPop();
}
namespace {

// K4: the game's kernel semaphores (src/runtime_sema.c): meters in TSC cycles and the spin-before-sleep setting, handed over at boot
void (*sema_meters_fn)(u64*, int) = nullptr;
volatile u64* sema_spin_cycles = nullptr;
std::atomic<u64> sema_spin_us{0};
double TscPerUs() {
    static const double rate = [] {
        const auto t0 = std::chrono::steady_clock::now();
        const u64 c0 = __rdtsc();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const u64 c1 = __rdtsc();
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
        return static_cast<double>(c1 - c0) / us;
    }();
    return rate;
}
/// src/runtime.h, RUNTIME_WAIT_*: how the game's threads wait
enum : u32 { WaitSpin, WaitSpinHavok, WaitSpinMutex, WaitDirectSema };
std::atomic<u32> havok_spin_us{0};
void SetHavokSpin(u32 us) {
    havok_spin_us.store(us, std::memory_order_relaxed);
    if (sema_spin_cycles != nullptr) {
        sema_spin_cycles[WaitSpinHavok] = us != 0 ? static_cast<u64>(static_cast<double>(us) * TscPerUs()) : 0;
    }
}
void SetSemaSpin(u64 us) {
    sema_spin_us.store(us, std::memory_order_relaxed);
    if (sema_spin_cycles != nullptr) {
        *sema_spin_cycles = static_cast<u64>(static_cast<double>(us) * TscPerUs());
    }
}
nlohmann::json SemaJson() {
    nlohmann::json j;
    j["spin_us"] = sema_spin_us.load();
    if (sema_spin_cycles != nullptr) {
        j["havok_spin_us"] = havok_spin_us.load();
        j["mutex_looks"] = sema_spin_cycles[WaitSpinMutex];
        j["direct"] = sema_spin_cycles[WaitDirectSema];
    }
    if (sema_meters_fn == nullptr) {
        j["meters"] = "not connected";
        return j;
    }
    u64 m[9]{};
    sema_meters_fn(m, 9);
    const double r = TscPerUs();
    j["signals"] = m[0];
    j["signal_us_total"] = static_cast<double>(m[1]) / r;
    j["wakes"] = m[2];
    j["blocks"] = m[3];
    j["blocked_us_total"] = static_cast<double>(m[4]) / r;
    j["wake_latency_us_total"] = static_cast<double>(m[5]) / r;
    j["spin_hits"] = m[6];
    j["spin_us_total"] = static_cast<double>(m[7]) / r;
    j["waits"] = m[8];
    return j;
}
std::atomic<u64> skip_below{0}, c_skipped_dispatches{0};
std::mutex skip_keep_mutex;
std::vector<u64> skip_keep{0xe15f3156, 0x9369a7f3, 0x950403da, 0xb664417a, 0xb5a91460, 0xbdcd8c92};

std::string_view StripTask(std::string_view v) {
    return v.starts_with("Task:") ? v.substr(5) : v;
}

/// `list` = name@us[+name@us...]: each registered span of that name gets its delay; every other span none (task_names_mutex held)
void ApplyTaskList(const std::string& list) {
    for (u32 id = 0; id < MaxTaskIds; ++id) {
        if (task_names[id].empty()) {
            continue;
        }
        u32 us = 0;
        size_t pos = 0;
        while (pos < list.size()) {
            const size_t end = std::min(list.find('+', pos), list.size());
            const std::string_view item{list.data() + pos, end - pos};
            const size_t at = item.rfind('@');
            if (at != std::string_view::npos && StripTask(item.substr(0, at)) == StripTask(task_names[id])) {
                us = static_cast<u32>(std::strtoul(std::string{item.substr(at + 1)}.c_str(), nullptr, 10));
            }
            pos = end + 1;
        }
        if (us != task_us[id].load(std::memory_order_relaxed)) {
            task_us[id].store(us, std::memory_order_relaxed);
            if (us != 0) {
                LOG_WARNING(Core, "TEST DELAY ON: task {} +{} us at each run", task_names[id], us);
            }
        }
    }
}

// GPU spin (made on first use, on the recording thread). One invocation runs a chain of `steps` multiply-adds and writes the result to a small buffer: the write
// keeps the loop (a loop without output is dead code; RADV removed the earlier clock-read loop whole, so that delay never waited). How long a step takes differs per
// chip and clock, so it is measured where it runs: two timestamps around every spin, and the measured time per step turns the asked us into steps for the next
// spins. Until the first measurement is back (a few frames) the start guess is used.
constexpr u32 SpinSlots = 8;             ///< timestamp pairs in turn: a pair is read back when its slot comes round again, frames later
constexpr u64 SpinMaxUs = 1'000'000;     ///< one frame's spin stays below the drivers' GPU watchdog (Windows: 2 s; a 2.3 s spin lost the device on the AMD test box)
std::once_flag spin_once;
vk::DescriptorSetLayout spin_set_layout{};
vk::PipelineLayout spin_layout{};
vk::Pipeline spin_pipeline{};
vk::QueryPool spin_stamps{};
VkBuffer spin_sink = VK_NULL_HANDLE;
VmaAllocation spin_sink_allocation{};
double spin_tick_ns = 1.0;   ///< timestampPeriod
u64 spin_stamp_mask = ~0ull; ///< the graphics queue's timestampValidBits
bool spin_ok = false;
std::mutex spin_mutex;                       ///< the slots and the measurement below
std::array<u32, SpinSlots> spin_slot_steps{}; ///< steps recorded in each slot (0: not used yet)
u32 spin_next = 0;
double spin_ns_per_step = 25.0; ///< start guess (the AMD test box measures about 23), replaced by the measurement
u64 spin_measured = 0;          ///< spins measured
double spin_measured_ns = 0.0;  ///< their GPU time together
double spin_last_ns = 0.0;
std::atomic<u64> c_gpu_capped{0};

void MakeSpin() {
    const VkbVulkan::Instance& instance = Core::Vkb::Device::Instance();
    const vk::PhysicalDevice physical = instance.GetPhysicalDevice();
    const u32 family = instance.GetGraphicsQueueFamilyIndex();
    const auto families = physical.getQueueFamilyProperties();
    const u32 valid_bits = family < families.size() ? families[family].timestampValidBits : 0;
    if (valid_bits == 0) {
        LOG_ERROR(Render_Vulkan, "test delay: the GPU delay needs timestamps on the graphics queue (timestampValidBits 0): GPU delay off");
        return;
    }
    spin_stamp_mask = valid_bits >= 64 ? ~0ull : (1ull << valid_bits) - 1;
    spin_tick_ns = physical.getProperties().limits.timestampPeriod;
    const vk::Device device = instance.GetDevice();
    const vk::DescriptorSetLayoutBinding sink{.binding = 0, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute};
    spin_set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR, .bindingCount = 1, .pBindings = &sink}).value;
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(u32)};
    spin_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &spin_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range}).value;
    const std::span<const u32> code{VKB_SPIN_COMP};
    const vk::ShaderModule module = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()}).value;
    const auto [r, pipeline] = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = spin_layout});
    device.destroyShaderModule(module);
    const VkBufferCreateInfo buffer_info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 16, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO};
    if (r != vk::Result::eSuccess || vmaCreateBuffer(instance.GetAllocator(), &buffer_info, &alloc_info, &spin_sink, &spin_sink_allocation, nullptr) != VK_SUCCESS) {
        LOG_ERROR(Render_Vulkan, "test delay: spin pipeline or its buffer failed: GPU delay off");
        return;
    }
    spin_stamps = device.createQueryPool({.queryType = vk::QueryType::eTimestamp, .queryCount = 2 * SpinSlots}).value;
    spin_pipeline = pipeline;
    spin_ok = true;
}

void RecordSpin(vk::CommandBuffer cmd, u64 us) {
    std::call_once(spin_once, MakeSpin);
    if (!spin_ok) {
        c_gpu_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (us > SpinMaxUs) {
        if (c_gpu_capped.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_WARNING(Render_Vulkan, "test delay: GPU delay {} us is above the {} us a frame's spin may take (GPU watchdog): capped", us, SpinMaxUs);
        }
        us = SpinMaxUs;
    }
    std::scoped_lock lock{spin_mutex};
    const u32 groups = static_cast<u32>(std::clamp<u64>(d_gpu_groups.load(std::memory_order_relaxed), 1, 65535));
    if (static u32 before = 1; before != groups) { // measured anew, from a careful guess (too long a step loses the device)
        before = groups;
        spin_ns_per_step = groups == 1 ? 25.0 : 25.0 + groups / 4.0;
        spin_slot_steps.fill(0);
    }
    const u32 slot = spin_next;
    spin_next = (spin_next + 1) % SpinSlots;
    if (const u32 steps = spin_slot_steps[slot]; steps != 0) { // this slot's last spin, frames ago: its time per step
        std::array<u64, 4> stamps{}; // start, its availability, end, its availability
        const vk::Result status = Core::Vkb::Device::Instance().GetDevice().getQueryPoolResults(
            spin_stamps, 2 * slot, 2, sizeof(stamps), stamps.data(), 2 * sizeof(u64), vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability);
        if (status == vk::Result::eSuccess && stamps[1] != 0 && stamps[3] != 0) {
            const double ns = static_cast<double>((stamps[2] - stamps[0]) & spin_stamp_mask) * spin_tick_ns;
            spin_measured += 1;
            spin_measured_ns += ns;
            spin_last_ns = ns;
            if (steps >= 1000 && ns > 0.0) { // long enough that the dispatch's own start cost does not count
                spin_ns_per_step = ns / steps;
            }
        }
    }
    const double want = static_cast<double>(us) * 1000.0 / spin_ns_per_step;
    const u32 steps = static_cast<u32>(std::clamp(want, 1.0, 4294967295.0));
    spin_slot_steps[slot] = steps;
    // a serial step: everything before it finishes first, everything after waits for it (the stream's own barrier tracking does not see these: more order, never less)
    const vk::MemoryBarrier all{.srcAccessMask = vk::AccessFlagBits::eMemoryWrite, .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite};
    cmd.resetQueryPool(spin_stamps, 2 * slot, 2);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, all, {}, {});
    cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, spin_stamps, 2 * slot);
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, spin_pipeline);
    const vk::DescriptorBufferInfo sink_info{.buffer = spin_sink, .offset = 0, .range = 16};
    const vk::WriteDescriptorSet write{.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &sink_info};
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, spin_layout, 0, write);
    cmd.pushConstants(spin_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(steps), &steps);
    cmd.dispatch(groups, 1, 1);
    cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, spin_stamps, 2 * slot + 1);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, all, {}, {});
    c_gpu.fetch_add(1, std::memory_order_relaxed);
}

nlohmann::json SpinJson() {
    std::scoped_lock lock{spin_mutex};
    return {{"ns_per_step", spin_ns_per_step}, {"measured", spin_measured}, {"ms_mean", spin_measured != 0 ? spin_measured_ns / spin_measured / 1e6 : 0.0},
            {"ms_last", spin_last_ns / 1e6}, {"capped", c_gpu_capped.load()}};
}

nlohmann::json ReportJson() {
    nlohmann::json j;
    j["us"] = {{"render", d_render.load()}, {"resolver", d_resolver.load()}, {"record", d_record.load()}, {"gpu", d_gpu.load()}, {"present", d_present.load()}};
    j["ran"] = {{"render", c_render.load()}, {"resolver", c_resolver.load()}, {"record", c_record.load()}, {"gpu", c_gpu.load()}, {"gpu_skipped", c_gpu_skipped.load()},
                {"present", c_present.load()}};
    j["gpu_spin"] = SpinJson(); // the GPU delay as it really ran (measured by timestamps)
    nlohmann::json tasks = nlohmann::json::object();
    u32 spans = 0;
    std::scoped_lock lock{task_names_mutex};
    for (u32 i = 0; i < MaxTaskIds; ++i) {
        spans += task_names[i].empty() ? 0 : 1;
        if (const u32 us = task_us[i].load(std::memory_order_relaxed); us != 0) {
            tasks[task_names[i]] = {{"us", us}, {"runs", task_runs[i].load()}};
        }
    }
    j["tasks"] = tasks;
    j["task_list"] = tasks_asked;
    j["spans_registered"] = spans;
    j["no_capture"] = no_capture.load();
    j["no_cs_waw"] = no_cs_waw.load();
    j["sched_all"] = {{"on", sched_all.load()}, {"polls", c_sched_polls.load()}, {"moved", c_sched_moved.load()}, {"polls_moving_several", c_sched_multi.load()},
                      {"polls_idle", c_sched_idle.load()}};
    nlohmann::json drops = nlohmann::json::array();
    for (u32 i = 0; i < drop_count.load(); ++i) {
        drops.push_back({{"task", fmt::format("{:#x}", drop_deps[2 * i].load())}, {"input", fmt::format("{:#x}", drop_deps[2 * i + 1].load())}, {"used", c_drop_used[i].load()}});
    }
    j["drop_dep"] = drops;
    j["twin"] = {{"on", twin_on.load()}, {"twins", c_twins.load()}, {"census", twin_census.load()}, {"publish_ids", publish_ids.load()}};
    {
        nlohmann::json sites = nlohmann::json::array();
        for (u32 k = 0; k < TwinSites; ++k) {
            sites.push_back({{"first", c_tw_first[k].load()}, {"same", c_tw_same[k].load()}, {"differ", c_tw_differ[k].load()}, {"missing", c_tw_missing[k].load()}, {"moved", c_tw_moved[k].load()},
                             {"bytes_differ", c_tw_bytes_differ[k].load()}});
        }
        j["twin_census"] = sites;
        nlohmann::json xs = nlohmann::json::array();
        for (u32 k = 0; k < TwinSites; ++k) {
            xs.push_back({{"probed", c_x_probed[k].load()}, {"same", c_x_same[k].load()}, {"changed", c_x_changed[k].load()}, {"bytes_changed", c_x_bytes_changed[k].load()}});
        }
        j["xtick"] = {{"on", xtick_on.load()}, {"sites", xs}, {"ticks_probed", c_x_ticks_probed.load()}, {"outside", c_x_outside.load()}, {"late", c_x_late.load()},
                      {"intra", c_x_intra.load()}, {"no_gen", c_x_no_gen.load()}, {"dropped", c_x_dropped.load()}, {"probes_after_two_published", c_x_probe_after_two.load()}, {"probe_ms", static_cast<double>(c_x_probe_ns.load()) / 1e6}};
        {
            std::scoped_lock lock{x_mutex};
            std::vector<std::pair<u64, XTagStats>> tags(x_tags.begin(), x_tags.end());
            std::sort(tags.begin(), tags.end(), [](const auto& a, const auto& b) { return a.second.bytes > b.second.bytes; });
            nlohmann::json tj = nlohmann::json::array();
            for (size_t i = 0; i < tags.size() && i < 20; ++i) {
                if (tags[i].second.changed == 0) {
                    break;
                }
                char tag[24];
                std::snprintf(tag, sizeof(tag), "%016llx", static_cast<unsigned long long>(tags[i].first));
                tj.push_back({{"tag", tag}, {"ranges", tags[i].second.ranges}, {"changed", tags[i].second.changed}, {"bytes", tags[i].second.bytes}, {"sites", tags[i].second.sites}});
            }
            j["xtick"]["tags"] = tj;
        }
        {
            std::scoped_lock lock{xcensus_mutex};
            const double i0 = static_cast<double>(std::max<u64>(1, xcensus_images[0].load())), i1 = static_cast<double>(std::max<u64>(1, xcensus_images[1].load()));
            std::vector<std::pair<u64, std::array<u64, 2>>> rows(xcensus_counts.begin(), xcensus_counts.end());
            const auto diff = [&](const std::array<u64, 2>& c) { return std::abs(c[0] / i0 - c[1] / i1); };
            std::sort(rows.begin(), rows.end(), [&](const auto& a, const auto& b) { return diff(a.second) > diff(b.second); });
            nlohmann::json list = nlohmann::json::array();
            for (size_t i = 0; i < rows.size() && i < 40; ++i) {
                if (diff(rows[i].second) < 0.01) {
                    break;
                }
                char tag[24];
                std::snprintf(tag, sizeof(tag), "%016llx", static_cast<unsigned long long>(rows[i].first));
                list.push_back({{"program", tag}, {"per_real_image", rows[i].second[0] / i0}, {"per_extra_image", rows[i].second[1] / i1}});
            }
            j["xcensus"] = {{"on", xcensus_on.load()}, {"real_images", xcensus_images[0].load()}, {"extra_images", xcensus_images[1].load()},
                            {"programs", rows.size()}, {"differ", list}};
        }
        {
            std::scoped_lock lock{own_mutex};
            std::vector<std::pair<u64, const OwnHandle*>> hs;
            u64 tick_handles = 0, whole_read = 0;
            for (const auto& [h, o] : own_handles) {
                tick_handles += o.write_gen != 0 ? 1 : 0;
                whole_read += o.whole && o.overlap_reads != 0 ? 1 : 0;
                if (o.overlap_reads != 0) {
                    hs.push_back({h, &o});
                }
            }
            std::sort(hs.begin(), hs.end(), [](const auto& a, const auto& b) { return a.second->versioned_bytes > b.second->versioned_bytes; });
            nlohmann::json list = nlohmann::json::array();
            for (size_t i = 0; i < hs.size() && i < 40; ++i) {
                const OwnHandle& o = *hs[i].second;
                char wp[24], rp[24];
                std::snprintf(wp, sizeof(wp), "%016llx", static_cast<unsigned long long>(o.writer_program));
                std::snprintf(rp, sizeof(rp), "%016llx", static_cast<unsigned long long>(o.reader_program));
                list.push_back({{"whole", o.whole}, {"writer", wp}, {"reader", rp}, {"scene_reads", o.scene_reads}, {"overlap_reads", o.overlap_reads},
                                {"overlap_bytes", o.overlap_bytes}, {"versioned_bytes", o.versioned_bytes}, {"same_gen", o.same_gen}, {"older_gen", o.older_gen},
                                {"scene_writes", o.scene_writes}});
            }
            j["own"] = {{"on", own_on.load()}, {"uses", c_own_uses.load()}, {"untagged", c_own_untagged.load()}, {"tick_written_bytes", c_own_tick_written.load()},
                        {"versioned_bytes", c_own_versioned.load()}, {"handles_tick_written", tick_handles}, {"handles_read_by_scene", hs.size()}, {"whole_handles_read_by_scene", whole_read}, {"whole_versions", c_own_whole_versions.load()},
                        {"gens", own_last_gen.load() - own_first_gen.load()}, {"top", list}};
        }
        std::vector<const TwinPassStats*> list;
        {
            std::scoped_lock lock{twin_mutex};
            for (const auto& [k, ps] : twin_passes) {
                list.push_back(&ps);
            }
            std::sort(list.begin(), list.end(), [](const TwinPassStats* a, const TwinPassStats* b) { return a->reads[0] + a->reads[1] > b->reads[0] + b->reads[1]; });
            nlohmann::json passes = nlohmann::json::array();
            for (size_t i = 0; i < list.size() && i < 32; ++i) {
                const TwinPassStats& ps = *list[i];
                passes.push_back({{"dsv", ps.dsv}, {"rtv0", ps.rtv0}, {"reads0", ps.reads[0]}, {"reads1", ps.reads[1]}, {"draws0", ps.draws[0]}, {"draws1", ps.draws[1]}, {"ticks0", ps.ticks[0]}, {"ticks1", ps.ticks[1]},
                                  {"same", ps.same}, {"missing", ps.missing}, {"moved", ps.moved}});
            }
            j["twin_passes"] = passes;
            j["twin_ticks"] = twin_tick;
        }
    }
    j["ids"] = {{"ticks", c_ticks.load()}, {"images", c_images.load()}, {"query_gens", c_query_gens.load()}, {"flips", c_flips.load()}};
    j["k7"] = {{"on", k7_on.load()}, {"cap_us", k7_cap_us.load()}, {"gates", c_k7_gates.load()}, {"waits", c_k7_waits.load()}, {"wait_us", c_k7_wait_us.load()},
               {"capped", c_k7_capped.load()}, {"offset_us", k7_offset_us.load()}, {"offsets", c_k7_offsets.load()}, {"ids_known", id_phys_update.load() != ~0u && id_phys_end.load() != ~0u && id_begin_rec.load() != ~0u}};
    j["sema"] = SemaJson();
    j["skip_dispatch_below"] = skip_below.load();
    j["skipped_dispatches"] = c_skipped_dispatches.load();
    return j;
}

/// /test_delay?render=us&resolver=us&record=us&gpu=us&present=us&task=name@us+name@us ; ?off=1 clears every delay; no arguments: the state
nlohmann::json Endpoint(const Core::DebugServer::Params& p) {
    const auto set = [&p](const char* key, std::atomic<u64>& v) {
        if (const auto it = p.find(key); it != p.end()) {
            v.store(std::strtoull(it->second.c_str(), nullptr, 10), std::memory_order_relaxed);
        }
    };
    if (p.contains("off")) {
        for (std::atomic<u64>* v : {&d_render, &d_resolver, &d_record, &d_gpu, &d_present}) {
            v->store(0, std::memory_order_relaxed);
        }
        no_capture.store(false, std::memory_order_relaxed);
        release_mode.store(release_mode_default, std::memory_order_relaxed);
        Core::Picks::bits.store(Core::Picks::at_start, std::memory_order_relaxed);
        Core::Trims::bits.store(Core::Trims::at_start, std::memory_order_relaxed);
        Core::SlotBlocks::check.store(Core::SlotBlocks::check_at_start, std::memory_order_relaxed);
        Core::SlotBlocks::vram.store(Core::SlotBlocks::vram_at_start, std::memory_order_relaxed);
        freeze_sim.store(false, std::memory_order_relaxed);
        no_cs_waw.store(false, std::memory_order_relaxed);
        sched_all.store(false, std::memory_order_relaxed);
        drop_count.store(0, std::memory_order_release);
        twin_on.store(false, std::memory_order_relaxed);
        twin_census.store(false, std::memory_order_relaxed);
        publish_ids.store(false, std::memory_order_relaxed);
        xtick_on.store(false, std::memory_order_relaxed);
        own_on.store(false, std::memory_order_relaxed);
        job_times_on.store(false, std::memory_order_relaxed);
        extra_frames.store(0, std::memory_order_relaxed);
        k7_on.store(false, std::memory_order_relaxed);
        k7_offset_us.store(0, std::memory_order_relaxed);
        SetSemaSpin(0);
        skip_below.store(0, std::memory_order_relaxed);
        std::scoped_lock lock{task_names_mutex};
        tasks_asked.clear();
        ApplyTaskList(tasks_asked);
    }
    set("skip_dispatch_below", skip_below);
    if (const auto it = p.find("skip_keep"); it != p.end()) {
        std::scoped_lock lock{skip_keep_mutex};
        for (const char* q = it->second.c_str(); *q != 0;) {
            char* end = nullptr;
            const u64 h = std::strtoull(q, &end, 16);
            if (end == q) {
                break;
            }
            skip_keep.push_back(h);
            q = (*end == '+' || *end == ' ' || *end == ',') ? end + 1 : end;
        }
    }
    if (const auto it = p.find("k7"); it != p.end()) {
        k7_on.store(it->second == "1", std::memory_order_relaxed);
    }
    set("k7_cap_us", k7_cap_us);
    set("k7_offset_us", k7_offset_us);
    if (const auto it = p.find("sema_spin"); it != p.end()) {
        SetSemaSpin(std::strtoull(it->second.c_str(), nullptr, 10));
    }
    if (const auto it = p.find("havok_spin"); it != p.end()) {
        SetHavokSpin(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)));
    }
    if (sema_spin_cycles != nullptr) {
        if (const auto it = p.find("mutex_looks"); it != p.end()) {
            sema_spin_cycles[WaitSpinMutex] = std::strtoul(it->second.c_str(), nullptr, 10);
        }
        if (const auto it = p.find("sema_direct"); it != p.end()) {
            sema_spin_cycles[WaitDirectSema] = it->second == "1" ? 1 : 0;
        }
    }
    if (const auto it = p.find("sema_spin_main"); it != p.end()) { // K8: only the engine's task manager thread ("main") spins
        const u64 us = std::strtoull(it->second.c_str(), nullptr, 10);
        sema_spin_us.store(us, std::memory_order_relaxed);
        if (sema_spin_cycles != nullptr) {
            *sema_spin_cycles = us != 0 ? (static_cast<u64>(static_cast<double>(us) * TscPerUs()) | (u64{1} << 63)) : 0;
        }
    }
    if (const auto it = p.find("sched_all"); it != p.end()) {
        sched_all.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("twin"); it != p.end()) {
        twin_on.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("xcensus"); it != p.end()) {
        const bool on = it->second == "1";
        if (on) {
            std::scoped_lock lock{xcensus_mutex};
            xcensus_counts.clear();
            xcensus_images[0].store(0), xcensus_images[1].store(0);
        }
        xcensus_on.store(on, std::memory_order_relaxed);
    }
    if (const auto it = p.find("xshots"); it != p.end()) {
        // e<K> the extra present, r<K> the game's present: one shot, numbered K (one kind at a time: the screenshot slot takes one)
        const bool extra = !it->second.empty() && it->second[0] == 'e';
        const u32 k = static_cast<u32>(std::atoi(it->second.c_str() + 1));
        xshots_total.store(k + 1);
        (extra ? xshots_extra : xshots_real).store(1);
    }
    if (const auto it = p.find("gchunks"); it != p.end()) {
        gchunks.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("gsplit"); it != p.end()) {
        gsplit.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("ahead"); it != p.end()) {
        splice_ahead.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("picks"); it != p.end()) {
        Core::Picks::bits.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("doorbell_us"); it != p.end()) {
        doorbell_us.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("doorbell_old_lock"); it != p.end()) {
        doorbell_old_lock.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("trims"); it != p.end()) {
        Core::Trims::bits.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("slot_check"); it != p.end()) {
        Core::SlotBlocks::check.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("slot_vram"); it != p.end()) {
        Core::SlotBlocks::vram.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("slot_again"); it != p.end()) {
        Core::SlotBlocks::again.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("wind_step"); it != p.end()) {
        Core::NativeGameTime::SetWindStep(it->second == "1");
    }
    if (const auto it = p.find("question_first"); it != p.end()) {
        question_first.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("question_ways"); it != p.end()) {
        question_ways.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("question_check"); it != p.end()) {
        question_check.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("release"); it != p.end()) {
        release_mode.store(std::min(2u, static_cast<u32>(std::atoi(it->second.c_str()))), std::memory_order_relaxed);
    }
    if (const auto it = p.find("freeze_sim"); it != p.end()) {
        freeze_sim.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("par_decal"); it != p.end()) {
        par_decal.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("par_decal_min"); it != p.end()) {
        par_decal_min.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("par_replay"); it != p.end()) {
        par_replay.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("par_replay_passes"); it != p.end()) {
        par_replay_passes.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("compute_thread"); it != p.end()) {
        compute_thread.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("wait_nap"); it != p.end()) {
        wait_nap.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("resolver_spin"); it != p.end()) {
        resolver_spin.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("compute_spin"); it != p.end()) {
        compute_spin.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("question_spin"); it != p.end()) {
        question_spin.store(static_cast<u32>(std::strtoul(it->second.c_str(), nullptr, 10)), std::memory_order_relaxed);
    }
    if (const auto it = p.find("skip_list"); it != p.end()) {
        skip_list.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("par_sun"); it != p.end()) {
        par_sun.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("post_queue"); it != p.end()) {
        post_queue.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("card_waves"); it != p.end()) {
        card_waves.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("feathers"); it != p.end()) { // (the setting feather_count: 100, 50, 33; not saved)
        TlgSettings::Get().feather_count = std::clamp(std::atoi(it->second.c_str()), 0, 100);
    }
    if (const auto it = p.find("window_mode"); it != p.end()) { // (0 window, 1 borderless, 2 exclusive full screen; the window follows it within a picture)
        TlgSettings::Get().display_mode = std::clamp(std::atoi(it->second.c_str()), 0, 2);
    }
    if (const auto it = p.find("present_mode"); it != p.end()) {
        present_mode.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("card_parts"); it != p.end()) {
        card_parts.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("card_lanes"); it != p.end()) {
        card_auto.store(it->second == "auto", std::memory_order_relaxed);
        if (it->second != "auto") {
            card_lanes.store(it->second == "1", std::memory_order_relaxed);
        }
    }
    if (const auto it = p.find("post_queue_no_labels"); it != p.end()) {
        post_queue_no_labels.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("post_queue_check"); it != p.end()) {
        post_queue_check.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("par_replay_min"); it != p.end()) {
        par_replay_min.store(std::atoi(it->second.c_str()), std::memory_order_relaxed);
    }
    if (const auto it = p.find("gskip"); it != p.end()) {
        gskip.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("gbuf_half"); it != p.end()) {
        gbuf_half.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("xobj"); it != p.end()) {
        extra_objects.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("extra_still"); it != p.end()) {
        extra_still.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("extra_s10"); it != p.end()) {
        extra_s10.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("video"); it != p.end()) { // every presented frame recorded for N seconds (user/screenshots, the Shift+F12 recorder)
        TlgCapture::RequestVideo(std::atof(it->second.c_str()));
    }
    if (const auto it = p.find("extra_frames"); it != p.end()) {
        extra_frames.store(static_cast<u32>(std::atoi(it->second.c_str())), std::memory_order_relaxed);
    }
    if (const auto it = p.find("job_times"); it != p.end()) {
        job_times_on.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("own"); it != p.end()) {
        const bool on = it->second == "1";
        if (on) {
            std::scoped_lock lock{own_mutex};
            own_handles.clear();
            own_first_gen.store(0), own_last_gen.store(0);
        }
        own_on.store(on, std::memory_order_relaxed);
    }
    if (const auto it = p.find("xtick"); it != p.end()) {
        xtick_on.store(it->second == "1", std::memory_order_relaxed);
        if (it->second == "1") {
            std::scoped_lock lock{x_mutex};
            x_tags.clear();
        }
    }
    if (const auto it = p.find("publish_ids"); it != p.end()) {
        publish_ids.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("twin_census"); it != p.end()) {
        const bool on = it->second == "1";
        twin_census.store(on, std::memory_order_relaxed);
        if (on) {
            {
                std::scoped_lock lock{twin_mutex};
                twin_passes.clear();
                twin_tick = 0;
            }
            twin_on.store(true, std::memory_order_relaxed);
        }
    }
    if (const auto it = p.find("drop_dep"); it != p.end()) { // task:input+task:input (hex Ghidra vtables)
        drop_count.store(0, std::memory_order_release);
        u32 n = 0;
        for (const char* q = it->second.c_str(); *q != 0 && n < MaxDropDeps;) {
            char* end = nullptr;
            const u64 task = std::strtoull(q, &end, 16);
            if (end == q || *end != ':') {
                break;
            }
            const char* q2 = end + 1;
            const u64 input = std::strtoull(q2, &end, 16);
            if (end == q2) {
                break;
            }
            drop_deps[2 * n].store(task, std::memory_order_relaxed);
            drop_deps[2 * n + 1].store(input, std::memory_order_relaxed);
            c_drop_used[n].store(0, std::memory_order_relaxed);
            ++n;
            q = (*end == '+' || *end == ' ' || *end == ',') ? end + 1 : end;
        }
        drop_count.store(n, std::memory_order_release);
    }
    if (const auto it = p.find("no_cs_waw"); it != p.end()) {
        no_cs_waw.store(it->second == "1", std::memory_order_relaxed);
    }
    if (const auto it = p.find("no_capture"); it != p.end()) {
        no_capture.store(it->second == "1", std::memory_order_relaxed);
    }
    set("render", d_render);
    set("resolver", d_resolver);
    set("record", d_record);
    set("gpu", d_gpu);
    set("gpu_groups", d_gpu_groups);
    set("present", d_present);
    if (const auto it = p.find("task"); it != p.end()) {
        std::scoped_lock lock{task_names_mutex};
        tasks_asked = it->second;
        ApplyTaskList(tasks_asked);
    }
    if (p.size() != 0) {
        LOG_WARNING(Core, "TEST DELAY set: render {} us, resolver {} us, record {} us, gpu {} us, present {} us, tasks '{}'", d_render.load(), d_resolver.load(),
                    d_record.load(), d_gpu.load(), d_present.load(), tasks_asked);
    }
    return ReportJson();
}

// ---- K1 thread layout test (/test_layout, design review 2026-12-01): affinity masks by thread group, applied live, re-applied about once a second for
// threads made since. Groups by thread name: render = ps4render*, backend = vkb:* and tlg:Present, engine = workerThread* and main, havok =
// HavokWorkerThread, other = everything else. A mask of 0 (or ?off=1) = every logical CPU of the process. Test only.
constexpr const char* LayoutGroups[] = {"render", "backend", "engine", "havok", "other"};
std::array<std::atomic<u64>, 5> layout_mask{};
// K6: thread priority by group (Windows THREAD_PRIORITY_*: -2 lowest .. 2 highest); kNoPrio = leave it. Each thread's own priority is kept from the
// first change and given back by ?off=1.
constexpr int kNoPrio = 100;
std::array<std::atomic<int>, 5> layout_prio{kNoPrio, kNoPrio, kNoPrio, kNoPrio, kNoPrio};
std::mutex prio_mutex;
std::unordered_map<u32, int> prio_original;
std::atomic<bool> layout_on{false};
std::atomic<u64> c_layout_threads{0}, c_layout_applied{0};

u32 GroupOf(const std::string& name) {
    if (name.starts_with("ps4render")) return 0;
    if (name.starts_with("vkb:") || name == "tlg:Present") return 1;
    if (name.starts_with("workerThread") || name == "main") return 2;
    if (name == "HavokWorkerThread") return 3;
    return 4;
}

void ApplyLayout() {
#ifdef _WIN32
    DWORD_PTR process = 0, system = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &process, &system);
    u64 n = 0;
    for (const auto& [tid, name] : VideoCore::ThreadNames()) {
        const u64 m = layout_mask[GroupOf(name)].load(std::memory_order_relaxed);
        const int pr = layout_prio[GroupOf(name)].load(std::memory_order_relaxed);
        if (const HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, tid); h != nullptr) {
            if (SetThreadAffinityMask(h, m != 0 ? static_cast<DWORD_PTR>(m & process) : process) != 0) {
                ++n;
            }
            std::scoped_lock lock{prio_mutex};
            if (pr != kNoPrio) {
                prio_original.try_emplace(tid, GetThreadPriority(h));
                SetThreadPriority(h, pr);
            } else if (const auto it = prio_original.find(tid); it != prio_original.end()) {
                SetThreadPriority(h, it->second); // back to its own priority
                prio_original.erase(it);
            }
            CloseHandle(h);
        }
    }
    c_layout_threads.store(n, std::memory_order_relaxed);
    c_layout_applied.fetch_add(1, std::memory_order_relaxed);
#endif
}

nlohmann::json LayoutEndpoint(const Core::DebugServer::Params& p) {
    if (p.contains("off")) {
        for (auto& m : layout_mask) {
            m.store(0, std::memory_order_relaxed);
        }
        for (auto& pr : layout_prio) {
            pr.store(kNoPrio, std::memory_order_relaxed);
        }
    }
    for (u32 g = 0; g < 5; ++g) {
        if (const auto it = p.find(LayoutGroups[g]); it != p.end()) {
            layout_mask[g].store(std::strtoull(it->second.c_str(), nullptr, 0), std::memory_order_relaxed);
        }
        if (const auto it = p.find(std::string{"prio_"} + LayoutGroups[g]); it != p.end()) {
            layout_prio[g].store(std::clamp(std::atoi(it->second.c_str()), -2, 2), std::memory_order_relaxed);
        }
    }
    bool any = false;
    for (const auto& m : layout_mask) {
        any |= m.load(std::memory_order_relaxed) != 0;
    }
    for (const auto& pr : layout_prio) {
        any |= pr.load(std::memory_order_relaxed) != kNoPrio;
    }
    if (p.size() != 0) {
        ApplyLayout(); // (also resets every thread to the process mask when all are 0)
        layout_on.store(any, std::memory_order_relaxed);
        LOG_WARNING(Core, "TEST LAYOUT: render {:#x} backend {:#x} engine {:#x} havok {:#x} other {:#x} ({} threads)", layout_mask[0].load(), layout_mask[1].load(),
                    layout_mask[2].load(), layout_mask[3].load(), layout_mask[4].load(), c_layout_threads.load());
    }
    nlohmann::json j;
    for (u32 g = 0; g < 5; ++g) {
        j["masks"][LayoutGroups[g]] = fmt::format("{:#x}", layout_mask[g].load());
        j["priority"][LayoutGroups[g]] = layout_prio[g].load() == kNoPrio ? nlohmann::json("own") : nlohmann::json(layout_prio[g].load());
    }
    j["on"] = layout_on.load();
    j["threads_set"] = c_layout_threads.load();
    j["applied"] = c_layout_applied.load();
    return j;
}

#ifdef _WIN32
// The scripts inside the samples (/task_profile?lua=1). The script machine keeps a record per call (state + 0x18 first, + 0x28 the running one, 0x18 bytes: {the
// caller's base, the caller's place}); the function lies in the slot below its base; function + 0x10 its text: + 0x20 the instructions, + 0x48 where it comes from
// {line, last line, count, + 0x10 a line per instruction, + 0x28 the file, + 0x30 the name}. Read through the system: a wrong pointer only ends the walk.
template <class T>
T Peek(u64 address) {
    T value{};
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), &value, sizeof(T), &got) != 0 && got == sizeof(T) ? value : T{};
}
constexpr u64 LuaRunFrom = 0x024a8e80, LuaRunTo = 0x024a8e80 + 30912; ///< HksVm_Execute
u64 LuaState() {
    const u64 app = Peek<u64>(NativeDraw::ImageBase() + (0x069a1b40 - 0x1000000));
    const u64 holder = app != 0 ? Peek<u64>(Peek<u64>(app + 0x40) + 0x20) : 0;
    return holder != 0 ? Peek<u64>(holder + 8) : 0;
}
struct LuaFrame {
    u64 text = 0; ///< the function's text; 0 = a function of the game
    s32 line = 0;
};
u32 LuaFrames(const CONTEXT& ctx, std::array<LuaFrame, 24>& out, s32& op) {
    const u64 state = LuaState();
    const u64 first = Peek<u64>(state + 0x18), last = Peek<u64>(state + 0x28);
    if (state == 0 || last < first || last - first > 0x18 * 400) {
        return 0;
    }
    op = -1;
    u64 base = Peek<u64>(state + 0x50), place = 0; // (the running function's place is only in a register)
    u32 n = 0;
    for (u64 record = last; record > first && n < out.size(); record -= 0x18) {
        LuaFrame f{};
        if ((Peek<u32>(base - 0x10) & 0xf) == 9) {
            f.text = Peek<u64>(Peek<u64>(base - 8) + 0x10);
            const u64 code = Peek<u64>(f.text + 0x20), from = Peek<u64>(f.text + 0x48);
            const u32 count = Peek<u32>(from + 8);
            const u64 in = place;
            if (n == 0) {
                for (const u64 r : {ctx.Rax, ctx.Rbx, ctx.Rcx, ctx.Rdx, ctx.Rsi, ctx.Rdi, ctx.R8, ctx.R9, ctx.R10, ctx.R11, ctx.R12, ctx.R13, ctx.R14, ctx.R15}) {
                    if (r >= code && r < code + 4ull * count && (r & 3) == (code & 3)) {
                        place = r;
                        break;
                    }
                }
                op = place != 0 ? static_cast<s32>(Peek<u32>(place) >> 25) : -1;
            }
            const u64 at = n == 0 ? place : in;
            f.line = at >= code && at < code + 4ull * count ? Peek<s32>(Peek<u64>(from + 0x10) + ((at - code) & ~3ull)) : 0;
        }
        out[n++] = f;
        base = Peek<u64>(record);
        place = Peek<u64>(record + 8) - 4;
    }
    return n;
}
std::string LuaText(u64 string) {
    std::array<char, 200> text{};
    for (u32 i = 0; string != 0 && i + 1 < text.size(); ++i) {
        if ((text[i] = Peek<char>(string + 0x14 + i)) == 0) {
            break;
        }
    }
    for (char& c : text) {
        c = c != 0 && (c < 32 || c > 126) ? '?' : c;
    }
    return text.data();
}
#endif

nlohmann::json TaskProfile(const Core::DebugServer::Params& p) {
    nlohmann::json j;
#ifdef _WIN32
    u32 stacks_of = p.contains("stacks") ? static_cast<u32>(std::strtoul(p.at("stacks").c_str(), nullptr, 16)) : 0u; // a job's callback: its samples with the chain of callers
    if (p.contains("stacks") && p.at("stacks").find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) { // or a task by its name: its samples the same way
        std::scoped_lock lock{task_names_mutex};
        stacks_of = ~0u - 1; // (a name nobody has: no samples)
        for (u32 id = 0; id < MaxTaskIds; ++id) {
            if (task_names[id] == "Task:" + p.at("stacks") || task_names[id] == p.at("stacks")) {
                stacks_of = id;
                break;
            }
        }
    }
    const bool lua = p.contains("lua"); // every sample inside the game's script machine, with the script functions that called each other
    auto stacks = nlohmann::json::array(), scripts = nlohmann::json::array();
    std::unordered_map<u64, u32> texts;
    const double seconds = p.contains("seconds") ? std::atof(p.at("seconds").c_str()) : 8.0;
    const u32 hz = p.contains("hz") ? static_cast<u32>(std::strtoul(p.at("hz").c_str(), nullptr, 10)) : 1000u;
    const u64 base = Core::GuestHooks::EbootBase();
    for (auto& sl : task_slots) { // fresh stacks: spans that began before the profile are not known (their samples count as "(none)" until they end)
        sl.depth = 0;
        sl.task.store(~0u, std::memory_order_relaxed);
    }
    task_profiling.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // slots of threads that run spans register now
    const u32 n_slots = std::min(task_slot_count.load(), MaxTaskSlots);
    std::vector<HANDLE> handles(n_slots, nullptr);
    for (u32 i = 0; i < n_slots; ++i) {
        handles[i] = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, task_slots[i].tid.load());
    }
    std::unordered_map<u64, u32> counts; // (task << 32) | image offset (or 0xffffffff outside the image)
    std::unordered_map<u32, std::unordered_map<u64, u32>> host;      // task -> instruction pointer outside the game image -> samples
    u64 samples = 0;
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    const auto period = std::chrono::nanoseconds(1'000'000'000ull / std::max(hz, 1u));
    auto next = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < end) {
        for (u32 i = 0; i < n_slots; ++i) {
            if (handles[i] == nullptr || SuspendThread(handles[i]) == static_cast<DWORD>(-1)) {
                continue;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            const bool ok = GetThreadContext(handles[i], &ctx) != 0;
            const u32 task = task_slots[i].task.load(std::memory_order_relaxed);
            std::array<u64, 40> chain{};
            u32 links = 0;
            std::array<LuaFrame, 24> frames{};
            u32 depth = 0;
            s32 op = -1;
            if (ok && ((lua && task != ~0u) || (stacks_of != 0 && task == stacks_of)) && stacks.size() < (lua ? 200000u : 30000u)) { // (the game keeps frame pointers; read through the system, a wrong one only ends the chain)
                chain[links++] = ctx.Rip;
                for (u64 frame = ctx.Rbp, two[2]; links < chain.size(); frame = two[0]) {
                    SIZE_T got = 0;
                    if (frame < 0x10000 || (frame & 7) != 0 || ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(frame), two, 16, &got) == 0 || got != 16) {
                        break;
                    }
                    chain[links++] = two[1];
                    if (two[0] <= frame) {
                        break;
                    }
                }
            }
            if (lua && std::any_of(chain.begin(), chain.begin() + links, [&](u64 at) { return at - base >= LuaRunFrom - 0x1000000 && at - base < LuaRunTo - 0x1000000; })) {
                depth = LuaFrames(ctx, frames, op);
            }
            ResumeThread(handles[i]);
            if (lua) {
                links = depth != 0 ? links : 0;
                if (depth != 0) {
                    auto one = nlohmann::json::array({task < MaxTaskIds ? task_names[task] : fmt::format("job {:08x}", task), op});
                    for (u32 k = 0; k < depth; ++k) {
                        one.push_back({frames[k].text != 0 ? static_cast<s32>(texts.try_emplace(frames[k].text, static_cast<u32>(texts.size())).first->second) : -1, frames[k].line});
                    }
                    scripts.push_back(std::move(one));
                }
            }
            if (!ok) {
                continue;
            }
            const u64 off = ctx.Rip >= base && ctx.Rip - base < 0x8000000ull ? ctx.Rip - base : 0xffffffffull;
            if (links != 0) {
                auto one = nlohmann::json::array();
                for (u32 k = 0; k < links; ++k) {
                    if (lua && k > 0 && chain[k - 1] - base >= LuaRunFrom - 0x1000000 && chain[k - 1] - base < LuaRunTo - 0x1000000) {
                        break; // (what calls the script machine is not looked at)
                    }
                    one.push_back(chain[k] >= base && chain[k] - base < 0x8000000ull ? chain[k] - base + 0x1000000 : 0);
                }
                stacks.push_back(std::move(one));
            }
            ++counts[(static_cast<u64>(task) << 32) | off];
            if (off == 0xffffffffull) {
                ++host[task][ctx.Rip];
            }
            ++samples;
        }
        next += period;
        std::this_thread::sleep_until(next);
    }
    task_profiling.store(false, std::memory_order_release);
    for (HANDLE h : handles) {
        if (h != nullptr) {
            CloseHandle(h);
        }
    }
    // per task: samples and the image offsets (Ghidra address = offset + 0x1000000)
    std::unordered_map<u32, std::vector<std::pair<u32, u32>>> per;
    std::unordered_map<u32, u64> per_total;
    for (const auto& [k, c] : counts) {
        per[static_cast<u32>(k >> 32)].push_back({static_cast<u32>(k), c});
        per_total[static_cast<u32>(k >> 32)] += c;
    }
    j["samples"] = samples;
    j["stacks"] = std::move(stacks);
    if (lua) { // per sample of `stacks`: [task, instruction, [function, line] from the running one outwards]
        std::vector<nlohmann::json> names(texts.size());
        for (const auto& [text, index] : texts) {
            const u64 from = Peek<u64>(text + 0x48);
            names[index] = {LuaText(Peek<u64>(from + 0x28)), Peek<s32>(from), Peek<s32>(from + 4), LuaText(Peek<u64>(from + 0x30))};
        }
        j["scripts"] = std::move(scripts);
        j["lua_state"] = LuaState();
        j["script_functions"] = names;
    }
    j["threads"] = n_slots;
    j["seconds"] = seconds;
    j["hz"] = hz;
    j["note"] = "per task: samples and [ghidra address, samples] of the sampled instruction (0 = outside the game image: our code, system, driver)";
    auto& tasks = j["tasks"] = nlohmann::json::object();
    std::scoped_lock lock{task_names_mutex};
    for (auto& [task, list] : per) {
        std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        const std::string name = task == ~0u ? std::string{"(none)"} : task < MaxTaskIds && !task_names[task].empty() ? task_names[task] : task >= MaxTaskIds ? fmt::format("job {:08x}", task) : fmt::format("span {}", task);
        auto& t = tasks[name];
        t["samples"] = per_total[task];
        auto& top = t["top"] = nlohmann::json::array();
        for (size_t i = 0; i < list.size() && i < 400; ++i) {
            top.push_back({list[i].first == 0xffffffffu ? 0u : list[i].first + 0x1000000u, list[i].second});
        }
        // outside the game image: module + offset (tlg-probe.exe offsets resolve with llvm-symbolizer)
        std::unordered_map<std::string, u32> by_place;
        for (const auto& [rip, c] : host[task]) {
            HMODULE module = nullptr;
            std::string place = "unknown";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(rip), &module) &&
                module != nullptr) {
                char path[MAX_PATH]{};
                GetModuleFileNameA(module, path, MAX_PATH);
                std::string mod{path};
                mod = mod.substr(mod.find_last_of("\/") + 1);
                place = fmt::format("{}+{:#x}", mod, rip - reinterpret_cast<u64>(module));
            }
            by_place[place] += c;
        }
        std::vector<std::pair<std::string, u32>> places(by_place.begin(), by_place.end());
        std::sort(places.begin(), places.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        auto& hj = t["host"] = nlohmann::json::array();
        for (size_t i = 0; i < places.size() && i < 300; ++i) {
            hj.push_back({places[i].first, places[i].second});
        }
    }
#else
    (void)p;
    j["error"] = "Windows only";
#endif
    return j;
}

void RegisterEndpoint() {
    static std::once_flag once;
    std::call_once(once, [] {
        Core::DebugServer::Register("/picks", "the four small savings of picks.h (/test_delay?picks=BITS): which are on, what they did", [](const Core::DebugServer::Params&) -> nlohmann::json {
            using namespace Core::Picks;
            nlohmann::json who = nlohmann::json::array();
            {
                const std::scoped_lock lock{check_mutex};
                for (const auto& [r, n] : readers) {
                    who.push_back({{"site", fmt::format("{:08x}", r.site)}, {"size", {r.width, r.height}}, {"row_pitch", r.row_pitch}, {"same_thread", r.same_thread},
                                   {"same_layout", r.same_layout}, {"direct", r.direct}, {"reads", n}});
                }
            }
            return {{"readers", who}, {"wet_lists_same", wet_lists_same.load()}, {"wet_lists_different", wet_lists_different.load()}, {"wet_lists_unseen", wet_lists_unseen.load()},
                    {"wet_list_uploaded_by_another_thread", wet_other_thread.load()}, {"bits", bits.load()}, {"wet_lists", wet_lists.load()}, {"wet_lists_where_no_force_acts", wet_lists_idle.load()}, {"wet_steps_run", wet_steps.load()},
                    {"wet_steps_left_out", wet_left_out.load()}, {"reads_direct", reads_direct.load()}, {"reads_copied", reads_copied.load()}, {"searches_checked", searches_checked.load()}, {"searches_different", searches_different.load()}};
        });
        Core::DebugServer::Register("/engine_preset", "the engine preset in force (issue 88, engine_preset.h) and the settings that hang on it", [](const Core::DebugServer::Params&) -> nlohmann::json {
            return {{"preset", Core::EnginePreset::Name()}, {"by_hand", Core::EnginePreset::by_hand.load()}, {"depth_scans_together", Core::Trims::On(Core::Trims::ScanTogether)},
                    {"question_ways", question_ways.load()}, {"workers_sleep", Core::EnginePreset::WorkersSleep()}, {"trico_order", Core::EnginePreset::TricoOrder()},
                    {"threads_stay_awake", card_of_its_own.load() && std::thread::hardware_concurrency() >= 12}, {"lanes", CardAutoJson()}};
        });
        Core::DebugServer::Register("/trims", "the small savings of trims.h (/test_delay?trims=BITS): which are on, how often each engine lock was found taken, window clears", [](const Core::DebugServer::Params&) -> nlohmann::json {
            using namespace Core::Trims;
            constexpr const char* Names[] = {"animation", "scripts", "post_effects", "loading"};
            nlohmann::json locks = nlohmann::json::object();
            for (std::size_t i = 0; i < places.size(); ++i) {
                const PlaceCount& c = places[i];
                locks[Names[i]] = {{"found_taken", c.waits.load()}, {"tries", c.steps.load()}, {"waited_us", c.ns.load() / 1000}, {"longest_us", c.longest_ns.load() / 1000}};
            }
            return {{"bits", bits.load()}, {"locks", locks}, {"window_clears", clears.load()}, {"window_clears_left_out", clears_left_out.load()}};
        });
        Core::DebugServer::Register("/step_list", "?ms=60[&every=1]: every job of the next pictures with its shader, time marks on the card, waits and the memory it reads and writes (issue 91)", [](const Core::DebugServer::Params& p) -> nlohmann::json {
            const auto it = p.find("ms");
            return Stream::StepList(it != p.end() ? static_cast<u32>(std::atoi(it->second.c_str())) : 60u, p.contains("every"));
        });
        Core::DebugServer::Register("/card_lanes", "two lanes on the card (issue 91): what went where, and what one lane waited for (the list starts over)", [](const Core::DebugServer::Params&) -> nlohmann::json { return Stream::LanesReport(true); });
        Core::DebugServer::Register("/answer_trace", "?on=0|1: times of the game's physics questions (native_answer_trace.h); without arguments the last ones", [](const Core::DebugServer::Params& p) -> nlohmann::json {
            namespace T = Core::AnswerTrace;
            if (const auto it = p.find("on"); it != p.end()) {
                T::uses_on.store(it->second == "1" && p.contains("uses"));
                T::jobs_on.store(it->second == "1" && p.contains("jobs"));
                {
                    const std::scoped_lock lock{T::jobs_mutex};
                    T::card_jobs.clear();
                }
                T::on.store(it->second == "1");
                return {{"on", T::On()}};
            }
            nlohmann::json list = nlohmann::json::array();
            for (const T::Asked& a : T::asked) {
                const u64 v = a.value.load();
                if (v == ~0ull) { // (went first, in a parcel of its own)
                    if (a.card_end.load() != 0) {
                        list.push_back({{"first", true}, {"queue", a.queue.load()}, {"made", a.made.load()}, {"taken", a.taken.load()}, {"sent", a.sent.load()}, {"done", a.done.load()}, {"told", a.told.load()},
                                        {"card_first", a.card_first.load()}, {"card_unit", a.card_unit.load()}, {"card_end", a.card_end.load()}, {"jobs", a.jobs.load()}, {"popped", a.popped.load()}, {"recorded", a.before.load()}, {"longest", a.longest.load()}, {"longest_job", a.longest_job.load()}, {"busy", a.busy.load()}, {"line", a.line.load()}, {"doing", a.doing.load()}, {"doing_since", a.doing_since.load()}, {"before_jobs", a.before_jobs.load()}, {"before_longest", a.before_longest.load()}, {"before_longest_kind", a.before_longest_kind.load()},
                                        {"sub_in", a.sub_in.load()}, {"sub_freed", a.sub_freed.load()}, {"sub_ended", a.sub_ended.load()}, {"sub_call", a.sub_call.load()}, {"sub_called", a.sub_called.load()}, {"sub_waits", a.sub_waits.load()}, {"first_begin", a.first_begin.load()}});
                    }
                    continue;
                }
                const T::Sent &s = T::sent[v % T::Kept], &b = T::sent[(v - 1) % T::Kept];
                if (v < 2 || s.value.load() != v || b.value.load() != v - 1 || s.end.load() == 0 || b.end.load() == 0) {
                    continue;
                }
                list.push_back({{"value", v}, {"made", a.made.load()}, {"taken", a.taken.load()}, {"closed", a.closed.load()}, {"sent", s.sent.load()}, {"queue", a.queue.load()}, {"popped", a.popped.load()}, {"before", a.before.load()}, {"done", a.done.load()},
                                {"told", a.told.load()}, {"card_first", s.first.load()}, {"card_unit", s.unit.load()}, {"card_end", s.end.load()}, {"card_before_first", b.first.load()},
                                {"card_before_end", b.end.load()}, {"before_sent", b.sent.load()}, {"jobs", s.jobs.load()}, {"jobs_before_unit", s.jobs_before_unit.load()}, {"stage_first", s.stage_first.load()}, {"stage_end", s.stage_end.load()}, {"buffers", s.stage_bytes.load()}});
            }
            nlohmann::json asks = nlohmann::json::array(), reads = nlohmann::json::array(); // (the question's two ends)
            for (const T::Ask& a : T::asks) {
                if (a.end.load() != 0) {
                    asks.push_back({{"begin", a.begin.load()}, {"end", a.end.load()}, {"ours", a.ours.load()}, {"dispatches", a.dispatches.load()}});
                }
            }
            for (const T::Read& r : T::reads) {
                if (r.done.load() != 0) {
                    reads.push_back({{"collect", r.collect.load()}, {"enter", r.enter.load()}, {"waited", r.waited.load()}, {"rays_done", r.rays_done.load()}, {"boxes_done", r.boxes_done.load()}, {"done", r.done.load()},
                                     {"rays", r.rays.load()}, {"boxes", r.boxes.load()}, {"items", r.items.load()}});
                }
            }
            nlohmann::json shared = nlohmann::json::array(), works = nlohmann::json::object();
            const std::scoped_lock lock{T::uses_mutex};
            for (const auto& [k, f] : T::shared_uses) {
                shared.push_back({{"back", std::get<0>(k)}, {"how", std::get<1>(k)}, {"queue", std::get<2>(k)}, {"work", std::get<3>(k)}, {"shader", fmt::format("{:x}", std::get<4>(k))},
                                  {"questions", std::get<0>(f)}, {"bytes", std::get<1>(f)}, {"buffer", fmt::format("{:x}", std::get<2>(f))}});
            }
            for (const auto& [w, n] : T::unit_works) {
                works[std::to_string(w)] = n;
            }
            nlohmann::json card = nlohmann::json::array();
            {
                const std::scoped_lock jobs_lock{T::jobs_mutex};
                for (const T::CardJob& c : T::card_jobs) {
                    card.push_back({{"shader", fmt::format("{:x}", c.tag)}, {"work", c.work}, {"seen", c.seen}, {"waits", c.waits}, {"ns", c.seen != 0 ? c.ns / c.seen : 0}});
                }
            }
            return {{"asks", asks}, {"reads", reads}, {"card_jobs", card}, {"asked", T::asked_count.load()}, {"questions", list}, {"question_first", Core::Vkb::Stream::QuestionReport()}, {"shared", shared}, {"uses", {{"questions", T::uses_questions}, {"nothing_shared_in_its_submission", T::uses_clean}, {"nothing_shared_4_back", T::uses_clean_all}, {"physics_uses_by_work", works}}}};
        });
        Core::DebugServer::Register("/slot_blocks", "the frame's copies of the object constants (slot_blocks.h, /test_delay?slot_vram=0|1&slot_check=0|1): where they lie, what the check found",
                                    [](const Core::DebugServer::Params&) { return Core::NativeDraw::SlotBlocksReport(); });
        Core::DebugServer::Register("/test_delay",
                                    "sensitivity test delays: ?render=us&resolver=us&record=us&gpu=us&present=us&task=name@us+name@us, ?off=1; no arguments: the state",
                                    Endpoint);
        Core::DebugServer::Register("/test_layout",
                                    "K1 / K6 thread layout test: ?render=mask&backend=mask&engine=mask&havok=mask&other=mask (logical CPU bits), ?prio_<group>=-2..2 (thread priority), ?off=1; no arguments: the state",
                                    LayoutEndpoint);
        Core::DebugServer::Register("/task_profile", "?seconds=8&hz=1000: samples every thread that runs engine task spans; per task the game-image addresses (spans file on); jobs by their callback; ?stacks=<callback, hex, or a task's name>: that job's or task's samples with their callers",
                                    TaskProfile);
        if (d_render.load() + d_resolver.load() + d_record.load() + d_gpu.load() + d_present.load() != 0 || !tasks_asked.empty()) {
            LOG_WARNING(Core, "TEST DELAY ON at start: render {} us, resolver {} us, record {} us, gpu {} us, present {} us, tasks '{}'", d_render.load(),
                        d_resolver.load(), d_record.load(), d_gpu.load(), d_present.load(), tasks_asked);
        }
    });
}

} // namespace

void BusyWaitUs(u64 us) {
    if (us == 0) {
        return;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) {
    }
}

void AtFlip() {
    RegisterEndpoint();
    c_flips.fetch_add(1, std::memory_order_relaxed);
    if (const u64 us = d_render.load(std::memory_order_relaxed); us != 0) {
        BusyWaitUs(us);
        c_render.fetch_add(1, std::memory_order_relaxed);
    }
    if ((d_resolver.load(std::memory_order_relaxed) | d_record.load(std::memory_order_relaxed) | d_gpu.load(std::memory_order_relaxed)) != 0) {
        armed.store(true, std::memory_order_relaxed);
    }
}

void AtGraphicsSubmit() {
    if (!armed.exchange(false, std::memory_order_relaxed)) {
        return;
    }
    if (const u64 us = d_resolver.load(std::memory_order_relaxed); us != 0) {
        Stream::DeferPrepared(Stream::Work::Other, {},
                              [us] {
                                  BusyWaitUs(us);
                                  c_resolver.fetch_add(1, std::memory_order_relaxed);
                              },
                              [](vk::CommandBuffer) {});
    }
    const u64 record = d_record.load(std::memory_order_relaxed);
    const u64 gpu = d_gpu.load(std::memory_order_relaxed);
    if (record != 0 || gpu != 0) {
        Stream::Defer(Stream::Work::Other, [record, gpu](vk::CommandBuffer cmd) {
            if (record != 0) {
                BusyWaitUs(record);
                c_record.fetch_add(1, std::memory_order_relaxed);
            }
            if (gpu != 0) {
                RecordSpin(cmd, gpu);
            }
        });
    }
}

void AtPresent() {
    RegisterEndpoint();
    if (layout_on.load(std::memory_order_relaxed)) { // threads made since the layout was set get it too
        static u32 n = 0;
        if (++n % 120 == 0) {
            ApplyLayout();
        }
    }
    if (const u64 us = d_present.load(std::memory_order_relaxed); us != 0) {
        BusyWaitUs(us);
        c_present.fetch_add(1, std::memory_order_relaxed);
    }
}

void RegisterTask(u32 id, const char* name) {
    if (id >= MaxTaskIds || name == nullptr) {
        return;
    }
    const std::string_view nm{name};
    if (nm == "Task:PhysicsUpdatePhase0") id_phys_update.store(id);
    if (nm == "Task:PhysicsEndPhase0") id_phys_end.store(id);
    if (nm == "RenderDev_BeginRecording") id_begin_rec.store(id);
    std::scoped_lock lock{task_names_mutex};
    task_names[id] = name;
    if (!tasks_asked.empty()) {
        ApplyTaskList(tasks_asked);
    }
}

bool SkipList() {
    return skip_list.load(std::memory_order_relaxed);
}
bool SkipDispatch(u64 groups, bool indirect, u64 hash) {
    const u64 below = skip_below.load(std::memory_order_relaxed);
    if (below == 0 || indirect || groups >= below) {
        return false;
    }
    {
        std::scoped_lock lock{skip_keep_mutex};
        if (std::find(skip_keep.begin(), skip_keep.end(), hash) != skip_keep.end()) {
            return false;
        }
    }
    c_skipped_dispatches.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool SchedAll() {
    return sched_all.load(std::memory_order_relaxed);
}

void NoteTick() {
    c_ticks.fetch_add(1, std::memory_order_relaxed);
}
void NoteImage() {
    c_images.fetch_add(1, std::memory_order_relaxed);
}
void NoteQueryGen() {
    c_query_gens.fetch_add(1, std::memory_order_relaxed);
}

u32 TwinImageNow() {
    return ImageHere();
}

void TwinImageThread(bool on, u32 image) {
    t_twin_override = on, t_twin_image = image;
}

bool TwinCensusOn() {
    return twin_census.load(std::memory_order_relaxed);
}

void TwinImage(u32 image) {
    if (image == 0 && twin_census.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{twin_mutex};
        twin_first.clear();
        twin_hashes.clear();
        ++twin_tick;
    }
    twin_image.store(image, std::memory_order_release);
}

void TwinPass(u64 dsv, u64 rtv0) {
    t_twin_dsv = dsv, t_twin_rtv0 = rtv0;
    const u32 image = ImageHere();
    if (image > 1) {
        return;
    }
    std::scoped_lock lock{twin_mutex};
    TwinPassStats& ps = twin_passes[(dsv * 0x9e3779b97f4a7c15ull) ^ rtv0];
    ps.dsv = dsv, ps.rtv0 = rtv0;
    ps.draws[image]++;
}

namespace {
u64 HashRange(u64 address, u64 size) {
    u64 h = 0xcbf29ce484222325ull;
    const u8* p = reinterpret_cast<const u8*>(address);
    if (size > 8192) { // sampled: 64 blocks of 64 bytes spread over the range (a census, not a proof for large buffers)
        const u64 step = (size - 64) / 63;
        for (u64 b = 0; b < 64; ++b) {
            for (u64 k = 0; k < 64; k += 8) {
                u64 w;
                std::memcpy(&w, p + b * step + k, 8);
                h = (h ^ w) * 0x100000001b3ull;
            }
        }
        return h;
    }
    const u64 n = size;
    u64 k = 0;
    for (; k + 8 <= n; k += 8) {
        u64 w;
        std::memcpy(&w, p + k, 8);
        h = (h ^ w) * 0x100000001b3ull;
    }
    for (; k < n; ++k) {
        h = (h ^ p[k]) * 0x100000001b3ull;
    }
    return h;
}

XManifest* XFind(u64 gen) {
    for (XManifest& m : x_manifests) {
        if (m.gen == gen) {
            return &m;
        }
    }
    return nullptr;
}

/// Under x_mutex: hash N's ranges again (N+1 is published and N's capture sealed).
void XProbe(XManifest& m) {
    if (m.probed) {
        return;
    }
    m.probed = true;
    const auto t0 = std::chrono::steady_clock::now();
    for (const auto& [key, r] : m.reads) {
        const u32 site = static_cast<u32>(r[0]);
        c_x_probed[site].fetch_add(1, std::memory_order_relaxed);
        XTagStats& ts = x_tags[r[4]];
        ++ts.ranges, ts.sites |= 1ull << site;
        if (HashRange(r[1], r[2]) == r[3]) {
            c_x_same[site].fetch_add(1, std::memory_order_relaxed);
        } else {
            ++ts.changed, ts.bytes += r[2];
            c_x_changed[site].fetch_add(1, std::memory_order_relaxed);
            c_x_bytes_changed[site].fetch_add(r[2], std::memory_order_relaxed);
        }
    }
    c_x_ticks_probed.fetch_add(1, std::memory_order_relaxed);
    c_x_late.fetch_add(m.late, std::memory_order_relaxed);
    c_x_intra.fetch_add(m.intra, std::memory_order_relaxed);
    m.reads.clear();
    c_x_probe_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
}

void XRecord(u32 site, u64 address, u64 size) {
    const u64 gen = XtickGenNow();
    if (gen == 0) {
        c_x_outside.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 h = HashRange(address, size);
    const u64 key = (address * 0x9e3779b97f4a7c15ull) ^ (size << 40) ^ (u64{site} << 60);
    std::scoped_lock lock{x_mutex};
    XManifest* m = XFind(gen);
    if (m == nullptr || m->probed) {
        c_x_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (m->sealed) {
        ++m->late;
        return;
    }
    const bool scene = t_x_scene >= 0 ? t_x_scene == 1 : x_in_scene.load(std::memory_order_relaxed);
    auto [it, fresh] = m->reads.try_emplace(key, std::array<u64, 5>{site, address, size, h, t_x_tag | (scene ? 1ull << 63 : 0)});
    if (!fresh && it->second[3] != h) {
        ++m->intra; // the same range read twice within N's capture with different bytes
    }
}
} // namespace

void XtickPublished(u64 fd) {
    if (!xtick_on.load(std::memory_order_relaxed) && !own_on.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lock{x_mutex};
    const u64 gen = ++x_gen_counter;
    const u32 side = x_fd[0] == fd ? 0 : x_fd[1] == fd ? 1 : (x_fd_gen[0] <= x_fd_gen[1] ? 0 : 1);
    x_fd[side] = fd, x_fd_gen[side] = gen;
    x_published = gen;
}

void XtickBegin(u64 fd) {
    if (!xtick_on.load(std::memory_order_relaxed) && !own_on.load(std::memory_order_relaxed)) {
        x_cur_gen.store(0, std::memory_order_relaxed);
        return;
    }
    std::scoped_lock lock{x_mutex};
    const u64 gen = x_fd[0] == fd && fd != 0 ? x_fd_gen[0] : x_fd[1] == fd && fd != 0 ? x_fd_gen[1] : 0;
    if (gen == 0) {
        c_x_no_gen.fetch_add(1, std::memory_order_relaxed);
        x_cur_gen.store(0, std::memory_order_release);
        return;
    }
    // a decoupled image of an older generation would render now, while this one is captured: probe every older, unprobed one
    for (XManifest& m : x_manifests) {
        if (m.gen + 1 < gen && !m.probed) { // N is probed when N+2 starts: N's pass workers (which outlive N's frame) are done by then
            m.sealed = true;
            if (x_published > m.gen + 1) {
                c_x_probe_after_two.fetch_add(1, std::memory_order_relaxed);
            }
            XProbe(m);
        }
    }
    if (XFind(gen) == nullptr) {
        while (x_manifests.size() >= 6) {
            x_manifests.pop_front();
        }
        x_manifests.emplace_back();
        x_manifests.back().gen = gen;
    }
    x_cur_gen.store(gen, std::memory_order_release);
}

void XtickEnd() {
    // the generation stays current on the render thread until the next frame's XtickBegin (the frame's work after RenderScene is its own)
}

u64 XtickGenNow() {
    return t_x_override ? t_x_gen : x_cur_gen.load(std::memory_order_acquire);
}

void XtickScene(bool in_scene) {
    x_in_scene.store(in_scene, std::memory_order_relaxed);
}

std::string XShotPath(bool extra) {
    std::atomic<u32>& left = extra ? xshots_extra : xshots_real;
    u32 n = left.load(std::memory_order_relaxed);
    while (n != 0 && !left.compare_exchange_weak(n, n - 1)) {
    }
    if (n == 0) {
        return {};
    }
    const u32 k = xshots_total.load() - n;
    return (Common::FS::GetUserPath(Common::FS::PathType::ScreenshotsDir) / (std::string(extra ? "xshot_extra_" : "xshot_real_") + std::to_string(k) + ".png")).string();
}

u32 GChunks() {
    return gchunks.load(std::memory_order_relaxed);
}

bool QuestionFirst() {
    return question_first.load(std::memory_order_relaxed);
}
u32 QuestionWays() {
    return question_ways.load(std::memory_order_relaxed);
}
bool QuestionCheck() {
    return question_check.load(std::memory_order_relaxed);
}
u32 ReleaseMode() {
    return release_mode.load(std::memory_order_relaxed);
}
bool GSplit() {
    return gsplit.load(std::memory_order_relaxed);
}

bool FreezeSim() {
    return freeze_sim.load(std::memory_order_relaxed);
}
bool SpliceAhead() {
    return splice_ahead.load(std::memory_order_relaxed);
}

bool GSkip() {
    return gskip.load(std::memory_order_relaxed);
}
int ParDecal() {
    return par_decal.load(std::memory_order_relaxed);
}
int ParDecalMin() {
    return par_decal_min.load(std::memory_order_relaxed);
}
int ParReplay() {
    return par_replay.load(std::memory_order_relaxed);
}
int ParReplayPasses() {
    return par_replay_passes.load(std::memory_order_relaxed);
}
int ComputeThread() {
    return compute_thread.load(std::memory_order_relaxed);
}
/// The waits that stay awake, by themselves. The card is chosen while the GPU library starts, the game's loader hands over its settings only later (tlggpu_set_sema_test): called by both, does
/// its work once both have been
static void AwakeWaits() {
    // Between the parts of a physics step the next work comes within tens of microseconds, and Havok's threads went to sleep each time. Awake that long the task PhysicsUpdatePhase0 is 11 to 14 %
    // shorter (spears, RTX 4090 and 5700X3D, 30 December 2026) for 0.6 ms of processor time a picture. Not on a small or shared processor: there it made the step longer (Ryzen 4700U, 15 W)
    const auto open = [](const char* name) { const char* v = std::getenv(name); return v == nullptr || v[0] == 0; };
    if (card_of_its_own.load() && std::thread::hardware_concurrency() >= 12 && sema_spin_cycles != nullptr && open("TLG_HAVOK_SPIN_US") && open("TLG_MUTEX_LOOKS")) {
        SetHavokSpin(50);
        sema_spin_cycles[WaitSpinMutex] = 300;
        if (open("TLG_DIRECT_WAIT")) { // (set to anything: the loader's own reading of it counts)
            sema_spin_cycles[WaitDirectSema] = 1;
        }
    }
}
void QuestionCardKnown(bool inside_the_processor) {
    const char* e = std::getenv("TLG_VKB_QUESTION_WAYS");
    if (inside_the_processor && (e == nullptr || e[0] == 0)) {
        question_ways.fetch_and(~QuestionLane, std::memory_order_relaxed); // (its own queue brought nothing on a Ryzen 4700U)
    } else if (!inside_the_processor && std::thread::hardware_concurrency() >= 12 && (e == nullptr || e[0] == 0) && question_first.load()) {
        question_ways.fetch_or(QuestionWatch | QuestionPastRuns, std::memory_order_relaxed); // (the answer is there 31 us earlier, spears; a thread looks for as long as the card works on it, about 0.2 ms a picture)
        // (QuestionPastRuns: with the compute thread on the question no longer stands behind its open runs: 33 us less to wait for, heaviest scene)
    }
    card_of_its_own.store(!inside_the_processor);
    AwakeWaits();
}
/// Lanes on the card (issue 91) on graphics inside the processor: TLG_CARD_LANES=1 leaves them out. Measured on a Ryzen 4700U (30 December 2026, turns in balanced order): at 1280x720
/// spears 2.6 % and the heaviest place 0.9 % slower; at 720p from 360p with the Laptop picture 1 and 4 %; up to 6 ms more processor time a picture. That chip is busy 99 % of the time without them.
bool LanesCardKnown(bool inside_the_processor) {
    const char* e = std::getenv("TLG_CARD_LANES");
    return e != nullptr && e[0] >= '1' && e[0] <= '3' && !(e[0] == '1' && inside_the_processor);
}
void NoLanes() {
    card_auto.store(false);
    card_lanes.store(false);
}
u32 WaitNap() {
    return wait_nap.load(std::memory_order_relaxed);
}
u32 ResolverSpin() {
    return resolver_spin.load(std::memory_order_relaxed);
}
u32 ComputeSpin() {
    return compute_spin.load(std::memory_order_relaxed);
}
u32 QuestionSpin() {
    return question_spin.load(std::memory_order_relaxed);
}
bool PostQueue() {
    return post_queue.load(std::memory_order_relaxed);
}
bool CardWaves() {
    return card_waves.load(std::memory_order_relaxed);
}
int PresentMode() {
    return present_mode.load(std::memory_order_relaxed);
}
int CardParts() {
    return card_parts.load(std::memory_order_relaxed);
}
nlohmann::json CardAutoJson() {
    return {{"auto", card_auto.load()}, {"lanes", card_lanes.load()}, {"behind_pct", card_behind_pct.load()}, {"switched_on", c_card_on.load()}, {"switched_off", c_card_off.load()}};
}
void CardFinished(u64 made_ns, u64 done_ns) {
    static u64 first = 0, behind = 0;
    static u32 pictures = 0, same = 0;
    static u32 patience = 8, since_off = ~0u; ///< windows of 32 pictures
    if (first == 0 || made_ns < first || made_ns - first > 2'000'000'000ull) { // (the first one, or a loading screen between)
        first = made_ns, behind = 0, pictures = 0, same = 0;
        return;
    }
    behind += done_ns - made_ns;
    if (++pictures < 32) {
        return;
    }
    const u64 pct = behind * 100 / std::max<u64>(made_ns - first, 1);
    first = made_ns, behind = 0, pictures = 0;
    card_behind_pct.store(pct, std::memory_order_relaxed);
    if (!card_auto.load(std::memory_order_relaxed)) {
        same = 0, patience = 8, since_off = ~0u;
        return;
    }
    const auto turn = [](bool on) {
        same = 0;
        card_lanes.store(on, std::memory_order_relaxed);
        (on ? c_card_on : c_card_off).fetch_add(1, std::memory_order_relaxed);
    };
    if (!card_lanes.load(std::memory_order_relaxed)) {
        since_off += since_off != ~0u ? 1u : 0u;
        same = pct >= 80 ? same + 1 : 0;
        if (same >= 3) {
            patience = since_off <= 6 ? std::min(patience * 2, 256u) : 8u; // (needed again at once: the next look comes later)
            turn(true);
        }
        return;
    }
    // With the lanes the card may get ahead because of them, or because it has little to do: only a look without them tells
    same = pct < 50 ? same + 1 : 0;
    if (same >= patience) {
        since_off = 0;
        turn(false);
    }
}
bool CardLanes() {
    return card_lanes.load(std::memory_order_relaxed);
}
bool PostQueueNoLabels() {
    return post_queue_no_labels.load(std::memory_order_relaxed);
}
bool PostQueueCheck() {
    return post_queue_check.load(std::memory_order_relaxed);
}
int ParSun() {
    return par_sun.load(std::memory_order_relaxed);
}
int ParReplayMin() {
    return par_replay_min.load(std::memory_order_relaxed);
}

bool GbufHalf() {
    return gbuf_half.load(std::memory_order_relaxed);
}

u32 ExtraObjects() {
    return extra_objects.load(std::memory_order_relaxed);
}

u32 ExtraStill() {
    return extra_still.load(std::memory_order_relaxed);
}

u32 ExtraS10() {
    return extra_s10.load(std::memory_order_relaxed);
}

u32 ExtraFrames() {
    return extra_frames.load(std::memory_order_relaxed);
}

bool JobTimesOn() {
    return job_times_on.load(std::memory_order_relaxed);
}

bool OwnCensusOn() {
    return own_on.load(std::memory_order_relaxed);
}

u64 OwnJobTag() {
    const bool scene = t_x_scene >= 0 ? t_x_scene == 1 : x_in_scene.load(std::memory_order_relaxed);
    return XtickGenNow() | (scene ? 1ull << 63 : 0);
}

u64 OwnJobProgram() {
    return t_x_tag;
}

void OwnUse(u64 handle, u64 begin, u64 end, bool write, u64 tag, u64 program) {
    if (handle == 0) {
        return;
    }
    c_own_uses.fetch_add(1, std::memory_order_relaxed);
    const u64 gen = tag & ~(1ull << 63);
    const bool scene = (tag >> 63) != 0;
    if (gen == 0) {
        c_own_untagged.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const bool whole = begin == 0 && end == ~0ull;
    std::scoped_lock lock{own_mutex};
    u64 first = own_first_gen.load(std::memory_order_relaxed);
    if (first == 0 || gen < first) {
        own_first_gen.store(gen, std::memory_order_relaxed);
    }
    if (gen > own_last_gen.load(std::memory_order_relaxed)) {
        own_last_gen.store(gen, std::memory_order_relaxed);
    }
    OwnHandle& o = own_handles[handle];
    o.whole |= whole;
    if (!scene) {
        if (!write) {
            return;
        }
        if (o.write_gen != gen) {
            o.write_gen = gen, o.ranges.clear(), o.gen_written = 0;
        }
        o.writer_program = program;
        const u64 bytes = whole ? 0 : end - begin;
        o.gen_written += bytes;
        c_own_tick_written.fetch_add(bytes, std::memory_order_relaxed);
        if (o.ranges.size() < 256) {
            o.ranges.push_back({begin, end});
        } else {
            o.ranges[0] = {std::min(o.ranges[0].first, begin), std::max(o.ranges[0].second, end)};
        }
        return;
    }
    if (write) {
        ++o.scene_writes;
        return;
    }
    ++o.scene_reads;
    if (o.write_gen == 0) {
        return;
    }
    u64 overlap = 0;
    bool hit = false;
    for (const auto& [b, e] : o.ranges) {
        const u64 lo = std::max(b, begin), hi = std::min(e, end);
        if (lo < hi || (whole && (b != e))) {
            hit = true;
            overlap += whole ? 0 : hi - lo;
        }
    }
    if (!hit) {
        return;
    }
    ++o.overlap_reads;
    o.overlap_bytes += overlap;
    o.reader_program = program;
    (gen == o.write_gen ? o.same_gen : o.older_gen)++;
    if (o.versioned_for != o.write_gen) { // what a copy per tick would move: each tick-write of this resource that an image reads, once
        o.versioned_for = o.write_gen;
        o.versioned_bytes += o.gen_written;
        c_own_versioned.fetch_add(o.gen_written, std::memory_order_relaxed);
        if (o.whole) {
            c_own_whole_versions.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void XCensusKind(int kind) {
    xcensus_kind.store(kind, std::memory_order_relaxed);
    if (kind >= 0 && xcensus_on.load(std::memory_order_relaxed)) {
        xcensus_images[kind].fetch_add(1, std::memory_order_relaxed);
    }
}

void XCensusNote(u64 key) {
    if (xcensus_on.load(std::memory_order_relaxed)) [[unlikely]] {
        if (const int kind = xcensus_kind.load(std::memory_order_relaxed); kind >= 0) {
            std::scoped_lock lock{xcensus_mutex};
            xcensus_counts[key][kind]++;
        }
    }
}

void XtickTag(u64 tag) {
    t_x_tag = tag;
    if (xcensus_on.load(std::memory_order_relaxed)) [[unlikely]] {
        if (const int kind = xcensus_kind.load(std::memory_order_relaxed); kind >= 0) {
            std::scoped_lock lock{xcensus_mutex};
            xcensus_counts[tag][kind]++;
        }
    }
}

void XtickThread(bool on, u64 gen) {
    t_x_override = on, t_x_gen = gen;
    t_x_scene = on ? 1 : -1; // pass workers run RenderScene's passes
}

void TwinRead(u32 site, u64 address, u64 size) {
    if (site < TwinSites && address != 0 && size != 0 && xtick_on.load(std::memory_order_relaxed)) {
        XRecord(site, address, size);
    }
    if (!twin_census.load(std::memory_order_relaxed) || address == 0 || size == 0 || site >= TwinSites) {
        return;
    }
    const u32 image = ImageHere();
    if (image > 1) {
        return;
    }
    u64 h = 0xcbf29ce484222325ull;
    const u8* p = reinterpret_cast<const u8*>(address);
    const u64 n = std::min<u64>(size, 65536);
    u64 k = 0;
    for (; k + 8 <= n; k += 8) {
        u64 w;
        std::memcpy(&w, p + k, 8);
        h = (h ^ w) * 0x100000001b3ull;
    }
    for (; k < n; ++k) {
        h = (h ^ p[k]) * 0x100000001b3ull;
    }
    const u64 key = (address * 0x9e3779b97f4a7c15ull) ^ (size << 40) ^ (u64{site} << 60);
    std::scoped_lock lock{twin_mutex};
    TwinPassStats& ps = twin_passes[(t_twin_dsv * 0x9e3779b97f4a7c15ull) ^ t_twin_rtv0];
    ps.dsv = t_twin_dsv, ps.rtv0 = t_twin_rtv0;
    ps.reads[image]++;
    if (ps.last_tick[image] != twin_tick) {
        ps.last_tick[image] = twin_tick, ps.ticks[image]++;
    }
    if (image == 0) {
        twin_first[key] = h;
        twin_hashes.insert(h ^ (u64{site} << 60));
        c_tw_first[site].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto it = twin_first.find(key);
    if (it == twin_first.end()) {
        c_tw_missing[site].fetch_add(1, std::memory_order_relaxed);
        ps.missing++;
        if (twin_hashes.contains(h ^ (u64{site} << 60))) {
            ps.moved++;
            c_tw_moved[site].fetch_add(1, std::memory_order_relaxed); // same bytes at another address (ring slot per image)
        }
    } else if (it->second == h) {
        c_tw_same[site].fetch_add(1, std::memory_order_relaxed);
        ps.same++;
    } else {
        c_tw_differ[site].fetch_add(1, std::memory_order_relaxed);
        c_tw_bytes_differ[site].fetch_add(n, std::memory_order_relaxed);
    }
}

bool PublishIds() {
    return publish_ids.load(std::memory_order_relaxed);
}

bool Twin() {
    return twin_on.load(std::memory_order_relaxed);
}

void NoteTwin() {
    c_twins.fetch_add(1, std::memory_order_relaxed);
}

bool DropDepsOn() {
    return drop_count.load(std::memory_order_acquire) != 0;
}

bool DropDep(u64 task_vtable, u64 input_vtable) {
    const u32 n = drop_count.load(std::memory_order_acquire);
    for (u32 i = 0; i < n; ++i) {
        if (drop_deps[2 * i].load(std::memory_order_relaxed) == task_vtable && drop_deps[2 * i + 1].load(std::memory_order_relaxed) == input_vtable) {
            c_drop_used[i].fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

void NoteSchedPoll(u32 moved) {
    c_sched_polls.fetch_add(1, std::memory_order_relaxed);
    c_sched_moved.fetch_add(moved, std::memory_order_relaxed);
    if (moved > 1) {
        c_sched_multi.fetch_add(1, std::memory_order_relaxed);
    }
    if (moved == 0) {
        c_sched_idle.fetch_add(1, std::memory_order_relaxed);
    }
}

bool NoCsWaw() {
    return no_cs_waw.load(std::memory_order_relaxed);
}

bool NoCapture() {
    return no_capture.load(std::memory_order_relaxed);
}

void AtTaskStart(u32 id) {
    if (task_profiling.load(std::memory_order_relaxed)) {
        SlotPush(id);
    }
    if (id == id_phys_update.load(std::memory_order_relaxed)) {
        phys_active.store(true, std::memory_order_release);
        return;
    }
    const u64 offset = k7_offset_us.load(std::memory_order_relaxed);
    if (id != id_begin_rec.load(std::memory_order_relaxed) || (!k7_on.load(std::memory_order_relaxed) && offset == 0)) {
        return;
    }
    static thread_local int is_render = -1; // RenderDev_BeginRecording also runs on a worker for the query pass: only the render thread waits
    if (is_render < 0) {
        is_render = 0;
#ifdef _WIN32
        PWSTR desc = nullptr;
        if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &desc)) && desc != nullptr) {
            is_render = std::wstring_view{desc} == L"ps4render" ? 1 : 0;
            LocalFree(desc);
        }
#endif
    }
    if (is_render != 1) {
        return;
    }
    if (offset != 0) { // K7b: a fixed later start; the core is given away while waiting
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(offset);
        while (std::chrono::steady_clock::now() < until) {
            std::this_thread::yield();
        }
        c_k7_offsets.fetch_add(1, std::memory_order_relaxed);
        if (!k7_on.load(std::memory_order_relaxed)) {
            return;
        }
    }
    c_k7_gates.fetch_add(1, std::memory_order_relaxed);
    if (!phys_active.load(std::memory_order_acquire)) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const auto cap = t0 + std::chrono::microseconds(k7_cap_us.load(std::memory_order_relaxed));
    bool capped = false;
    while (phys_active.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= cap) {
            capped = true;
            break;
        }
        _mm_pause();
    }
    c_k7_waits.fetch_add(1, std::memory_order_relaxed);
    c_k7_wait_us.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
    if (capped) {
        c_k7_capped.fetch_add(1, std::memory_order_relaxed);
    }
}

void AtTaskEnd(u32 id) {
    if (task_profiling.load(std::memory_order_relaxed)) {
        SlotPop();
    }
    if (id == id_phys_end.load(std::memory_order_relaxed)) {
        phys_active.store(false, std::memory_order_release);
    }
    if (id < MaxTaskIds) {
        if (const u32 us = task_us[id].load(std::memory_order_relaxed); us != 0) {
            BusyWaitUs(us);
            task_runs[id].fetch_add(1, std::memory_order_relaxed);
        }
    }
}

} // namespace Core::TestDelay

extern "C" void tlggpu_set_sema_test(void (*meters)(u64* out, int n), volatile u64* settings) {
    Core::TestDelay::sema_meters_fn = meters;
    Core::TestDelay::sema_spin_cycles = settings;
    const auto number = [](const char* name) { const char* e = std::getenv(name); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; };
    Core::TestDelay::SetHavokSpin(number("TLG_HAVOK_SPIN_US"));
    settings[Core::TestDelay::WaitSpinMutex] = number("TLG_MUTEX_LOOKS");
    Core::TestDelay::AwakeWaits();
}
