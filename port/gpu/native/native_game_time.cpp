// SPDX-License-Identifier: GPL-2.0-or-later
// 120 fps game timing (documents/tlg/native plan/pc-port/game-timing-120fps.md): the game's own code advances two kinds of effects by a constant 1/30 s per frame, which is right at
// 30 fps and runs four times too fast at 120. The constant is read at four places; each is followed by a mid hook (core/guest_hooks.h, mode "mid") that multiplies the register that
// holds the constant by (frame time * 30), so the step is the real frame time and stays exactly 1 at 30 fps.
//
//   env_phase_dt   0x01e0f071  FUN_01e0eec0: phase = fract(phase + rate * (time scale * 1/30))        xmm1 = time scale (the constant is multiplied in the next instruction)
// FUN_01bcac40 is a water ripple field (the damped wave equation on a grid) that drops fall on, not a particle system. It takes a whole number of
// fixed 1/30 s steps per frame (dt * 30 + carry), at every frame rate:
//   particle_dt_a  0x01bcb5d1  FUN_01bcac40: the frame's first drops = max(1/30 * rate, 0) + carry          xmm0 = the constant
//   particle_dt_b  0x01bcbf34  FUN_01bcac40: the same for each further step of a frame longer than 1/30 s   xmm0
//   particle_dt_c  0x01bcb790  FUN_01bcac40: the damping of one fixed step (damping * 1/30)                  xmm6
//
// So a short frame needs fewer drops (a: factor below 1), a long one takes further steps with a full portion each (a and b: factor at most 1), and the damping
// belongs to a step and not to the frame (c: always 1). Until 2026-12-25 all three were scaled: twice the drops at 15 FPS, half the damping at 60 FPS.
// TLG_LEGACY_GAME_TIME=1 brings that back, and the environment's scrolling without a frame time in the native culling (FrameFactor).
//
// The frame time is the engine clock's raw frame time (`[0x069a1b40 (ghidra)] + 0x190`, written by FUN_01d16480 every frame, before smoothing, the snap and the pause / slow motion
// scale), so a paused game keeps its environment animating as the console does. Switch: `TLG_GAME_TIME=0` turns it off (the factor is 1).

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "common/types.h"
#include "native/native_debug_server.h"
#include "native/native_game_time.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_timeline.h"

// shim/tlg_lua.cpp: set while a game fix's slow-motion 30 FPS cap runs; the continuous step below then gives way to the game's own step.
extern "C" volatile unsigned char tlg_slowmo_game_step;
// shim/tlg_lua.cpp: the physics world moves by the exact frame time (set by src/probe.c); the step hook below has run (the slow-motion fix then needs no cap).
extern "C" volatile unsigned char tlg_physics_exact;
extern "C" volatile unsigned char tlg_step_hook_live;

namespace Core::NativeGameTime {

namespace {
constexpr u64 ClockSlotImageOffset = 0x069a1b40 - 0x1000000;
constexpr u32 RawFrameTimeOffset = 0x190;
constexpr float ConsoleStep = 1.0f / 30.0f;

std::atomic<u64> calls[4]{}, fallbacks{0};
std::atomic<u32> lua_dt_bits{0}, lua_edt_bits{0};
std::atomic<u32> last_dt_bits{0}, min_factor_bits{0x7f7fffff}, max_factor_bits{0};

bool Enabled() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GAME_TIME");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

/// TLG_LEGACY_GAME_TIME=1: the scaling as it was before 2026-12-25 (for comparisons).
bool LegacyScaling() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_LEGACY_GAME_TIME");
        return e != nullptr && e[0] == '1';
    }();
    return on;
}

/// dt * 30 for this frame (1 when it cannot be read or is not a plausible frame time).
float Factor() {
    const u64 image = GuestHooks::EbootBase();
    if (!Enabled() || image == 0) {
        return 1.0f;
    }
    const u64 clock = *reinterpret_cast<const u64*>(image + ClockSlotImageOffset);
    if (clock == 0) {
        fallbacks.fetch_add(1, std::memory_order_relaxed);
        return 1.0f;
    }
    float dt;
    std::memcpy(&dt, reinterpret_cast<const void*>(clock + RawFrameTimeOffset), sizeof(dt));
    if (!(dt > 0.0001f && dt <= 0.1f)) {
        fallbacks.fetch_add(1, std::memory_order_relaxed);
        return 1.0f;
    }
    const float factor = dt / ConsoleStep;
    u32 bits;
    // the two values the Lua ticks get as (dt, edt): needed to pick the input of the Lua frame factor
    std::memcpy(&bits, reinterpret_cast<const void*>(clock + 0x19c), sizeof(bits));
    lua_dt_bits.store(bits, std::memory_order_relaxed);
    std::memcpy(&bits, reinterpret_cast<const void*>(clock + 0x194), sizeof(bits));
    lua_edt_bits.store(bits, std::memory_order_relaxed);
    std::memcpy(&bits, &dt, sizeof(bits));
    last_dt_bits.store(bits, std::memory_order_relaxed);
    std::memcpy(&bits, &factor, sizeof(bits));
    u32 low = min_factor_bits.load(std::memory_order_relaxed);
    while (bits < low && !min_factor_bits.compare_exchange_weak(low, bits)) {
    }
    u32 high = max_factor_bits.load(std::memory_order_relaxed);
    while (bits > high && !max_factor_bits.compare_exchange_weak(high, bits)) {
    }
    return factor;
}

