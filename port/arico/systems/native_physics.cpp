// SPDX-License-Identifier: GPL-2.0-or-later
// See native_physics.h. Written from the engine's code.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <immintrin.h>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "base/log.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/delayed_tasks.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/job.h"
#include "arico/binding/physics_body.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/scene_node.h"
#include "arico/diag/switch_reader.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/system_functions.h"
#include "arico/systems/native_physics.h"
#include "arico/diag/picks.h"
#include "arico/systems/native_world.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/workers.h"

namespace Core::NativePhysics {
using namespace Core::NativeGuest;
using namespace Core::Binding;
namespace {

constexpr u64 Handled = 1ull << 63;

bool Listed(Core::Diag::Name env, const char* name) {
    const char* v = Core::Diag::Raw(env);
    if (v == nullptr) {
        return false;
    }
    const std::string list = std::string(",") + v + ",";
    return list.find(std::string(",") + name + ",") != std::string::npos;
}
bool Verify(const char* name) {
    return Listed("TLG_PHYSICS_VERIFY", name);
}

std::atomic<u64> snoop_pre_runs{0}, snoop_post_runs{0}, update_runs{0}, end_runs{0};
std::atomic<u64> snoop_checks{0}, snoop_diffs{0}, snoop_groups{0};
std::mutex diff_mutex;
std::string first_diff;

void MutexLock(u64 m) {
    CallA(At::MutexLock, m);
}
void MutexUnlock(u64 m) {
    CallA(At::MutexUnlock, m);
}

// ----- the rigid-body watch (App + 0xf78): groups (+ 0x38, count + 0x40) of bodies (+ 0x50 list, count + 0x58, lock + 0x64) -----
/// A group's bodies told a value under the group's list lock: + 0xb0 (changed ones marked + 0x20 bit 6) or + 0x58 (+ 0x20 bit 0).
void GroupSet(u64 g, u32 value, bool b0) {
    ArrayLock(g + offsetof(BodyGroup, bodies));
    for (u32 i = 0; i < R<u32>(g + offsetof(BodyGroup, bodies.count)); ++i) {
        const u64 m = R<u64>(R<u64>(g + offsetof(BodyGroup, bodies.data)) + 8ull * i);
        if (b0) {
            if (R<u32>(m + offsetof(RigidBody, group_word)) != value) {
                W<u32>(m + offsetof(RigidBody, group_word), value);
                W<u8>(m + offsetof(RigidBody, change_marks), R<u8>(m + offsetof(RigidBody, change_marks)) | 0x40);
            }
        } else {
            W<u32>(m + offsetof(RigidBody, enabled), value);
            W<u8>(m + offsetof(RigidBody, change_marks), R<u8>(m + offsetof(RigidBody, change_marks)) | 1);
        }
    }
    ArrayUnlock(g + offsetof(BodyGroup, bodies));
}
/// per group, its request bits (+ 0x4c): 1 = start watching (bodies + 0xb0 = 0, bit 1 set), 4 = + 0xb0 = 0, 8 = + 0xb0 = 1,
/// 0x10 = + 0x58 = 1, 0x20 = + 0x58 = 0 (groups with bodies only).
void SnoopPre(u64 s) {
    MutexLock(s + offsetof(BodyWatch, mutex));
    W<u32>(s + offsetof(BodyWatch, busy), 1);
    for (u32 i = 0; i < R<u32>(s + offsetof(BodyWatch, groups.count)); ++i) {
        const u64 g = R<u64>(R<u64>(s + offsetof(BodyWatch, groups.data)) + 8ull * i);
        u32 f = R<u32>(g + offsetof(BodyGroup, request_bits));
        if ((f & 1) != 0) {
            W<u32>(g + offsetof(BodyGroup, request_bits), f & ~1u);
            if (R<u32>(g + offsetof(BodyGroup, has_bodies)) != 0) {
                GroupSet(g, 0, true);
            }
            f = R<u32>(g + offsetof(BodyGroup, request_bits)) | 2;
            W<u32>(g + offsetof(BodyGroup, request_bits), f);
        }
        if ((f & 4) != 0) {
            if (R<u32>(g + offsetof(BodyGroup, has_bodies)) != 0) {
                GroupSet(g, 0, true);
            }
            f = R<u32>(g + offsetof(BodyGroup, request_bits));
        }
        if ((f & 8) != 0) {
            if (R<u32>(g + offsetof(BodyGroup, has_bodies)) != 0) {
                GroupSet(g, 1, true);
            }
            f = R<u32>(g + offsetof(BodyGroup, request_bits));
        }
        if ((f & 0x10) != 0) {
            if (R<u32>(g + offsetof(BodyGroup, has_bodies)) != 0) {
                GroupSet(g, 1, false);
            }
            f = R<u32>(g + offsetof(BodyGroup, request_bits));
        }
        if ((f & 0x20) != 0 && R<u32>(g + offsetof(BodyGroup, has_bodies)) != 0) {
            GroupSet(g, 0, false);
        }
    }
    W<u32>(s + offsetof(BodyWatch, busy), 0);
    MutexUnlock(s + offsetof(BodyWatch, mutex));
}
/// groups that started watching (+ 0x4c bit 1) have it cleared and their bodies' + 0xb0 set to 1.
void SnoopPost(u64 s) {
    MutexLock(s + offsetof(BodyWatch, mutex));
    W<u32>(s + offsetof(BodyWatch, busy), 1);
    for (u32 i = 0; i < R<u32>(s + offsetof(BodyWatch, groups.count)); ++i) {
        const u64 g = R<u64>(R<u64>(s + offsetof(BodyWatch, groups.data)) + 8ull * i);
        const u32 f = R<u32>(g + offsetof(BodyGroup, request_bits));
        if ((f & 2) != 0) {
            W<u32>(g + offsetof(BodyGroup, request_bits), f & ~2u);
            if (R<u32>(g + offsetof(BodyGroup, has_bodies)) != 0) {
                GroupSet(g, 1, true);
            }
        }
    }
    W<u32>(s + offsetof(BodyWatch, busy), 0);
    MutexUnlock(s + offsetof(BodyWatch, mutex));
}
/// The fields the watch passes change: per group + 0x4c, + 0x64; per body + 0x20 (byte), + 0x58, + 0xb0.
struct Field {
    u64 at;
    u32 value;
    bool byte;
    bool operator==(const Field&) const = default;
};
std::vector<Field> SnoopState(u64 s) {
    std::vector<Field> v;
    for (u32 i = 0; i < R<u32>(s + offsetof(BodyWatch, groups.count)); ++i) {
        const u64 g = R<u64>(R<u64>(s + offsetof(BodyWatch, groups.data)) + 8ull * i);
        v.push_back({g + offsetof(BodyGroup, request_bits), R<u32>(g + offsetof(BodyGroup, request_bits)), false});
        v.push_back({g + offsetof(BodyGroup, bodies.lock), R<u32>(g + offsetof(BodyGroup, bodies.lock)), false});
        for (u32 k = 0; k < R<u32>(g + offsetof(BodyGroup, bodies.count)); ++k) {
            const u64 m = R<u64>(R<u64>(g + offsetof(BodyGroup, bodies.data)) + 8ull * k);
            v.push_back({m + offsetof(RigidBody, change_marks), R<u8>(m + offsetof(RigidBody, change_marks)), true});
            v.push_back({m + offsetof(RigidBody, enabled), R<u32>(m + offsetof(RigidBody, enabled)), false});
            v.push_back({m + offsetof(RigidBody, group_word), R<u32>(m + offsetof(RigidBody, group_word)), false});
        }
    }
    return v;
}
void PutBack(const std::vector<Field>& v) {
    for (const Field& f : v) {
        if (f.byte) {
            W<u8>(f.at, static_cast<u8>(f.value));
        } else {
            W<u32>(f.at, f.value);
        }
    }
}
/// The check: the engine's pass, its result kept; the fields put back; ours; both results compared.
template <class Ours>
void SnoopChecked(const char* hook, u64 s, Ours ours) {
    const u64 original = GuestHooks::OriginalEntry(hook);
    if (original == 0) {
        ours(s);
        return;
    }
    const auto before = SnoopState(s);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(original)(s);
    const auto engine = SnoopState(s);
    PutBack(before);
    ours(s);
    const auto mine = SnoopState(s);
    snoop_checks.fetch_add(1, std::memory_order_relaxed);
    if (engine != mine) {
        snoop_diffs.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock{diff_mutex};
        if (first_diff.empty()) {
            size_t i = 0;
            while (i < engine.size() && i < mine.size() && engine[i] == mine[i]) {
                ++i;
            }
            first_diff = std::string(hook) + ": field " + std::to_string(i) + " of " + std::to_string(engine.size());
        }
    }
}

// ----- the physics manager (App + 0xb0) -----
/// The manager's frame around a step: denormals flushed (MXCSR bit 15, left on as the engine does), the manager's allocator as the
/// thread's (ThreadAllocatorPlace(tcb), put back after), its recursive lock (+ 0x330 mutex, + 0x338 owner, + 0x340 depth); the body only with a world.
template <class Body>
void ManagerFrame(u64 p, Body body) {
    _mm_setcsr(_mm_getcsr() | 0x8000);
    const u64 tcb = GuestTcb();
    u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
    if (saved == 0) {
        saved = R<u64>(Global(At::Allocators));
        W<u64>(ThreadAllocatorPlace(tcb), saved);
    }
    W<u64>(ThreadAllocatorPlace(tcb), R<u64>(p + offsetof(PhysicsManager, allocator)));
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(p + offsetof(PhysicsManager, lock_owner)) != self) {
        MutexLock(p + offsetof(PhysicsManager, mutex));
        W<u64>(p + offsetof(PhysicsManager, lock_owner), self);
    }
    W<u32>(p + offsetof(PhysicsManager, lock_depth), R<u32>(p + offsetof(PhysicsManager, lock_depth)) + 1);
    if (R<u64>(p + offsetof(PhysicsManager, world)) != 0) {
        body();
    }
    W<u32>(p + offsetof(PhysicsManager, lock_depth), R<u32>(p + offsetof(PhysicsManager, lock_depth)) - 1);
    if (R<u32>(p + offsetof(PhysicsManager, lock_depth)) == 0) {
        W<u64>(p + offsetof(PhysicsManager, lock_owner), 0);
        MutexUnlock(p + offsetof(PhysicsManager, mutex));
    }
    W<u64>(ThreadAllocatorPlace(tcb), saved);
}
/// The step description handed to the world's methods and the step callback: |time step + 0x39c|, + 0x3b8 low, "tiny step" (below
/// 1e-5, or not a number), + 0x3b8 high.
struct alignas(16) StepInfo {
    float dt;
    u32 a, tiny, b;
};
StepInfo Step(u64 p) {
    const float dt = std::fabs(R<float>(p + offsetof(PhysicsManager, step_time)));
    const u64 q = R<u64>(p + offsetof(PhysicsManager, step_value));
    return StepInfo{dt, static_cast<u32>(q), (dt >= R<float>(Global(At::Number1EMinus05_25))) ? 0u : 1u, static_cast<u32>(q >> 32)};
}
/// PhysicsUpdatePhase0: the world's update (virtual + 0x60 with the step), the job counter + 0x360 cleared, the update
/// callback (+ 0x20) told.
void PhysicsUpdate(u64 p) {
    ManagerFrame(p, [p] {
        StepInfo step = Step(p);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(p, offsetof(PhysicsManagerFunctions, update)))(p, reinterpret_cast<u64>(&step));
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(p + offsetof(PhysicsManager, read_lock))).store(0);
        if (const u64 cb = R<u64>(p + offsetof(PhysicsManager, update_callback)); cb != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(cb)(reinterpret_cast<u64>(&step));
        }
    });
}
/// PhysicsEnd: the world's end (virtual + 0x78), + 0x3b4 = 0.
void PhysicsEnd(u64 p) {
    ManagerFrame(p, [p] {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(p, offsetof(PhysicsManagerFunctions, end_step)))(p);
        W<u32>(p + offsetof(PhysicsManager, in_step), 0);
    });
}

