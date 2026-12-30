// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Late": what runs after the physics and the culling. Same results as the game's code.
//
// Bit 1 (/new_engine?late=bits, live): ray batches. The game has one function that casts a list of rays one after the other into the physics world, copied into every rig that
//   asks the world something: 0x01fe2ff0 and twelve more that differ only in addresses (the boy's joints in the middle 0x0208e960, his foot IK 0x020fdef0, the wall touch 0x0211fd90,
//   the paws, tails and quadruped rigs). A ray only reads the world and has its own entry, so several workers cast them at once (the one of Trico's move control, 0x0216b120,
//   belongs to the animation's part). In the boy's late step the middle joints' rays are 8 % of the task.
//
// An entry is 0xb0 bytes: + 0 two vectors (the ray), from + 0x20 the answer. The game casts with one request on its stack, so what a cast does not write stays from the ray before
// it: + 0x20, + 0x40 (to + 0x6f), + 0x88 and the counted reference at + 0x98 for a ray that hits nothing (+ 0x30, the fraction, is -1), + 0x40 alone for a hit whose shape is not
// resolved (+ 0x34 < 0). The same is done after our workers are through. + 0x38 and + 0x70 to + 0x7f are written by no cast at all: the game leaves what lay on its stack there.

#include "native/new_engine/late_tasks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <string_view>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/new_engine/workers.h"