/// Frame pacing (2026-11-21, parallel-passes-research.md section 14): TLG_GAME_STEP=raw makes the game move its world by the real frame time. FUN_01d16480 first
/// stores the unsmoothed step at clock + 0x19c (raw frame time, clamped, times the time scales; 0 when paused), then overrides it with a smoothed step cut to
/// 1/360 s (the filter object at clock + 0xb0). The hook sits on the override's store (0x01d16670, VMOVSS [RDI + 0x19c], XMM0, where both branches meet) and puts
/// the unsmoothed step back into XMM0 (and into the filter's copy, + 0x39c); the catch-up term after it then stays near zero. Measured: speed per frame
/// sd 0.175 -> 0.121, frames off by > 20 % 23 -> 8 % (the step against the frames' screen time, owner capture).
/// TLG_GAME_STEP=raw: always the real frame time. =auto (the launcher's 120 mode): the game's own step while it holds its frame rate (the step is then an exact
/// 3/360 s and the limiter paces the presents: steadier than the raw time's +-1 ms), the real frame time while it runs below (dips: the rounded step alternates 3
/// and 4 units and the error term corrects in jumps). Below = the game's smoothed frame time (the filter, + 0x3a0) over 1.05 x the target (1 / TLG_ENGINE_FPS),
/// back above at 1.02 x. Heaviest save at 4224x2376, 120 mode (~110 fps): frames whose motion is off by > 20 % 33.5 -> 10.0 % (raw, with the 1000 Hz tick).
enum class StepMode { Game, Raw, Auto };
StepMode Mode() {
    static const StepMode mode = [] {
        const char* e = std::getenv("TLG_GAME_STEP");
        const std::string_view v = e != nullptr ? e : "";
        return v == "raw" ? StepMode::Raw : v == "auto" ? StepMode::Auto : StepMode::Game;
    }();
    return mode;
}
bool ContinuousStepOn() {
    return Mode() != StepMode::Game;
}
float TargetFrameTime() {
    static const float t = [] {
        const char* e = std::getenv("TLG_ENGINE_FPS");
        const int fps = e != nullptr ? std::atoi(e) : 0;
        return fps > 0 ? 1.0f / static_cast<float>(fps) : 0.0f;
    }();
    return t;
}
std::atomic<u64> c_continuous{0}, c_auto_raw_frames{0}, c_auto_switches{0}, c_slowmo_game_step{0}, c_slowed{0}, c_attach_pull{0};
/// TLG_VKB_GAME_FIX_CAPS=0: the continuous step runs through the slow-motion cap as before (the boy can fall short of Trico's tail), and a
/// fixed frame limit wins over the game-fix lock again (videoout/driver.cpp)
bool SlowmoKeepsGameStep() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_GAME_FIX_CAPS"); return e == nullptr || e[0] != '0'; }();
    return on;
}
bool auto_raw = false; // (the game's main thread only)
/// The game's own step is cut to whole 1/360 s: in slow motion above 30 FPS that is under a unit a frame and the boy cannot jump (60) or move (120). While the game is
/// slowed (the clock's two time scales, + 0x1b0 and + 0x1b8, which FUN_01d16480 multiplies into the step; 0.10 and 0.15 are the game's own slow motions, far below is the
/// photo mode's frozen world; a long frame does not count) every mode takes the real frame time. Needs the physics world to move by exactly that (src/probe.c).
float GameSpeed(const GuestHooks::MidContext* context) {
    float a = 1.0f, b = 1.0f;
    std::memcpy(&a, reinterpret_cast<const void*>(context->rdi + 0x1b0), sizeof(a));
    std::memcpy(&b, reinterpret_cast<const void*>(context->rdi + 0x1b8), sizeof(b));
    return a * b;
}
bool Slowed(const GuestHooks::MidContext* context) {
    float step = 0.0f; // 0 while paused
    std::memcpy(&step, reinterpret_cast<const void*>(context->rdi + 0x19c), sizeof(step));
    const float speed = GameSpeed(context);
    return tlg_physics_exact != 0 && TargetFrameTime() < 1.0f / 45.0f && step > 0.0f && speed > 0.05f && speed < 0.9f;
}
u64 PS4_SYSV_ABI ContinuousStep(GuestHooks::MidContext* context) {
    tlg_step_hook_live = 1;
    if (tlg_slowmo_game_step != 0 && SlowmoKeepsGameStep()) {
        if (c_slowmo_game_step.fetch_add(1, std::memory_order_relaxed) == 0) {
            std::printf("Game step: the game's own step during the slow-motion cap\n");
        }
        return 0; // the game's own step while the slow-motion cap runs: the same whole 1/360 s units for every reader
    }
    const bool slowed = Slowed(context);
    if (slowed && Mode() != StepMode::Raw) {
        if (c_slowed.fetch_add(1, std::memory_order_relaxed) == 0) {
            std::printf("Game step: the real frame time while the game is slowed (speed %.3f)\n", GameSpeed(context));
        }
    } else if (!ContinuousStepOn()) {
        return 0;
    }
    if (Mode() == StepMode::Auto && !slowed) {
        const float target = TargetFrameTime();
        float smooth = 0.0f;
        if (context->rax != 0) {
            std::memcpy(&smooth, reinterpret_cast<const void*>(context->rax + 0x3a0), sizeof(smooth));
        }
        const bool was = auto_raw;
        auto_raw = target > 0.0f && (auto_raw ? smooth > target * 1.02f : smooth > target * 1.05f);
        if (auto_raw != was) {
            c_auto_switches.fetch_add(1, std::memory_order_relaxed);
        }
        if (!auto_raw) {
            return 0; // the game's step
        }
        c_auto_raw_frames.fetch_add(1, std::memory_order_relaxed);
    }
    float step;
    std::memcpy(&step, reinterpret_cast<const void*>(context->rdi + 0x19c), sizeof(step)); // (not yet overwritten: the hooked store writes it)
    // TLG_GAME_STEP_AVG=N: one shared step for the world, characters, animation and physics (they must match: a separate physics step made the boy slide,
    // 2026-11-21), the average of the last N raw steps: steadier for Havok, close to the real time for the camera. Pause (step 0) resets the history.
    // default 3 since 2026-11-21 (owner play OK: boy walks normally, contacts steadier); TLG_GAME_STEP_AVG=1: the raw step
    static const u32 avg_n = [] { const char* e = std::getenv("TLG_GAME_STEP_AVG"); const int n = e != nullptr ? std::atoi(e) : 3; return static_cast<u32>(std::clamp(n, 1, 8)); }();
    if (avg_n > 1) {
        static float history[8]{};
        static u32 count = 0, at = 0;
        if (step < 1e-5f) {
            count = 0, at = 0;
        } else {
            history[at] = step;
            at = (at + 1) % avg_n;
            count = std::min(count + 1, avg_n);
            float sum = 0.0f;
            for (u32 i = 0; i < count; ++i) {
                sum += history[i];
            }
            step = sum / static_cast<float>(count);
        }
    }
    std::memcpy(context->ymm[0], &step, sizeof(step));
    if (context->rax != 0) {
        std::memcpy(reinterpret_cast<void*>(context->rax + 0x39c), &step, sizeof(step));
    }
    c_continuous.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

// A held character (Trico's mouth, a soldier's grip): DynamicsAttach_Update asks the mover for the whole distance to the holding bone in one frame (TransitTime 0),
// and the mover drops a move faster than about 200 m/s (measured: 150 taken, 400 dropped). At 30 FPS that is metres of room; with short frames (slow motion above
// 30 FPS: 1 ms) a 1.5 m pull is 1400 m/s, so the boy is never moved, falls, and the checkpoint restarts (s10 collapsing bridge: "Trico grabs him and lets go").
// So ask for no more than the mover takes: the same pull over a few frames (the update asks again next frame). Only for distances the game itself covers in one
// 30 FPS frame (150 m/s * 1/30 s), longer ones stay as they were. Hooked at the update's exit (r12 = the state, r14 = its context, + 4 = the frame step).
// TLG_ATTACH_PULL_LIMIT=0: off.
constexpr float AttachPullSpeed = 150.0f;
u64 PS4_SYSV_ABI AttachPull(GuestHooks::MidContext* context) {
    static const bool on = [] { const char* e = std::getenv("TLG_ATTACH_PULL_LIMIT"); return e == nullptr || e[0] != '0'; }();
    if (!on || TargetFrameTime() >= 1.0f / 45.0f) {
        return 0;
    }
    const u64 owner = *reinterpret_cast<const u64*>(context->r12 + 0x68);
    float step = 0.0f, delta[3];
    std::memcpy(&step, reinterpret_cast<const void*>(context->r14 + 4), sizeof(step));
    std::memcpy(delta, reinterpret_cast<const void*>(owner + 0xba0), sizeof(delta)); // posDelta
    const float length = std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
    const float most = AttachPullSpeed * step;
    if (!(most > 0.0f && length > most && length <= AttachPullSpeed * ConsoleStep)) {
        return 0;
    }
    for (float& d : delta) {
        d *= most / length;
    }
    std::memcpy(reinterpret_cast<void*>(owner + 0xba0), delta, sizeof(delta));
    if (c_attach_pull.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::printf("Game step: a held character's pull spread over frames (%.2f m asked in %.2f ms)\n", length, step * 1000.0f);
    }
    return 0;
}

template <u32 Site, u32 Reg>
u64 PS4_SYSV_ABI ScaleRegister(GuestHooks::MidContext* context) {
    const u64 n = calls[Site].fetch_add(1, std::memory_order_relaxed);
    float value;
    std::memcpy(&value, context->ymm[Reg], sizeof(value));
    float factor = Factor();
    if (!LegacyScaling()) {
        if (Site == 1 || Site == 2) {
            factor = std::min(factor, 1.0f); // a long frame takes further steps, each with its own portion
        } else if (Site == 3) {
            factor = 1.0f; // one fixed step
        }
    }
    value *= factor;
    std::memcpy(context->ymm[Reg], &value, sizeof(value));
    if (Site == 0 && n % 600 == 0) {
        Report();
    }
    return 0;
}

// Engine frame counts (documents/native plan/frame-rate-gaps.md track C, notes 6-7). Places in the game's compiled code that count updates where they mean 30 FPS frames;
// each is right at 30 FPS. At a fixed 30 FPS target (TLG_ENGINE_FPS=30) the game's own code runs unchanged. TLG_FRAME_COUNTS=0: all off.
bool FrameCountsOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_FRAME_COUNTS"); return e == nullptr || e[0] != '0'; }();
    return on && TargetFrameTime() < 1.0f / 31.0f;
}
/// The engine clock's raw frame time (see Factor), 0 when unreadable.
float RawFrameTime() {
    const u64 image = GuestHooks::EbootBase();
    const u64 clock = image != 0 ? *reinterpret_cast<const u64*>(image + ClockSlotImageOffset) : 0;
    if (clock == 0) {
        return 0.0f;
    }
    float dt;
    std::memcpy(&dt, reinterpret_cast<const void*>(clock + RawFrameTimeOffset), sizeof(dt));
    return dt > 0.0001f && dt <= 0.1f ? dt : 0.0f;
}
std::atomic<u64> c_pin_calls{0}, c_pin_restored{0}, c_pin_frames{0}, c_pin_game_frames{0}, c_wing_calls{0}, c_break_calls{0}, c_wing_dt_bits{0}, c_wing{0}, c_break_held{0}, c_break_ticks{0}, c_work_default{0}, c_work_fallback{0}, c_work_fallback_all{0};