// ----- call hooks -----
u64 PS4_SYSV_ABI SnoopPreHook(u64 s, u64, u64, u64, u64, u64, u64, u64) {
    snoop_groups.fetch_add(R<u32>(s + offsetof(BodyWatch, groups.count)), std::memory_order_relaxed);
    if (Verify("snoop")) {
        SnoopChecked("PhysSnoopPre", s, SnoopPre);
    } else {
        SnoopPre(s);
    }
    snoop_pre_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI SnoopPostHook(u64 s, u64, u64, u64, u64, u64, u64, u64) {
    if (Verify("snoop")) {
        SnoopChecked("PhysSnoopPost", s, SnoopPost);
    } else {
        SnoopPost(s);
    }
    snoop_post_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI UpdateHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    PhysicsUpdate(p);
    update_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI EndHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    PhysicsEnd(p);
    end_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}


// ----- part 2: the step phases, characters, ragdolls -----
/// The manager and a copy of the step side by side (the engine's frame: manager at rbp - 0x48, the step right after it).
struct alignas(16) WithManager {
    u64 manager;
    u8 step[sizeof(StepInfo)];
};
static_assert(sizeof(StepInfo) == 0x10);
/// New engine (part "slices"): the range in some 20 portions for whoever is free. The caller takes portions too and waits only for those that were taken, not for helpers that have not
/// started (the game's way: five equal parts, the caller waits for all four jobs even when no thread was free to start them).
struct Portions {
    std::atomic<u32> users{1}, next{0};
    u32 n{}, step{}, count{}; // entries, entries a portion, portions
    alignas(4) u32 finished{0};
    u64 job{}, vtable{}, holder{}, array{};
    template <class Run>
    void Work(Run run) {
        for (u32 i; (i = next.fetch_add(1, std::memory_order_relaxed)) < count;) {
            run(i * step, std::min(n, (i + 1) * step));
        }
    }
    void Leave() {
        if (users.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
    static u64 PS4_SYSV_ABI Help(u64 payload) {
        auto* p = R<Portions*>(payload + (offsetof(RangeJob, holder) - offsetof(JobRecord, payload_functions)));
        p->Work([p](u32 lo, u32 hi) { // the game's own job on one portion; it counts itself as finished
            struct alignas(8) {
                u64 vtable, zero, holder, array;
                u32 lo, hi;
                u64 counter;
            } part{Global(p->vtable), 0, p->holder, p->array, lo, hi, reinterpret_cast<u64>(&p->finished)};
            CallA(p->job, reinterpret_cast<u64>(&part));
        });
        p->Leave();
        return 0;
    }
};
bool Sliced() {
    return NewEngine::Has(NewEngine::Part::Slices);
}
/// New engine (part "bodies"): `n` entries in some 20 portions, shared out by our own workers. No job of the game is made, nobody waits for a helper that has not started
bool BodiesOurs() {
    return NewEngine::Has(NewEngine::Part::Bodies);
}
template <class Walk>
void Share(u32 n, u32 task, Walk walk) {
    const u32 step = std::max(8u, (n + 19) / 20), helpers = NewEngine::BodyHelpers(task);
    if (helpers == 0) {
        walk(0u, n);
    } else {
        NewEngine::Workers::Each((n + step - 1) / step, [&](u32 i) { walk(i * step, std::min(n, (i + 1) * step)); }, helpers);
    }
}
/// The engine's parallel walk over an array (`array`, count `n`): up to 0x13 entries the caller walks them all; above, four pool jobs
/// (`job`, payload vtable `vtable`; payload + 0x10 the holder of the manager, + 0x18 the array, + 0x20 / + 0x24 the range, + 0x28 the
/// done counter) take a fifth each and the caller walks the rest, then waits for the four.
template <class Walk>
void Spread(u64 job, u64 vtable, u64 holder, u64 array, u32 n, Walk walk) {
    if (n <= 0x13) {
        walk(0u, n);
        return;
    }
    if (BodiesOurs()) {
        const bool end_of_step = job == At::WorldStepJob; // (PhysicsEndPhase0's walk is long enough to share)
        Share(n, end_of_step ? 2 : 0, walk);
        return;
    }
    if (Sliced()) {
        auto* p = new Portions;
        p->n = n, p->step = std::max(8u, (n + 19) / 20), p->count = (n + p->step - 1) / p->step;
        p->job = job, p->vtable = vtable, p->holder = holder, p->array = array;
        const u32 helpers = std::min(3u, p->count - 1);
        p->users.fetch_add(helpers, std::memory_order_relaxed);
        for (u32 k = 0; k < helpers; ++k) {
            Job(reinterpret_cast<u64>(&Portions::Help), 0, vtable, [&](u64 j) { W<u64>(j + offsetof(RangeJob, holder), reinterpret_cast<u64>(p)); });
        }
        const std::atomic_ref<u32> finished(p->finished);
        p->Work([&](u32 lo, u32 hi) {
            walk(lo, hi);
            finished.fetch_add(1);
        });
        for (u32 tries = 0; finished.load() < p->count;) {
            Backoff(tries);
        }
        p->Leave();
        return;
    }
    const u32 q = n / 5;
    u32 done = 0;
    for (u32 k = 0; k < 4; ++k) {
        Job(Global(job), 0, vtable, [&](u64 j) {
            W<u64>(j + offsetof(RangeJob, holder), holder);
            W<u64>(j + offsetof(RangeJob, list), array);
            W<u32>(j + offsetof(RangeJob, first), k * q);
            W<u32>(j + offsetof(RangeJob, end), (k + 1) * q);
            W<u64>(j + offsetof(RangeJob, done_count), reinterpret_cast<u64>(&done));
        });
    }
    walk(4 * q, n);
    while (std::atomic_ref<u32>(done).load() < 4) {
        std::this_thread::yield();
    }
}
/// The objects lo to hi - 1 of an array of pointers: virtual `slot` of each, with `step`.
void TellEach(u64 list, u32 slot, u64 step, u32 lo, u32 hi) {
    for (u32 i = lo; i < hi; ++i) {
        const u64 o = R<u64>(R<u64>(list) + 8ll * static_cast<s32>(i));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, slot))(o, step);
    }
}
/// PhysicsBeginPhase0: the world's pre-step (virtual + 0x150), the manager's flush (PhysicsFlush with 1), virtual + 0x158,
/// the begin callback (+ 0x28), then under the job counter + 0x360 (TakeLock before and after, cleared between) the two body lists
/// (+ 0x270, + 0x288) told the step twice (TellPhysicsStep with the step, TellPhysicsStepContext with the manager and a copy), then virtual + 0x58.
void BeginPhase0(u64 p) {
    ManagerFrame(p, [p] {
        StepInfo step = Step(p);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(p, offsetof(PhysicsManagerFunctions, before_flush)))(p);
        CallA(At::PhysicsFlush, p, u64{1});
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(p, offsetof(PhysicsManagerFunctions, after_flush)))(p);
        if (const u64 cb = R<u64>(p + offsetof(PhysicsManager, begin_callback)); cb != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)()>(cb)();
        }
        CallA(At::TakeLock, p + offsetof(PhysicsManager, read_lock));
        u64 with_step = reinterpret_cast<u64>(&step);
        WithManager ctx{};
        ctx.manager = p;
        std::memcpy(ctx.step, &step, sizeof(ctx.step));
        const u64 lists[2] = {p + offsetof(PhysicsManager, stepped_objects), p + offsetof(PhysicsManager, begin_objects)};
        if (BodiesOurs()) {
            // First round over both lists at once: a body (01f99af0) copies its place out of the physics world, a joint (01f9c330) looks whether its two bodies and itself are in it. Both only
            // read the world and write themselves. Second round: a body (01f99c30) may enter or leave the world and take its joints out, a joint (01f9c4c0) enters or leaves after that: bodies first
            const u32 first = R<u32>(lists[0] + offsetof(GameArray, count)), joints = R<u32>(lists[1] + offsetof(GameArray, count));
            const u64 second = reinterpret_cast<u64>(&ctx) + offsetof(WithManager, step);
            Share(first + joints, 1, [&](u32 lo, u32 hi) {
                TellEach(lists[0], u32{offsetof(SteppedBodyFunctions, step_begins)}, with_step, lo, std::min(hi, first));
                TellEach(lists[1], u32{offsetof(SteppedBodyFunctions, step_begins)}, with_step, std::max(lo, first) - first, std::max(hi, first) - first);
            });
            Share(first, 1, [&](u32 lo, u32 hi) { TellEach(lists[0], u32{offsetof(SteppedBodyFunctions, step_begins_second)}, second, lo, hi); });
            Share(joints, 1, [&](u32 lo, u32 hi) { TellEach(lists[1], u32{offsetof(SteppedBodyFunctions, step_begins_second)}, second, lo, hi); });
        } else if (Sliced()) { // (the same four walks, each in portions; one after the other as in the game)
            for (const u64 list : lists) {
                Spread(At::TellStepJob, At::TellStepJobFunctions, reinterpret_cast<u64>(&with_step), list, R<u32>(list + offsetof(GameArray, count)), [&](u32 lo, u32 hi) { TellEach(list, u32{offsetof(SteppedBodyFunctions, step_begins)}, with_step, lo, hi); });
            }
            for (const u64 list : lists) {
                Spread(At::TellStepContextJob, At::TellStepContextJobFunctions, reinterpret_cast<u64>(&ctx), list, R<u32>(list + offsetof(GameArray, count)), [&](u32 lo, u32 hi) { TellEach(list, u32{offsetof(SteppedBodyFunctions, step_begins_second)}, reinterpret_cast<u64>(&ctx) + offsetof(WithManager, step), lo, hi); });
            }
        } else {
            CallA(At::TellPhysicsStep, reinterpret_cast<u64>(&with_step), lists[0]);
            CallA(At::TellPhysicsStep, reinterpret_cast<u64>(&with_step), lists[1]);
            CallA(At::TellPhysicsStepContext, reinterpret_cast<u64>(&ctx), lists[0]);
            CallA(At::TellPhysicsStepContext, reinterpret_cast<u64>(&ctx), lists[1]);
        }
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(p + offsetof(PhysicsManager, read_lock))).store(0);
        CallA(At::TakeLock, p + offsetof(PhysicsManager, read_lock));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(p, offsetof(PhysicsManagerFunctions, step)))(p, reinterpret_cast<u64>(&step));
    });
}
/// PhysicsEndPhase0: the world's post-step (virtual + 0x68 with the step), the body list + 0x270 told the step (virtual
/// + 0x40 each; 20 or more: 4 jobs WorldStepJob over the first 4/5 in fifths, the rest here, then a wait for the 4), the world lock's
/// release WorldTransformRelease (App + 0x108), + 0x3bc + 1.
void EndPhase0(u64 p) {
    ManagerFrame(p, [p] {
        StepInfo step = Step(p);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(p, offsetof(PhysicsManagerFunctions, collect_step)))(p, reinterpret_cast<u64>(&step));
        WithManager ctx{};
        ctx.manager = p;
        std::memcpy(ctx.step, &step, sizeof(ctx.step));
        u32 done = 0;
        const u64 list = p + offsetof(PhysicsManager, stepped_objects);
        const u32 n = R<u32>(p + offsetof(PhysicsManager, stepped_objects.count));
        const u64 step_copy = reinterpret_cast<u64>(ctx.step);
        const auto tell = [&](u32 i) {
            const u64 o = R<u64>(R<u64>(list) + 8ll * static_cast<s32>(i));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, offsetof(SteppedBodyFunctions, step_told)))(o, step_copy);
        };
        if (n < 0x14) {
            for (u32 i = 0; i < n; ++i) {
                tell(i);
            }
        } else if (BodiesOurs() || Sliced()) {
            Spread(At::WorldStepJob, At::WorldStepJobFunctions, reinterpret_cast<u64>(&ctx), list, n, [&](u32 lo, u32 hi) { TellEach(list, u32{offsetof(SteppedBodyFunctions, step_told)}, step_copy, lo, hi); });
        } else {
            const u32 fifth = n / 5;
            const u32 four = static_cast<u32>((u64{n} * 0xcccccccdull) >> 32) & 0xfffffffcu;
            const u32 bounds[5] = {0, fifth, fifth * 2, fifth * 3, four};
            for (u32 j = 0; j < 4; ++j) {
                Job(Global(At::WorldStepJob), 0, At::WorldStepJobFunctions, [&](u64 job) {
                    W<u64>(job + offsetof(RangeJob, holder), reinterpret_cast<u64>(&ctx));
                    W<u64>(job + offsetof(RangeJob, list), list);
                    W<u32>(job + offsetof(RangeJob, first), bounds[j]);
                    W<u32>(job + offsetof(RangeJob, end), bounds[j + 1]);
                    W<u64>(job + offsetof(RangeJob, done_count), reinterpret_cast<u64>(&done));
                });
            }
            for (u32 i = four; i < n; ++i) {
                tell(i);
            }
            while (std::atomic_ref<u32>(done).load() < 4) {
                std::this_thread::yield();
            }
        }
        // every object brought up to date (World_Transform). The game's walk makes a job for each tree and tells the flat list that somebody else was there; ours stops only where something moved
        if (!BodiesOurs() || NativeWorld::WorldTransform(0, 0, 0, 0, 0, 0, 0, 0) == 0) {
            CallA(At::WorldTransformRelease, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        }
        W<u32>(p + offsetof(PhysicsManager, phases_done), R<u32>(p + offsetof(PhysicsManager, phases_done)) + 1);
    });
}
/// A job group handle (index low, generation high) to its entry in the pool's table (pool + 0xa0, 0x28 each); 0 when stale.
u64 GroupEntry(u64 handle) {
    if (handle == 0) {
        return 0;
    }
    const u64 e = R<u64>(R<u64>(Global(At::JobSystem)) + offsetof(JobPoolRecord, groups)) + static_cast<s64>(sizeof(JobGroup)) * static_cast<s32>(handle);
    return R<u32>(e + offsetof(JobGroup, generation)) == static_cast<u32>(handle >> 32) ? e : 0;
}
/// PhysicsCharacterPostProc: one job (CharacterPostJob) per active character (+ 0xdc and + 0xe0 both 0) of the manager's list
/// (+ 0x3c8), chained by the characters' phase (+ 0xd8): a phase's jobs go into the previous phase's group and signal their own.
void CharacterPost(u64 p) {
    if (R<u32>(p + offsetof(PhysicsManager, characters.count)) == 0) {
        return;
    }
    const u64 first = CallA(At::NewJobGroup);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(GroupEntry(first) + offsetof(JobGroup, waiting))).fetch_add(1);
    u64 a = 0, b = first;
    u32 phase = 0;
    const u32 count = R<u32>(p + offsetof(PhysicsManager, characters.count));
    for (u32 i = 0; i < count; ++i) {
        const u64 ch = R<u64>(R<u64>(p + offsetof(PhysicsManager, characters.data)) + 8ull * i);
        if (R<u32>(ch + offsetof(PhysicsCharacter, skip_marks)) != 0 || R<u32>(ch + offsetof(PhysicsCharacter, skip_marks[1])) != 0) {
            continue;
        }
        const u32 ph = R<u32>(ch + offsetof(PhysicsCharacter, phase));
        u64 signal, into;
        if (a != 0 && ph == phase) {
            signal = b;
            into = a;
        } else {
            phase = ph;
            signal = CallA(At::NewJobGroup);
            into = b;
        }
        const u64 entry = GroupEntry(signal);
        if (entry != 0) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(entry + offsetof(JobGroup, waiting))).fetch_add(1);
        }
        struct alignas(8) Description {
            u64 function;
            u32 zero, pad;
            u64 entry, zero2;
        } description{Global(At::CharacterPostJob), 0, 0, entry, 0};
        const u32 dt = R<u32>(p + offsetof(PhysicsManager, step_time));
        const u64 job = CallA(At::NewJob, reinterpret_cast<u64>(&description));
        W<u64>(job + offsetof(JobRecord, group_id), 0);
        W<u64>(job + offsetof(JobRecord, payload_functions), Global(At::CharacterStepJobFunctions));
        W<u64>(job + offsetof(CharacterJob, character), ch);
        W<u32>(job + offsetof(CharacterJob, step_time), dt);
        const u64 owner = R<u64>(job + offsetof(JobRecord, group));
        W<u64>(job + offsetof(JobRecord, group_id), owner != 0 ? (u64{R<u32>(owner + offsetof(JobGroup, generation))} << 32) | R<u32>(owner + offsetof(JobGroup, index)) : 0);
        u64 handle = job;
        CallA(At::SubmitJob, into, reinterpret_cast<u64>(&handle));
        SubmitJob(job);
        if (entry != 0) {
            CallA(At::ReleaseGroup, R<u64>(Global(At::JobSystem)), entry);
        }
        a = into;
        b = signal;
    }
    if (const u64 e = GroupEntry(first); e != 0) {
        CallA(At::ReleaseGroup, R<u64>(Global(At::JobSystem)), e);
    }
}
/// Task:PhysicsCharacterColliderFeedback: every character of the manager told the step time (virtual + 0x60).
void ColliderFeedback() {
    const u64 p = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
    const u32 n = R<u32>(p + offsetof(PhysicsManager, characters.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 ch = R<u64>(R<u64>(p + offsetof(PhysicsManager, characters.data)) + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(ch, offsetof(PhysicsCharacterFunctions, after_step)))(ch, R<float>(p + offsetof(PhysicsManager, step_time)));
    }
}
/// A ragdoll's owner (+ 0x28) is an object of the class HolderClass (its class chain from + 0x18), active (+ 0x24 bit 0), and the
/// ragdoll has a body (+ 0x34, + 0x38).
bool RagdollLive(u64 r, u64 o) {
    if (o == 0) {
        return false;
    }
    const u64 target = R<u64>(Global(At::HolderClass));
    u64 c = R<u64>(o + offsetof(SceneNode, class_record));
    while (c != target) {
        c = R<u64>(c);
        if (c == 0) {
            return false;
        }
    }
    return (R<u8>(o + offsetof(SceneNode, state_flags)) & 1) != 0 && R<u32>(r + offsetof(Ragdoll, body_marks)) != 0 && R<u32>(r + offsetof(Ragdoll, body_marks[1])) != 0;
}
/// The engine's "time moves" test (|dt| >= 1e-05, Number1EMinus05_21 / d8 / dc); not a number counts as still.
bool Moving(float dt) {
    return std::fabs(dt) >= R<float>(Global(At::Number1EMinus05_21));
}
/// Task:RagdollStart: under the ragdoll list lock (App + 0xc0, list + 8): finished ragdolls (only the list holds them,
/// + 0x16 bit 1) dropped from the back; then the list sorted (CompareRagdolls) and each live one started (virtual + 0x48: owner, step time).
void RagdollStart() {
    const u64 m = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, ragdoll_manager));
    const u64 list = m + offsetof(RagdollManager, ragdolls);
    ArrayLock(list);
    for (s32 i = static_cast<s32>(R<u32>(m + offsetof(RagdollManager, ragdolls.count))) - 1; i >= 0; --i) {
        const u64 r = R<u64>(R<u64>(list) + 8ll * i);
        if (R<u32>(r + offsetof(Ragdoll, references)) != 1 || (R<u8>(r + offsetof(Ragdoll, state_bits)) & 2) == 0) {
            continue;
        }
        const u64 slot = R<u64>(list) + 8ull * static_cast<u32>(i);
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
        const u64 at = R<u64>(m + offsetof(RagdollManager, ragdolls.data)) + 8ull * static_cast<u32>(i);
        CallA(At::Memmove, at, ItemAt<u64>(at, 1), u64{static_cast<u32>((R<u32>(m + offsetof(RagdollManager, ragdolls.count)) - static_cast<u32>(i)) * 8 - 8)});
        W<u32>(m + offsetof(RagdollManager, ragdolls.count), R<u32>(m + offsetof(RagdollManager, ragdolls.count)) - 1);
    }
    ArrayUnlock(list);
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    ArrayLock(list);
    u32 n = R<u32>(m + offsetof(RagdollManager, ragdolls.count));
    if (n >= 2) {
        CallA(At::Sort, R<u64>(m + offsetof(RagdollManager, ragdolls.data)), u64{n}, u64{8}, Global(At::CompareRagdolls));
        n = R<u32>(m + offsetof(RagdollManager, ragdolls.count));
    }
    for (u32 i = 0; i < n; ++i) {
        const u64 r = R<u64>(R<u64>(list) + 8ll * static_cast<s32>(i));
        if ((R<u8>(r + offsetof(Ragdoll, hold_bits)) & 1) != 0 || !Moving(dt)) {
            continue;
        }
        const u64 o = R<u64>(r + offsetof(Ragdoll, owner));
        if (!RagdollLive(r, o)) {
            continue;
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(r, offsetof(RagdollFunctions, update)))(r, o, dt);
        n = R<u32>(m + offsetof(RagdollManager, ragdolls.count));
    }
    ArrayUnlock(list);
}
/// Task:RagdollPrePhysics: under the list lock, each live ragdoll not held (+ 0x44 bit 1; for
/// post bit 2 and + 0x3c) told the step time (virtual + 0x50 / + 0x58).
void RagdollStep(bool post) {
    const u64 m = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, ragdoll_manager));
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    const u64 list = m + offsetof(RagdollManager, ragdolls);
    ArrayLock(list);
    u32 n = R<u32>(m + offsetof(RagdollManager, ragdolls.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 r = R<u64>(R<u64>(list) + 8ll * static_cast<s32>(i));
        if ((R<u8>(r + offsetof(Ragdoll, hold_bits)) & (post ? 4 : 2)) != 0 || (post && R<u32>(r + offsetof(Ragdoll, skip_post)) != 0) || !Moving(dt)) {
            continue;
        }
        const u64 o = R<u64>(r + offsetof(Ragdoll, owner));
        if (!RagdollLive(r, o)) {
            continue;
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(r, post ? offsetof(RagdollFunctions, after_step) : offsetof(RagdollFunctions, before_step)))(r, o, dt); // the owner too (rsi)
        n = R<u32>(m + offsetof(RagdollManager, ragdolls.count));
    }
    ArrayUnlock(list);
}
std::atomic<u64> phase_runs{0}, character_runs{0}, ragdoll_runs{0};
/// result: the hooked function's return value (the engine's lock-guarded tasks return their unlock's old value, 1).
template <class F>
u64 Own(std::atomic<u64>& counter, F f, u64 result = 0) {
    f();
    counter.fetch_add(1, std::memory_order_relaxed);
    return Handled | result;
}
u64 PS4_SYSV_ABI BeginPhase0Hook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own(phase_runs, [p] { BeginPhase0(p); });
}
u64 PS4_SYSV_ABI EndPhase0Hook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own(phase_runs, [p] { EndPhase0(p); });
}
u64 PS4_SYSV_ABI CharacterPostHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own(character_runs, [p] { CharacterPost(p); });
}
u64 PS4_SYSV_ABI ColliderFeedbackHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(character_runs, [] { ColliderFeedback(); });
}
u64 PS4_SYSV_ABI RagdollStartHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(ragdoll_runs, [] { RagdollStart(); }, 1);
}
u64 PS4_SYSV_ABI RagdollPreHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(ragdoll_runs, [] { RagdollStep(false); }, 1);
}
u64 PS4_SYSV_ABI RagdollPostHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(ragdoll_runs, [] { RagdollStep(true); }, 1);
}

