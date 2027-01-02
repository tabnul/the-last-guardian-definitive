// SPDX-License-Identifier: GPL-2.0-or-later
// Corrections for frame rates above 30. The game moves many of its simulations by a fixed amount per frame, made for its own 30 FPS: at 120 FPS they run four times
// as fast or lose their speed four times as quickly. Here such a value is changed on its way from the game's settings into the simulation, by the part of a
// 30 FPS frame the running frame lasts (NativeGameTime::RateFactor; the sums are in frame_rate_math.h). This works around the game's per-frame steps, the steps
// themselves stay.
//
// Each group has its own switch and prints one line the first time it changes a value. At 30 FPS and below, and at a fixed 30 FPS target, nothing is changed
// and no line is printed. Where our own code does the game's work, it calls the functions of the header; the other places are hooks in the game's code.

#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <iterator>
#include <string_view>

#include <nlohmann/json.hpp>

#include "arico/binding/frame_counts.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/vertex_clusters.h"
#include "arico/binding/wind.h"
#include "arico/diag/native_debug_server.h"
#include "arico/diag/switch_reader.h"
#include "arico/systems/frame_rate_math.h"
#include "arico/systems/native_frame_rates.h"
#include "arico/systems/native_game_time.h"

namespace Core::NativeFrameRates {
using namespace Core::Binding;
using namespace Core::NativeGuest;

namespace {
/// All the wind groups at once (TLG_WIND_STEP, default on). Live: /test_delay?wind_step=.
std::atomic<bool> wind_on{Diag::On("TLG_WIND_STEP", true)};
struct Group {
    const char* name;
    const char* key; ///< in the report
    bool enabled;
    std::atomic<u64> values{0}; ///< changed
    std::atomic<u64> kept{0};   ///< the game's own value left as it was, because it is outside what the sum is for
    std::atomic<u32> factor_bits{0x3f800000};
    std::atomic_flag logged = ATOMIC_FLAG_INIT;

    Group(const char* shown, const char* report_key, bool on) : name{shown}, key{report_key}, enabled{on} {}
    bool wind = false; ///< wind on plants and grass: also off with TLG_WIND_STEP=0 (SetWindStep)

