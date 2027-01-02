// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <ctime>
#include <map>
#include <fmt/format.h>
#include <httplib.h>
#include "arico/binding/game_addresses.h"
#include "ui/tlg_scene_label.h" // TlgStats::SceneLabel (the open items' scene)
#include "base/check.h"
#include "base/log.h"
#include "base/game.h"
#include "base/folders.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_debug_server.h"
#include "arico/tracker/native_vkb.h"
#include "arico/vk/native_vkb_compute.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/diag/native_log.h"
#include "arico/diag/native_flight.h"
#include "arico/diag/native_framewalk.h"
#include "arico/diag/native_marker.h"
#include "arico/diag/native_ui_trace.h"
#include "arico/diag/native_invariant.h"
#include "arico/diag/native_timeline.h"
#include "arico/device/native_frame_gate.h"
#include "arico/frame/native_zpass_gen.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/game_image.h"
#include "arico/device/work_counters.h"
#include "arico/diag/native_renderdoc.h"
#include "arico/systems/native_raycast_cpu.h"
#include "arico/diag/native_prof.h"
#include "arico/diag/native_stall.h"
#include "arico/device/native_frame_events.h"
#include "arico/device/native_flip.h"
#include "arico/device/native_display.h"
#include "arico/device/native_presenter.h"
#include "arico/diag/thread_profiler.h"
#include "arico/diag/thread_usage.h"

namespace Core::DebugServer {

namespace {

struct Entry {
    std::string description;
    Handler handler;
};

std::mutex registry_mutex;
std::map<std::string, Entry> registry;
std::unique_ptr<httplib::Server> server;
std::jthread server_thread;
std::jthread snapshot_thread;
bool files_started = false; // under lifecycle_mutex
std::atomic<bool> snapshot_now{false};
std::mutex rare_mutex;
std::map<std::string, u64> rare_counts;
std::string rare_snapshot_kind; // the tag of the snapshot the next pass of the snapshot thread writes at once
std::mutex lifecycle_mutex;
std::mutex published_mutex;
std::map<std::string, nlohmann::json> published;
std::map<std::string, std::function<nlohmann::json()>> providers; ///< under published_mutex

const auto start_time = std::chrono::steady_clock::now();
std::atomic<u64> presents{0};
constexpr u64 TimeRing = 1024;
std::array<std::atomic<u64>, TimeRing> present_times{};

constexpr u64 FaultRegions = 1u << 14; // 4 MB regions, aliased above 64 GB
std::array<std::atomic<u32>, FaultRegions> fault_regions{};
std::array<std::atomic<u64>, FaultRegions> fault_ns{};
std::atomic<u64> faults_read_at_ns{0};

u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - start_time)
                                .count());
}

u64 ParseNumber(const Params& params, const std::string& key, u64 fallback) {
    const auto it = params.find(key);
    if (it == params.end() || it->second.empty()) {
        return fallback;
    }
    return std::stoull(it->second, nullptr, 0);
}

double FpsOver(double seconds) {
    const u64 count = presents.load(std::memory_order_acquire);
    const u64 now = NowNs();
    const u64 window = static_cast<u64>(seconds * 1e9);
    u64 frames = 0;
    u64 oldest = now;
    for (u64 i = 0; i < std::min<u64>(count, TimeRing); ++i) {
        const u64 t = present_times[(count - 1 - i) & (TimeRing - 1)].load(std::memory_order_relaxed);
        if (t == 0 || now - t > window) {
            break;
        }
        ++frames;
        oldest = t;
    }
    if (frames < 2) {
        return 0.0;
    }
    return static_cast<double>(frames - 1) / (static_cast<double>(now - oldest) / 1e9);
}

nlohmann::json Status(const Params&) {
    nlohmann::json j;
    j["uptime_s"] = static_cast<double>(NowNs()) / 1e9;
    j["presents"] = presents.load();
    j["fps_1s"] = FpsOver(1.0);
    j["fps_5s"] = FpsOver(5.0);
    j["game_serial"] = Base::game_serial;
    return j;
}

nlohmann::json Native(const Params&) {
    auto& live = NativeDraw::Live();
    nlohmann::json j;
    j["note"] = "cumulative counters of the engine hooks since start; take differences for rates";
    j["mode_switch"] = live.mode_switch_exec.load();
    j["calls_with_nothing_to_do"] = live.calls_with_nothing_to_do.load();
    j["empty_calls"] = live.empty_calls.load();
    j["asc_barrier"] = live.asc_barrier_exec.load();
    j["barrier_calls_skipped"] = live.barrier_calls_skipped.load();
    j["counter_readback"] = live.counter_readback.load();
    j["counter_value"] = {{"stream", live.counter_value_stream.load()}, {"not_ours", live.counter_value_not_ours.load()}};
    j["track_native"] = live.track_native.load();
    j["track_fce"] = live.track_fce.load();
    return j;
}