// ----- part 3: the penetration solver and the delayed ragdoll step (the post-physics block, Game) -----
u64 PostBlock(u32 at) {
    return R<u64>(R<u64>(Global(At::Game)) + at);
}
/// Task:RBPenetrationSolverPreProcess: the solver (+ 0x120): pending entries (+ 0x28) moved into its list (+ 0x10,
/// PenetrationErase each, then PenetrationPendingClear), entries without a body (+ 0x30 == 0) dropped from the back (the last moved in), then each entry
/// with an owner (+ 0x28) and + 0x34 refreshed (owner virtual + 0x38, + 0x40 = owner + 0x140, + 0x50 = owner + 0x120, + 0x60 = 1),
/// else + 0x60 = 0.
void PenetrationPre() {
    const u64 s = PostBlock(offsetof(GameState, penetration_solver));
    ArrayLock(s + offsetof(PenetrationSolver, pending));
    {
        const u32 n = R<u32>(s + offsetof(PenetrationSolver, pending.count));
        u64 at = R<u64>(s + offsetof(PenetrationSolver, pending.data));
        for (u32 i = 0; i < n; ++i, at += 8) {
            CallA(At::PenetrationErase, s + offsetof(PenetrationSolver, entries), at);
        }
    }
    CallA(At::PenetrationPendingClear, s + offsetof(PenetrationSolver, pending));
    ArrayUnlock(s + offsetof(PenetrationSolver, pending));
    ArrayLock(s + offsetof(PenetrationSolver, entries));
    for (s32 i = static_cast<s32>(R<u32>(s + offsetof(PenetrationSolver, entries.count))) - 1; i >= 0; --i) {
        if (R<u32>(R<u64>(R<u64>(s + offsetof(PenetrationSolver, entries.data)) + 8ull * static_cast<u32>(i)) + offsetof(PenetrationEntry, has_body)) != 0) {
            continue;
        }
        const u32 count = R<u32>(s + offsetof(PenetrationSolver, entries.count));
        if (static_cast<u32>(i) < count - 1) {
            const u64 data = R<u64>(s + offsetof(PenetrationSolver, entries.data));
            const u64 slot = data + 8ull * static_cast<u32>(i);
            const u64 last = R<u64>(data + 8ull * (count - 1));
            const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(last);
            if (last != old) {
                if (last != 0 && R<u32>(last + offsetof(PenetrationEntry, references)) != 0xdeadc0deu) {
                    std::atomic_ref<u32>(*reinterpret_cast<u32*>(last + offsetof(PenetrationEntry, references))).fetch_add(1);
                }
                Release(old);
            }
        }
        const u64 last_slot = R<u64>(s + offsetof(PenetrationSolver, entries.data)) + 8ull * (R<u32>(s + offsetof(PenetrationSolver, entries.count)) - 1);
        if (const u64 o = R<u64>(last_slot); o != 0) {
            W<u64>(last_slot, 0);
            Release(o);
        }
        W<u32>(s + offsetof(PenetrationSolver, entries.count), R<u32>(s + offsetof(PenetrationSolver, entries.count)) - 1);
    }
    for (u32 i = 0; i < R<u32>(s + offsetof(PenetrationSolver, entries.count)); ++i) {
        const u64 e = R<u64>(R<u64>(s + offsetof(PenetrationSolver, entries.data)) + 8ll * static_cast<s32>(i));
        const u64 b = R<u64>(e + offsetof(PenetrationEntry, node));
        if (b == 0 || R<u32>(e + offsetof(PenetrationEntry, wants_refresh)) == 0) {
            W<u32>(e + offsetof(PenetrationEntry, ready), 0);
            continue;
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(b, offsetof(SceneNodeFunctions, placement_changed)))(b);
        std::memcpy(reinterpret_cast<void*>(e + offsetof(PenetrationEntry, rotation)), reinterpret_cast<const void*>(b + offsetof(SceneNode, rotation)), 0x10);
        std::memcpy(reinterpret_cast<void*>(e + offsetof(PenetrationEntry, position)), reinterpret_cast<const void*>(b + offsetof(SceneNode, position)), 0x10);
        W<u32>(e + offsetof(PenetrationEntry, ready), 1);
    }
    ArrayUnlock(s + offsetof(PenetrationSolver, entries));
}
/// Task:RBPenetrationSolverPostProcess: each solver entry resolved (PenetrationEntryStep) under the list lock.
void PenetrationPost() {
    const u64 s = PostBlock(offsetof(GameState, penetration_solver));
    ArrayLock(s + offsetof(PenetrationSolver, entries));
    for (u32 i = 0; i < R<u32>(s + offsetof(PenetrationSolver, entries.count)); ++i) {
        CallA(At::PenetrationEntryStep, R<u64>(R<u64>(s + offsetof(PenetrationSolver, entries.data)) + 8ll * static_cast<s32>(i)));
    }
    ArrayUnlock(s + offsetof(PenetrationSolver, entries));
}
/// A plain spin lock word (0 -> 1), the engine's 100 us timer waits replaced by pauses / yields.
void SpinLock(u64 at) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(at));
    u32 tries = 0;
    for (;;) {
        u32 expected = 0;
        if (lock.compare_exchange_strong(expected, 1)) {
            return;
        }
        Backoff(tries);
    }
}
void SpinUnlock(u64 at) {
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(at)).compare_exchange_strong(held, 0);
}
/// Task:DelayRagdollPostPhysicsTick: when its step time (+ 0x24) moves, under its lock (+ 0x38) each live ragdoll of its
/// list (+ 0xa0) not held (+ 0x44 bit 2) told the post-physics step late (virtual + 0x58: owner, step time).
void DelayRagdollPost() {
    const u64 d = PostBlock(offsetof(GameState, delayed_tasks));
    if (!Moving(R<float>(d + offsetof(DelayedTasks, step_time)))) {
        return;
    }
    SpinLock(d + offsetof(DelayedTasks, tasks_lock));
    u32 n = R<u32>(d + offsetof(DelayedTasks, ragdolls.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 r = R<u64>(R<u64>(d + offsetof(DelayedTasks, ragdolls.data)) + 8ll * static_cast<s32>(i));
        if ((R<u8>(r + offsetof(Ragdoll, hold_bits)) & 4) != 0 || !Moving(R<float>(d + offsetof(DelayedTasks, step_time)))) {
            continue;
        }
        const u64 o = R<u64>(r + offsetof(Ragdoll, owner));
        if (!RagdollLive(r, o)) {
            continue;
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(r, offsetof(RagdollFunctions, after_step)))(r, o, R<float>(d + offsetof(DelayedTasks, step_time)));
        n = R<u32>(d + offsetof(DelayedTasks, ragdolls.count));
    }
    SpinUnlock(d + offsetof(DelayedTasks, tasks_lock));
}
std::atomic<u64> solver_runs{0}, delay_runs{0};
u64 PS4_SYSV_ABI PenetrationPreHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(solver_runs, [] { PenetrationPre(); }, 1);
}
u64 PS4_SYSV_ABI PenetrationPostHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(solver_runs, [] { PenetrationPost(); }, 1);
}
u64 PS4_SYSV_ABI DelayRagdollPostHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own(delay_runs, [] { DelayRagdollPost(); });
}

