// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Anim": the characters' animation (AnimationTick, DelayAnimPostPhysicsTick). Every function here gives the same result as the game's, for less work;
// with the check on, both run on the same input and the results are compared.
//
// Bit 1 (/new_engine?anim_work=bits, live): an empty table of names is not swept again (0x01361120; cheap bit 5 of the branch opus-new-engine).
// Bit 2: the additive blend of two poses (0x01caba40), bit 4: the additive difference of two poses (the loop of 0x0160e7f0): in vector registers, two joints at a time (anim_pose.h).

#include "native/new_engine/anim_work.h"

#include <array>
#include <atomic>
#include <cstring>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include <immintrin.h>

#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/new_engine/anim_pose.h"

namespace Core::NewEngine::AnimWork {
namespace {
using namespace Core::NativeGuest;

enum Bit : u32 { EmptyNameTable = 1, AdditivePose = 2, DifferencePose = 4, AllBits = 7 };
// The switches, on a cache line of their own: nobody writes to it while the game runs
struct alignas(64) Switches {
    std::atomic<bool> on{false}, check{false};
    std::atomic<u32> bits{AllBits};
} switches;

// The counters: each thread its own (one writer, no lock, no line shared), summed up in Report
enum Counter : u32 { Checked, Differences, TablesLeft, TablesSwept, Added, AddedJoints, Subtracted, SubtractedJoints, Counters };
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
std::array<std::atomic<u64>, 4> first_different{}; ///< what, where, two words of it
std::atomic<bool> have_first{false};

bool Has(Bit bit) {
    return switches.on.load(std::memory_order_acquire) && (switches.bits.load(std::memory_order_relaxed) & bit) != 0;
}
void Different(u64 what, u64 where, u64 a, u64 b) {
    Count(Differences);
    if (!have_first.exchange(true)) {
        first_different[0] = what, first_different[1] = where, first_different[2] = a, first_different[3] = b;
    }
}
template <class Fn>
Fn Original(const char* name) {
    return reinterpret_cast<Fn>(GuestHooks::OriginalEntry(name));
}

/// 0x01361120: 512 lists of names (+0, 8 bytes each) freed and their heads set to 0, then the count (+0x1018, raised only by the insert at 0x01ca0d9c) set to 0.
/// With a count of 0 every head is 0 already: the game reads and writes 4 KB and changes nothing
using ClearFn = u64(PS4_SYSV_ABI*)(u64);
u64 PS4_SYSV_ABI NameTableClear(u64 table) {
    static const ClearFn game = Original<ClearFn>("AnimNameTableClear");
    if (!Has(EmptyNameTable) || R<u32>(table + 0x1018) != 0) {
        Count(TablesSwept, Has(EmptyNameTable));
        return game(table);
    }
    Count(TablesLeft);
    if (switches.check.load(std::memory_order_relaxed)) {
        Count(Checked);
        for (u32 i = 0; i < 512; ++i) {
            if (const u64 head = R<u64>(table + 8ull * i); head != 0) { // (the game would free it)
                Different(EmptyNameTable, table, i, head);
                return game(table);
            }
        }
    }
    return 0;
}

constexpr u64 MaxJoints = 4096; ///< (above this the check does not copy)
/// The bytes of a pose's joints, from + 0x10
u64 Bytes(u32 count) {
    return 0x40ull * count;
}

/// 0x01caba40(out, a, b, reference, weight): joint by joint out = a + b * weight
using AdditiveFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, float);
void PS4_SYSV_ABI AdditiveBlend(u64 out, u64 a, u64 b, u64 ref, float weight) {
    static const AdditiveFn game = Original<AdditiveFn>("AnimAdditiveBlend");
    if (!Has(AdditivePose)) {
        return game(out, a, b, ref, weight);
    }
    const u32 count = R<u32>(out);
    if (count == 0) {
        return;
    }
    Count(Added);
    Count(AddedJoints, count);
    if (switches.check.load(std::memory_order_relaxed) && count <= MaxJoints) {
        thread_local std::vector<u8> before, theirs;
        auto* const joints = reinterpret_cast<u8*>(out + 0x10);
        before.assign(joints, joints + Bytes(count));
        game(out, a, b, ref, weight);
        theirs.assign(joints, joints + Bytes(count));
        std::memcpy(joints, before.data(), before.size());
        Pose::AdditiveAll(out, a, b, ref, weight, count);
        Count(Checked, count);
        for (u64 i = 0; i < theirs.size(); i += 4) {
            u32 ours_word, their_word;
            std::memcpy(&ours_word, joints + i, 4), std::memcpy(&their_word, theirs.data() + i, 4);
            if (ours_word != their_word) {
                Different(AdditivePose, i, their_word, ours_word);
                std::memcpy(joints, theirs.data(), theirs.size());
                break;
            }
        }
        return;
    }
    Pose::AdditiveAll(out, a, b, ref, weight, count);
}

/// The difference loop's arguments where 0x0160e7f0 enters it: rsi the pose, r8 the one taken away, rbx out, r13d the joints, the weight at rbp - 0x58, the context (+ 0xf0: the
/// reference pose) at rbp - 0x88
struct Shadow {
    u64 out = 0;
    u32 count = 0;
    std::vector<u8> pose;
};
thread_local Shadow t_shadow;
u64 PS4_SYSV_ABI DifferenceLoop(GuestHooks::MidContext* c) {
    if (!Has(DifferencePose)) {
        return 0;
    }
    const u32 count = static_cast<u32>(c->r13);
    const float weight = R<float>(c->rbp - 0x58);
    const u64 ref = R<u64>(R<u64>(c->rbp - 0x88) + 0xf0);
    Count(Subtracted);
    Count(SubtractedJoints, count);
    if (switches.check.load(std::memory_order_relaxed)) { // (ours into a copy; the game's loop runs; compared behind it)
        if (count <= MaxJoints) {
            t_shadow.pose.resize(0x10 + Bytes(count));
            std::memcpy(t_shadow.pose.data(), reinterpret_cast<const void*>(c->rbx), t_shadow.pose.size());
            Pose::DifferenceAll(reinterpret_cast<u64>(t_shadow.pose.data()), c->rsi, c->r8, ref, weight, count);
            t_shadow.out = c->rbx, t_shadow.count = count;
        }
        return 0;
    }
    Pose::DifferenceAll(c->rbx, c->rsi, c->r8, ref, weight, count);
    return Global(0x0160eb76);
}
u64 PS4_SYSV_ABI DifferenceDone(GuestHooks::MidContext* c) {
    if (t_shadow.out != 0 && t_shadow.out == c->rbx) {
        const auto* const theirs = reinterpret_cast<const u8*>(c->rbx);
        Count(Checked, t_shadow.count);
        for (u64 i = 0x10; i < t_shadow.pose.size(); i += 4) {
            u32 ours_word, their_word;
            std::memcpy(&ours_word, t_shadow.pose.data() + i, 4), std::memcpy(&their_word, theirs + i, 4);
            if (ours_word != their_word) {
                Different(DifferencePose, i - 0x10, their_word, ours_word);
                break;
            }
        }
    }
    t_shadow.out = 0;
    return 0;
}
} // namespace