    /// This frame's factor; 1 = change nothing
    float Factor() const {
        return enabled && (!wind || wind_on.load(std::memory_order_relaxed)) ? NativeGameTime::RateFactor() : 1.0f;
    }
    void NoteChange(float f) {
        values.fetch_add(1, std::memory_order_relaxed);
        factor_bits.store(std::bit_cast<u32>(f), std::memory_order_relaxed);
        if (!logged.test(std::memory_order_relaxed) && !logged.test_and_set(std::memory_order_relaxed)) {
            std::printf("Frame counts: %s corrected, factor %.3f\n", name, f);
        }
    }
};

Group& Plants() {
    static Group g{"plant wind", "plant_wind", Diag::On("TLG_PLANT_WIND_STEP", true)};
    g.wind = true;
    return g;
}
Group& WindSmoothing() {
    static Group g{"wind smoothing", "wind_smoothing", Diag::On("TLG_WIND_SMOOTH_STEP", true)};
    g.wind = true;
    return g;
}
Group& Particles() {
    static Group g{"particles", "particles", Diag::On("TLG_PARTICLE_RATE_STEP", true)};
    g.wind = true;
    return g;
}
Group& Fur() {
    static Group g{"fur", "fur", Diag::On("TLG_FUR_RATE_STEP", true)};
    return g;
}
/// Off unless asked for: whether the game's levels have senders that must reach one frame at full strength is not known yet (see ForceSend)
Group& ForceSenders() {
    static Group g{"force senders", "force_senders", Diag::On("TLG_FORCE_SEND_STEP", false)};
    return g;
}
Group& LightVolume() {
    static Group g{"light volume", "light_volume", Diag::On("TLG_LIGHT_VOLUME_STEP", true)};
    return g;
}
Group& Wetness() {
    static Group g{"wetness", "wetness", Diag::On("TLG_WET_FADE_STEP", true)};
    return g;
}
Group& Grass() {
    static Group g{"grass", "grass", Diag::On("TLG_GRASS_RATE_STEP", true)};
    g.wind = true;
    return g;
}
Group& EdgeFollow() {
    static Group g{"edge following", "edge_follow", Diag::On("TLG_EDGE_FOLLOW_STEP", true)};
    return g;
}
Group& BatFlying() {
    static Group g{"bat flight", "bat_flight", Diag::On("TLG_BAT_FLIGHT_STEP", true)};
    return g;
}
Group& WarpWait() {
    static Group g{"wait after a warp", "warp_wait", Diag::On("TLG_WARP_WAIT_STEP", true)};
    return g;
}
/// (no switch of its own)
Group& StillGround() {
    static Group g{"still ground under a character", "still_ground", true};
    return g;
}
Group* AllGroups(u32 i) {
    constexpr Group& (*Groups[])() = {&Plants, &WindSmoothing, &Particles, &Fur, &ForceSenders, &LightVolume, &Wetness, &Grass, &EdgeFollow, &BatFlying, &WarpWait,
                                      &StillGround};
    return i < std::size(Groups) ? &Groups[i]() : nullptr;
}

enum class Rate { Step, Share, Decay };

/// A share or decay for this frame. A frame uses few different ones: each costs one power.
float PowerForFrame(Rate rate, float k, float f) {
    struct Known {
        float k, f, result;
        Rate rate;
    };
    thread_local Known known[8]{};
    thread_local u32 next = 0;
    for (const Known& entry : known) {
        if (entry.k == k && entry.f == f && entry.rate == rate) {
            return entry.result;
        }
    }
    const float result = rate == Rate::Share ? FrameRate::Share(k, f) : FrameRate::Decay(k, f);
    known[next++ % std::size(known)] = {k, f, result, rate};
    return result;
}

/// The game's value `v` for a frame of factor `f`
float ForFactor(Group& group, Rate rate, float v, float f) {
    if (f >= 1.0f || v == 0.0f) {
        return v;
    }
    if (rate == Rate::Step ? !std::isfinite(v) : !(v > 0.0f && v < 1.0f)) {
        group.kept.fetch_add(1, std::memory_order_relaxed);
        return v;
    }
    group.NoteChange(f);
    return rate == Rate::Step ? FrameRate::Step(v, f) : PowerForFrame(rate, v, f);
}

float ForFrame(Group& group, Rate rate, float v) {
    return ForFactor(group, rate, v, group.Factor());
}
/// The same for a float in the low or high half of a register; the other half stays
void LowForFrame(Group& group, Rate rate, u64& reg) {
    const u32 changed = std::bit_cast<u32>(ForFrame(group, rate, std::bit_cast<float>(static_cast<u32>(reg))));
    reg = (reg >> 32 << 32) | changed;
}
void HighForFrame(Group& group, Rate rate, u64& reg) {
    reg = std::rotl(reg, 32);
    LowForFrame(group, rate, reg);
    reg = std::rotl(reg, 32);
}

/// Per-frame values that do no harm as long as the game's data leaves them at a value without effect. Nothing is corrected: one line tells the first other
/// value, or that none came in the first `Enough` looks. (Not whether one comes later in the game.)
struct DataCheck {
    static constexpr u32 Enough = 2000;
    const char* what;
    std::atomic<u32> looks{0};
    std::atomic<bool> done{false};