// ----- part 4: the watch tick -----
// Watch entries are linked into intrusive lists: + 0x38 the next entry, + 0x40 the slot that points at this one (a list head or the
// previous entry's + 0x38). Heads: + 0x20 (entries to (re)file), + 0x28 (entries to drop), + 0x30 (watched); + 0x38 the watched array.
void Unlink(u64 e, u32 link = offsetof(BodyGroup, link)) {
    const u64 next = R<u64>(e + link);
    if (next != 0) {
        W<u64>(next + link + offsetof(ListLink, previous_slot), R<u64>(e + link + offsetof(ListLink, previous_slot)));
    }
    if (const u64 slot = R<u64>(e + link + offsetof(ListLink, previous_slot)); slot != 0) {
        W<u64>(slot, R<u64>(e + link));
    }
    W<u64>(e + link, 0);
    W<u64>(e + link + offsetof(ListLink, previous_slot), 0);
}
void LinkFront(u64 head, u64 e, u32 link = offsetof(BodyGroup, link)) {
    u64 first = 0;
    if (R<u64>(head) != 0) {
        W<u64>(R<u64>(head) + link + offsetof(ListLink, previous_slot), e + link);
        first = R<u64>(head);
    }
    W<u64>(e + link, first);
    W<u64>(e + link + offsetof(ListLink, previous_slot), head);
    W<u64>(head, e);
}
/// The watched array (+ 0x38, count + 0x40, capacity + 0x44, allocator + 0x48) grown the engine's way and the entry appended.
void ArrayAppend(u64 a, u64 e) {
    const u32 n = R<u32>(a + offsetof(GameArray, count));
    const u32 next = n + 1;
    W<u32>(a + offsetof(GameArray, count), next);
    if (R<u32>(a + offsetof(GameArray, capacity)) < next) {
        u32 cap = std::min((next >> 1) + 1, 0x80000u) + next;
        if (cap >= 0x1fffffffu) {
            cap = 0x1fffffff;
        }
        W<u32>(a + offsetof(GameArray, capacity), cap);
        const u64 data = R<u64>(a);
        u64 block;
        if (data != 0) {
            const u64 owner = AllocatorOf(data);
            block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32)>(Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, cap << 3, 8, 1);
        } else {
            const u64 alloc = AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
            block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(alloc, offsetof(AllocatorFunctions, allocate)))(alloc, cap << 3, 8, 1);
        }
        W<u64>(a, block);
    }
    W<u64>(R<u64>(a) + 8ull * n, e);
}
/// RBSnoopTick: under the watch mutex (+ 0x10) and the array lock (+ 0x38): entries to drop (+ 0x28) unlinked, released
/// when only the list held them, else watched (+ 0x30 and the array); under the spin lock + 0x54 entries to file (+ 0x20) go to drop when
/// only the list holds them, else watched; then watched entries only the array holds move to drop (the last array entry moved in);
/// + 0x50 = the watched count.
void SnoopTick(u64 s) {
    MutexLock(s + offsetof(BodyWatch, mutex));
    W<u32>(s + offsetof(BodyWatch, busy), 1);
    ArrayLock(s + offsetof(BodyWatch, groups));
    for (u64 e = R<u64>(s + offsetof(BodyWatch, to_drop)); e != 0;) {
        const u64 next = R<u64>(e + offsetof(BodyGroup, link.next));
        Unlink(e);
        if (R<u32>(e + offsetof(BodyGroup, references)) == 1) {
            if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(e + offsetof(BodyGroup, references))).fetch_sub(1) == 1) {
                if (ThreadDestroys()) {
                    std::atomic_ref<u32>(*reinterpret_cast<u32*>(e + offsetof(BodyGroup, references))).store(0xdeadc0deu);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(e, offsetof(ObjectFunctions, destroy)))(e);
                } else {
                    CallA(At::DeferredDelete, e);
                }
            }
        } else {
            LinkFront(s + offsetof(BodyWatch, kept), e);
            ArrayAppend(s + offsetof(BodyWatch, groups), e);
        }
        e = next;
    }
    SpinLock(s + offsetof(BodyWatch, file_lock));
    for (u64 e = R<u64>(s + offsetof(BodyWatch, to_file)); e != 0;) {
        const u64 next = R<u64>(e + offsetof(BodyGroup, link.next));
        Unlink(e);
        if (R<u32>(e + offsetof(BodyGroup, references)) == 1) {
            LinkFront(s + offsetof(BodyWatch, to_drop), e);
        } else {
            LinkFront(s + offsetof(BodyWatch, kept), e);
            ArrayAppend(s + offsetof(BodyWatch, groups), e);
        }
        e = next;
    }
    SpinUnlock(s + offsetof(BodyWatch, file_lock));
    u32 n = R<u32>(s + offsetof(BodyWatch, groups.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 e = R<u64>(R<u64>(s + offsetof(BodyWatch, groups.data)) + 8ll * static_cast<s32>(i));
        if (R<u32>(e + offsetof(BodyGroup, references)) != 1) {
            continue;
        }
        Unlink(e);
        LinkFront(s + offsetof(BodyWatch, to_drop), e);
        const u32 count = R<u32>(s + offsetof(BodyWatch, groups.count));
        if (count - 1 > i) {
            W<u64>(R<u64>(s + offsetof(BodyWatch, groups.data)) + 8ull * i, R<u64>(R<u64>(s + offsetof(BodyWatch, groups.data)) + 8ull * (count - 1)));
        }
        W<u32>(s + offsetof(BodyWatch, groups.count), count - 1);
        --n;
        --i;
    }
    W<u32>(s + offsetof(BodyWatch, group_count), R<u32>(s + offsetof(BodyWatch, groups.count)));
    ArrayUnlock(s + offsetof(BodyWatch, groups));
    W<u32>(s + offsetof(BodyWatch, busy), 0);
    MutexUnlock(s + offsetof(BodyWatch, mutex));
}
std::atomic<u64> tick_runs{0};
u64 PS4_SYSV_ABI SnoopTickHook(u64 s, u64, u64, u64, u64, u64, u64, u64) {
    return Own(tick_runs, [s] { SnoopTick(s); });
}