void Switch(bool wanted) {
    if (switches.on.load(std::memory_order_relaxed) != wanted) { // (no write when nothing changes: every worker reads this line)
        switches.on.store(wanted, std::memory_order_release);
    }
}
void SetCheck(bool wanted) {
    switches.check.store(wanted);
}
void SetBits(u32 wanted) {
    switches.bits.store(wanted & AllBits);
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    return n == "new_engine_anim_name_table_clear" ? reinterpret_cast<u64>(&NameTableClear)
           : n == "new_engine_anim_additive"      ? reinterpret_cast<u64>(&AdditiveBlend)
           : n == "new_engine_anim_difference"    ? reinterpret_cast<u64>(&DifferenceLoop)
           : n == "new_engine_anim_difference_done" ? reinterpret_cast<u64>(&DifferenceDone)
                                                    : 0;
}
nlohmann::json Report() {
    nlohmann::json j{{"on", switches.on.load()}, {"bits", switches.bits.load()}, {"checking", switches.check.load()}, {"checked", Sum(Checked)}, {"different", Sum(Differences)},
                     {"name_tables", {{"left_alone", Sum(TablesLeft)}, {"swept", Sum(TablesSwept)}}},
                     {"additive", {{"calls", Sum(Added)}, {"joints", Sum(AddedJoints)}}}, {"difference", {{"calls", Sum(Subtracted)}, {"joints", Sum(SubtractedJoints)}}}};
    if (have_first.load()) {
        j["first_different"] = {first_different[0].load(), first_different[1].load(), first_different[2].load(), first_different[3].load()};
    }
    return j;
}

} // namespace Core::NewEngine::AnimWork
