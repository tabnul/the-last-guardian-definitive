// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Late": what runs after the physics and the culling. Same results as the game's code.
//
// Bit 1 (/new_engine?late=bits, live): ray batches. The game has one function that casts a list of rays one after the other into the physics world, copied into every rig that
//   asks the world something: 0x01fe2ff0 and twelve more that differ only in addresses (the boy's joints in the middle 0x0208e960, his foot IK 0x020fdef0, the wall touch 0x0211fd90,
//   the paws, tails and quadruped rigs). A ray only reads the world and has its own entry, so several workers cast them at once (the one of Trico's move control, 0x0216b120,
//   belongs to the animation's part).
//
// Bit 2: the character controller's two shape casts. CharacterControllerExt_Update (0x0177f1e0, the boy's and Trico's) casts his shape at 0x01780b30 and again at 0x01780c8d
//   (0x0167f0e0): two query objects of their own, and nothing between the two calls looks at the first answer. The first call is held back (its three vectors copied, the game
//   writes the second ones over them) and both are cast at the second place, at once.
//
// An entry is 0xb0 bytes: + 0 two vectors (the ray), from + 0x20 the answer. The game casts with one request on its stack, so what a cast does not write stays from the ray before
// it: + 0x20, + 0x40 (to + 0x6f), + 0x88 and the counted reference at + 0x98 for a ray that hits nothing (+ 0x30, the fraction, is -1), + 0x40 alone for a hit whose shape is not
// resolved (+ 0x34 < 0). The same is done after our workers are through. + 0x38 and + 0x70 to + 0x7f are written by no cast at all: the game leaves what lay on its stack there.

#include "arico/systems/new_engine/late_tasks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string_view>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/binding/camera.h"
#include "arico/binding/game_functions.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/ray_answer.h"
#include "arico/binding/site_stacks.h"
#include "arico/systems/new_engine/workers.h"