// ----- part 5: the character pre-step -----
/// A character shape taken out of its group (shape + 0x10: array, the shape's index + 8): the last moved into its place (its index
/// fixed), under the group's lock (LockShapeGroup / + 0x14); then the shape handed to the character world (manager + 0x370, virtual + 0x80).
void ShapeRemove(u64 shape, u64 world, u64 group_lock = At::LockShapeGroup, u32 method = offsetof(WorldMakerFunctions, remove)) {
    const u64 group = R<u64>(shape + offsetof(GroupedShape, group));
    CallA(group_lock, group);
    s32 count = R<s32>(group + offsetof(GameArray, count));
    const u32 index = R<u32>(shape + offsetof(GroupedShape, index));
    const u32 last = static_cast<u32>(count) - 1;
    if (index < last) {
        W<u64>(R<u64>(group) + 8ull * index, R<u64>(R<u64>(group) + 8ull * last));
        count = R<s32>(group + offsetof(GameArray, count));
    }
    W<s32>(group + offsetof(GameArray, count), count - 1);
    if (static_cast<s32>(index) < static_cast<s32>(last)) {
        W<u32>(R<u64>(R<u64>(group) + 8ll * static_cast<s32>(index)) + offsetof(GroupedShape, index), index);
    }
    ArrayUnlock(group);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(world, method))(world, shape);
}
/// The last reference of a counted object dropped the engine's way (no 0xdeadc0de check before the decrement).
void DropLast(u64 o) {
    if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(o + offsetof(CountedObject, references))).fetch_sub(1) != 1) {
        return;
    }
    if (ThreadDestroys()) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(o + offsetof(CountedObject, references))).store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, offsetof(ObjectFunctions, destroy)))(o);
    } else {
        CallA(At::DeferredDelete, o);
    }
}
/// PhysicsCharacterPreProc: under the manager's frame (no world check) and its character array lock (+ 0x80): characters to
/// drop (+ 0x70) whose last holder is the list leave (their shape + 0x48 detached and removed) and are released, the others are kept
/// (+ 0x78, the array, the manager's character list + 0x3c8); under the spin lock + 0x9c characters to file (+ 0x68) go to drop or kept;
/// kept characters only the array holds move to drop (out of the array and the character list); + 0x98 = the count; then shapes with no
/// body (+ 0x20) of + 0x2a0 removed, the character list sorted (CompareCharacters) and each character stepped (+ 0xd8 = + 0xd4, virtual + 0x58).
void CharacterPre(u64 p) {
    _mm_setcsr(_mm_getcsr() | 0x8000);
    const u64 tcb = GuestTcb();
    u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
    if (saved == 0) {
        saved = R<u64>(Global(At::Allocators));
        W<u64>(ThreadAllocatorPlace(tcb), saved);
    }
    W<u64>(ThreadAllocatorPlace(tcb), R<u64>(p + offsetof(PhysicsManager, allocator)));
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(p + offsetof(PhysicsManager, lock_owner)) != self) {
        MutexLock(p + offsetof(PhysicsManager, mutex));
        W<u64>(p + offsetof(PhysicsManager, lock_owner), self);
    }
    W<u32>(p + offsetof(PhysicsManager, lock_depth), R<u32>(p + offsetof(PhysicsManager, lock_depth)) + 1);
    CallA(At::SettleCharacterRoster, p + offsetof(PhysicsManager, rosters[1].entries));
    const auto keep = [p](u64 c) {
        LinkFront(p + offsetof(PhysicsManager, rosters[1].kept), c);
        ArrayAppend(p + offsetof(PhysicsManager, rosters[1].entries), c);
        ArrayAppend(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager)) + offsetof(PhysicsManager, characters), c);
    };
    for (u64 c = R<u64>(p + offsetof(PhysicsManager, rosters[1].to_drop)); c != 0;) {
        const u64 next = R<u64>(c + offsetof(PhysicsCharacter, link.next));
        Unlink(c);
        if (R<u32>(c + offsetof(PhysicsCharacter, references)) == 1) {
            bool release = true;
            if (const u64 shape = R<u64>(c + offsetof(PhysicsCharacter, shape)); shape != 0) {
                if (const u64 body = R<u64>(shape + offsetof(GroupedShape, character)); body != 0) {
                    W<u64>(body + offsetof(PhysicsCharacter, shape), 0);
                    W<u64>(shape + offsetof(GroupedShape, character), 0);
                }
                ShapeRemove(shape, R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager)) + offsetof(PhysicsManager, world_maker)));
                release = R<u32>(c + offsetof(PhysicsCharacter, references)) != 0xdeadc0deu;
            }
            if (release) {
                DropLast(c);
            }
        } else {
            keep(c);
        }
        c = next;
    }
    SpinLock(p + offsetof(PhysicsManager, rosters[1].file_lock));
    for (u64 c = R<u64>(p + offsetof(PhysicsManager, rosters[1].to_file)); c != 0;) {
        const u64 next = R<u64>(c + offsetof(PhysicsCharacter, link.next));
        Unlink(c);
        if (R<u32>(c + offsetof(PhysicsCharacter, references)) == 1) {
            LinkFront(p + offsetof(PhysicsManager, rosters[1].to_drop), c);
        } else {
            keep(c);
        }
        c = next;
    }
    SpinUnlock(p + offsetof(PhysicsManager, rosters[1].file_lock));
    u32 n = R<u32>(p + offsetof(PhysicsManager, rosters[1].entries.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 c = R<u64>(R<u64>(p + offsetof(PhysicsManager, rosters[1].entries.data)) + 8ll * static_cast<s32>(i));
        if (R<u32>(c + offsetof(PhysicsCharacter, references)) != 1) {
            continue;
        }
        Unlink(c);
        LinkFront(p + offsetof(PhysicsManager, rosters[1].to_drop), c);
        const u32 count = R<u32>(p + offsetof(PhysicsManager, rosters[1].entries.count));
        if (count - 1 > i) {
            W<u64>(R<u64>(p + offsetof(PhysicsManager, rosters[1].entries.data)) + 8ull * i, R<u64>(R<u64>(p + offsetof(PhysicsManager, rosters[1].entries.data)) + 8ull * (count - 1)));
        }
        W<u32>(p + offsetof(PhysicsManager, rosters[1].entries.count), R<u32>(p + offsetof(PhysicsManager, rosters[1].entries.count)) - 1);
        const u64 m = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
        u32 mc = R<u32>(m + offsetof(PhysicsManager, characters.count));
        u32 at = 0xffffffffu;
        for (u32 k = 0; k < mc; ++k) {
            if (R<u64>(R<u64>(m + offsetof(PhysicsManager, characters.data)) + 8ull * k) == c) {
                at = k;
                break;
            }
        }
        if (mc - 1 > at) {
            W<u64>(R<u64>(m + offsetof(PhysicsManager, characters.data)) + 8ull * at, R<u64>(R<u64>(m + offsetof(PhysicsManager, characters.data)) + 8ull * (mc - 1)));
            mc = R<u32>(m + offsetof(PhysicsManager, characters.count));
        }
        W<u32>(m + offsetof(PhysicsManager, characters.count), mc - 1);
        --n;
        --i;
    }
    W<u32>(p + offsetof(PhysicsManager, rosters[1].entry_count), R<u32>(p + offsetof(PhysicsManager, rosters[1].entries.count)));
    ArrayUnlock(p + offsetof(PhysicsManager, rosters[1].entries));
    const s32 shapes = R<s32>(p + offsetof(PhysicsManager, character_shapes.count));
    for (s32 i = 0; i < shapes; ++i) {
        const u64 shape = R<u64>(R<u64>(p + offsetof(PhysicsManager, character_shapes.data)) + 8ll * i);
        if (R<u64>(shape + offsetof(GroupedShape, character)) == 0) {
            ShapeRemove(shape, R<u64>(p + offsetof(PhysicsManager, world_maker)));
        }
    }
    const u32 chars = R<u32>(p + offsetof(PhysicsManager, characters.count));
    if (chars >= 2) {
        CallA(At::Sort, R<u64>(p + offsetof(PhysicsManager, characters.data)), u64{chars}, u64{8}, Global(At::CompareCharacters));
    }
    for (u32 i = 0; i < chars; ++i) {
        const u64 c = R<u64>(R<u64>(p + offsetof(PhysicsManager, characters.data)) + 8ll * static_cast<s32>(i));
        W<u32>(c + offsetof(PhysicsCharacter, phase), R<u32>(c + offsetof(PhysicsCharacter, next_phase)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(c, offsetof(PhysicsCharacterFunctions, step)))(c, R<float>(p + offsetof(PhysicsManager, step_time)));
    }
    W<u32>(p + offsetof(PhysicsManager, lock_depth), R<u32>(p + offsetof(PhysicsManager, lock_depth)) - 1);
    if (R<u32>(p + offsetof(PhysicsManager, lock_depth)) == 0) {
        W<u64>(p + offsetof(PhysicsManager, lock_owner), 0);
        MutexUnlock(p + offsetof(PhysicsManager, mutex));
    }
    W<u64>(ThreadAllocatorPlace(tcb), saved);
}
std::atomic<u64> char_pre_runs{0};
u64 PS4_SYSV_ABI CharacterPreHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own(char_pre_runs, [p] { CharacterPre(p); });
}

