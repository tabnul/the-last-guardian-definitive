// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Anim": the characters' animation (AnimationTick, DelayAnimPostPhysicsTick). Every function here gives the same result as the game's, for less work;
// with the check on, both run on the same input and the results are compared.
//
// Bit 1 (/new_engine?anim_work=bits, live): an empty table of names is not swept again (0x01361120).
// Bit 2: the additive blend of two poses (0x01caba40), bit 4: the additive difference of two poses (the loop of 0x0160e7f0): in vector registers, two joints at a time (anim_pose.h).
// Bit 8: the mix of two poses with one weight (0x01cab800), bit 16: with a weight for each joint (the loop of 0x01cc8510): the same way.
// Bit 32: the 21 rays under a character's body (0x0216b120) are cast by several of our workers at once: a ray only reads the physics world, and each has its own entry.
// Bit 64: the rays of the ragdoll's bones (0x01df5a80) likewise, all of one pass.
// Bit 128: the job no longer wakes a helper thread and waits for it when that thread has nothing to do (0x0161e3d0).

#include "arico/systems/new_engine/anim_work.h"

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

#include <immintrin.h>

#include "arico/binding/animation.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/ray_answer.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/system_places.h"
#include "arico/systems/new_engine/anim_pose.h"
#include "arico/systems/new_engine/workers.h"