namespace Core::NewEngine::Late {
namespace {
using namespace Core::NativeGuest;

enum Bit : u32 { RayBatches = 1, AllBits = 1 };
struct alignas(64) Switches {
    std::atomic<bool> on{false}, check{false};
    std::atomic<u32> bits{AllBits};
} switches;

enum Counter : u32 { Checked, Differences, Batches, Rays, Small, Counters };
struct alignas(64) Counts {
    std::array<std::atomic<u64>, Counters> n{};
};
std::array<Counts, 128> counts{}; ///< (the last one is shared by whoever comes after 127 threads)
std::atomic<u32> n_counts{0};
thread_local Counts* t_counts = nullptr;
void Count(Counter what, u64 more = 1) {
    if (t_counts == nullptr) {
        t_counts = &counts[std::min<u32>(n_counts.fetch_add(1), counts.size() - 1)];
    }
    auto& n = t_counts->n[what];
    n.store(n.load(std::memory_order_relaxed) + more, std::memory_order_relaxed);
}
u64 Sum(Counter what) {
    u64 sum = 0;
    for (const Counts& c : counts) {
        sum += c.n[what].load(std::memory_order_relaxed);
    }
    return sum;
}
std::array<std::atomic<u64>, 3> first_different{}; ///< function, offset in the entries, their word and ours

struct RayBatchArgs {
    u64 entries;
    u32 count, filter, layer, pad;
};
using BatchFn = void(PS4_SYSV_ABI*)(const RayBatchArgs*);
constexpr u32 Copies = 12, MissedFraction = 0xbf800000u, RayBytes = 0xb0, RaysAtOnce = 3, RayHelpers = 2;
constexpr std::array<u64, Copies> CopyAt{0x01fe2ff0, 0x0208e960, 0x020d16f0, 0x020fdef0, 0x0211fd90, 0x021a2130, 0x021c3a10, 0x022d2260, 0x02327d20, 0x023e8320, 0x02405560, 0x02440130};
std::array<std::atomic<u64>, Copies> calls_of{}, rays_of{};

/// The reference at + 0x98 is taken over from the ray before (its count at + 8; 0xdeadc0de: not counted)
void ShareReference(u64 entry) {
    if (R<u64>(entry + 0x98) != 0) {
        return;
    }
    const u64 object = R<u64>(entry + 0x98 - RayBytes);
    if (object == 0) {
        return;
    }
    if (std::atomic_ref<u32> users{*reinterpret_cast<u32*>(object + 8)}; users.load(std::memory_order_relaxed) != 0xdeadc0deu) {
        users.fetch_add(1);
    }
    W<u64>(entry + 0x98, object);
}

void CastInPortions(BatchFn game, const RayBatchArgs& all) {
    Workers::Each(
        (all.count + RaysAtOnce - 1) / RaysAtOnce,
        [&](u32 k) {
            RayBatchArgs some = all;
            some.entries += static_cast<u64>(k) * RaysAtOnce * RayBytes, some.count = std::min(all.count - k * RaysAtOnce, RaysAtOnce);
            game(&some);
        },
        RayHelpers);
    for (u32 i = 1; i < all.count; ++i) { // (in order: a run of them passes the last one written on)
        const u64 at = all.entries + static_cast<u64>(i) * RayBytes;
        auto* const entry = reinterpret_cast<u8*>(at);
        const bool missed = R<u32>(at + 0x30) == MissedFraction;
        if (missed) {
            std::memcpy(entry + 0x20, entry + 0x20 - RayBytes, 0x10);
            std::memcpy(entry + 0x88, entry + 0x88 - RayBytes, 0x10);
            ShareReference(at);
        }
        if (missed || R<s32>(at + 0x34) < 0) {
            std::memcpy(entry + 0x40, entry + 0x40 - RayBytes, 0x30);
        }
    }
}

/// The game casts them again one after the other: the answers must be the same
void Compare(BatchFn game, const RayBatchArgs& all, u32 which) {
    thread_local std::vector<u8> ours;
    const auto* const entries = reinterpret_cast<const u8*>(all.entries);
    ours.assign(entries, entries + static_cast<size_t>(all.count) * RayBytes);
    game(&all);
    Count(Checked, all.count);
    bool no_hit_yet = true, no_shape_yet = true; // (then those fields hold the stack's leftovers on both sides)
    for (u32 i = 0; i < all.count; ++i) {
        const u64 entry = all.entries + static_cast<u64>(i) * RayBytes;
        const bool missed = R<u32>(entry + 0x30) == MissedFraction;
        no_hit_yet = no_hit_yet && missed;
        no_shape_yet = no_shape_yet && (missed || R<s32>(entry + 0x34) < 0);
        for (u32 at = 0x20; at < 0xa0; at += 4) {
            if ((at >= 0x38 && at < 0x40) || (at >= 0x70 && at < 0x80) || (no_hit_yet && (at < 0x30 || at >= 0x88)) || (no_shape_yet && at >= 0x40 && at < 0x70)) {
                continue;
            }
            u32 ours_word, their_word;
            std::memcpy(&ours_word, ours.data() + i * RayBytes + at, 4), std::memcpy(&their_word, entries + i * RayBytes + at, 4);
            if (ours_word != their_word) {
                if (Count(Differences); first_different[0].load() == 0) {
                    first_different[0] = CopyAt[which], first_different[1] = i * RayBytes + at, first_different[2] = static_cast<u64>(their_word) << 32 | ours_word;
                }
                return;
            }
        }
    }
}

template <u32 I>
void PS4_SYSV_ABI CastBatch(const RayBatchArgs* batch) {
    static const BatchFn game = reinterpret_cast<BatchFn>(GuestHooks::OriginalEntry(("LateRays" + std::to_string(I)).c_str()));
    const RayBatchArgs all = *batch;
    if (!switches.on.load(std::memory_order_relaxed) || (switches.bits.load(std::memory_order_relaxed) & RayBatches) == 0 || all.count <= RaysAtOnce || all.count > 256) {
        if (switches.on.load(std::memory_order_relaxed)) {
            Count(Small);
        }
        return game(batch);
    }
    Count(Batches);
    Count(Rays, all.count);
    calls_of[I].fetch_add(1, std::memory_order_relaxed);
    rays_of[I].fetch_add(all.count, std::memory_order_relaxed);
    CastInPortions(game, all);
    if (switches.check.load(std::memory_order_relaxed)) {
        Compare(game, all, I);
    }
}

template <u32... I>
u64 Handler(u32 which, std::integer_sequence<u32, I...>) {
    constexpr std::array<BatchFn, sizeof...(I)> all{&CastBatch<I>...};
    return which < all.size() ? reinterpret_cast<u64>(all[which]) : 0;
}
} // namespace

void Switch(bool on) {
    switches.on.store(on, std::memory_order_relaxed);
}
void SetBits(u32 bits) {
    switches.bits.store(bits & AllBits, std::memory_order_relaxed);
}
void SetCheck(bool on) {
    switches.check.store(on, std::memory_order_relaxed);
}
u64 FindHandler(const char* name) {
    constexpr std::string_view Prefix = "new_engine_late_rays_";
    const std::string_view n{name};
    if (!n.starts_with(Prefix)) {
        return 0;
    }
    u32 which = 0;
    for (const char c : n.substr(Prefix.size())) {
        which = which * 10 + static_cast<u32>(c - '0');
    }
    return Handler(which, std::make_integer_sequence<u32, Copies>{});
}
nlohmann::json Report() {
    nlohmann::json by = nlohmann::json::object();
    for (u32 i = 0; i < Copies; ++i) {
        if (const u64 n = calls_of[i].load(); n != 0) {
            by[fmt::format("{:08x}", CopyAt[i])] = {n, rays_of[i].load()};
        }
    }
    nlohmann::json j{{"on", switches.on.load()}, {"bits", switches.bits.load()}, {"checked", Sum(Checked)}, {"different", Sum(Differences)},
                     {"ray_batches", Sum(Batches)}, {"rays", Sum(Rays)}, {"small_batches", Sum(Small)}, {"calls_and_rays_by_function", by}};
    if (const u64 f = first_different[0].load(); f != 0) {
        j["first_different"] = fmt::format("{:08x} at {:#x}: theirs {:08x}, ours {:08x}", f, first_different[1].load(), first_different[2].load() >> 32, static_cast<u32>(first_different[2].load()));
    }
    return j;
}

} // namespace Core::NewEngine::Late