namespace Core::NewEngine::Late {
namespace {
using namespace Core::NativeGuest;
using namespace Core::Binding;

enum Bit : u32 { RayBatches = 1, CastPair = 2, AllBits = 3 };
struct alignas(64) Switches {
    std::atomic<bool> on{false}, check{false};
    std::atomic<u32> bits{AllBits};
} switches;

enum Counter : u32 { Checked, Differences, Batches, Rays, Small, Pairs, PairsChecked, PairsDifferent, Counters };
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
std::mutex cases_mutex;
nlohmann::json cases = nlohmann::json::array(); ///< (check) the first batches that differed, whole: words 0x20 to 0xa0 of every ray, ours then theirs

struct RayBatchArgs {
    u64 entries;
    u32 count, filter, layer, pad;
};
using BatchFn = void(PS4_SYSV_ABI*)(const RayBatchArgs*);
constexpr u32 Copies = 12, MissedFraction = 0xbf800000u, RayBytes = sizeof(RayEntry), RaysAtOnce = 3, RayHelpers = 2;
constexpr std::array<u64, Copies> CopyAt{At::RayBatchShared,      At::RayBatchBoyMiddle,    At::RayBatchBipedFootIk, At::RayBatchBoyFootIk,   At::RayBatchBoyWallTouch, At::RayBatchCondorPaws,
                                       At::RayBatchQuadrupedRig, At::RayBatchQuadrupedIk, At::RayBatchCondorTail,  At::RayBatchBipedRig,    At::RayBatchTricoTail,    At::RayBatchTricoPaws};
std::array<std::atomic<u64>, Copies> calls_of{}, rays_of{};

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
        // (a miss leaves these as the ray before left them; the object hit is not among them: the game empties it before every ray)
        const u64 at = all.entries + static_cast<u64>(i) * RayBytes;
        auto* const entry = reinterpret_cast<u8*>(at);
        const bool missed = R<u32>(at + offsetof(RayEntry, answer.fraction)) == MissedFraction;
        if (missed) {
            std::memcpy(entry + offsetof(RayEntry, answer.point), entry + offsetof(RayEntry, answer.point) - RayBytes, sizeof(RayAnswer::point));
            std::memcpy(entry + offsetof(RayEntry, answer.late_part), entry + offsetof(RayEntry, answer.late_part) - RayBytes, sizeof(RayAnswer::late_part));
        }
        if (missed || R<s32>(at + offsetof(RayEntry, answer.shape)) < 0) {
            std::memcpy(entry + offsetof(RayEntry, answer.details), entry + offsetof(RayEntry, answer.details) - RayBytes, sizeof(RayAnswer::details));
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
        const bool missed = R<u32>(entry + offsetof(RayEntry, answer.fraction)) == MissedFraction;
        no_hit_yet = no_hit_yet && missed;
        no_shape_yet = no_shape_yet && (missed || R<s32>(entry + offsetof(RayEntry, answer.shape)) < 0);
        constexpr u32 Answered = offsetof(RayEntry, answer), Fraction = offsetof(RayEntry, answer.fraction), Unwritten = offsetof(RayEntry, answer.never_written), Details = offsetof(RayEntry, answer.details),
                      UnwrittenRow = offsetof(RayEntry, answer.never_written_row), Late = offsetof(RayEntry, answer.late_part), Object = offsetof(RayEntry, answer.object);
        for (u32 at = Answered; at < Answered + sizeof(RayAnswer); at += 4) {
            if ((at >= Unwritten && at < Details) || (at >= UnwrittenRow && at < UnwrittenRow + sizeof(RayAnswer::never_written_row)) || (no_hit_yet && (at < Fraction || (at >= Late && at < Object))) ||
                (no_shape_yet && at >= Details && at < UnwrittenRow)) {
                continue;
            }
            u32 ours_word, their_word;
            std::memcpy(&ours_word, ours.data() + i * RayBytes + at, 4), std::memcpy(&their_word, entries + i * RayBytes + at, 4);
            if (ours_word != their_word) {
                {
                    std::scoped_lock lock{cases_mutex};
                    if (cases.size() < 6) {
                        nlohmann::json rays = nlohmann::json::array();
                        for (u32 k = 0; k < all.count; ++k) {
                            std::array<u32, 32> a, b;
                            std::memcpy(a.data(), ours.data() + k * RayBytes + offsetof(RayEntry, answer), sizeof(RayAnswer)), std::memcpy(b.data(), entries + k * RayBytes + offsetof(RayEntry, answer), sizeof(RayAnswer));
                            rays.push_back({a, b});
                        }
                        cases.push_back({{"function", fmt::format("{:08x}", CopyAt[which])}, {"ray", i}, {"at", at}, {"rays", rays}});
                    }
                }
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

// ---- the controller's two casts ----
/// At::CameraProbe: (query, from, to, extra, flags, ignored, mode, immediate)
using CastFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64);
struct alignas(16) Held {
    std::array<u8, 16> from, to, extra;
    u64 query, flags, ignored, mode, immediate;
    bool waiting = false;
};
thread_local Held held;
std::array<std::atomic<u64>, 2> first_pair_different{}; ///< offset in the query object, their word and ours

void Cast(const Held& h) {
    reinterpret_cast<CastFn>(Global(At::CameraProbe))(h.query, reinterpret_cast<u64>(h.from.data()), reinterpret_cast<u64>(h.to.data()), reinterpret_cast<u64>(h.extra.data()),
                                                      h.flags, h.ignored, h.mode, h.immediate);
}
/// Of a query object's (SweepProbe) answer, what a cast defines: with uses_shape the closest hit's index and the hits' places, fractions and objects; else the fraction and what comes with a hit
void Answer(u64 query, std::vector<std::pair<u32, u32>>& out) {
    out.clear();
    const auto take = [&](u64 from, u32 at, u32 bytes) {
        for (u32 i = 0; i < bytes; i += 4) {
            out.emplace_back(at + i, R<u32>(from + i));
        }
    };
    constexpr u32 HitBytes = sizeof(SweepHit), HitObject = offsetof(SweepHit, object), Companion = offsetof(SweepProbe, nearest_hit_companion), HitCount = offsetof(SweepProbe, shape_hit_count),
                  Fraction = offsetof(SweepProbe, hit_fraction), Vectors = offsetof(SweepProbe, hit_vectors);
    if (R<u32>(query + offsetof(SweepProbe, uses_shape)) != 0) {
        take(query + Companion, Companion, 8);
        const u32 hits = std::min(R<u32>(query + HitCount), 32u);
        out.emplace_back(static_cast<int>(HitCount), hits);
        const u64 at = R<u64>(query + offsetof(SweepProbe, shape_hits));
        for (u32 i = 0; i < hits; ++i) {
            take(at + i * HitBytes, 0x1000 + i * HitBytes, offsetof(SweepHit, fraction) + sizeof(float));
            take(at + i * HitBytes + HitObject, 0x1000 + i * HitBytes + HitObject, sizeof(u64));
        }
    } else {
        take(query + Fraction, Fraction, sizeof(float));
        if (R<u32>(query + Fraction) != MissedFraction) {
            take(query + Vectors, Vectors, sizeof(SweepProbe::hit_vectors));
        }
    }
}
void ComparePair(const std::array<const Held*, 2>& casts) {
    thread_local std::array<std::vector<std::pair<u32, u32>>, 2> ours;
    thread_local std::vector<std::pair<u32, u32>> theirs;
    for (u32 k = 0; k < 2; ++k) {
        Answer(casts[k]->query, ours[k]);
    }
    for (u32 k = 0; k < 2; ++k) { // the game's order, one after the other: its answers stay
        Cast(*casts[k]);
        Answer(casts[k]->query, theirs);
        Count(PairsChecked);
        if (theirs != ours[k]) {
            u32 i = 0;
            while (i < theirs.size() && i < ours[k].size() && theirs[i] == ours[k][i]) {
                ++i;
            }
            if (Count(PairsDifferent); first_pair_different[0].load() == 0 && i < theirs.size() && i < ours[k].size()) {
                first_pair_different[0] = theirs[i].first;
                first_pair_different[1] = static_cast<u64>(theirs[i].second) << 32 | ours[k][i].second;
            }
        }
    }
}
void Keep(Held& h, const GuestHooks::MidContext* c) {
    std::memcpy(h.from.data(), reinterpret_cast<const void*>(c->rsi), 16);
    std::memcpy(h.to.data(), reinterpret_cast<const void*>(c->rdx), 16);
    h.query = c->rdi, h.flags = static_cast<u32>(c->r8), h.ignored = c->r9, h.mode = R<u32>(c->rsp + offsetof(ControllerCastStack, mode)), h.immediate = R<u32>(c->rsp + offsetof(ControllerCastStack, immediate));
}
/// Mid hook 0x01780b28, one instruction before the first call (which is left out, with the lea before it)
u64 PS4_SYSV_ABI FirstCast(GuestHooks::MidContext* c) {
    if (!switches.on.load(std::memory_order_relaxed) || (switches.bits.load(std::memory_order_relaxed) & CastPair) == 0 || !Workers::Open()) {
        return 0;
    }
    Keep(held, c);
    std::memcpy(held.extra.data(), reinterpret_cast<const void*>(c->rsp + offsetof(ControllerCastStack, first_extra)), 16); // (the fourth argument, its lea not run yet)
    held.waiting = true;
    return Global(At::AfterControllerFirstCast);
}
/// Mid hook 0x01780c85, one instruction before the second call: both at once
u64 PS4_SYSV_ABI SecondCast(GuestHooks::MidContext* c) {
    if (!held.waiting) {
        return 0;
    }
    held.waiting = false;
    W<u32>(c->rsp + offsetof(ControllerCastStack, kept_register), static_cast<u32>(c->r13)); // (the instruction this hook stands on)
    Held second;
    Keep(second, c);
    std::memcpy(second.extra.data(), reinterpret_cast<const void*>(c->rcx), 16);
    const std::array<const Held*, 2> casts{&held, &second};
    Workers::Each(2, [&](u32 k) { Cast(*casts[k]); }, 1);
    Count(Pairs);
    if (switches.check.load(std::memory_order_relaxed)) {
        ComparePair(casts);
    }
    return Global(At::AfterControllerSecondCast);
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
    // (written out: the hook table test looks for every handler name in the Find...Handler functions)
    constexpr std::array<std::string_view, Copies> Batches{
        "new_engine_late_rays_0", "new_engine_late_rays_1", "new_engine_late_rays_2", "new_engine_late_rays_3", "new_engine_late_rays_4", "new_engine_late_rays_5",
        "new_engine_late_rays_6", "new_engine_late_rays_7", "new_engine_late_rays_8", "new_engine_late_rays_9", "new_engine_late_rays_10", "new_engine_late_rays_11"};
    const std::string_view n{name};
    if (n == "new_engine_late_first_cast") {
        return reinterpret_cast<u64>(&FirstCast);
    }
    if (n == "new_engine_late_second_cast") {
        return reinterpret_cast<u64>(&SecondCast);
    }
    for (u32 which = 0; which < Copies; ++which) {
        if (n == Batches[which]) {
            return Handler(which, std::make_integer_sequence<u32, Copies>{});
        }
    }
    return 0;
}
nlohmann::json Report() {
    nlohmann::json by = nlohmann::json::object();
    for (u32 i = 0; i < Copies; ++i) {
        if (const u64 n = calls_of[i].load(); n != 0) {
            by[fmt::format("{:08x}", CopyAt[i])] = {n, rays_of[i].load()};
        }
    }
    nlohmann::json j{{"on", switches.on.load()}, {"bits", switches.bits.load()}, {"checked", Sum(Checked)}, {"different", Sum(Differences)},
                     {"ray_batches", Sum(Batches)}, {"rays", Sum(Rays)}, {"small_batches", Sum(Small)}, {"cast_pairs", Sum(Pairs)}, {"casts_checked", Sum(PairsChecked)}, {"casts_different", Sum(PairsDifferent)}, {"calls_and_rays_by_function", by}};
    if (const u64 f = first_different[0].load(); f != 0) {
        j["first_different"] = fmt::format("{:08x} at {:#x}: theirs {:08x}, ours {:08x}", f, first_different[1].load(), first_different[2].load() >> 32, static_cast<u32>(first_different[2].load()));
    }
    {
        std::scoped_lock lock{cases_mutex};
        j["cases"] = cases;
    }
    if (const u64 at = first_pair_different[0].load(); at != 0) {
        j["first_cast_different"] = fmt::format("at {:#x}: theirs {:08x}, ours {:08x}", at, first_pair_different[1].load() >> 32, static_cast<u32>(first_pair_different[1].load()));
    }
    return j;
}

} // namespace Core::NewEngine::Late