namespace Core::NewEngine::AnimWork {
namespace {
using namespace Core::NativeGuest;
using namespace Core::Binding;

enum Bit : u32 { EmptyNameTable = 1, AdditivePose = 2, DifferencePose = 4, MixPose = 8, MixJointPose = 16, RayBatch = 32, BoneRays = 64, PinAlone = 128, AllBits = 255 };
// The switches, on a cache line of their own: nobody writes to it while the game runs
struct alignas(64) Switches {
    std::atomic<bool> on{false}, check{false};
    std::atomic<u32> bits{AllBits};
} switches;

// The counters: each thread its own (one writer, no lock, no line shared), summed up in Report
enum Counter : u32 { Checked, Differences, TablesLeft, TablesSwept, Added, AddedJoints, Subtracted, SubtractedJoints, Mixed, MixedJoints, MixedEach, MixedEachJoints, Batches, BatchRays, BonePasses, Bones, PinInline, PinHandedOver, Counters };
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

/// 0x01361120: 512 lists of names (+0, 8 bytes each) freed and their heads set to 0, then the count (AnimationNameTable::count, raised only by the insert) set to 0.
/// With a count of 0 every head is 0 already: the game reads and writes 4 KB and changes nothing
using ClearFn = u64(PS4_SYSV_ABI*)(u64);
u64 PS4_SYSV_ABI NameTableClear(u64 table) {
    static const ClearFn game = Original<ClearFn>("AnimNameTableClear");
    if (!Has(EmptyNameTable) || R<u32>(table + offsetof(AnimationNameTable, count)) != 0) {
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
/// The bytes of a pose's joints, from Pose::bones
u64 Bytes(u32 count) {
    return sizeof(PoseBone) * count;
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
        auto* const joints = reinterpret_cast<u8*>(out + offsetof(Binding::Pose, bones));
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

/// The difference loop's arguments where 0x0160e7f0 enters it: rsi the pose, r8 the one taken away, rbx out, r13d the joints, the weight at PoseDifferenceWeightBelowFrame, the stage's record (PoseStageCall::pose_buffer:
/// the reference pose) at PoseDifferenceCallBelowFrame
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
    const float weight = R<float>(c->rbp - PoseDifferenceWeightBelowFrame);
    const u64 ref = R<u64>(R<u64>(c->rbp - PoseDifferenceCallBelowFrame) + offsetof(PoseStageCall, pose_buffer));
    Count(Subtracted);
    Count(SubtractedJoints, count);
    if (switches.check.load(std::memory_order_relaxed)) { // (ours into a copy; the game's loop runs; compared behind it)
        if (count <= MaxJoints) {
            t_shadow.pose.resize(offsetof(Binding::Pose, bones) + Bytes(count));
            std::memcpy(t_shadow.pose.data(), reinterpret_cast<const void*>(c->rbx), t_shadow.pose.size());
            Pose::DifferenceAll(reinterpret_cast<u64>(t_shadow.pose.data()), c->rsi, c->r8, ref, weight, count);
            t_shadow.out = c->rbx, t_shadow.count = count;
        }
        return 0;
    }
    Pose::DifferenceAll(c->rbx, c->rsi, c->r8, ref, weight, count);
    return Global(At::AfterPoseDifferenceLoop);
}
u64 PS4_SYSV_ABI DifferenceDone(GuestHooks::MidContext* c) {
    if (t_shadow.out != 0 && t_shadow.out == c->rbx) {
        const auto* const theirs = reinterpret_cast<const u8*>(c->rbx);
        Count(Checked, t_shadow.count);
        for (u64 i = offsetof(Binding::Pose, bones); i < t_shadow.pose.size(); i += 4) {
            u32 ours_word, their_word;
            std::memcpy(&ours_word, t_shadow.pose.data() + i, 4), std::memcpy(&their_word, theirs + i, 4);
            if (ours_word != their_word) {
                Different(DifferencePose, i - offsetof(Binding::Pose, bones), their_word, ours_word);
                break;
            }
        }
    }
    t_shadow.out = 0;
    return 0;
}
/// 0x01cab800(out, count, a, b, reference, weight): the joints of a mix of two poses (each argument the first joint, not the pose). Entered at 0x01cab836, behind the check for no
/// joints: rdi, esi, rdx, rcx, r8 and xmm0 are still the arguments. Left through 0x01caba3e (pop rbx, ret). (The function's first bytes hold a branch, so it cannot be replaced whole)
using MixFn = void(PS4_SYSV_ABI*)(u64, u32, u64, u64, u64, float);
thread_local bool t_game_mixes = false; ///< the check calls the game's function: the hook lets it run
u64 PS4_SYSV_ABI MixBlend(GuestHooks::MidContext* c) {
    if (!Has(MixPose) || t_game_mixes) {
        return 0;
    }
    const u64 out = c->rdi, a = c->rdx, b = c->rcx, ref = c->r8;
    const u32 count = static_cast<u32>(c->rsi);
    float weight;
    std::memcpy(&weight, c->ymm[0], 4);
    Count(Mixed);
    Count(MixedJoints, count);
    if (switches.check.load(std::memory_order_relaxed) && count <= MaxJoints) {
        thread_local std::vector<u8> before, theirs;
        auto* const joints = reinterpret_cast<u8*>(out);
        before.assign(joints, joints + Bytes(count));
        t_game_mixes = true;
        reinterpret_cast<MixFn>(Global(At::MixPoses))(out, count, a, b, ref, weight);
        t_game_mixes = false;
        theirs.assign(joints, joints + Bytes(count));
        std::memcpy(joints, before.data(), before.size());
        Pose::MixAll(out - offsetof(Binding::Pose, bones), a - offsetof(Binding::Pose, bones), b - offsetof(Binding::Pose, bones), ref - offsetof(Binding::Pose, bones), weight, count);
        Count(Checked, count);
        for (u64 i = 0; i < theirs.size(); i += 4) {
            u32 ours_word, their_word;
            std::memcpy(&ours_word, joints + i, 4), std::memcpy(&their_word, theirs.data() + i, 4);
            if (ours_word != their_word) {
                Different(MixPose, i, their_word, ours_word);
                std::memcpy(joints, theirs.data(), theirs.size());
                break;
            }
        }
    } else {
        Pose::MixAll(out - offsetof(Binding::Pose, bones), a - offsetof(Binding::Pose, bones), b - offsetof(Binding::Pose, bones), ref - offsetof(Binding::Pose, bones), weight, count);
    }
    return Global(At::MixPosesReturn);
}

/// The loop of 0x01cc8510 with a weight for each joint, entered at 0x01cc85e5: r14 the weights' array (a GameArray), r11d the joints, at JointMixCallBelowFrame the stage's record
/// (PoseStageCall::pose_buffer: the reference pose), then the pose on top, the result and the pose below (JointMix...BelowFrame). Behind the loop (0x01cc8885) every register used is loaded anew
thread_local Shadow t_mixed;
u64 PS4_SYSV_ABI MixLoop(GuestHooks::MidContext* c) {
    if (!Has(MixJointPose)) {
        return 0;
    }
    const u32 count = static_cast<u32>(c->r11);
    const u64 out = R<u64>(c->rbp - JointMixResultBelowFrame), a = R<u64>(c->rbp - JointMixLowerPoseBelowFrame), b = R<u64>(c->rbp - JointMixTopPoseBelowFrame),
              ref = R<u64>(R<u64>(c->rbp - JointMixCallBelowFrame) + offsetof(PoseStageCall, pose_buffer));
    const auto* const weights = reinterpret_cast<const float*>(R<u64>(c->r14));
    Count(MixedEach);
    Count(MixedEachJoints, count);
    if (switches.check.load(std::memory_order_relaxed)) {
        if (count <= MaxJoints) {
            t_mixed.pose.resize(offsetof(Binding::Pose, bones) + Bytes(count));
            std::memcpy(t_mixed.pose.data(), reinterpret_cast<const void*>(out), t_mixed.pose.size());
            Pose::MixEach(reinterpret_cast<u64>(t_mixed.pose.data()), a, b, ref, weights, count);
            t_mixed.out = out, t_mixed.count = count;
        }
        return 0;
    }
    Pose::MixEach(out, a, b, ref, weights, count);
    return Global(At::AfterJointMixLoop);
}
u64 PS4_SYSV_ABI MixDone(GuestHooks::MidContext* c) { // 0x01cc888c, also reached with no joints
    if (t_mixed.out != 0 && t_mixed.out == R<u64>(c->rbp - JointMixResultBelowFrame)) {
        const auto* const theirs = reinterpret_cast<const u8*>(t_mixed.out);
        Count(Checked, t_mixed.count);
        for (u64 i = offsetof(Binding::Pose, bones); i < t_mixed.pose.size(); i += 4) {
            u32 ours_word, their_word;
            std::memcpy(&ours_word, t_mixed.pose.data() + i, 4), std::memcpy(&their_word, theirs + i, 4);
            if (ours_word != their_word) {
                Different(MixJointPose, i - offsetof(Binding::Pose, bones), their_word, ours_word);
                break;
            }
        }
    }
    t_mixed.out = 0;
    return 0;
}
/// 0x0216b120(batch): the batch is RayBatchArgs: RayEntry records, their count and the filter of all of them. Each entry is its own ray and its own
/// answer. The game casts them with one request on its stack, so what a cast does not write (0x01f886c0) stays from the ray before: point, details and late_part
/// for a ray that hits nothing (its fraction is -1), details alone for a hit whose shape is not resolved (shape < 0). The same is done after our workers are through.
/// never_written and never_written_row are written by no cast at all: the game puts whatever lay on its stack there
struct RayBatchArgs {
    u64 entries;
    u32 count, filter, layer, pad;
};
using BatchFn = void(PS4_SYSV_ABI*)(const RayBatchArgs*);
constexpr u32 MissedFraction = 0xbf800000u, RayBytes = u32{sizeof(RayEntry)}, RaysAtOnce = 3, RayHelpers = 2;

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

void PS4_SYSV_ABI CastBatch(const RayBatchArgs* batch) {
    static const BatchFn game = Original<BatchFn>("AnimRayBatch");
    const RayBatchArgs all = *batch;
    if (!Has(RayBatch) || all.count <= RaysAtOnce || all.count > 256) {
        return game(batch);
    }
    Count(Batches);
    Count(BatchRays, all.count);
    CastInPortions(game, all);
    if (switches.check.load(std::memory_order_relaxed)) { // the game casts them again one after the other: the answers must be the same
        thread_local std::vector<u8> ours;
        const auto* const entries = reinterpret_cast<const u8*>(all.entries);
        ours.assign(entries, entries + static_cast<size_t>(all.count) * RayBytes);
        game(batch);
        Count(Checked, all.count);
        bool no_hit_yet = true, no_shape_yet = true; // (then those fields hold the stack's leftovers on both sides)
        for (u32 i = 0; i < all.count; ++i) {
            const u64 entry = all.entries + static_cast<u64>(i) * RayBytes;
            const bool missed = R<u32>(entry + offsetof(RayEntry, answer.fraction)) == MissedFraction;
            no_hit_yet = no_hit_yet && missed;
            no_shape_yet = no_shape_yet && (missed || R<s32>(entry + offsetof(RayEntry, answer.shape)) < 0);
            for (u32 at = u32{offsetof(RayEntry, answer)}; at < u32{offsetof(RayEntry, unused_0a0)}; at += 4) { // (the object hit is compared too)
                if ((at >= u32{offsetof(RayEntry, answer.never_written)} && at < u32{offsetof(RayEntry, answer.details)}) ||
                    (at >= u32{offsetof(RayEntry, answer.never_written_row)} && at < u32{offsetof(RayEntry, answer.unused_060)}) ||
                    (no_hit_yet && (at < u32{offsetof(RayEntry, answer.fraction)} || (at >= u32{offsetof(RayEntry, answer.late_part)} && at < u32{offsetof(RayEntry, answer.object)}))) ||
                    (no_shape_yet && at >= u32{offsetof(RayEntry, answer.details)} && at < u32{offsetof(RayEntry, answer.never_written_row)})) {
                    continue;
                }
                u32 ours_word, their_word;
                std::memcpy(&ours_word, ours.data() + i * RayBytes + at, 4), std::memcpy(&their_word, entries + i * RayBytes + at, 4);
                if (ours_word != their_word) {
                    Different(RayBatch, i * RayBytes + at, their_word, ours_word);
                    return;
                }
            }
        }
    }
}
/// The rays of the ragdoll's bones (0x01df5a80): per bone the loop builds a request on its stack, takes the world's read lock, casts, and copies the answer into the bone's own
/// entry; nothing later in the loop reads it. Entered at 0x01df606b, where the request (a RayCastRequest at BoneRayRequestBelowFrame) is complete but for its last word: it is put aside and the loop goes on
/// with the next bone (At::NextBoneRay). Behind the loop (0x01df6268) all rays are cast at once, on this thread and two helpers
constexpr u32 RequestBytes = u32{sizeof(RayCastRequest)}, MaxBones = 256;
struct BoneRay {
    alignas(32) u8 request[0xc0];
    u64 entry, world; ///< the answer (RayEntry::answer of the bone's entry), the physics manager
};
struct BoneList {
    std::array<BoneRay, MaxBones> ray;
    u32 count = 0;
    u64 solver = 0;
};
thread_local std::unique_ptr<BoneList> t_bones;

void CastBone(const BoneRay& r) {
    alignas(32) u8 request[0xc0];
    std::memcpy(request, r.request, RequestBytes);
    const u64 at = reinterpret_cast<u64>(request);
    W<u64>(at + offsetof(RayCastRequest, answer.object), 0); // (the answer's counted object: the copy below takes it from the entry, with a count of its own)
    CallA(At::CopyRayAnswer, at + offsetof(RayCastRequest, answer), r.entry); // the answer so far: what a ray that hits nothing leaves alone stays
    CallA(At::ReaderLock, r.world + offsetof(PhysicsManager, read_lock));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(r.world, offsetof(PhysicsManagerFunctions, cast)))(r.world, at);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(r.world + offsetof(PhysicsManager, read_lock))).fetch_sub(1);
    CallA(At::CopyRayAnswer, r.entry, at + offsetof(RayCastRequest, answer));
    Release(R<u64>(at + offsetof(RayCastRequest, answer.object)));
}
u64 PS4_SYSV_ABI BoneRayAside(GuestHooks::MidContext* c) {
    if (!Has(BoneRays)) {
        return 0;
    }
    if (t_bones == nullptr) {
        t_bones = std::make_unique<BoneList>();
    }
    BoneList& list = *t_bones;
    if (list.count != 0 && list.solver != R<u64>(c->rbp - BoneRaySolverBelowFrame)) {
        list.count = 0; // (left over by a loop that was switched off under way)
    }
    if (list.count == MaxBones) {
        return 0; // (the rest one by one)
    }
    list.solver = R<u64>(c->rbp - BoneRaySolverBelowFrame);
    BoneRay& r = list.ray[list.count++];
    std::memcpy(r.request, reinterpret_cast<const void*>(c->rbp - BoneRayRequestBelowFrame), RequestBytes);
    const u64 kept = reinterpret_cast<u64>(r.request);
    W<u64>(kept + offsetof(RayCastRequest, last_word), R<u64>(R<u64>(c->rbp - BoneRayLastWordBelowFrame))); // (the instruction not run: the request's last word)
    W<u64>(kept + offsetof(RayCastRequest, answer.object), 0);
    r.entry = c->r12, r.world = R<u64>(c->rbp - BoneRayManagerBelowFrame);
    Release(R<u64>(c->rbp - BoneRayHitObjectBelowFrame)); // what the loop does after the cast
    W<u64>(c->rbp - BoneRayHitObjectBelowFrame, 0);
    return Global(At::NextBoneRay);
}
u64 PS4_SYSV_ABI BoneRaysCast(GuestHooks::MidContext* c) {
    BoneList* const list = t_bones.get();
    if (list == nullptr || list->count == 0) {
        return 0;
    }
    const u32 n = list->count;
    list->count = 0;
    if (list->solver != R<u64>(c->rbp - BoneRaySolverBelowFrame)) {
        return 0;
    }
    Count(BonePasses);
    Count(Bones, n);
    Workers::Each((n + RaysAtOnce - 1) / RaysAtOnce,
                  [&](u32 k) {
                      for (u32 i = k * RaysAtOnce; i < std::min(n, (k + 1) * RaysAtOnce); ++i) {
                          CastBone(list->ray[i]);
                      }
                  },
                  RayHelpers);
    if (switches.check.load(std::memory_order_relaxed)) { // cast again one after the other: the answers must be the same
        for (u32 i = 0; i < n; ++i) {
            u8 ours[offsetof(RayAnswer, object)];
            const auto* const answer = reinterpret_cast<const u8*>(list->ray[i].entry);
            std::memcpy(ours, answer, sizeof(ours));
            CastBone(list->ray[i]);
            Count(Checked);
            for (u32 at = 0; at < sizeof(ours); at += 4) {
                if (at >= u32{offsetof(RayAnswer, never_written)} && at < u32{offsetof(RayAnswer, details)}) {
                    continue; // (never written)
                }
                u32 ours_word, their_word;
                std::memcpy(&ours_word, ours + at, 4), std::memcpy(&their_word, answer + at, 4);
                if (ours_word != their_word) {
                    Different(BoneRays, i * 0x100 + at, their_word, ours_word);
                    break;
                }
            }
        }
    }
    return 0;
}
/// 0x0161e3d0 (an animation layer node) hands the prediction of the pin channels to a sleeping helper thread, runs its layers, and then waits for the helper, mostly
/// for it to wake up. The helper's function (0x0161f310) returns at once when the channel_count of the AnimationRig of the record
/// is 0 (0x01b8fbf0), so then there is nothing to hand over. The game has this path itself (At::PinPredictionOnJob, taken when the helper is busy): it calls the function here. Entered at
/// 0x0161f116, where the helper's use count (At::PinHelperUsers) has just been raised: it is taken back under the engine's lock (At::PinHelperMutex...)
u64 PS4_SYSV_ABI PinHandOver(GuestHooks::MidContext* c) {
    const u64 context = R<u64>(c->rbp - PinCallBelowFrame);
    const u64 pins = R<u64>(R<u64>(context + offsetof(GraphTickCall, area_d)) + (offsetof(CharacterAnimation, rig) - offsetof(CharacterAnimation, area_d)));
    if (!Has(PinAlone) || R<u32>(pins + offsetof(AnimationRig, channel_count)) != 0) {
        Count(PinHandedOver);
        return 0;
    }
    Count(PinInline);
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(Global(At::PinHelperMutexHolder)) != self) {
        CallA(At::MutexLock, Global(At::PinHelperMutex));
        W<u64>(Global(At::PinHelperMutexHolder), self);
    }
    W<u32>(Global(At::PinHelperMutexDepth), R<u32>(Global(At::PinHelperMutexDepth)) + 1);
    W<u32>(Global(At::PinHelperUsers), R<u32>(Global(At::PinHelperUsers)) - 1);
    W<u32>(Global(At::PinHelperMutexDepth), R<u32>(Global(At::PinHelperMutexDepth)) - 1);
    if (R<u32>(Global(At::PinHelperMutexDepth)) == 0) {
        W<u64>(Global(At::PinHelperMutexHolder), 0);
        CallA(At::MutexUnlock, Global(At::PinHelperMutex));
    }
    return Global(At::PinPredictionOnJob);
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
           : n == "new_engine_anim_ray_batch"     ? reinterpret_cast<u64>(&CastBatch)
           : n == "new_engine_anim_bone_ray"      ? reinterpret_cast<u64>(&BoneRayAside)
           : n == "new_engine_anim_bone_rays_cast" ? reinterpret_cast<u64>(&BoneRaysCast)
           : n == "new_engine_anim_pin_hand_over" ? reinterpret_cast<u64>(&PinHandOver)
           : n == "new_engine_anim_mix"           ? reinterpret_cast<u64>(&MixBlend)
           : n == "new_engine_anim_mix_joints"    ? reinterpret_cast<u64>(&MixLoop)
           : n == "new_engine_anim_mix_joints_done" ? reinterpret_cast<u64>(&MixDone)
                                                    : 0;
}
nlohmann::json Report() {
    nlohmann::json j{{"on", switches.on.load()}, {"bits", switches.bits.load()}, {"checking", switches.check.load()}, {"checked", Sum(Checked)}, {"different", Sum(Differences)},
                     {"name_tables", {{"left_alone", Sum(TablesLeft)}, {"swept", Sum(TablesSwept)}}},
                     {"additive", {{"calls", Sum(Added)}, {"joints", Sum(AddedJoints)}}}, {"difference", {{"calls", Sum(Subtracted)}, {"joints", Sum(SubtractedJoints)}}},
                     {"mix", {{"calls", Sum(Mixed)}, {"joints", Sum(MixedJoints)}}}, {"mix_joints", {{"calls", Sum(MixedEach)}, {"joints", Sum(MixedEachJoints)}}},
                     {"ray_batches", {{"calls", Sum(Batches)}, {"rays", Sum(BatchRays)}}},
                     {"bone_rays", {{"passes", Sum(BonePasses)}, {"rays", Sum(Bones)}}},
                     {"pin_prediction", {{"on_the_job", Sum(PinInline)}, {"handed_over", Sum(PinHandedOver)}}}};
    if (have_first.load()) {
        j["first_different"] = {first_different[0].load(), first_different[1].load(), first_different[2].load(), first_different[3].load()};
    }
    return j;
}

} // namespace Core::NewEngine::AnimWork