    void Look(bool usual, float value) {
        if (done.load(std::memory_order_relaxed)) {
            return;
        }
        if (!usual) {
            if (!done.exchange(true)) {
                std::printf("Frame counts: check, %s: in use, value %g (not corrected)\n", what, value);
            }
        } else if (looks.fetch_add(1, std::memory_order_relaxed) + 1 == Enough) {
            std::printf("Frame counts: check, %s: not in use in the first %u looks\n", what, Enough);
        }
    }
};
DataCheck ground_direction{"direction kept by a character that follows the ground"};
DataCheck property_weight{"weight of a property animation"};
DataCheck turn_speed_kept{"turning speed the boy keeps"};
DataCheck turn_speed_gain{"turning speed the boy gains"};
DataCheck turn_first_speed{"turning speed the boy starts with"};
DataCheck sender_motion{"force sender that pushes along its motion"};
DataCheck sender_once{"force sender for one frame only"};

float VectorLow(const GuestHooks::MidContext* context, u32 index) {
    float v;
    std::memcpy(&v, context->ymm[index], sizeof(v));
    return v;
}
void SetVectorLow(GuestHooks::MidContext* context, u32 index, float v) {
    std::memcpy(context->ymm[index], &v, sizeof(v));
}

// Plants: ivy, leaves and other plants that move in the wind. One update a frame runs over their clusters and gives two compute shaders their values:
//   - the leaf animation: offset = fract(offset + step), step = min(gated wind * strength, longest step). The three values are written new every frame just
//     before they are copied for the graphics card; all three by f gives f times the step, and the gate keeps its answer.
//   - wind and push smoothing: wind += (target - wind) * share, one share while it grows and one while it drops, the same for the push. The game copies the four
//     shares from the cluster's settings once per entry (about 17,000 a frame in the garden). So the settings hold the changed shares while the loop over a
//     cluster's entries runs, and get their own back when it is done: at the next cluster's loop, and where the entries go to the graphics card.
//   - the cluster's fade in and out: fade += (target - fade) * share.
u64 PS4_SYSV_ABI PlantAnimStep(GuestHooks::MidContext* context) {
    const u64 cluster = context->r14;
    const float f = Plants().Factor();
    if (f >= 1.0f || cluster == 0) {
        return 0;
    }
    for (const u64 field : {offsetof(ClusterObject, leaf_gate), offsetof(ClusterObject, leaf_longest_step), offsetof(ClusterObject, leaf_strength)}) {
        W<float>(cluster + field, ForFactor(Plants(), Rate::Step, R<float>(cluster + field), f));
    }
    return 0;
}

constexpr u64 SmoothingShares[] = {offsetof(ClusterTextureOwner, wind_rise_share), offsetof(ClusterTextureOwner, wind_fall_share),
                                   offsetof(ClusterTextureOwner, force_rise_share), offsetof(ClusterTextureOwner, force_fall_share)};
/// Settings that hold changed shares right now. Clusters can share them, also between two threads: the last user puts them back.
struct Borrowed {
    u64 settings;
    u32 users;
    float own[std::size(SmoothingShares)];
};
Borrowed borrowed[64]{};
std::atomic_flag borrowed_lock = ATOMIC_FLAG_INIT;
thread_local u64 borrowed_here = 0; ///< the settings this thread has to give back

struct BorrowedLock {
    BorrowedLock() {
        for (u32 tries = 0; borrowed_lock.test_and_set(std::memory_order_acquire);) {
            Backoff(tries);
        }
    }
    ~BorrowedLock() {
        borrowed_lock.clear(std::memory_order_release);
    }
};
void GiveBack() {
    if (borrowed_here == 0) {
        return;
    }
    const BorrowedLock lock;
    for (Borrowed& entry : borrowed) {
        if (entry.settings != borrowed_here) {
            continue;
        }
        if (--entry.users == 0) {
            for (u32 i = 0; i < std::size(SmoothingShares); ++i) {
                W<float>(entry.settings + SmoothingShares[i], entry.own[i]);
            }
            entry.settings = 0;
        }
        break;
    }
    borrowed_here = 0;
}
u64 PS4_SYSV_ABI PlantBlendRange(GuestHooks::MidContext* context) {
    GiveBack();
    const u64 cluster = context->r14;
    const float f = Plants().Factor();
    const u64 settings = f < 1.0f && cluster != 0 ? R<u64>(cluster + offsetof(ClusterObject, texture_owner)) : 0;
    if (settings == 0) {
        return 0;
    }
    const BorrowedLock lock;
    Borrowed* unused = nullptr;
    for (Borrowed& entry : borrowed) {
        if (entry.settings == settings) { // changed already, by another thread's update
            ++entry.users;
            borrowed_here = settings;
            return 0;
        }
        if (entry.settings == 0 && unused == nullptr) {
            unused = &entry;
        }
    }
    if (unused == nullptr) {
        Plants().kept.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    unused->settings = settings;
    unused->users = 1;
    for (u32 i = 0; i < std::size(SmoothingShares); ++i) {
        unused->own[i] = R<float>(settings + SmoothingShares[i]);
        W<float>(settings + SmoothingShares[i], ForFactor(Plants(), Rate::Share, unused->own[i], f));
    }
    borrowed_here = settings;
    return 0;
}
u64 PS4_SYSV_ABI PlantBlendApply(GuestHooks::MidContext*) {
    GiveBack();
    if (static std::atomic<u64> updates{0}; updates.fetch_add(1, std::memory_order_relaxed) % 600 == 599) {
        Report();
    }
    return 0;
}
/// The target is moved so that the game's own line, fade + (target - fade) * share, goes the way of the changed share
u64 PS4_SYSV_ABI PlantFadeStep(GuestHooks::MidContext* context) {
    const u64 cluster = context->r14;
    const float f = Plants().Factor();
    if (f >= 1.0f || cluster == 0) {
        return 0;
    }
    const float share = R<float>(cluster + offsetof(ClusterObject, fade_share));
    const float fade = R<float>(cluster + offsetof(ClusterObject, fade));
    const float target = VectorLow(context, 1);
    if (const float changed = target != fade ? ForFactor(Plants(), Rate::Share, share, f) : share; changed != share) {
        SetVectorLow(context, 1, fade + (target - fade) * (changed / share));
    }
    return 0;
}

// Wind smoothing: the wind a mesh with bones feels follows the real one by a share per frame, one while it grows and one while it drops. The handlers do the load
// of the share. (The gusts of a wind source go the same way in our own code: GustShare.)
u64 MeshWindShare(GuestHooks::MidContext* context, u64 field, u64 next) {
    const float share = R<float>(context->rax + field);
    const float changed = ForFrame(WindSmoothing(), Rate::Share, share);
    if (changed == share) {
        return 0;
    }
    std::memset(context->ymm[5], 0, sizeof(context->ymm[5])); // as the load clears the rest of the register
    SetVectorLow(context, 5, changed);
    return Binding::InGame(next);
}
u64 PS4_SYSV_ABI WindMeshRise(GuestHooks::MidContext* context) {
    return MeshWindShare(context, offsetof(ClusterTextureOwner, wind_rise_share), At::AfterWindRiseShare);
}
u64 PS4_SYSV_ABI WindMeshFall(GuestHooks::MidContext* context) {
    return MeshWindShare(context, offsetof(ClusterTextureOwner, wind_fall_share), At::AfterWindFallShare);
}

// The groups below: settings the game hands to a simulation on the graphics card once per frame. Only the value on its way there is changed, never the setting.

// Particles: the most speed they gain per frame near Trico, and the part of the swing that is left after a frame
u64 PS4_SYSV_ABI ParticleWindCap(GuestHooks::MidContext* context) {
    LowForFrame(Particles(), Rate::Step, context->rsi);
    return 0;
}
/// The particles the processor moves: the game's own min(gain, largest) comes right behind and then changes nothing any more
u64 PS4_SYSV_ABI ParticleWindCapCpu(GuestHooks::MidContext* context) {
    const float largest = R<float>(context->rdi + offsetof(ParticleWindLimits, largest_growth));
    const float changed = ForFrame(Particles(), Rate::Step, largest);
    if (changed < largest && VectorLow(context, 0) > changed) {
        SetVectorLow(context, 0, changed);
    }
    return 0;
}
u64 PS4_SYSV_ABI ParticleSwingKept(GuestHooks::MidContext* context) {
    LowForFrame(Particles(), Rate::Decay, context->rdi);
    return 0;
}

/// Blood, dirt and water a sender adds to fur and grass per frame. A sender that clears itself after one frame gives its amount once at any frame rate: it keeps it.
u64 PS4_SYSV_ABI ForceSend(GuestHooks::MidContext* context) {
    const u32 flags = static_cast<u32>(context->rdx);
    sender_motion.Look((flags & PushesAlongMotion) == 0, static_cast<float>(flags));
    sender_once.Look((flags & ClearsAfterOneFrame) == 0, static_cast<float>(flags));
    if ((flags & ClearsAfterOneFrame) == 0) {
        LowForFrame(ForceSenders(), Rate::Step, context->rax);
        HighForFrame(ForceSenders(), Rate::Step, context->rax);
        LowForFrame(ForceSenders(), Rate::Step, context->rcx);
    }
    return 0;
}

/// The part of the last frame's light volume in the new one
u64 PS4_SYSV_ABI LightVolumeKept(GuestHooks::MidContext* context) {
    LowForFrame(LightVolume(), Rate::Decay, context->rdx);
    return 0;
}

// Grass: the part of the sway left after a frame, what the wind adds to it, and the fade with the distance
u64 PS4_SYSV_ABI GrassSway(GuestHooks::MidContext* context) {
    LowForFrame(Grass(), Rate::Decay, context->rcx);
    LowForFrame(Grass(), Rate::Step, context->rdx);
    return 0;
}
/// Before the game's line fade += way, where way = (target - fade) * 0.2
u64 PS4_SYSV_ABI GrassFade(GuestHooks::MidContext* context) {
    constexpr float Share = 0.2f;
    if (const float way = VectorLow(context, 0); way != 0.0f) {
        if (const float changed = ForFrame(Grass(), Rate::Share, Share); changed != Share) {
            SetVectorLow(context, 0, way * (changed / Share));
        }
    }
    return 0;
}

/// The point Trico follows along an edge moves at most this far (xmm0) per update; both callers of the function come past here
u64 PS4_SYSV_ABI EdgeFollowStep(GuestHooks::MidContext* context) {
    SetVectorLow(context, 0, ForFrame(EdgeFollow(), Rate::Step, VectorLow(context, 0)));
    return 0;
}

// Bats: a bat takes a random direction and a random number of updates to turn to it, and its velocity gains one part of the way per update. Near a floor or a
// ceiling the velocity also gains a fixed push per update until the turn is done. So a turn takes more updates at higher frame rates, and each has a smaller push.
/// Where the way is divided by the number of updates (eax)
u64 PS4_SYSV_ABI BatDirectionFrames(GuestHooks::MidContext* context) {
    const s32 updates = static_cast<s32>(context->rax);
    const float f = BatFlying().Factor();
    if (const s32 changed = FrameRate::Frames(updates, f); changed != updates) {
        context->rax = static_cast<u32>(changed);
        W<s32>(context->rdi + offsetof(BatFlight, updates_left), changed);
        BatFlying().NoteChange(f);
    }
    return 0;
}
/// Before velocity += push (xmm0: x and y, xmm1: z). The push is set once: by a floor or a ceiling, or at random for a random time; without one it is 0.
u64 PS4_SYSV_ABI BatPushStep(GuestHooks::MidContext* context) {
    const float f = BatFlying().Factor();
    if (f >= 1.0f) {
        return 0;
    }
    float push[2];
    std::memcpy(push, context->ymm[0], sizeof(push));
    for (float& part : push) {
        part = ForFactor(BatFlying(), Rate::Step, part, f);
    }
    std::memcpy(context->ymm[0], push, sizeof(push));
    SetVectorLow(context, 1, ForFactor(BatFlying(), Rate::Step, VectorLow(context, 1), f));
    return 0;
}
/// A bat that slows down for a while keeps 98% of its speed per update (xmm4: the speed, xmm5: what is kept of it)
u64 PS4_SYSV_ABI BatSlowing(GuestHooks::MidContext* context) {
    if (const float f = BatFlying().Factor(); f < 1.0f) {
        SetVectorLow(context, 5, VectorLow(context, 4) * ForFactor(BatFlying(), Rate::Decay, 0.98f, f));
    }
    return 0;
}
/// A bat on its way to a chosen point turns to it by at most a random angle (xmm0) per update
u64 PS4_SYSV_ABI BatTurnLimit(GuestHooks::MidContext* context) {
    SetVectorLow(context, 0, ForFrame(BatFlying(), Rate::Step, VectorLow(context, 0)));
    return 0;
}
/// Past that point it swoops: half its falling speed is added to its forward speed per update (xmm3, xmm4: what x and y gain, xmm6: z before the falling speed)
u64 PS4_SYSV_ABI BatSwoopGain(GuestHooks::MidContext* context) {
    const float f = BatFlying().Factor();
    if (f >= 1.0f) {
        return 0;
    }
    for (const u32 part : {3u, 4u, 6u}) {
        SetVectorLow(context, part, ForFactor(BatFlying(), Rate::Step, VectorLow(context, part), f));
    }
    return 0;
}
/// A bat leans into its turns: its up side points along the change of its velocity in this update plus 0.05 up, the part of gravity. The change is smaller in a
/// shorter frame, so that part has to be too. The game takes the 0.05 from the old upward speed (xmm3) right after this.
u64 PS4_SYSV_ABI BatLean(GuestHooks::MidContext* context) {
    if (const float f = BatFlying().Factor(); f < 1.0f) {
        constexpr float Gravity = 0.05f;
        SetVectorLow(context, 3, VectorLow(context, 3) + (Gravity - ForFactor(BatFlying(), Rate::Step, Gravity, f)));
    }
    return 0;
}

// The wait after a warp: Trico's area sensors stay off for 10 updates. The first one also marks what is in the areas, and knows itself by the full count: so the
// count is not made larger but goes down once per 30 FPS frame. Only counts the game has itself are written.
FrameRate::CountWait warp_counts[16]{};
std::atomic_flag warp_counts_lock = ATOMIC_FLAG_INIT;
/// Before the game's count - 1 (eax = the count, rdx = the sensors)
u64 PS4_SYSV_ABI WarpWaitCount(GuestHooks::MidContext* context) {
    constexpr s32 FullCount = 10;
    const s32 count = static_cast<s32>(context->rax);
    const float f = WarpWait().Factor();
    for (u32 tries = 0; warp_counts_lock.test_and_set(std::memory_order_acquire);) {
        Backoff(tries);
    }
    const bool due = FrameRate::WaitIsDue(warp_counts, context->rdx, count, FullCount, f);
    warp_counts_lock.clear(std::memory_order_release);
    if (!due) {
        context->rax = static_cast<u32>(count + 1); // the game's own - 1 leaves the count as it was
        WarpWait().NoteChange(f);
    }
    return 0;
}

// The ground under a character: the correction of the body's place works in one way on still ground and in another on ground that moves, and the game tells them
// apart by the ground's speed. On still ground that speed is only rounding, and above 30 FPS it came over the limit in some frames and not in others: the
// correction changed back and forth and the boy's body jerked while he walked slowly.
/// Where the limit (xmm0) is compared with the ground's speed; r13 = the correction
u64 PS4_SYSV_ABI StillGroundLimit(GuestHooks::MidContext* context) {
    const float f = StillGround().Factor();
    if (f >= 1.0f) {
        return 0;
    }
    float farthest = 0.0f;
    for (u32 axis = 0; axis < 3; ++axis) {
        farthest = std::fmax(farthest, std::fabs(R<float>(context->r13 + offsetof(BodyCorrection, body_position) + axis * sizeof(float))));
    }
    const float limit = VectorLow(context, 0);
    if (const float changed = FrameRate::StillLimit(limit, farthest, f); changed != limit) {
        SetVectorLow(context, 0, changed);
        StillGround().NoteChange(f);
    }
    return 0;
}

// Values that may never differ from the usual one (DataCheck)
u64 PS4_SYSV_ABI GroundDirection(GuestHooks::MidContext* context) {
    // (this code runs only for a character whose data asks for it)
    ground_direction.Look(false, R<float>(context->rbx + offsetof(GroundFollower, direction_kept)));
    return 0;
}
u64 PS4_SYSV_ABI BoyTurn(GuestHooks::MidContext* context) {
    const float kept = R<float>(context->rbx + offsetof(TurnSettings, speed_kept)), gain = R<float>(context->rbx + offsetof(TurnSettings, speed_gain)),
                first = R<float>(context->rbx + offsetof(TurnSettings, first_speed));
    turn_speed_kept.Look(kept == 1.0f, kept);
    turn_speed_gain.Look(gain == 0.0f, gain);
    turn_first_speed.Look(first == std::numeric_limits<float>::max(), first);
    return 0;
}
} // namespace

void SetWindStep(bool on) {
    wind_on.store(on, std::memory_order_relaxed);
    std::printf("Frame counts: wind on plants and grass %s\n", on ? "corrected" : "as the game's");
    Report();
}
float GustShare(float share) {
    return ForFrame(WindSmoothing(), Rate::Share, share);
}
float FurBristleShare(float share) {
    return ForFrame(Fur(), Rate::Share, share);
}
float WetFadeShare(float share) {
    return ForFrame(Wetness(), Rate::Share, share);
}
void LookAtPropertyWeight(float weight) {
    property_weight.Look(weight == 1.0f || weight == 0.0f, weight);
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "plant_anim_step") {
        return reinterpret_cast<u64>(&PlantAnimStep);
    }
    if (n == "plant_blend_range") {
        return reinterpret_cast<u64>(&PlantBlendRange);
    }
    if (n == "plant_blend_apply") {
        return reinterpret_cast<u64>(&PlantBlendApply);
    }
    if (n == "plant_fade_step") {
        return reinterpret_cast<u64>(&PlantFadeStep);
    }
    if (n == "wind_mesh_rise") {
        return reinterpret_cast<u64>(&WindMeshRise);
    }
    if (n == "wind_mesh_fall") {
        return reinterpret_cast<u64>(&WindMeshFall);
    }
    if (n == "particle_wind_cap") {
        return reinterpret_cast<u64>(&ParticleWindCap);
    }
    if (n == "particle_wind_cap_cpu") {
        return reinterpret_cast<u64>(&ParticleWindCapCpu);
    }
    if (n == "particle_swing_kept") {
        return reinterpret_cast<u64>(&ParticleSwingKept);
    }
    if (n == "force_send") {
        return reinterpret_cast<u64>(&ForceSend);
    }
    if (n == "light_volume_kept") {
        return reinterpret_cast<u64>(&LightVolumeKept);
    }
    if (n == "grass_sway") {
        return reinterpret_cast<u64>(&GrassSway);
    }
    if (n == "grass_fade") {
        return reinterpret_cast<u64>(&GrassFade);
    }
    if (n == "edge_follow_step") {
        return reinterpret_cast<u64>(&EdgeFollowStep);
    }
    if (n == "bat_direction_frames") {
        return reinterpret_cast<u64>(&BatDirectionFrames);
    }
    if (n == "bat_push_step") {
        return reinterpret_cast<u64>(&BatPushStep);
    }
    if (n == "bat_slowing") {
        return reinterpret_cast<u64>(&BatSlowing);
    }
    if (n == "bat_turn_limit") {
        return reinterpret_cast<u64>(&BatTurnLimit);
    }
    if (n == "bat_swoop_gain") {
        return reinterpret_cast<u64>(&BatSwoopGain);
    }
    if (n == "bat_lean") {
        return reinterpret_cast<u64>(&BatLean);
    }
    if (n == "warp_wait_count") {
        return reinterpret_cast<u64>(&WarpWaitCount);
    }
    if (n == "still_ground_limit") {
        return reinterpret_cast<u64>(&StillGroundLimit);
    }
    if (n == "ground_direction") {
        return reinterpret_cast<u64>(&GroundDirection);
    }
    if (n == "boy_turn") {
        return reinterpret_cast<u64>(&BoyTurn);
    }
    return 0;
}

void Report() {
    nlohmann::json groups;
    for (u32 i = 0; const Group* group = AllGroups(i); ++i) {
        groups[group->key] = {{"on", group->enabled}, {"values_changed", group->values.load()}, {"values_kept", group->kept.load()},
                              {"last_factor", std::bit_cast<float>(group->factor_bits.load())}};
    }
    DebugServer::Publish("frame_rates", {{"factor_now", NativeGameTime::RateFactor()}, {"groups", groups}});
}

} // namespace Core::NativeFrameRates