nlohmann::json Threads(const Params& params) {
    static VideoCore::ThreadUsageSampler sampler;
    static std::mutex mutex;
    std::scoped_lock lk{mutex};
    double total = 0.0;
    // ?all=1: every thread; else the 14 busiest of 3 % or more
    const auto it = params.find("all");
    const bool all = it != params.end() && it->second == "1";
    const auto usage = all ? sampler.Sample(&total, 0.0, static_cast<size_t>(-1)) : sampler.Sample(&total);
    nlohmann::json j;
    j["note"] = "percent of one core since the previous call of this endpoint";
    j["total_percent"] = total;
    auto& list = j["threads"] = nlohmann::json::array();
    for (const auto& entry : usage) {
        list.push_back({{"name", entry.name}, {"percent", entry.percent}});
    }
    return j;
}

nlohmann::json Memory(const Params& params) {
    // ?game=0x... reads at an address of the game program (as port/arico/binding writes them) instead of one of this run
    u64 address = ParseNumber(params, "addr", 0);
    if (params.find("game") != params.end()) {
        if (NativeDraw::ImageBase() == 0) {
            return {{"error", "the image base is not known yet"}};
        }
        address = Binding::InGame(ParseNumber(params, "game", 0));
    }
    const u64 size = ParseNumber(params, "size", 64);
    if (size == 0 || size > 0x10000) {
        return {{"error", "size must be 1..65536"}};
    }
    std::vector<u8> data(size);
    if (address != 0 && Base::IsGameMemory(address, size)) {
        Base::ReadGameMemory(address, data.data(), size);
    } else {
        // the game image and the engine's own memory are plain host memory of this process (not in the GPU memory manager): read it when it is committed and readable
        bool readable = address != 0;
#ifdef _WIN32
        for (u64 at = address; readable && at < address + size;) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) == 0 || info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
                readable = false;
                break;
            }
            at = reinterpret_cast<u64>(info.BaseAddress) + info.RegionSize;
        }
#else
        readable = false;
#endif
        if (!readable) {
            return {{"error", "address range is not mapped"}, {"addr", address}, {"size", size}};
        }
        std::memcpy(data.data(), reinterpret_cast<const void*>(address), size);
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(size * 2);
    for (const u8 byte : data) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    nlohmann::json j;
    j["addr"] = fmt::format("{:#x}", address);
    j["image_base"] = fmt::format("{:#x}", NativeDraw::ImageBase());
    j["size"] = size;
    j["hex"] = hex;
    if (size % 4 == 0 && size <= 256) {
        auto& words = j["u32"] = nlohmann::json::array();
        for (u64 i = 0; i < size; i += 4) {
            u32 word;
            std::memcpy(&word, data.data() + i, 4);
            words.push_back(fmt::format("{:#010x}", word));
        }
    }
    return j;
}

nlohmann::json Log(const Params& params) {
    const u64 lines = std::min<u64>(ParseNumber(params, "lines", 50), 2000);
    std::string name = "shad_log.txt";
    if (const auto it = params.find("file"); it != params.end()) {
        name = it->second;
    }
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        name.find("..") != std::string::npos) {
        return {{"error", "bad file name"}};
    }
    std::string filter;
    if (const auto it = params.find("filter"); it != params.end()) {
        filter = it->second;
    }
    const auto path = Base::PathOf(Base::Folder::Log) / name;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {{"error", "cannot open " + path.string()}};
    }
    in.seekg(0, std::ios::end);
    const auto end = static_cast<s64>(in.tellg());
    const s64 chunk = std::min<s64>(end, 1 << 20);
    in.seekg(end - chunk);
    std::string text(static_cast<size_t>(chunk), '\0');
    in.read(text.data(), chunk);
    std::vector<std::string> result;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) {
            eol = text.size();
        }
        std::string line = text.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (filter.empty() || line.find(filter) != std::string::npos) {
            result.push_back(std::move(line));
        }
        pos = eol + 1;
    }
    if (result.size() > lines) {
        result.erase(result.begin(), result.end() - static_cast<s64>(lines));
    }
    return {{"file", name}, {"lines", result}};
}

namespace {
// Write faults by the instruction that took them (address in the game program): small open addressed table, emptied by /faults.
constexpr u32 FaultRipSlots = 512;
std::array<std::atomic<u64>, FaultRipSlots> fault_rip_keys{};
std::array<std::atomic<u64>, FaultRipSlots> fault_rip_counts{};
} // namespace