// C-a. Trico's foot pin markers (pin_FL_pin ...; CondorA_SetupTaskStages): the frames of the animation's flag track crossed since the last update are read as
// n = int((t - t_prev) * 30), skipped when t - t_prev < 1/30, so above 30 FPS n is always 0 and the foot pins are never set. The frames crossed are
// floor(t * 30) - floor(t_prev * 30) (they add up to the same count over updates). Hooked at the compare (0x23330a3): xmm0 = t - t_prev, xmm1 = t_prev,
// [rbp - 0xe0] = t; xmm0 is set so the game's own code takes exactly that many frames (or skips).
u64 PS4_SYSV_ABI FootPinFrames(GuestHooks::MidContext* context) {
    if (!FrameCountsOn()) {
        return 0;
    }
    float t, prev;
    std::memcpy(&t, reinterpret_cast<const void*>(context->rbp - 0xe0), sizeof(t));
    std::memcpy(&prev, context->ymm[1], sizeof(prev));
    // the game's own rounding (float product, cut to a whole number; 023330e0): it reads the frames back from there, so each frame is read once (issue 66)
    const double frames = static_cast<double>(static_cast<s32>(t * 30.0f)) - static_cast<double>(static_cast<s32>(prev * 30.0f));
    float diff = 0.0f;
    if (const float own = t - prev; own >= ConsoleStep) {
        c_pin_game_frames.fetch_add(static_cast<u64>(own * 30.0f), std::memory_order_relaxed); // what the game's own code would take
    }
    if (frames > 0.0 && frames < 1000.0) {
        diff = (static_cast<float>(frames) + 0.5f) / 30.0f;
        c_pin_frames.fetch_add(static_cast<u64>(frames), std::memory_order_relaxed);
        if (static_cast<double>(static_cast<s32>((t - prev) * 30.0f)) < frames) {
            c_pin_restored.fetch_add(1, std::memory_order_relaxed);
        }
    }
    std::memcpy(context->ymm[0], &diff, sizeof(diff));
    const u64 n = c_pin_calls.fetch_add(1, std::memory_order_relaxed);
    if (n == 0) {
        std::printf("Frame counts: Trico's foot pin markers read at the 30 FPS pace\n");
    }
    if (n % 600 == 0) {
        Report();
    }
    return 0;
}