// ----- part 6: the physics start step -----
/// One of the manager's four rosters at `base`: + 0 entries to file, + 8 entries to drop, + 0x10 kept entries, + 0x18 the kept array
/// (its lock taken by `array_lock`, released at + 0x14), + 0x30 the count copy, + 0x34 the spin lock of the file list. Entries link at
/// + 0x28 / + 0x30. Entries to drop whose last holder is the list leave: their shape (`shape_at`, 0 = none) detached from its back
/// object (shape + `back_at`, whose `shape_at` is cleared), taken out of its group (`group_lock`) and handed to the world (virtual
/// `method`), then released; the others are kept. Entries to file go to drop (last holder) or kept; kept entries only the array holds
/// move to drop.
void Roster(u64 p, u32 base, u64 array_lock, u32 shape_at, u32 back_at, u64 group_lock, u32 method) {
    const u64 file = p + base, drop = p + base + offsetof(PhysicsRoster, to_drop), kept = p + base + offsetof(PhysicsRoster, kept), array = p + base + offsetof(PhysicsRoster, entries);
    CallA(array_lock, array);
    const auto keep = [&](u64 e) {
        LinkFront(kept, e, offsetof(RosterEntry, link));
        ArrayAppend(array, e);
    };
    for (u64 e = R<u64>(drop); e != 0;) {
        const u64 next = R<u64>(e + offsetof(RosterEntry, link.next));
        Unlink(e, offsetof(RosterEntry, link));
        if (R<u32>(e + offsetof(RosterEntry, references)) == 1) {
            bool release = true;
            if (const u64 s = shape_at != 0 ? R<u64>(e + shape_at) : 0; s != 0) {
                if (const u64 back = R<u64>(s + back_at); back != 0) {
                    W<u64>(back + shape_at, 0);
                    W<u64>(s + back_at, 0);
                }
                ShapeRemove(s, R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager)) + offsetof(PhysicsManager, world_maker)), group_lock, method);
                release = R<u32>(e + offsetof(RosterEntry, references)) != 0xdeadc0deu;
            }
            if (release) {
                DropLast(e);
            }
        } else {
            keep(e);
        }
        e = next;
    }
    SpinLock(p + base + offsetof(PhysicsRoster, file_lock));
    for (u64 e = R<u64>(file); e != 0;) {
        const u64 next = R<u64>(e + offsetof(RosterEntry, link.next));
        Unlink(e, offsetof(RosterEntry, link));
        if (R<u32>(e + offsetof(RosterEntry, references)) == 1) {
            LinkFront(drop, e, offsetof(RosterEntry, link));
        } else {
            keep(e);
        }
        e = next;
    }
    SpinUnlock(p + base + offsetof(PhysicsRoster, file_lock));
    u32 n = R<u32>(array + offsetof(GameArray, count));
    for (u32 i = 0; i < n; ++i) {
        const u64 e = R<u64>(R<u64>(array) + 8ll * static_cast<s32>(i));
        if (R<u32>(e + offsetof(RosterEntry, references)) != 1) {
            continue;
        }
        Unlink(e, offsetof(RosterEntry, link));
        LinkFront(drop, e, offsetof(RosterEntry, link));
        const u32 count = R<u32>(array + offsetof(GameArray, count));
        if (count - 1 > i) {
            W<u64>(R<u64>(array) + 8ull * i, R<u64>(R<u64>(array) + 8ull * (count - 1)));
        }
        W<u32>(array + offsetof(GameArray, count), R<u32>(array + offsetof(GameArray, count)) - 1);
        --n;
        --i;
    }
    W<u32>(p + base + offsetof(PhysicsRoster, entry_count), R<u32>(array + offsetof(GameArray, count)));
    ArrayUnlock(array);
}
/// A walk run by the engine's range function (context: vtable, 0, holder, array, range, counter; the range passed apart).
struct alignas(8) RangeContext {
    u64 vtable, zero, holder, array;
    u32 lo, hi;
    u64 counter;
};
void SpreadRange(u64 range, u64 job, u64 vtable, u64 holder, u64 array, u32 n) {
    RangeContext context{Global(vtable), 0, holder, array, 0, 0, 0};
    Spread(job, vtable, holder, array, n, [&](u32 lo, u32 hi) {
        CallA(range, reinterpret_cast<u64>(&context), u64{lo}, u64{hi});
    });
}
/// PhysicsBegin: under the manager's frame, the world swapped when its source
/// changed (the source's last holder dropped; a world with no bodies + 0x20 removed, virtual + 0x80; a new one made from the source,
/// virtual + 0x78); with a world, the four rosters (bodies + 0x180, + 0x228, + 0x1b8, + 0x1f0) settled with the engine's list steps
/// between them, then eight walks over the manager's arrays (two through WalkRosterFour), and the manager's own begin (virtual + 0x50).
void PhysicsBegin(u64 p) {
    _mm_setcsr(_mm_getcsr() | 0x8000);
    W<u32>(p + offsetof(PhysicsManager, phases_done), 0);
    const u64 tcb = GuestTcb();
    u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
    if (saved == 0) {
        saved = R<u64>(Global(At::Allocators));
        W<u64>(ThreadAllocatorPlace(tcb), saved);
    }
    W<u64>(ThreadAllocatorPlace(tcb), R<u64>(p + offsetof(PhysicsManager, allocator)));
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(p + offsetof(PhysicsManager, lock_owner)) != self) {
        MutexLock(p + offsetof(PhysicsManager, mutex));
        W<u64>(p + offsetof(PhysicsManager, lock_owner), self);
    }
    W<u32>(p + offsetof(PhysicsManager, lock_depth), R<u32>(p + offsetof(PhysicsManager, lock_depth)) + 1);
    W<u32>(p + offsetof(PhysicsManager, in_step), 1);
    const u64 worlds = R<u64>(p + offsetof(PhysicsManager, world_maker));
    if (const u64 d = R<u64>(p + offsetof(PhysicsManager, world_source)); d != 0 && R<u32>(d + offsetof(WorldSource, references)) == 1) {
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(p + offsetof(PhysicsManager, world_source))).exchange(0));
    }
    bool body = true;
    if (const u64 w = R<u64>(p + offsetof(PhysicsManager, world)); w == 0 || R<u64>(w + offsetof(PhysicsWorld, bodies)) == 0) {
        if (w != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(worlds, offsetof(WorldMakerFunctions, remove)))(worlds, w);
            W<u64>(p + offsetof(PhysicsManager, world), 0);
        }
        u64 made = 0;
        if (const u64 d = R<u64>(p + offsetof(PhysicsManager, world_source)); d != 0) {
            made = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(worlds, offsetof(WorldMakerFunctions, make_world)))(worlds, d, 0);
        }
        if (made == 0) {
            body = false;
        } else {
            W<u64>(p + offsetof(PhysicsManager, world), made);
            W<u32>(R<u64>(p + offsetof(PhysicsManager, world_source)) + offsetof(WorldSource, to_make), 0);
        }
    }
    if (body) {
        Roster(p, offsetof(PhysicsManager, rosters[6]), At::RosterSixRemove, offsetof(RosterSixEntry, shape), offsetof(RosterSixShape, owner), At::RosterSixAdd, offsetof(WorldMakerFunctions, remove_roster_six_shape));
        CallA(At::SettleRosterFive, p + offsetof(PhysicsManager, rosters[5]));
        CallA(At::SettleRosterFive, p + offsetof(PhysicsManager, rosters[4]));
        CallA(At::SettleRosterZero, p + offsetof(PhysicsManager, rosters));
        Roster(p, offsetof(PhysicsManager, rosters[9]), At::RosterNineRemove, 0, 0, 0, 0);
        CallA(At::SettleRosterZero, p + offsetof(PhysicsManager, rosters[2]));
        CallA(At::SettleRosterZero, p + offsetof(PhysicsManager, rosters[3]));
        Roster(p, offsetof(PhysicsManager, rosters[7]), At::RosterSevenRemove, offsetof(PhysicsCharacter, shape), offsetof(GroupedShape, character), At::RosterSevenAdd, offsetof(WorldMakerFunctions, remove_roster_seven_shape));
        Roster(p, offsetof(PhysicsManager, rosters[8]), At::RosterEightRemove, offsetof(RosterEightEntry, shape), offsetof(RosterEightShape, owner), At::RosterEightAdd, offsetof(WorldMakerFunctions, remove_roster_eight_shape));
        u64 holder = p;
        const u64 h = reinterpret_cast<u64>(&holder);
        SpreadRange(At::SpreadBodiesRange, At::SpreadBodiesOne, At::BeginRosterZeroJobFunctions, h, p + offsetof(PhysicsManager, rosters[0].entries), R<u32>(p + offsetof(PhysicsManager, rosters[0].entries.count)));
        Spread(At::SpreadRosterNinePart, At::RosterNineJobFunctions, h, p + offsetof(PhysicsManager, rosters[9].entries), R<u32>(p + offsetof(PhysicsManager, rosters[9].entries.count)), [p](u32 lo, u32 hi) {
            for (u32 i = lo; i < hi; ++i) {
                const u64 e = R<u64>(R<u64>(p + offsetof(PhysicsManager, rosters[9].entries.data)) + 8ll * static_cast<s32>(i));
                W<u32>(e + offsetof(RosterEntry, step_marks), (R<u32>(e + offsetof(RosterEntry, step_marks)) * 2) & 2);
            }
        });
        CallA(At::WalkRosterFour, h, p + offsetof(PhysicsManager, rosters[4].entries));
        CallA(At::WalkRosterFour, h, p + offsetof(PhysicsManager, rosters[5].entries));
        SpreadRange(At::SpreadThirdRange, At::SpreadThirdOne, At::RosterZeroJobFunctions, h, p + offsetof(PhysicsManager, rosters[0].entries), R<u32>(p + offsetof(PhysicsManager, rosters[0].entries.count)));
        SpreadRange(At::SpreadFourthRange, At::SpreadFourthOne, At::RosterTwoJobFunctions, h, p + offsetof(PhysicsManager, rosters[2].entries), R<u32>(p + offsetof(PhysicsManager, rosters[2].entries.count)));
        SpreadRange(At::SpreadSecondRange, At::SpreadSecondOne, At::RosterSevenJobFunctions, h, p + offsetof(PhysicsManager, rosters[7].entries), R<u32>(p + offsetof(PhysicsManager, rosters[7].entries.count)));
        Spread(At::SpreadRosterEightPart, At::RosterEightJobFunctions, h, p + offsetof(PhysicsManager, rosters[8].entries), R<u32>(p + offsetof(PhysicsManager, rosters[8].entries.count)), [p](u32 lo, u32 hi) {
            for (u32 i = lo; i < hi; ++i) {
                const u64 e = R<u64>(R<u64>(p + offsetof(PhysicsManager, rosters[8].entries.data)) + 8ll * static_cast<s32>(i));
                if ((R<u8>(e + offsetof(RosterEntry, state_bits)) & 2) != 0 && (R<u8>(e + offsetof(RosterEntry, step_marks)) & 3) != 0) {
                    CallA(At::PhysicsEntryStep, p, e);
                }
            }
        });
        SpreadRange(At::SpreadFifthRange, At::SpreadFifthOne, At::RosterThreeJobFunctions, h, p + offsetof(PhysicsManager, rosters[3].entries), R<u32>(p + offsetof(PhysicsManager, rosters[3].entries.count)));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(p, offsetof(PhysicsManagerFunctions, begin_step)))(p);
    }
    W<u32>(p + offsetof(PhysicsManager, lock_depth), R<u32>(p + offsetof(PhysicsManager, lock_depth)) - 1);
    if (R<u32>(p + offsetof(PhysicsManager, lock_depth)) == 0) {
        W<u64>(p + offsetof(PhysicsManager, lock_owner), 0);
        MutexUnlock(p + offsetof(PhysicsManager, mutex));
    }
    W<u64>(ThreadAllocatorPlace(tcb), saved);
}
std::atomic<u64> begin_runs{0};
/// The task reads the step's return value: the engine leaves its thread block there.
u64 PS4_SYSV_ABI PhysicsBeginHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own(begin_runs, [p] { PhysicsBegin(p); }, GuestTcb());
}
} // namespace