nlohmann::json Faults(const Params& params) {
    const u64 top = std::min<u64>(ParseNumber(params, "top", 15), 100);
    std::vector<std::pair<u32, u32>> counts; // {count, region}
    u64 total = 0;
    u64 total_ns = 0;
    std::array<u64, FaultRegions> region_ns{};
    for (u32 i = 0; i < FaultRegions; ++i) {
        const u32 count = fault_regions[i].exchange(0, std::memory_order_relaxed);
        region_ns[i] = fault_ns[i].exchange(0, std::memory_order_relaxed);
        total_ns += region_ns[i];
        if (count != 0) {
            counts.emplace_back(count, i);
            total += count;
        }
    }
    const u64 now = NowNs();
    const u64 previous = faults_read_at_ns.exchange(now, std::memory_order_relaxed);
    const double seconds = previous == 0 ? 0.0 : static_cast<double>(now - previous) / 1e9;
    std::ranges::sort(counts, std::greater<>{});
    nlohmann::json j;
    {
        const u64 base = NativeDraw::ImageBase();
        std::vector<std::pair<u64, u64>> rips;
        for (u32 i = 0; i < FaultRipSlots; ++i) {
            const u64 key = fault_rip_keys[i].load(std::memory_order_relaxed);
            if (key == 0) {
                continue;
            }
            const u64 count = fault_rip_counts[i].exchange(0, std::memory_order_relaxed);
            fault_rip_keys[i].store(0, std::memory_order_relaxed);
            if (count != 0) {
                rips.emplace_back(count, key);
            }
        }
        std::ranges::sort(rips, std::greater<>{});
        auto& list = j["top_instructions"] = nlohmann::json::array();
        for (size_t i = 0; i < rips.size() && i < top; ++i) {
            list.push_back({{"address", fmt::format("{:#x}", rips[i].second >= base ? Binding::GameAddressOf(rips[i].second) : rips[i].second)}, {"faults", rips[i].first}});
        }
    }
    j["note"] = "CPU write faults on tracked pages since the previous call, by 4 MB region and by faulting instruction (address in the game program)";
    j["total"] = total;
    j["seconds_since_previous_call"] = seconds;
    j["handler_ms_total"] = static_cast<double>(total_ns) / 1e6;
    j["handler_cores"] = seconds > 0.0 ? static_cast<double>(total_ns) / 1e9 / seconds : 0.0;
    j["handler_us_per_fault"] = total != 0 ? static_cast<double>(total_ns) / 1e3 / static_cast<double>(total) : 0.0;
    j["faults_per_second"] = seconds > 0.0 ? static_cast<double>(total) / seconds : 0.0;
    auto& list = j["top_regions"] = nlohmann::json::array();
    for (size_t i = 0; i < counts.size() && i < top; ++i) {
        list.push_back({{"addr", fmt::format("{:#x}", static_cast<u64>(counts[i].second) << 22)},
                        {"faults", counts[i].first},
                        {"handler_ms", static_cast<double>(region_ns[counts[i].second]) / 1e6}});
    }
    return j;
}

nlohmann::json Profile(const Params& params) {
    std::string thread = "ps4render"; // the backend: the game's render thread, where its capture runs (no raster thread)
    if (const auto it = params.find("thread"); it != params.end() && !it->second.empty()) {
        thread = it->second;
    }
    const double seconds = static_cast<double>(ParseNumber(params, "seconds", 5));
    const u32 hz = static_cast<u32>(ParseNumber(params, "hz", 500));
    const u32 top = static_cast<u32>(std::min<u64>(ParseNumber(params, "top", 25), 999));
    static std::mutex profile_mutex; // one profile at a time
    std::scoped_lock lk{profile_mutex};
    return VideoCore::ProfileThread(thread, seconds, hz, top + (ParseNumber(params, "leaf", 0) == 2 ? 1000 : ParseNumber(params, "leaf", 0) == 3 ? 2000 : 0), ParseNumber(params, "leaf", 0) != 0); // ?leaf=1 never unwinds
}

nlohmann::json SetPolicy(const Params& params) {
    nlohmann::json j;
    for (const auto& [name, value] : params) {
        if (name == "inject_fault") {
            // L2 dry run (development only): "cpu" faults on this thread, "device_lost" writes the report and goes on, "assert" is the real assertion path
            if (value == "cpu") {
                j[name] = "faulting now";
                *static_cast<volatile int*>(nullptr) = 1;
            } else if (value == "device_lost") {
                Core::Flight::Add(Core::Flight::DeviceLost, 0, 0, 99);
                Core::Flight::DumpCrash("injected Vulkan device lost");
                j[name] = "report written";
            } else if (value == "assert") {
                j[name] = "asserting now";
                ASSERT_MSG(false, "injected assertion (inject_fault=assert)");
            } else {
                j[name] = "unknown: cpu, device_lost or assert";
            }
            continue;
        }
        j[name] = "unknown name";
    }
    return j;
}

std::mutex periodic_mutex;
std::map<std::string, std::vector<std::pair<double, double>>> periodic; // name -> {at_ms, cost_ms}