// C-b. Trico's wing simulation (Trico_WingPose_Update) steps by clamp(dt, 1/60, 1/15): above 60 FPS every update simulates 1/60 s, so the wings move up to
// 4x too fast. Hooked where the lower bound is stored (0x246138c, xmm0 = dt, xmm1 = 1/60): a shorter frame lowers the bound to dt, which sends it down the
// game's own variable-step path (step dt, rate 1 / dt from the work record) that it already takes between 1/60 and 1/15 s.
u64 PS4_SYSV_ABI WingStep(GuestHooks::MidContext* context) {
    if (!FrameCountsOn()) {
        return 0;
    }
    float dt;
    std::memcpy(&dt, context->ymm[0], sizeof(dt));
    c_wing_calls.fetch_add(1, std::memory_order_relaxed);
    u32 dt_bits;
    std::memcpy(&dt_bits, &dt, sizeof(dt_bits));
    c_wing_dt_bits.store(dt_bits, std::memory_order_relaxed);
    if (dt > 1e-5f && dt < 1.0f / 60.0f) {
        std::memcpy(context->ymm[1], &dt, sizeof(dt));
        if (c_wing.fetch_add(1, std::memory_order_relaxed) == 0) {
            std::printf("Frame counts: Trico's wing simulation steps by the frame time (%.2f ms)\n", dt * 1000.0f);
        }
    }
    return 0;
}

// C-c. A breakable's change of state waits BreakEventLink.delay_frame updates (BreakableExt + 0x198, counted down once per update by the game task at
// 0x197c585). The count is kept at the 30 FPS pace: each object gathers the raw frame time and the count goes down once per 1/30 s (a long frame takes
// the extra steps, the game's own decrement takes the last). Hooked at the load of the count (r14 = the BreakableExt).
struct DelaySlot {
    u64 object;
    float time;
};
DelaySlot delay_slots[64]{};
std::atomic_flag delay_lock = ATOMIC_FLAG_INIT;
u64 PS4_SYSV_ABI BreakDelay(GuestHooks::MidContext* context) {
    if (!FrameCountsOn()) {
        return 0;
    }
    const u64 object = context->r14;
    c_break_calls.fetch_add(1, std::memory_order_relaxed);
    s32 count;
    std::memcpy(&count, reinterpret_cast<const void*>(object + 0x198), sizeof(count));
    while (delay_lock.test_and_set(std::memory_order_acquire)) {
    }
    DelaySlot* slot = nullptr;
    DelaySlot* free_slot = nullptr;
    for (auto& s : delay_slots) {
        if (s.object == object) {
            slot = &s;
            break;
        }
        if (s.object == 0 && free_slot == nullptr) {
            free_slot = &s;
        }
    }
    const float dt = RawFrameTime();
    if (count <= 0 || dt == 0.0f) {
        if (slot != nullptr && count <= 0) {
            slot->object = 0;
        }
        delay_lock.clear(std::memory_order_release);
        return 0;
    }
    if (slot == nullptr) {
        slot = free_slot != nullptr ? free_slot : &delay_slots[object % 64]; // full: one object loses its part of a 1/30 s
        slot->object = object;
        slot->time = 0.0f;
    }
    slot->time += dt;
    s32 ticks = 0;
    while (slot->time >= ConsoleStep - 1e-6f && ticks < 8) {
        slot->time -= ConsoleStep;
        ++ticks;
    }
    delay_lock.clear(std::memory_order_release);
    if (ticks == 0) {
        ++count; // the game's decrement leaves it as it was
        c_break_held.fetch_add(1, std::memory_order_relaxed);
    } else {
        count -= std::min(ticks - 1, count - 1);
        if (c_break_ticks.fetch_add(static_cast<u64>(ticks), std::memory_order_relaxed) == 0) {
            std::printf("Frame counts: a breakable's delay counts at the 30 FPS pace (%d left)\n", count);
        }
    }
    std::memcpy(reinterpret_cast<void*>(object + 0x198), &count, sizeof(count));
    return 0;
}

