// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/diag/switch_reader.h"
#include "arico/diag/native_byte_audit.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "platform/native_content.h"
#include "arico/diag/native_timeline.h"
#include "arico/diag/native_tsharp_watch.h"

namespace Core::ByteAudit {

namespace {

std::atomic<bool> g_active{false};

struct Hot {
    u64 size;
    u32 last;
};
std::mutex g_hot_mutex;
std::unordered_map<u64, Hot> g_hot;
std::atomic<u32> g_newest_snapshot{0};

struct SnapRange {
    u64 first_chunk; ///< absolute chunk number (address / Chunk)
    std::vector<u32> hashes;
};
struct Snapshot {
    u32 index{};
    std::vector<SnapRange> ranges; ///< sorted by first_chunk, no overlaps
    u64 bytes{};
};
std::mutex g_snap_mutex;
std::deque<std::shared_ptr<const Snapshot>> g_snaps;

struct Stale {
    u64 ns;
    u32 submit;
    u32 newest_submit;
    u64 address;
    u64 size;
    u64 first_diff_address;
    u64 last_diff_address;
    u32 chunks_different;
    u32 chunks_audited;
    std::string kind;
    std::string bind;
};
std::mutex g_stale_mutex;
std::deque<Stale> g_stale;

struct Counters {
    std::atomic<u64> reads{}, reads_audited{}, reads_stale{};
    std::atomic<u64> chunks_audited{}, chunks_different{}, chunks_not_in_snapshot{};
    std::atomic<u64> reads_no_submit{}, reads_before_snapshot{}, reads_snapshot_gone{}, reads_too_small{};
    std::atomic<u64> bytes_read{}, bytes_audited{}, bytes_stale{};
    std::atomic<u64> snapshots{}, snapshot_bytes{}, snapshot_ns{}, snapshot_ranges{}, snapshot_ranges_dropped_unreadable{}, snapshot_ranges_cut{}, snapshot_skipped_full{};
    std::atomic<u64> read_audit_ns{};
    std::atomic<u64> arms{}, arms_skipped{};
};
Counters c;
std::atomic<u64> g_last_arm_ns{0};
std::vector<u64> g_armed_pages;
std::mutex g_arm_mutex;
std::unordered_map<std::string, std::pair<u64, u64>> g_stale_by_kind; ///< kind -> reads, chunks (under g_stale_mutex)
struct KindCoverage {
    u64 reads{}, bytes_read{}, bytes_audited{}, reads_no_submit{}, reads_no_snapshot{};
};
std::mutex g_cov_mutex;
std::unordered_map<std::string, KindCoverage> g_cov_by_kind; ///< 2026-11-06: which kinds of reads the audit can and cannot see

} // namespace

bool Active() {
    return g_active.load(std::memory_order_relaxed);
}

void SetActive(bool on) {
    g_active.store(on);
}

void Reset() {
    {
        std::scoped_lock lock{g_hot_mutex};
        g_hot.clear();
    }
    {
        std::scoped_lock lock{g_snap_mutex};
        g_snaps.clear();
    }
    {
        std::scoped_lock lock{g_stale_mutex};
        g_stale.clear();
        g_stale_by_kind.clear();
    }
    {
        std::scoped_lock lock{g_arm_mutex};
        g_armed_pages.clear();
    }
    {
        std::scoped_lock lock{g_cov_mutex};
        g_cov_by_kind.clear();
    }
    g_newest_snapshot.store(0);
    g_last_arm_ns.store(0);
    c.reads = 0;
    c.reads_audited = 0;
    c.reads_stale = 0;
    c.chunks_audited = 0;
    c.chunks_different = 0;
    c.chunks_not_in_snapshot = 0;
    c.reads_no_submit = 0;
    c.reads_before_snapshot = 0;
    c.reads_snapshot_gone = 0;
    c.reads_too_small = 0;
    c.bytes_read = 0;
    c.bytes_audited = 0;
    c.bytes_stale = 0;
    c.snapshots = 0;
    c.snapshot_bytes = 0;
    c.snapshot_ns = 0;
    c.snapshot_ranges = 0;
    c.snapshot_ranges_dropped_unreadable = 0;
    c.snapshot_ranges_cut = 0;
    c.snapshot_skipped_full = 0;
    c.read_audit_ns = 0;
    c.arms = 0;
    c.arms_skipped = 0;
}

std::string Report() {
    nlohmann::json j;
    j["what"] = "byte audit: each read of game memory by the raster thread, compared chunk by chunk (64 bytes) with the memory hashed at the game's submit of that read's submission; a differing chunk = the GPU read other bytes than the game submitted";
    j["active"] = Active();
    auto& k = j["counters"];
    k["reads"] = c.reads.load();
    k["reads_audited"] = c.reads_audited.load();
    k["reads_stale"] = c.reads_stale.load();
    k["bytes_read"] = c.bytes_read.load();
    k["bytes_audited"] = c.bytes_audited.load();
    k["bytes_stale"] = c.bytes_stale.load();
    k["chunks_audited"] = c.chunks_audited.load();
    k["chunks_different"] = c.chunks_different.load();
    k["chunks_not_in_snapshot_(range_not_read_in_the_last_8_submissions)"] = c.chunks_not_in_snapshot.load();
    k["reads_without_submission"] = c.reads_no_submit.load();
    k["reads_before_their_submit_snapshot_(raster ran ahead of the submit)"] = c.reads_before_snapshot.load();
    k["reads_snapshot_already_dropped"] = c.reads_snapshot_gone.load();
    k["reads_smaller_than_a_chunk"] = c.reads_too_small.load();
    k["snapshots"] = c.snapshots.load();
    k["snapshot_ranges_total"] = c.snapshot_ranges.load();
    k["snapshot_bytes_total"] = c.snapshot_bytes.load();
    k["snapshot_ms_total"] = double(c.snapshot_ns.load()) / 1e6;
    k["snapshot_ranges_cut_at_32MB"] = c.snapshot_ranges_cut.load();
    k["snapshot_ranges_unreadable"] = c.snapshot_ranges_dropped_unreadable.load();
    k["snapshot_pieces_skipped_over_512MB"] = c.snapshot_skipped_full.load();
    k["read_audit_ms_total"] = double(c.read_audit_ns.load()) / 1e6;
    k["write_watches_armed"] = c.arms.load();
    k["write_watch_arms_skipped_(throttle)"] = c.arms_skipped.load();
    {
        std::scoped_lock lock{g_stale_mutex};
        auto& by_kind = j["stale_by_read_kind"] = nlohmann::json::object();
        for (const auto& [name, v] : g_stale_by_kind) {
            by_kind[name] = {{"reads", v.first}, {"chunks", v.second}};
        }
        auto& list = j["stale_reads"] = nlohmann::json::array();
        for (const Stale& s : g_stale) {
            list.push_back({{"ns", s.ns},
                            {"kind", s.kind},
                            {"submit", s.submit},
                            {"newest_snapshot_then", s.newest_submit},
                            {"address", fmt::format("{:#x}", s.address)},
                            {"size", s.size},
                            {"first_different_chunk", fmt::format("{:#x}", s.first_diff_address)},
                            {"last_different_chunk", fmt::format("{:#x}", s.last_diff_address)},
                            {"chunks_different", s.chunks_different},
                            {"chunks_audited", s.chunks_audited},
                            {"bind", s.bind}});
        }
    }
    {
        std::scoped_lock lock{g_cov_mutex};
        auto& cov = j["coverage_by_read_kind"] = nlohmann::json::object();
        for (const auto& [name, v] : g_cov_by_kind) {
            cov[name] = {{"reads", v.reads}, {"MB_read", double(v.bytes_read) / 1048576.0}, {"MB_audited", double(v.bytes_audited) / 1048576.0}, {"audited_percent", v.bytes_read ? 100.0 * double(v.bytes_audited) / double(v.bytes_read) : 0.0},
                         {"reads_without_submission", v.reads_no_submit}, {"reads_without_snapshot", v.reads_no_snapshot}};
        }
    }
    j["writer_hits"] = nlohmann::json::parse(Core::NativeTsharpWatch::HitsJson(), nullptr, false);
    return j.dump(1);
}

} // namespace Core::ByteAudit
