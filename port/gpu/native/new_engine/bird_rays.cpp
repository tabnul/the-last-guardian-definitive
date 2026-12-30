// SPDX-License-Identifier: GPL-2.0-or-later
// See bird_rays.h.

#include "native/new_engine/bird_rays.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/new_engine/workers.h"

namespace Core::NewEngine::BirdRays {
namespace {

using NativeGuest::CallA;
using NativeGuest::R;
using NativeGuest::W;

enum Bit : u32 { TracePortions = 1, SegmentList = 2, AllBits = 3 };
constexpr u32 CellBytes = 0x20, RecordBytes = 0x10, LeastPortion = 12, MostPortions = 16;

std::atomic<bool> on{false}, check{false};
std::atomic<u32> bits{AllBits};
std::atomic<u64> traces{0}, switched_off{0}, portioned{0}, portions{0}, records_seen{0}, cells_seen{0}, trace_ns{0}, checked{0}, different{0};
std::atomic<u64> segment_passes{0}, segment_ours{0}, segment_elements{0}, segment_ns{0};

bool Has(Bit bit) {
    return on.load(std::memory_order_relaxed) && (bits.load(std::memory_order_relaxed) & bit) != 0;
}
u64 Now() {
    return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
}

// 0x01a1d400: (range, two angles; hit counter, pose, column planes, row planes, out, records, record count, columns, rows) -> triangles drawn
using TraceFn = u32(PS4_SYSV_ABI*)(float, float, float, u32*, u64, u64, u64, u64, u64, u32, u32, u32);

u32 PS4_SYSV_ABI Trace(float range, float a, float b, u32* counter, u64 pose, u64 columns_at, u64 rows_at, u64 out, u64 records, u32 count,
                       u32 cols, u32 rows) {
    static const auto game = reinterpret_cast<TraceFn>(GuestHooks::OriginalEntry("BirdHeadTrace"));
    const u32 cells = cols * rows;
    const u64 from = Now();
    traces.fetch_add(1, std::memory_order_relaxed);
    records_seen.fetch_add(count, std::memory_order_relaxed);
    cells_seen.fetch_add(cells, std::memory_order_relaxed);
    const u32 per = std::max(LeastPortion, (count + MostPortions - 1) / MostPortions);
    switched_off.fetch_add(Has(TracePortions) ? 0 : 1, std::memory_order_relaxed);
    if (!Has(TracePortions) || count < 2 * LeastPortion || static_cast<s32>(cells) <= 0 || !Workers::Open()) {
        const u32 drawn = game(range, a, b, counter, pose, columns_at, rows_at, out, records, count, cols, rows);
        trace_ns.fetch_add(Now() - from, std::memory_order_relaxed);
        return drawn;
    }
    const u32 n = (count + per - 1) / per;
    u32 hits[MostPortions]{}, drawn[MostPortions]{};
    std::vector<u8> grids(static_cast<size_t>(n - 1) * cells * CellBytes); // (portion 0 writes the real one)
    const auto grid = [&](u32 k) { return k == 0 ? out : reinterpret_cast<u64>(grids.data()) + u64{k - 1} * cells * CellBytes; };
    Workers::Each(
        n,
        [&](u32 k) {
            drawn[k] = game(range, a, b, &hits[k], pose, columns_at, rows_at, grid(k), records + u64{k} * per * RecordBytes,
                            std::min(per, count - k * per), cols, rows);
        },
        n - 1);
    u32 total_hits = hits[0], total_drawn = drawn[0];
    for (u32 k = 1; k < n; ++k) {
        total_hits += hits[k], total_drawn += drawn[k];
        if (hits[k] == 0) {
            continue;
        }
        for (u32 i = 0; i < cells; ++i) {
            const u64 t = grid(k) + u64{i} * CellBytes, r = out + u64{i} * CellBytes;
            // (the game's merge of its two halves: taken unless the cell already has a distance that is not farther)
            if (R<u32>(t + 0x10) != 0 && !(R<u32>(r + 0x10) != 0 && R<float>(r + 0xc) <= R<float>(t + 0xc))) {
                W<u32>(r + 0xc, R<u32>(t + 0xc));
                W<u32>(r + 0x10, 1);
            }
        }
    }
    *counter = total_hits; // (a count of improvements: the callers only look whether it is 0)
    trace_ns.fetch_add(Now() - from, std::memory_order_relaxed);
    portioned.fetch_add(1, std::memory_order_relaxed);
    portions.fetch_add(n, std::memory_order_relaxed);
    if (check.load(std::memory_order_relaxed)) {
        std::vector<u8> whole(static_cast<size_t>(cells) * CellBytes);
        u32 whole_hits = 0;
        const u32 whole_drawn = game(range, a, b, &whole_hits, pose, columns_at, rows_at, reinterpret_cast<u64>(whole.data()), records, count,
                                     cols, rows);
        bool same = (whole_hits != 0) == (total_hits != 0) && whole_drawn == total_drawn;
        for (u32 i = 0; same && i < cells; ++i) {
            const u64 w = reinterpret_cast<u64>(whole.data()) + u64{i} * CellBytes, r = out + u64{i} * CellBytes;
            same = R<u32>(w + 0xc) == R<u32>(r + 0xc) && R<u32>(w + 0x10) == R<u32>(r + 0x10);
        }
        checked.fetch_add(1, std::memory_order_relaxed);
        different.fetch_add(same ? 0 : 1, std::memory_order_relaxed);
    }
    return total_drawn;
}

} // namespace

bool Segments(u64 head) {
    segment_passes.fetch_add(1, std::memory_order_relaxed);
    u64 first[5];
    u32 before[6]{};
    for (u32 list = 0; list < 5; ++list) {
        first[list] = R<u64>(head + 0x290 + 0x18 * list);
        before[list + 1] = before[list] + static_cast<u32>(std::max(R<s32>(head + 0x298 + 0x18 * list), 0));
    }
    const u32 total = before[5];
    segment_elements.fetch_add(total, std::memory_order_relaxed);
    if (!Has(SegmentList)) {
        return false;
    }
    const u64 target = R<u64>(head + 0x280) + 0x1a0;
    Workers::Each(total, [&](u32 i) {
        u32 list = 0;
        while (i >= before[list + 1]) {
            ++list;
        }
        CallA(0x01a20fc0, head, first[list] + 0x50ull * (i - before[list]), u64{list}, target); // (the list's number as the game's jobs pass it)
    });
    segment_ours.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void SegmentsTook(u64 ns) {
    segment_ns.fetch_add(ns, std::memory_order_relaxed);
}
void Switch(bool wanted) {
    on.store(wanted, std::memory_order_relaxed);
}
void SetBits(u32 value) {
    bits.store(value & AllBits, std::memory_order_relaxed);
}
void SetCheck(bool value) {
    check.store(value, std::memory_order_relaxed);
}
u64 FindHandler(const char* name) {
    return std::string_view{name} == "new_engine_bird_trace" ? reinterpret_cast<u64>(&Trace) : 0;
}
nlohmann::json Report() {
    nlohmann::json j;
    j["on"] = on.load(), j["bits"] = bits.load(), j["checking"] = check.load();
    j["trace"] = {{"calls", traces.load()},        {"switch_off", switched_off.load()}, {"in_portions", portioned.load()}, {"portions", portions.load()},
                  {"records", records_seen.load()}, {"cells", cells_seen.load()},      {"ns", trace_ns.load()},
                  {"checked", checked.load()},      {"different", different.load()}};
    j["segments"] = {{"passes", segment_passes.load()}, {"by_workers", segment_ours.load()}, {"elements", segment_elements.load()},
                     {"ns", segment_ns.load()}};
    return j;
}

} // namespace Core::NewEngine::BirdRays