// C-f. The rig update gives every work record in the animation's list (+ 0x170) this update's step and its inverse (+ 0x14, + 0x18), but not the default
// record at + 0x148 (dt 1/30, rate 30 from its constructor), which readers take when no list record matches (FUN_01fc1a60 blends, FUN_01fc55c0, the rig
// update itself): above 30 FPS those blends run 2-4x too fast. The default gets the same step at the end of the refresh (0x212879b; r10 = the instance,
// its + 0x68 the animation, [+ 0x58] + 0xc the step). Not tied to the 30 FPS target: the list records get the real step at any rate.
u64 PS4_SYSV_ABI WorkDefault(GuestHooks::MidContext* context) {
    static const bool on = [] { const char* e = std::getenv("TLG_FRAME_COUNTS"); return e == nullptr || e[0] != '0'; }();
    const u64 instance = context->r10;
    if (!on || instance == 0) {
        return 0;
    }
    u32 ready;
    std::memcpy(&ready, reinterpret_cast<const void*>(instance + 0x1d8), sizeof(ready));
    const u64 animation = *reinterpret_cast<const u64*>(instance + 0x68);
    const u64 clock = *reinterpret_cast<const u64*>(instance + 0x58);
    if (ready == 0 || animation == 0 || clock == 0) {
        return 0;
    }
    float step;
    std::memcpy(&step, reinterpret_cast<const void*>(clock + 0xc), sizeof(step));
    const float rate = step != 0.0f ? 1.0f / step : 0.0f;
    std::memcpy(reinterpret_cast<void*>(animation + 0x148 + 0x14), &step, sizeof(step));
    std::memcpy(reinterpret_cast<void*>(animation + 0x148 + 0x18), &rate, sizeof(rate));
    const u64 n = c_work_default.fetch_add(1, std::memory_order_relaxed);
    if (n == 0) {
        std::printf("Frame counts: the rig's default work record gets the frame step (%.2f ms)\n", step * 1000.0f);
    }
    if (n % 2000 == 0) {
        Report();
    }
    return 0;
}
// C-g. A soldier hit by Trico (SoldierAi2ComPortExt impact; character controller body 0x017c3390) posts the launch velocity to each bone of its body once
// per update for as long as the hit lasts (about 1/3 s, ImpactElapsedFrame + 0x7c counts the updates), so above 30 FPS the body gets 2-4x the pushes and
// flies too far (issue 37). The posts keep the 30 FPS pace: per (soldier, bone) the frame time is gathered and a post goes out once per 1/30 s; the
// others go out with a count of 0 (the queue's own empty post). The first post of a hit always goes out. Hooked before the post (0x17c6ed2): rdx = the
// count, [rbp - 0x70] = the bone name id, [rbp - 0x298] = the soldier's impact port.
struct ImpactSlot {
    u64 port;
    u32 name;
    float time;
};
ImpactSlot impact_slots[128]{};
std::atomic_flag impact_lock = ATOMIC_FLAG_INIT;
std::atomic<u64> c_impact_posts{0}, c_impact_held{0};
std::atomic<u64> c_soldier_turns{0}; // C-h below
u64 PS4_SYSV_ABI ImpactPost(GuestHooks::MidContext* context) {
    if (!FrameCountsOn()) {
        return 0;
    }
    const float dt = RawFrameTime();
    u64 port;
    u32 name;
    std::memcpy(&port, reinterpret_cast<const void*>(context->rbp - 0x298), sizeof(port));
    std::memcpy(&name, reinterpret_cast<const void*>(context->rbp - 0x70), sizeof(name));
    if (dt == 0.0f || port == 0) {
        return 0;
    }
    s32 frame;
    std::memcpy(&frame, reinterpret_cast<const void*>(port + 0x7c), sizeof(frame));
    while (impact_lock.test_and_set(std::memory_order_acquire)) {
    }
    ImpactSlot* slot = nullptr;
    ImpactSlot* free_slot = nullptr;
    for (auto& s : impact_slots) {
        if (s.port == port && s.name == name) {
            slot = &s;
            break;
        }
        if (s.port == 0 && free_slot == nullptr) {
            free_slot = &s;
        }
    }
    if (slot == nullptr) {
        slot = free_slot != nullptr ? free_slot : &impact_slots[(port ^ name) % 128]; // full: one bone's gathered time starts over
        slot->port = port;
        slot->name = name;
        slot->time = 0.0f;
    }
    bool post = true;
    if (frame == 0) {
        slot->time = 0.0f;
    } else {
        slot->time = std::min(slot->time + dt, 2.0f * ConsoleStep); // the rest of a step counts for the next post (issue 66: 20 a second at 40 FPS)
        post = slot->time >= ConsoleStep - 0.004f; // a 30 FPS frame a few ms short still posts
        if (post) {
            slot->time -= ConsoleStep;
        }
    }
    impact_lock.clear(std::memory_order_release);
    if (!post) {
        context->rdx = 0;
        c_impact_held.fetch_add(1, std::memory_order_relaxed);
    } else if (c_impact_posts.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::printf("Frame counts: a soldier's hit launch is posted at the 30 FPS pace\n");
    }
    return 0;
}

// C-h. A soldier turns to a new random direction in 5 to 35 updates (SoldierAi2_PlayerInteract: + 0x360 = the updates left, + 0x350 = one update's part). Hooked where
// the count is known and the part is not worked out yet (0x01540050, eax = the count, rdi = the soldier's data): the count becomes the same time in updates of now.
u64 PS4_SYSV_ABI SoldierTurn(GuestHooks::MidContext* context) {
    const float f = RawFrameTime() * 30.0f;
    if (!FrameCountsOn() || !(f > 0.0f && f < 1.0f)) {
        return 0;
    }
    const s32 count = static_cast<s32>(context->rax);
    const s32 own = static_cast<s32>(static_cast<float>(count) / f + 0.5f);
    if (count <= 0 || own == count) {
        return 0;
    }
    std::memcpy(reinterpret_cast<void*>(context->rdi + 0x360), &own, sizeof(own));
    context->rax = static_cast<u32>(own);
    if (c_soldier_turns.fetch_add(1, std::memory_order_relaxed) == 0) {
        std::printf("Frame counts: a soldier's turn takes the time it takes at 30 FPS (%d updates for %d)\n", own, count);
    }
    return 0;
}
// Wind on plants and grass (corrections by tabnul, brought over from integration 73b6236e8). The game gives these simulations values that are applied once per update and were made
// for 30 updates a second: at 200 a second leaves and grass move several times too fast. Each value is changed on its way into the simulation by f = the part of a 30 FPS frame the
// running update lasts: a step by v * f, a share of the way to a target by 1 - (1 - k)^f, a part that is kept by k^f. f = 1 (30 FPS and below) changes nothing.
// TLG_WIND_STEP=0 or TLG_FRAME_COUNTS=0: off. Live: /test_delay?wind_step=.
std::atomic<bool> wind_step_on{[] { const char* e = std::getenv("TLG_WIND_STEP"); return e == nullptr || e[0] != '0'; }()};
enum WindUse : u32 { LeafStep, LeafSmooth, LeafFade, MeshSmooth, Gust, ParticleCap, ParticleCapCpu, GrassKept, GrassRise, GrassDistance, WindUses };
constexpr const char* WindUseNames[WindUses] = {"leaf_step", "leaf_smooth", "leaf_fade", "mesh_smooth", "gust", "particle_cap", "particle_cap_cpu",
                                                "grass_kept", "grass_rise", "grass_fade"};