nlohmann::json Timeline(const Params& params) {
    const u64 end = FrameTimeline::head.load(std::memory_order_acquire);
    const u64 count = std::min<u64>({ParseNumber(params, "n", 8000), static_cast<u64>(FrameTimeline::RingSize), end});
    std::vector<std::array<u64, 5>> list;
    list.reserve(count);
    for (u64 i = end - count; i < end; ++i) {
        const auto& e = FrameTimeline::ring[i & (FrameTimeline::RingSize - 1)];
        const u32 type = e.type.load(std::memory_order_acquire);
        if (type == 0) {
            continue;
        }
        list.push_back({e.ns.load(std::memory_order_relaxed), type, e.arg.load(std::memory_order_relaxed), e.thread.load(std::memory_order_relaxed),
                        e.arg2.load(std::memory_order_relaxed)});
    }
    std::ranges::sort(list, [](const auto& a, const auto& b) { return a[0] < b[0]; });
    nlohmann::json j;
    const u64 t0 = list.empty() ? 0 : list.front()[0];
    j["note"] = "events [ms since the first, type, arg, thread id, arg2]; types: 10 GameWait (arg: ns | kind << 56, 1 cond 2 sema 3 sleep 4 equeue; arg2: object), 11 GameSignal (arg: kind 5 signal 6 broadcast; arg2: object), 1 FirstHook, 2 Submit, 3 SubmitFlip (arg: last hook ns), 4 FlipCp, 5 FlipPrepared, 6 PresentStart (arg: vblank count), 7 PresentEnd, 8 CpWait (arg: ns | site << 56), 9 FlipWait (arg: ns)";
    j["t0_ns"] = t0;
    auto& events = j["events"] = nlohmann::json::array();
    for (const auto& e : list) {
        events.push_back({static_cast<double>(e[0] - t0) / 1e6, e[1], e[2], e[3], e[4]});
    }
    auto& names = j["threads"] = nlohmann::json::object();
    for (const auto& [id, name] : VideoCore::ThreadNames()) {
        names[std::to_string(id)] = name;
    }
    return j;
}

nlohmann::json TimelineCapture(const Params& params) {
    nlohmann::json j;
    if (params.contains("seconds")) {
        const u32 seconds = static_cast<u32>(std::clamp<u64>(ParseNumber(params, "seconds", 10), 1, 60));
        const auto tag = params.contains("tag") ? params.at("tag") : std::string("capture");
        j["started"] = FrameTimeline::StartCapture(seconds, tag);
    }
    j["status"] = nlohmann::json::parse(FrameTimeline::CaptureStatus());
    return j;
}

nlohmann::json Frames(const Params& params) {
    const u64 want = std::min<u64>(ParseNumber(params, "n", 600), TimeRing - 1);
    const u64 count = presents.load(std::memory_order_acquire);
    const u64 available = std::min<u64>(count, TimeRing - 1);
    const u64 n = std::min(want, available);
    nlohmann::json j;
    j["now_ms"] = UptimeMs();
    auto& frames = j["frames"] = nlohmann::json::array();
    for (u64 i = n; i >= 1; --i) {
        const u64 t = present_times[(count - i) & (TimeRing - 1)].load(std::memory_order_relaxed);
        const u64 previous =
            present_times[(count - i - 1) & (TimeRing - 1)].load(std::memory_order_relaxed);
        if (t == 0 || previous == 0) {
            continue;
        }
        frames.push_back({t / 1e6, (t - previous) / 1e6});
    }
    return j;
}

nlohmann::json Periodic(const Params&) {
    std::scoped_lock lk{periodic_mutex};
    nlohmann::json j;
    j["now_ms"] = UptimeMs();
    for (const auto& [name, runs] : periodic) {
        auto& array = j[name] = nlohmann::json::array();
        for (const auto& [at, cost] : runs) {
            array.push_back({{"at_ms", at}, {"cost_ms", cost}});
        }
    }
    return j;
}

nlohmann::json Stats(const Params&) {
    std::map<std::string, std::function<nlohmann::json()>> make; // (called without the lock: one may wait for the next picture)
    {
        std::scoped_lock lk{published_mutex};
        make = providers;
    }
    for (const auto& [group, provider] : make) {
        Publish(group, provider());
    }
    return Published();
}

nlohmann::json Index(const Params&) {
    nlohmann::json j;
    std::scoped_lock lk{registry_mutex};
    for (const auto& [path, entry] : registry) {
        j[path] = entry.description;
    }
    return j;
}