u64 FindHandler(const char* name) {
    const std::string n = name;
    if (n == "phys_snoop_pre") {
        return reinterpret_cast<u64>(&SnoopPreHook);
    }
    if (n == "phys_snoop_post") {
        return reinterpret_cast<u64>(&SnoopPostHook);
    }
    if (n == "phys_update") {
        return reinterpret_cast<u64>(&UpdateHook);
    }
    if (n == "phys_end") {
        return reinterpret_cast<u64>(&EndHook);
    }
    if (n == "phys_begin_phase0") {
        return reinterpret_cast<u64>(&BeginPhase0Hook);
    }
    if (n == "phys_end_phase0") {
        return reinterpret_cast<u64>(&EndPhase0Hook);
    }
    if (n == "phys_char_post") {
        return reinterpret_cast<u64>(&CharacterPostHook);
    }
    if (n == "phys_collider_feedback") {
        return reinterpret_cast<u64>(&ColliderFeedbackHook);
    }
    if (n == "phys_ragdoll_start") {
        return reinterpret_cast<u64>(&RagdollStartHook);
    }
    if (n == "phys_ragdoll_pre") {
        return reinterpret_cast<u64>(&RagdollPreHook);
    }
    if (n == "phys_ragdoll_post") {
        return reinterpret_cast<u64>(&RagdollPostHook);
    }
    if (n == "phys_solver_pre") {
        return reinterpret_cast<u64>(&PenetrationPreHook);
    }
    if (n == "phys_solver_post") {
        return reinterpret_cast<u64>(&PenetrationPostHook);
    }
    if (n == "phys_delay_ragdoll") {
        return reinterpret_cast<u64>(&DelayRagdollPostHook);
    }
    if (n == "phys_snoop_tick") {
        return reinterpret_cast<u64>(&SnoopTickHook);
    }
    if (n == "phys_char_pre") {
        return reinterpret_cast<u64>(&CharacterPreHook);
    }
    if (n == "phys_begin") {
        return reinterpret_cast<u64>(&PhysicsBeginHook);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out;
    out["legacy"] = false;
    out["ours"] = {{"snoop_pre", snoop_pre_runs.load()}, {"snoop_post", snoop_post_runs.load()}, {"update", update_runs.load()}, {"end", end_runs.load()}};
    out["engine"] = 0;
    out["part2"] = {{"phases", phase_runs.load()}, {"character", character_runs.load()}, {"ragdoll", ragdoll_runs.load()}};
    out["part3"] = {{"solver", solver_runs.load()}, {"delay_ragdoll", delay_runs.load()}};
    out["part4"] = {{"snoop_tick", tick_runs.load()}};
    out["part5"] = {{"character_pre", char_pre_runs.load()}};
    out["part6"] = {{"begin", begin_runs.load()}};
    out["snoop_groups"] = snoop_groups.load();
    out["verify"] = {{"snoop", {snoop_checks.load(), snoop_diffs.load()}}};
    std::lock_guard lock{diff_mutex};
    out["first_diff"] = first_diff;
    return out;
}

} // namespace Core::NativePhysics