std::atomic<u64> c_wind[WindUses]{}, c_wind_looks[WindUses]{}, c_wind_full{0};
std::atomic<u32> c_wind_factor{0x3f800000};

/// f for this update, 1 = leave the game's value alone. `use` counts that the place ran, also when nothing is changed.
float WindFactor(WindUse use) {
    c_wind_looks[use].fetch_add(1, std::memory_order_relaxed);
    if (!wind_step_on.load(std::memory_order_relaxed) || !FrameCountsOn()) {
        return 1.0f;
    }
    const float f = RawFrameTime() * 30.0f;
    return f > 0.0f && f < 1.0f ? f : 1.0f;
}
void NoteWind(WindUse use, float f) {
    c_wind[use].fetch_add(1, std::memory_order_relaxed);
    u32 bits;
    std::memcpy(&bits, &f, sizeof(bits));
    c_wind_factor.store(bits, std::memory_order_relaxed);
}
/// v is added every update.
float WindStepValue(WindUse use, float v, float f) {
    if (f >= 1.0f || v == 0.0f || !std::isfinite(v)) {
        return v;
    }
    NoteWind(use, f);
    return v * f;
}
/// k of the way to a target is gone every update. A k that is not between 0 and 1 stays.
float WindShareValue(WindUse use, float k, float f) {
    if (f >= 1.0f || !(k > 0.0f && k < 1.0f)) {
        return k;
    }
    NoteWind(use, f);
    return static_cast<float>(1.0 - std::pow(1.0 - static_cast<double>(k), static_cast<double>(f)));
}
/// k of the value is kept every update. A k that is not between 0 and 1 stays.
float WindKeptValue(WindUse use, float k, float f) {
    if (f >= 1.0f || !(k > 0.0f && k < 1.0f)) {
        return k;
    }
    NoteWind(use, f);
    return static_cast<float>(std::pow(static_cast<double>(k), static_cast<double>(f)));
}
float XmmLow(const GuestHooks::MidContext* context, u32 index) {
    float v;
    std::memcpy(&v, context->ymm[index], sizeof(v));
    return v;
}
void SetXmmLow(GuestHooks::MidContext* context, u32 index, float v) {
    std::memcpy(context->ymm[index], &v, sizeof(v));
}
void SetLow(u64& reg, float v) {
    u32 bits;
    std::memcpy(&bits, &v, sizeof(bits));
    reg = (reg & ~u64{0xffffffff}) | bits;
}
float Low(u64 reg) {
    const u32 bits = static_cast<u32>(reg);
    float v;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}
using NativeGuest::R;
using NativeGuest::W;

// VertexClusterGroup_UpdateCompute (0x01d7d260): leaves, ivy and other plants. The leaf shader adds to its phase, per update, step = wind * [+0xc4], nothing below [+0xb8] / 32,
// at most [+0xbc] / 32. The three are written new just before this hook (0x01d7d759, r14 = the cluster), so all three by f gives f times the step with the same choice.
u64 PS4_SYSV_ABI PlantAnimStep(GuestHooks::MidContext* context) {
    const float f = WindFactor(LeafStep);
    if (f < 1.0f && context->r14 != 0) {
        for (const u64 at : {context->r14 + 0xb8, context->r14 + 0xbc, context->r14 + 0xc4}) {
            W<float>(at, WindStepValue(LeafStep, R<float>(at), f));
        }
    }
    return 0;
}

// The wind and push smoothing shares lie in the cluster's settings (cluster + 0x108: rise / fall of the wind + 0x24 / 0x28, of a push + 0x60 / 0x64). The game copies them once
// per entry (about 17,000 a picture in a garden), so the settings hold the changed shares while the loop over a cluster's entries runs (hook 0x01d7d804) and get their own back
// at the next cluster's loop or behind all loops (hook 0x01d7de9e). Clusters can share settings, also between threads: the last user puts them back.
constexpr u64 SmoothingShares[] = {0x24, 0x28, 0x60, 0x64};
struct Borrowed {
    u64 settings;
    u32 users;
    float own[std::size(SmoothingShares)];
};
Borrowed borrowed[64]{};
std::atomic_flag borrowed_lock = ATOMIC_FLAG_INIT;
thread_local u64 borrowed_here = 0; ///< the settings this thread has to give back