void RegisterBuiltins() {
    Register("/", "list of endpoints", Index);
    Register("/status", "uptime, presented frames, fps", Status);
    Register("/native", "native renderer counters (cumulative)", Native);
    Register("/frame_gate", "frames in flight: the setting, frames submitted, end-of-pipe interrupts, waits of the gate",
             [](const Params&) { return Core::FrameGate::Status(); });
    Register("/uitrace", "?arm=1&ps=<hex,hex> arms the UI draw trace (default pixel program bb4d66bf, the title menu text), ?arm=0 stops it; answers with the kept frames: each traced draw with the guest memory it read (address, size, hash, first 64 bytes as hex and floats)",
             [](const Params& params) {
                 const auto arm = params.find("arm");
                 if (arm != params.end()) {
                     const auto ps = params.find("ps");
                     Core::UiTrace::Arm(arm->second != "0", ps == params.end() ? std::string{} : ps->second);
                 }
                 return nlohmann::json::parse(Core::UiTrace::Json());
             });
    Register("/raycast","CPU port of the ray against triangle shader (0xe15f3156), shadow compare against the GPU result (TLG_RAYCAST_SHADOW=1)",
             [](const Params&) { return Core::NativeRaycast::Report(); });
    Register("/stall_capture", "?seconds=10 starts the stall profiler (the same as F8); without arguments it shows whether it runs",
             [](const Params& params) {
                 if (params.contains("seconds")) {
                     Core::Stall::Start(static_cast<u32>(std::min<u64>(ParseNumber(params, "seconds", 10), 60)), ParseNumber(params, "open", 0) != 0);
                 }
                 return nlohmann::json{{"recording", Core::Stall::Recording()}, {"report_age_s", Core::Stall::ReportAgeSeconds()}};
             });
    Register("/prof", "?seconds=10&level=2&groups=raster,buffer&threads=ps4render&open=1 starts the profiler (the same as Shift+F9, which uses TLG_PROF_* or the defaults); without arguments it shows whether it runs and the last report. "
                      "level: 1 coarse, 2 normal, 3 fine; groups: the part of a probe's name before the first '.' (empty: all); threads: parts of thread names, or all (default: ps4render,present,vkb:)",
             [](const Params& params) {
                 if (params.contains("seconds") || params.contains("level") || params.contains("groups") || params.contains("threads")) {
                     Core::Prof::Config config = Core::Prof::DefaultConfig();
                     config.open = ParseNumber(params, "open", 0) != 0;
                     config.seconds = static_cast<u32>(std::min<u64>(ParseNumber(params, "seconds", 10), 60));
                     config.level = static_cast<u32>(std::clamp<u64>(ParseNumber(params, "level", 2), 1, 9));
                     config.groups.clear();
                     config.threads.clear();
                     if (const auto it = params.find("groups"); it != params.end()) {
                         config.groups = it->second;
                     }
                     if (const auto it = params.find("threads"); it != params.end()) {
                         config.threads = it->second;
                     }
                     Core::Prof::Start(config);
                 }
                 nlohmann::json j = nlohmann::json::parse(Core::Prof::ReportJson(), nullptr, false);
                 if (j.is_discarded() || !j.is_object()) {
                     j = nlohmann::json::object();
                 }
                 j["recording"] = Core::Prof::Recording();
                 j["report_age_s"] = Core::Prof::ReportAgeSeconds();
                 return j;
             });
    Register("/prof_sites", "every probe of the profiler that has run so far (name, group, level, kind) and the tag names",
             [](const Params&) { return Core::Prof::SitesJson(); });
    Register("/prof_baseline", "?set=1 keeps the last profile report as the baseline later reports are compared with; ?clear=1 forgets it",
             [](const Params& params) {
                 const bool clear = ParseNumber(params, "clear", 0) != 0;
                 return nlohmann::json{{"ok", Core::Prof::SetBaseline(clear)}, {"cleared", clear}};
             });
    Register("/frame_events", "E6.2a: the console's frame events (end of pipe, compute releases, GPU idle, flip ready): signals and subscriber runs",
             [](const Params&) { auto j = Core::NativeFrameEvents::Report(); j["flip_request"] = Core::NativeFlip::Report(); j["display"] = Core::NativeDisplay::Report(); j["presenter"] = Core::NativePresenter::Report(); return j; });
    Register("/stall", "the report of the last stall profiler capture (F8): the waits and our threads ranked by how much more the slow frames contain",
             [](const Params&) { return nlohmann::json::parse(Core::Stall::ReportJson()); });
    Register("/zpassgen", "(N6.3i, TLG_ZPASS_GEN=1) the cascade generator: passes generated, run by the loop, declined (and why), verify runs and their differences, the learned variant table",
             [](const Params&) -> nlohmann::json {
                 // its reports read game globals relative to the image base, which the guest hooks' install sets: without it
                 // they read unmapped low addresses and faulted the game during a stage load (2026-12-09)
                 if (Core::NativeDraw::ImageBase() == 0) {
                     return {{"available", false}, {"why", "no game image base (guest hooks not installed)"}};
                 }
                 return Core::NativeZPassGen::Report();
             });
    Register("/threads", "CPU use of the busiest threads since the previous call; ?all=1: of every thread", Threads);
    Register("/memory", "?addr=0x..&size=N (max 65536): guest memory as hex", Memory);
    Register("/log", "?lines=N&filter=text&file=shad_log.txt: tail of a log file", Log);
    Register("/profile",
             "?thread=ps4render&seconds=5&hz=500&top=25: stack sampling of one thread (default: ps4render; functions as "
             "offsets, resolve with the linker map)",
             Profile);
    Register("/set", "?inject_fault=cpu|device_lost|assert (development only)",
             SetPolicy);
    Register("/timeline", "?n=8000: the latest frame events (study): hooks, submits, flips, command processor waits, presents", Timeline);
    Register("/flight", "(L1) the flight recorder: ?n=200 events per thread (merged by time), what each thread is doing; ?bench=1 first runs the microbenchmark",
             [](const Params& params) { return nlohmann::json::parse(Core::Flight::Report(static_cast<u32>(std::min<u64>(ParseNumber(params, "n", 200), Core::Flight::RingEvents)), ParseNumber(params, "bench", 0) != 0)); });
    Register("/marker", "(L3) ?mode=1|2 writes a glitch marker folder (1 full, 2 light) and answers with its path; the keys F6 and F7 do the same while the owner plays",
             [](const Params& params) {
                 const u64 mode = ParseNumber(params, "mode", 1);
                 return nlohmann::json{{"folder", Core::Marker::RequestForTest(mode == 2 ? 2 : 1)}, {"markers_written", Core::Marker::Written()}};
             });
    Register("/vkb_reupload_volumes", "debug: every 3D texture of the backend uploaded again from the engine's memory", [](const Params&) {
        return nlohmann::json{{"volumes", Core::Vkb::ReuploadVolumes()}};
    });
    Register("/renderdoc", "?capture=1: RenderDoc captures the next frame (TLG_RENDERDOC=1); without arguments: the state", [](const Params& params) {
        if (params.contains("capture")) {
            VideoCore::RenderDocCaptureNext();
        }
        return nlohmann::json::parse(VideoCore::RenderDocState());
    });
    Register("/vkb_dump_frame", "(debug) ?submits=8&min_width=960&max=48: over the next graphics submissions every dispatch dumps each image at least min_width wide "
                                "it reads or writes, once per image, right after the dispatch (log/vkb_image_dump: fdNNN_*.bin, frame_dump.txt lists them in order)",
             [](const Params& params) {
                 return Core::Vkb::Compute::ArmFrameDump(static_cast<u32>(ParseNumber(params, "submits", 8)), static_cast<u32>(ParseNumber(params, "min_width", 960)),
                                                         static_cast<u32>(ParseNumber(params, "max", 48)));
             });
    Register("/framewalk", "(frame walk, Shift+F5 / F5) the state, the folder and timeline file of the last freeze; ?action=record|freeze|resume does what the keys do",
             [](const Params& params) {
                 const auto it = params.find("action");
                 return nlohmann::json::parse(Core::FrameWalk::Report(it != params.end() ? it->second : std::string{}));
             });
    Register("/log_test","(L4) ?count=100 writes that many warnings from one call site: the rate limit (10 per second per site) cuts them; answers with the counts",
             [](const Params& params) {
                 const u64 count = ParseNumber(params, "count", 100);
                 const u64 written_before = Core::Log::Written(), suppressed_before = Core::Log::Suppressed();
                 for (u64 i = 0; i < count; ++i) {
                     TLG_LOG(RUNTIME, Warn, "log test message {} of {}", i, count);
                 }
                 return nlohmann::json{{"sent", count}, {"written", Core::Log::Written() - written_before}, {"suppressed", Core::Log::Suppressed() - suppressed_before}};
             });
    Register("/invariants", "(L5) the checks at the boundaries that failed before: how often each one failed since the start", [](const Params&) { return Core::Invariant::Report(); });
    Register("/frames", "?n=600: the last n frame intervals (time stamp and length in ms)", Frames);
    Register("/timeline_capture", "?seconds=10&tag=name: records every frame timeline event for that long into log/timeline_<tag>.bin (+ .json); without arguments: the state", TimelineCapture);
    Register("/periodic", "last runs of periodic jobs (when they ended, how long they took)",
             Periodic);
    Register("/stats", "figures published by the subsystems (latest interval)", Stats);
    Register("/faults", "CPU write faults on tracked pages by 4 MB region since the previous call",
             Faults);
}

} // namespace

