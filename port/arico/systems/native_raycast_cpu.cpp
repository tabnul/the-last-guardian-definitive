// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/diag/switch_reader.h"
#include "arico/systems/native_raycast_cpu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "arico/diag/native_debug_server.h"

// The arithmetic below is the shader's, statement by statement: the GPU compiled every `precise` operation without fusing, so
// the CPU must not fuse either.
#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace Core::NativeRaycast {

namespace {

constexpr u32 ClosedLists = 6; ///< lists kept for the comparison (the game reads one frame late, a second copy may already be closed)

struct Record {
    std::array<u32, 28> w{};
};

float F(u32 bits) {
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

struct Closed {
    u64 seq{};
    u64 list_destination{};
    u64 counter_destination{};
    u32 count{};     ///< hits the shader found (the atomic counter)
    u32 stored{};    ///< records inside the output buffer's capacity
    bool complete{};
    std::vector<Record> records;
};

struct Pending {
    std::vector<Record> records;
    u32 count{};       ///< hits found (the atomic counter)
    u32 capacity{};    ///< records the output buffer holds
    u64 dispatches{};
    bool complete{true}; ///< every dispatch of the list had CPU skinned vertices and a usable index buffer
    u64 first_params[8]{};
    u32 params_dwords{}, indices_dwords_seen{}, vertices_dwords_seen{}, rays_dwords_seen{};
};

struct Writer {
    u64 count{};
    u64 example_base{}, example_size{}, example_vertex_base{}, example_vertex_size{};
    u32 example_groups{};
};
std::unordered_map<u32, Writer> g_writers;                     ///< program hash -> overlaps with a ray dispatch's vertex buffer
std::vector<std::pair<u64, u64>> g_vertex_ranges;              ///< distinct vertex buffers (base, size), capped
std::mutex g_mutex;
std::unordered_map<u64, Pending> g_pending; ///< by output buffer: the shader runs for several systems, only the lists the game copies out matter
std::unordered_map<u64, u64> g_copy_sources; ///< memory to memory copies seen (source -> count), capped, to see whether an output buffer is ever copied
std::deque<Closed> g_closed;

std::atomic<u64> g_dispatches{}, g_threads_run{}, g_hits{}, g_overflow{};
std::atomic<u64> g_bad_params{}, g_bad_index{}, g_bad_vertex{}, g_bad_ray{};
std::atomic<u64> g_from_skin{}, g_from_guest{}, g_index_cache_hits{}, g_index_zero{}, g_complete_matched_nonempty{}, g_complete_matched_empty{}, g_complete_mismatch{};
std::atomic<u64> g_tris{}, g_ray_tests{}, g_pass_det{}, g_pass_u{}, g_pass_v{};
std::string g_first_bad;
std::string g_dump_first;
std::string g_dump_third;
std::string g_dump_skin;
std::atomic<u64> g_closes{}, g_compares{}, g_matched{}, g_matched_empty{}, g_matched_nonempty{}, g_mismatch{}, g_mismatch_count{}, g_mismatch_data{};
std::atomic<u64> g_unreadable{}, g_no_list{};
std::array<std::atomic<u64>, ClosedLists> g_matched_age{};
std::atomic<u32> g_max_ulp{};
std::string g_last_mismatch;

/// Distance of two floats in units of the last place (sign magnitude order); NaN equals NaN.
u32 UlpDistance(u32 a, u32 b) {
    if (a == b) {
        return 0;
    }
    const float fa = F(a), fb = F(b);
    if (std::isnan(fa) && std::isnan(fb)) {
        return 0;
    }
    if (std::isnan(fa) || std::isnan(fb)) {
        return 0xffffffffu;
    }
    if (std::fabs(fa - fb) < 1e-6f) {
        return 1; // near zero the unit of the last place is meaningless
    }
    const auto order = [](u32 v) -> s64 {
        return (v & 0x80000000u) ? -static_cast<s64>(v & 0x7fffffffu) : static_cast<s64>(v);
    };
    const s64 d = order(a) - order(b);
    return static_cast<u32>(d < 0 ? -d : d);
}

bool Equal(const Record& cpu, const Record& gpu, u32& worst) {
    for (u32 i = 0; i < 28; ++i) {
        if (i == 26 || i == 27) {
            if (cpu.w[i] != gpu.w[i]) {
                return false;
            }
            continue;
        }
        const u32 d = UlpDistance(cpu.w[i], gpu.w[i]);
        worst = std::max(worst, d);
        if (d > 16) {
            return false;
        }
    }
    return true;
}

u64 Key(const Record& r) {
    return (static_cast<u64>(r.w[26]) << 32) | r.w[27];
}

} // namespace

bool ShadowOn() noexcept {
    static const bool on = Core::Diag::On("TLG_RAYCAST_SHADOW", false, Core::Diag::Off::NotOne);
    return on;
}

void CompareAfterRead() {
    std::vector<Closed> lists;
    {
        std::lock_guard lock(g_mutex);
        if (g_closed.empty()) {
            g_no_list.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        lists.assign(g_closed.begin(), g_closed.end());
    }
    const Closed& newest = lists.back();
    if (newest.list_destination == 0 || newest.counter_destination == 0) {
        g_unreadable.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_compares.fetch_add(1, std::memory_order_relaxed);
    const u32 landed_count = *reinterpret_cast<const volatile u32*>(newest.counter_destination);

    std::string first_difference;
    bool any_count_equal = false;
    for (size_t age = 0; age < lists.size(); ++age) {
        const Closed& c = lists[lists.size() - 1 - age];
        if (c.count != landed_count) {
            continue;
        }
        any_count_equal = true;
        if (c.count > c.stored || c.count > 256) {
            continue; // the output buffer overflowed: the GPU kept an unknown subset
        }
        if (c.count == 0) {
            if (c.complete) {
                g_complete_matched_empty.fetch_add(1, std::memory_order_relaxed);
            }
            g_matched.fetch_add(1, std::memory_order_relaxed);
            g_matched_empty.fetch_add(1, std::memory_order_relaxed);
            g_matched_age[std::min<size_t>(age, ClosedLists - 1)].fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // the landed list: copy it first, the game's worker thread may be about to read the next frame
        std::vector<Record> landed(c.count);
        std::memcpy(landed.data(), reinterpret_cast<const void*>(c.list_destination), sizeof(Record) * c.count);
        std::unordered_map<u64, const Record*> cpu_by_key;
        cpu_by_key.reserve(c.records.size() * 2);
        for (const auto& r : c.records) {
            cpu_by_key.emplace(Key(r), &r);
        }
        u32 worst = 0;
        bool ok = true;
        for (const auto& gpu : landed) {
            const auto it = cpu_by_key.find(Key(gpu));
            if (it == cpu_by_key.end()) {
                ok = false;
                if (first_difference.empty()) {
                    first_difference = fmt::format("age {} count {}: GPU hit ray {:#x} tri {:#x} has no CPU hit", age, c.count, gpu.w[26], gpu.w[27]);
                }
                break;
            }
            if (!Equal(*it->second, gpu, worst)) {
                ok = false;
                if (first_difference.empty()) {
                    u32 field = 0;
                    for (; field < 28; ++field) {
                        if (field >= 26 ? it->second->w[field] != gpu.w[field] : UlpDistance(it->second->w[field], gpu.w[field]) > 16) {
                            break;
                        }
                    }
                    first_difference = fmt::format("age {} count {}: field {} CPU {:#010x} GPU {:#010x}", age, c.count, field,
                                                    field < 28 ? it->second->w[field] : 0, field < 28 ? gpu.w[field] : 0);
                }
                break;
            }
        }
        if (ok) {
            u32 previous = g_max_ulp.load(std::memory_order_relaxed);
            while (worst > previous && !g_max_ulp.compare_exchange_weak(previous, worst, std::memory_order_relaxed)) {
            }
            g_matched.fetch_add(1, std::memory_order_relaxed);
            g_matched_nonempty.fetch_add(1, std::memory_order_relaxed);
            if (c.complete) {
                g_complete_matched_nonempty.fetch_add(1, std::memory_order_relaxed);
            }
            g_matched_age[std::min<size_t>(age, ClosedLists - 1)].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_mismatch.fetch_add(1, std::memory_order_relaxed);
    if (newest.complete) {
        g_complete_mismatch.fetch_add(1, std::memory_order_relaxed);
    }
    if (!any_count_equal) {
        g_mismatch_count.fetch_add(1, std::memory_order_relaxed);
        first_difference = fmt::format("landed counter {} equals no closed list (counts {}, {}, {}...)", landed_count, lists.back().count,
                                       lists.size() > 1 ? lists[lists.size() - 2].count : 0, lists.size() > 2 ? lists[lists.size() - 3].count : 0);
    } else {
        g_mismatch_data.fetch_add(1, std::memory_order_relaxed);
    }
    {
        std::lock_guard lock(g_mutex);
        g_last_mismatch = first_difference;
    }
    if (g_mismatch.load(std::memory_order_relaxed) <= 5) {
        Core::RareEvents::Note("raycast_shadow_mismatch", first_difference);
    }
}

nlohmann::json Report() {
    nlohmann::json j;
    j["shadow_on"] = ShadowOn();
    j["dispatches"] = g_dispatches.load();
    j["threads_run"] = g_threads_run.load();
    j["hits"] = g_hits.load();
    j["lists_closed"] = g_closes.load();
    j["compares"] = g_compares.load();
    j["matched"] = g_matched.load();
    j["matched_empty"] = g_matched_empty.load();
    j["matched_nonempty"] = g_matched_nonempty.load();
    j["matched_by_age"] = nlohmann::json::array();
    for (auto& a : g_matched_age) {
        j["matched_by_age"].push_back(a.load());
    }
    j["complete_lists_matched_empty"] = g_complete_matched_empty.load();
    j["complete_lists_matched_nonempty"] = g_complete_matched_nonempty.load();
    j["complete_lists_mismatch"] = g_complete_mismatch.load();
    j["index_buffers_zero_in_guest_memory"] = g_index_zero.load();
    j["index_cache_hits"] = g_index_cache_hits.load();
    j["mismatch"] = g_mismatch.load();
    j["mismatch_counter_equals_no_list"] = g_mismatch_count.load();
    j["mismatch_data"] = g_mismatch_data.load();
    j["overflow_records"] = g_overflow.load();
    j["dispatches_vertices_from_cpu_skin"] = g_from_skin.load();
    j["dispatches_vertices_from_guest_memory"] = g_from_guest.load();
    j["bad_params_buffer"] = g_bad_params.load();
    j["bad_index"] = g_bad_index.load();
    j["bad_vertex"] = g_bad_vertex.load();
    j["triangles_processed"] = g_tris.load();
    j["ray_triangle_tests"] = g_ray_tests.load();
    j["pass_determinant"] = g_pass_det.load();
    j["pass_u"] = g_pass_u.load();
    j["pass_v"] = g_pass_v.load();
    j["bad_ray"] = g_bad_ray.load();
    j["no_list_yet"] = g_no_list.load();
    j["unreadable"] = g_unreadable.load();
    j["worst_ulp_seen_in_matches"] = g_max_ulp.load();
    std::lock_guard lock(g_mutex);
    j["last_mismatch"] = g_last_mismatch;
    j["first_bad_vertex"] = g_first_bad;
    j["dump_first_dispatch"] = g_dump_first;
    j["dump_dispatch_3000"] = g_dump_third;
    j["dump_first_skinned"] = g_dump_skin;
    j["output_buffers"] = nlohmann::json::array();
    for (const auto& [base, pending] : g_pending) {
        j["output_buffers"].push_back({{"base", fmt::format("{:#x}", base)}, {"dispatches", pending.dispatches}, {"capacity", pending.capacity},
                                       {"params_dwords", pending.params_dwords}, {"indices_dwords", pending.indices_dwords_seen},
                                       {"vertices_dwords", pending.vertices_dwords_seen}, {"rays_dwords", pending.rays_dwords_seen},
                                       {"first_params", fmt::format("{:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}", pending.first_params[0], pending.first_params[1],
                                                                    pending.first_params[2], pending.first_params[3], pending.first_params[4], pending.first_params[5],
                                                                    pending.first_params[6], pending.first_params[7])}});
    }
    j["vertex_ranges_seen"] = g_vertex_ranges.size();
    j["vertex_writers"] = nlohmann::json::array();
    for (const auto& [hash, w] : g_writers) {
        j["vertex_writers"].push_back({{"program_hash", fmt::format("{:#x}", hash)}, {"overlapping_dispatches", w.count}, {"example_written_base", fmt::format("{:#x}", w.example_base)},
                                       {"example_written_size", w.example_size}, {"example_vertex_base", fmt::format("{:#x}", w.example_vertex_base)},
                                       {"example_vertex_size", w.example_vertex_size}, {"example_groups", w.example_groups}});
    }
    j["copy_sources"] = nlohmann::json::object();
    for (const auto& [source, n] : g_copy_sources) {
        j["copy_sources"][fmt::format("{:#x}", source)] = n;
    }
    return j;
}

} // namespace Core::NativeRaycast