void LockBorrowed() {
    while (borrowed_lock.test_and_set(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
}
/// Not behind the switch: what was changed is put back also when the switch has just gone off.
void GiveBack() {
    if (borrowed_here == 0) {
        return;
    }
    LockBorrowed();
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
    borrowed_lock.clear(std::memory_order_release);
    borrowed_here = 0;
}
u64 PS4_SYSV_ABI PlantBlendRange(GuestHooks::MidContext* context) {
    GiveBack();
    const float f = WindFactor(LeafSmooth);
    const u64 settings = f < 1.0f && context->r14 != 0 ? R<u64>(context->r14 + 0x108) : 0;
    if (settings == 0) {
        return 0;
    }
    LockBorrowed();
    Borrowed* slot = nullptr;
    Borrowed* unused = nullptr;
    for (Borrowed& entry : borrowed) {
        if (entry.settings == settings) { // changed already, by another thread's update
            slot = &entry;
            break;
        }
        if (entry.settings == 0 && unused == nullptr) {
            unused = &entry;
        }
    }
    if (slot != nullptr) {
        ++slot->users;
        borrowed_here = settings;
    } else if (unused != nullptr) {
        unused->settings = settings;
        unused->users = 1;
        for (u32 i = 0; i < std::size(SmoothingShares); ++i) {
            unused->own[i] = R<float>(settings + SmoothingShares[i]);
            W<float>(settings + SmoothingShares[i], WindShareValue(LeafSmooth, unused->own[i], f));
        }
        borrowed_here = settings;
    } else {
        c_wind_full.fetch_add(1, std::memory_order_relaxed);
    }
    borrowed_lock.clear(std::memory_order_release);
    return 0;
}
u64 PS4_SYSV_ABI PlantBlendApply(GuestHooks::MidContext*) {
    GiveBack();
    static std::atomic<u64> updates{0};
    if (updates.fetch_add(1, std::memory_order_relaxed) % 600 == 0) {
        Report();
    }
    return 0;
}
// A cluster's fade by distance: fade += (target - fade) * share (+ 0x64, + 0x60; xmm1 = target at 0x01d7d6f3). The target is moved so that the game's own line goes the way of
// the changed share.
u64 PS4_SYSV_ABI PlantFadeStep(GuestHooks::MidContext* context) {
    const float f = WindFactor(LeafFade);
    if (f >= 1.0f || context->r14 == 0) {
        return 0;
    }
    const float share = R<float>(context->r14 + 0x60), fade = R<float>(context->r14 + 0x64), target = XmmLow(context, 1);
    if (target != fade) {
        if (const float changed = WindShareValue(LeafFade, share, f); changed != share) {
            SetXmmLow(context, 1, fade + (target - fade) * (changed / share));
        }
    }
    return 0;
}
// SkinMesh_UpdateWind (0x01e2ce60): the wind a mesh with bones feels follows the real one by a share per update, one while it grows ([rax + 0x24], load at 0x01e2d4f9) and one
// while it drops ([rax + 0x28], 0x01e2d504). The hook does the load and goes on behind it.
u64 MeshShare(GuestHooks::MidContext* context, u64 field, u64 next) {
    const float f = WindFactor(MeshSmooth);
    const float share = R<float>(context->rax + field);
    const float changed = WindShareValue(MeshSmooth, share, f);
    if (changed == share) {
        return 0;
    }
    std::memset(context->ymm[5], 0, sizeof(context->ymm[5])); // as the load clears the rest of the register
    SetXmmLow(context, 5, changed);
    return NativeGuest::Global(next);
}
u64 PS4_SYSV_ABI WindMeshRise(GuestHooks::MidContext* context) {
    return MeshShare(context, 0x24, 0x01e2d4fe);
}
u64 PS4_SYSV_ABI WindMeshFall(GuestHooks::MidContext* context) {
    return MeshShare(context, 0x28, 0x01e2d509);
}
// Particles near Trico: the most speed they gain per update. On its way to the card (0x01a0db32, esi) and for those the processor moves (0x01a0eb76, the game's own
// min(xmm0, [rdi + 0xc8]) comes right behind).
u64 PS4_SYSV_ABI ParticleWindCap(GuestHooks::MidContext* context) {
    const float f = WindFactor(ParticleCap);
    if (f < 1.0f) {
        SetLow(context->rsi, WindStepValue(ParticleCap, Low(context->rsi), f));
    }
    return 0;
}
u64 PS4_SYSV_ABI ParticleWindCapCpu(GuestHooks::MidContext* context) {
    const float f = WindFactor(ParticleCapCpu);
    if (f < 1.0f) {
        const float largest = R<float>(context->rdi + 0xc8);
        const float changed = WindStepValue(ParticleCapCpu, largest, f);
        if (changed < largest && XmmLow(context, 0) > changed) {
            SetXmmLow(context, 0, changed);
        }
    }
    return 0;
}
// SwingBuffer_UpdateSimulation (0x01e663c0): grass. ecx = the part of the sway left after an update, edx = what the wind adds to it (both loops: 0x01e6738e, 0x01e67496).
u64 PS4_SYSV_ABI GrassSway(GuestHooks::MidContext* context) {
    const float f = WindFactor(GrassKept);
    c_wind_looks[GrassRise].fetch_add(1, std::memory_order_relaxed);
    if (f < 1.0f) {
        SetLow(context->rcx, WindKeptValue(GrassKept, Low(context->rcx), f));
        SetLow(context->rdx, WindStepValue(GrassRise, Low(context->rdx), f));
    }
    return 0;
}
// The grass's fade with the distance: fade += way, way = (target - fade) * 0.2 (xmm0 at 0x01e6768f)
u64 PS4_SYSV_ABI GrassFade(GuestHooks::MidContext* context) {
    constexpr float Share = 0.2f;
    const float f = WindFactor(GrassDistance);
    if (const float way = XmmLow(context, 0); f < 1.0f && way != 0.0f) {
        SetXmmLow(context, 0, way * (WindShareValue(GrassDistance, Share, f) / Share));
    }
    return 0;
}

// Measurement only (track C3): counts the blends of FUN_01fc1a60 that take the default record (r8 = it, rdi = the instance). Not in the hook list by default.
u64 PS4_SYSV_ABI WorkFallbackProbe(GuestHooks::MidContext* context) {
    c_work_fallback_all.fetch_add(1, std::memory_order_relaxed);
    const u64 animation = *reinterpret_cast<const u64*>(context->rdi + 0x68);
    if (context->r8 == animation + 0x148) {
        c_work_fallback.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}
} // namespace

void NoteClock() {
    const u64 image = GuestHooks::EbootBase();
    if (image == 0) {
        return;
    }
    const u64 clock = *reinterpret_cast<const u64*>(image + ClockSlotImageOffset);
    if (clock == 0) {
        return;
    }
    u32 raw = 0, step = 0, error = 0, smooth = 0;
    std::memcpy(&raw, reinterpret_cast<const void*>(clock + 0x190), 4);
    std::memcpy(&step, reinterpret_cast<const void*>(clock + 0x19c), 4);
    std::memcpy(&error, reinterpret_cast<const void*>(clock + 0x1a4), 4);
    if (const u64 filter = *reinterpret_cast<const u64*>(clock + 0xb0); filter != 0) {
        std::memcpy(&smooth, reinterpret_cast<const void*>(filter + 0x3a0), 4);
    }
    FrameTimeline::Record(FrameTimeline::GameClock, u64{raw} | (u64{step} << 32), FrameTimeline::Now(), u64{error} | (u64{smooth} << 32));
}

void SetWindStep(bool on) {
    wind_step_on.store(on, std::memory_order_relaxed);
    std::printf("Frame counts: wind on plants and grass %s\n", on ? "corrected" : "as the game's");
    Report();
}

float GustShare(float share) {
    const float f = WindFactor(Gust);
    return WindShareValue(Gust, share, f);
}

float FrameFactor() {
    return LegacyScaling() ? 1.0f : Factor();
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "env_phase_dt") {
        return reinterpret_cast<u64>(&ScaleRegister<0, 1>);
    }
    if (n == "particle_dt_a") {
        return reinterpret_cast<u64>(&ScaleRegister<1, 0>);
    }
    if (n == "particle_dt_b") {
        return reinterpret_cast<u64>(&ScaleRegister<2, 0>);
    }
    if (n == "particle_dt_c") {
        return reinterpret_cast<u64>(&ScaleRegister<3, 6>);
    }
    if (n == "continuous_step") {
        return reinterpret_cast<u64>(&ContinuousStep);
    }
    if (n == "attach_pull") {
        return reinterpret_cast<u64>(&AttachPull);
    }
    if (n == "foot_pin_frames") {
        return reinterpret_cast<u64>(&FootPinFrames);
    }
    if (n == "wing_step") {
        return reinterpret_cast<u64>(&WingStep);
    }
    if (n == "break_delay") {
        return reinterpret_cast<u64>(&BreakDelay);
    }
    if (n == "work_default") {
        return reinterpret_cast<u64>(&WorkDefault);
    }
    if (n == "impact_post") {
        return reinterpret_cast<u64>(&ImpactPost);
    }
    if (n == "soldier_turn") {
        return reinterpret_cast<u64>(&SoldierTurn);
    }
    constexpr std::pair<std::string_view, u64(PS4_SYSV_ABI*)(GuestHooks::MidContext*)> wind[] = {
        {"plant_anim_step", &PlantAnimStep}, {"plant_blend_range", &PlantBlendRange}, {"plant_blend_apply", &PlantBlendApply},
        {"plant_fade_step", &PlantFadeStep}, {"wind_mesh_rise", &WindMeshRise},       {"wind_mesh_fall", &WindMeshFall},
        {"particle_wind_cap", &ParticleWindCap}, {"particle_wind_cap_cpu", &ParticleWindCapCpu},
        {"grass_sway", &GrassSway},          {"grass_fade", &GrassFade}};
    for (const auto& [name_of, handler] : wind) {
        if (n == name_of) {
            return reinterpret_cast<u64>(handler);
        }
    }
    if (n == "work_fallback_probe") {
        return reinterpret_cast<u64>(&WorkFallbackProbe);
    }
    return 0;
}

void Report() {
    const auto f = [](u32 bits) {
        float v;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    };
    // wind on plants and grass: how often each place ran ("seen") and how many values were changed there
    nlohmann::json wind = {{"on", wind_step_on.load() && FrameCountsOn()}, {"last_factor", f(c_wind_factor.load())},
                           {"last_step_ms", RawFrameTime() * 1000.0f}, {"settings_table_full", c_wind_full.load()}};
    for (u32 i = 0; i < WindUses; ++i) {
        wind[WindUseNames[i]] = {{"seen", c_wind_looks[i].load()}, {"changed", c_wind[i].load()}};
    }
    DebugServer::Publish("game_time", {{"enabled", Enabled()},
                                       {"env_phase_calls", calls[0].load()},
                                       {"particle_a_calls", calls[1].load()},
                                       {"particle_b_calls", calls[2].load()},
                                       {"particle_c_calls", calls[3].load()},
                                       {"last_raw_frame_time_s", f(last_dt_bits.load())},
                                       {"last_lua_dt_s_clock_19c", f(lua_dt_bits.load())},
                                       {"last_lua_edt_s_clock_194", f(lua_edt_bits.load())},
                                       {"factor_min", f(min_factor_bits.load())},
                                       {"factor_max", f(max_factor_bits.load())},
                                       {"unreadable_or_implausible_frame_time", fallbacks.load()},
                                       {"continuous_step", {{"on", ContinuousStepOn()}, {"auto", Mode() == StepMode::Auto}, {"frames", c_continuous.load()},
                                                            {"auto_raw_frames", c_auto_raw_frames.load()}, {"auto_switches", c_auto_switches.load()},
                                                            {"slowmo_game_step_frames", c_slowmo_game_step.load()}, {"slowmo_keeps_game_step", SlowmoKeepsGameStep()}}},
                                       {"attach_pulls_spread", c_attach_pull.load()},
                                       {"wind_step", wind},
                                       {"frame_counts", {{"on", FrameCountsOn()}, {"foot_pin_calls", c_pin_calls.load()}, {"foot_pin_frames_restored", c_pin_restored.load()},
                                                         {"foot_pin_frames_taken", c_pin_frames.load()}, {"foot_pin_frames_game_would_take", c_pin_game_frames.load()},
                                                         {"wing_short_steps", c_wing.load()}, {"wing_calls", c_wing_calls.load()}, {"wing_last_dt", f(static_cast<u32>(c_wing_dt_bits.load()))},
                                                         {"break_delay_calls", c_break_calls.load()}, {"break_delay_held", c_break_held.load()}, {"break_delay_ticks", c_break_ticks.load()},
                                                         {"work_default_refreshed", c_work_default.load()}, {"work_fallback_probe", c_work_fallback.load()},
                                                         {"work_fallback_probe_calls", c_work_fallback_all.load()},
                                                         {"impact_posts", c_impact_posts.load()}, {"impact_posts_held", c_impact_held.load()},
                                                         {"soldier_turns", c_soldier_turns.load()}}},
                                       {"note", "factor = raw frame time * 30; 1 at 30 fps, 0.25 at 120 fps"}});
}

} // namespace Core::NativeGameTime