void Register(const std::string& path, const std::string& description, Handler handler) {
    std::scoped_lock lk{registry_mutex};
    registry[path] = Entry{description, std::move(handler)};
}

u64 PresentCount() {
    return presents.load(std::memory_order_acquire);
}

double UptimeMs() {
    return static_cast<double>(NowNs()) / 1e6;
}

void Publish(const std::string& group, nlohmann::json value) {
    std::scoped_lock lk{published_mutex};
    published[group] = std::move(value);
}

nlohmann::json Published() {
    std::scoped_lock lk{published_mutex};
    nlohmann::json j = nlohmann::json::object();
    for (const auto& [group, value] : published) {
        j[group] = value;
    }
    return j;
}

void Provide(const std::string& group, std::function<nlohmann::json()> make) {
    std::scoped_lock lk{published_mutex};
    providers[group] = std::move(make);
}

void NotePresent() {
    const u64 index = presents.fetch_add(1, std::memory_order_acq_rel);
    present_times[index & (TimeRing - 1)].store(NowNs(), std::memory_order_relaxed);
    Core::Invariant::NoteFrame(); // L5
    Core::GuestHooks::OnFrame();
}

std::mutex periodic_snapshot_mutex;
nlohmann::json periodic_snapshot;
std::chrono::steady_clock::time_point periodic_snapshot_time;
bool periodic_snapshot_valid = false;

nlohmann::json CountersSnapshot() {
    nlohmann::json out;
    {
        std::scoped_lock lk{rare_mutex};
        out["rare_events"] = rare_counts;
    }
    out["written_unix_s"] = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    for (const char* name : {"/status", "/zpassgen", "/native", "/stats", "/invariants"}) {
        Handler handler;
        {
            std::scoped_lock lk{registry_mutex};
            const auto it = registry.find(name);
            if (it != registry.end()) {
                handler = it->second.handler;
            }
        }
        if (!handler) {
            continue;
        }
        try {
            out[name] = handler(Params{});
        } catch (const std::exception& e) {
            out[name] = nlohmann::json{{"error", e.what()}};
        }
    }
    return out;
}

/// L6: one line per 20 s snapshot in user/log/stats_history.jsonl (about 60 KB an hour): when did a counter start to move.
void AppendStatsHistory(const nlohmann::json& snapshot) {
    nlohmann::json line;
    line["unix_s"] = snapshot.value("written_unix_s", 0);
    if (snapshot.contains("/status")) {
        const auto& status = snapshot["/status"];
        for (const char* key : {"uptime_s", "presents", "fps_1s", "fps_5s"}) {
            if (status.contains(key)) {
                line[key] = status[key];
            }
        }
    }
    u64 rare_total = 0;
    if (snapshot.contains("rare_events")) {
        for (const auto& [kind, count] : snapshot["rare_events"].items()) {
            rare_total += count.is_number() ? count.get<u64>() : 0;
        }
    }
    line["rare_events"] = rare_total;
    nlohmann::json invariants;
    const nlohmann::json report = Core::Invariant::Report(); // kept alive: items() only refers to it (a temporary dies before the loop body)
    for (const auto& [name, value] : report.items()) {
        invariants[name] = value["count"];
    }
    line["invariants"] = invariants;
    line["native_log_lines"] = Core::Log::Written();
    line["native_log_suppressed"] = Core::Log::Suppressed();
    line["markers"] = Core::Marker::Written();
    line["flight_events"] = Core::Flight::EventsWritten();
    std::ofstream file{Base::PathOf(Base::Folder::Log) / "stats_history.jsonl", std::ios::app | std::ios::binary};
    file << line.dump() << std::endl;
}

bool LastPeriodicSnapshot(nlohmann::json& out, double& age_s) {
    std::scoped_lock lk{periodic_snapshot_mutex};
    if (!periodic_snapshot_valid) {
        return false;
    }
    out = periodic_snapshot;
    age_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - periodic_snapshot_time).count();
    return true;
}

void Start(u16 port) {
    std::scoped_lock lk{lifecycle_mutex};
    if (port == 0 || server) {
        return;
    }
    server = std::make_unique<httplib::Server>();
    server->Get(R"(/.*)", [](const httplib::Request& req, httplib::Response& res) {
        Handler handler;
        {
            std::scoped_lock lk{registry_mutex};
            auto it = registry.find(req.path);
            if (it != registry.end()) {
                handler = it->second.handler;
            }
        }
        if (!handler) {
            res.status = 404;
            res.set_content(Index({}).dump(2), "application/json");
            return;
        }
        Params params;
        for (const auto& [key, value] : req.params) {
            params[key] = value;
        }
        try {
            res.set_content(handler(params).dump(), "application/json");
        } catch (const std::exception& e) {
            res.status = 500;
            res.set_content(nlohmann::json{{"error", e.what()}}.dump(), "application/json");
        }
    });
    if (!server->bind_to_port("127.0.0.1", port)) {
        TLG_LOG(RUNTIME, Error, "debug server: cannot listen on 127.0.0.1:{}", port);
        server.reset();
        return;
    }
    server_thread = std::jthread{[] { server->listen_after_bind(); }};
    LOG_INFO(Core, "debug server listening on 127.0.0.1:{}", port);
}

void StartFiles() {
    std::scoped_lock lk{lifecycle_mutex};
    if (files_started) {
        return;
    }
    files_started = true;
    {
        const auto log_dir = Base::PathOf(Base::Folder::Log).string();
        Core::Flight::SetLogDirectory(log_dir.c_str()); // L2: where crash_<time>.txt goes
    }
    RegisterBuiltins(); // the snapshot is made of the reports the endpoints give
    // The counters of a play session survive the game: every 20 s (TLG_COUNTER_SNAPSHOT=0 turns it off) the reports of /status, /zpassgen, /native, /registry and /stats are written to
    // user/log/last_counters.json (written aside and renamed), so they can be read after the game is closed.
    if (Core::Diag::On("TLG_COUNTER_SNAPSHOT", true)) {
        snapshot_thread = std::jthread{[](std::stop_token stop) {
            const auto path = Base::PathOf(Base::Folder::Log) / "last_counters.json";
            const auto write_snapshot = [&](const std::filesystem::path& target_path) {
                auto temp = target_path;
                temp += ".tmp";
                nlohmann::json out = CountersSnapshot();
                {
                    std::ofstream file{temp, std::ios::binary | std::ios::trunc};
                    file << out.dump(1);
                }
                std::error_code ec;
                std::filesystem::rename(temp, target_path, ec);
                {
                    std::scoped_lock lk{periodic_snapshot_mutex};
                    periodic_snapshot = std::move(out);
                    periodic_snapshot_time = std::chrono::steady_clock::now();
                    periodic_snapshot_valid = true;
                }
            };
            // development: one made up rare event and open item after TLG_RARE_EVENT_TEST seconds (a number; 3 otherwise), to see the files and the snapshot
            const bool self_test = Core::Diag::On("TLG_RARE_EVENT_TEST", false, Core::Diag::Off::Missing);
            const int self_test_seconds = Core::Diag::Int("TLG_RARE_EVENT_TEST", 0);
            const u32 self_test_ticks = self_test_seconds > 0 ? static_cast<u32>(self_test_seconds) * 10u : 30u;
            u32 ticks = 0;
            while (!stop.stop_requested()) {
                for (int i = 0; i < 200 && !stop.stop_requested(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    if (self_test && ++ticks == self_test_ticks) {
                        Core::RareEvents::Note("self_test", "made up by TLG_RARE_EVENT_TEST");
                        Core::RareEvents::OpenItem("self_test", "made up by TLG_RARE_EVENT_TEST");
                    }
                    if (snapshot_now.exchange(false)) {
                        std::string kind;
                        {
                            std::scoped_lock lk{rare_mutex};
                            kind = rare_snapshot_kind;
                        }
                        write_snapshot(path.parent_path() / ("rare_" + kind + "_counters.json"));
                    }
                }
                write_snapshot(path);
                {
                    nlohmann::json latest;
                    double age = 0;
                    if (LastPeriodicSnapshot(latest, age)) {
                        AppendStatsHistory(latest);
                    }
                }
            }
        }};
    }
}

} // namespace Core::DebugServer

namespace Core::RareEvents {

void Note(const std::string& kind, const std::string& detail, bool expected) {
    u64 n;
    {
        std::scoped_lock lk{DebugServer::rare_mutex};
        n = ++DebugServer::rare_counts[kind];
        if (n == 1) {
            DebugServer::rare_snapshot_kind = kind;
        }
    }
    Core::Flight::Add(Core::Flight::RareEvent, 0, std::hash<std::string>{}(kind), n); // L1: the refusal appears in time order with the other events
    if (n > 5) {
        return; // counted, not written again
    }
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    char when[32]{};
    std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &local);
    // the mission scene the game is in (the Lua "mission" marker): where in the game the event came up
    const auto line = fmt::format("[{}] uptime {:.1f} s, scene \"{}\", {} #{}: {}\n", when, DebugServer::UptimeMs() / 1000.0, TlgStats::SceneLabel(), kind, n, detail);
    {
        std::scoped_lock lk{DebugServer::rare_mutex};
        std::ofstream file{Base::PathOf(Base::Folder::Log) / "rare_events.txt", std::ios::app | std::ios::binary};
        file << line;
    }
    if (expected) {
        TLG_LOG(RUNTIME, Info, "rare event {} (#{}), saved in user/log/rare_events.txt: {}", kind, n, detail);
    } else {
        TLG_LOG(RUNTIME, Error, "rare event {} (#{}), saved in user/log/rare_events.txt: {}", kind, n, detail);
    }
    if (n == 1 && DebugServer::PresentCount() != 0) { // before the first frame the reports would read game state not made yet (crashed at boot)
        DebugServer::snapshot_now.store(true);
    }
}

void OpenItem(const std::string& id, const std::string& detail) {
    Note("open_item_" + id, detail);
}

} // namespace Core::RareEvents
