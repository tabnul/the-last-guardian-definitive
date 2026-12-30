// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A15: see native_physics.h. Written from the engine's code (0x01dc7d00, 0x01dc7f80, 0x01db9040, 0x01db96a0).

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <immintrin.h>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/picks.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_physics.h"
#include "native/native_world.h"
#include "native/new_engine/engine.h"
#include "native/new_engine/havok_probe.h"
#include "native/new_engine/workers.h"

namespace Core::NativePhysics {
using namespace Core::NativeGuest;
namespace {

constexpr u64 Handled = 1ull << 63;

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_PHYSICS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool Listed(const char* env, const char* name) {
    const char* v = Core::Picks::EnvOnce(env);
    if (v == nullptr) {
        return false;
    }
    const std::string list = std::string(",") + v + ",";
    return list.find(std::string(",") + name + ",") != std::string::npos;
}
bool Off(const char* name) {
    return LegacyOn() || Listed("TLG_PHYSICS_OFF", name);
}
bool Verify(const char* name) {
    return Listed("TLG_PHYSICS_VERIFY", name);
}

std::atomic<u64> snoop_pre_runs{0}, snoop_post_runs{0}, update_runs{0}, end_runs{0}, engine_runs{0};
std::atomic<u64> snoop_checks{0}, snoop_diffs{0}, snoop_groups{0};
std::mutex diff_mutex;
std::string first_diff;

void MutexLock(u64 m) {
    CallA(NativeGuest::MutexLock, m);
}
void MutexUnlock(u64 m) {
    CallA(NativeGuest::MutexUnlock, m);
}

// ----- the rigid-body watch (App + 0xf78): groups (+ 0x38, count + 0x40) of bodies (+ 0x50 list, count + 0x58, lock + 0x64) -----
/// A group's bodies told a value under the group's list lock: + 0xb0 (changed ones marked + 0x20 bit 6) or + 0x58 (+ 0x20 bit 0).
void GroupSet(u64 g, u32 value, bool b0) {
    ArrayLock(g + 0x50);
    for (u32 i = 0; i < R<u32>(g + 0x58); ++i) {
        const u64 m = R<u64>(R<u64>(g + 0x50) + 8ull * i);
        if (b0) {
            if (R<u32>(m + 0xb0) != value) {
                W<u32>(m + 0xb0, value);
                W<u8>(m + 0x20, R<u8>(m + 0x20) | 0x40);
            }
        } else {
            W<u32>(m + 0x58, value);
            W<u8>(m + 0x20, R<u8>(m + 0x20) | 1);
        }
    }
    ArrayUnlock(g + 0x50);
}
/// 0x01dc7d00: per group, its request bits (+ 0x4c): 1 = start watching (bodies + 0xb0 = 0, bit 1 set), 4 = + 0xb0 = 0, 8 = + 0xb0 = 1,
/// 0x10 = + 0x58 = 1, 0x20 = + 0x58 = 0 (groups with bodies only).
void SnoopPre(u64 s) {
    MutexLock(s + 0x10);
    W<u32>(s + 0x18, 1);
    for (u32 i = 0; i < R<u32>(s + 0x40); ++i) {
        const u64 g = R<u64>(R<u64>(s + 0x38) + 8ull * i);
        u32 f = R<u32>(g + 0x4c);
        if ((f & 1) != 0) {
            W<u32>(g + 0x4c, f & ~1u);
            if (R<u32>(g + 0x48) != 0) {
                GroupSet(g, 0, true);
            }
            f = R<u32>(g + 0x4c) | 2;
            W<u32>(g + 0x4c, f);
        }
        if ((f & 4) != 0) {
            if (R<u32>(g + 0x48) != 0) {
                GroupSet(g, 0, true);
            }
            f = R<u32>(g + 0x4c);
        }
        if ((f & 8) != 0) {
            if (R<u32>(g + 0x48) != 0) {
                GroupSet(g, 1, true);
            }
            f = R<u32>(g + 0x4c);
        }
        if ((f & 0x10) != 0) {
            if (R<u32>(g + 0x48) != 0) {
                GroupSet(g, 1, false);
            }
            f = R<u32>(g + 0x4c);
        }
        if ((f & 0x20) != 0 && R<u32>(g + 0x48) != 0) {
            GroupSet(g, 0, false);
        }
    }
    W<u32>(s + 0x18, 0);
    MutexUnlock(s + 0x10);
}
/// 0x01dc7f80: groups that started watching (+ 0x4c bit 1) have it cleared and their bodies' + 0xb0 set to 1.
void SnoopPost(u64 s) {
    MutexLock(s + 0x10);
    W<u32>(s + 0x18, 1);
    for (u32 i = 0; i < R<u32>(s + 0x40); ++i) {
        const u64 g = R<u64>(R<u64>(s + 0x38) + 8ull * i);
        const u32 f = R<u32>(g + 0x4c);
        if ((f & 2) != 0) {
            W<u32>(g + 0x4c, f & ~2u);
            if (R<u32>(g + 0x48) != 0) {
                GroupSet(g, 1, true);
            }
        }
    }
    W<u32>(s + 0x18, 0);
    MutexUnlock(s + 0x10);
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
    for (u32 i = 0; i < R<u32>(s + 0x40); ++i) {
        const u64 g = R<u64>(R<u64>(s + 0x38) + 8ull * i);
        v.push_back({g + 0x4c, R<u32>(g + 0x4c), false});
        v.push_back({g + 0x64, R<u32>(g + 0x64), false});
        for (u32 k = 0; k < R<u32>(g + 0x58); ++k) {
            const u64 m = R<u64>(R<u64>(g + 0x50) + 8ull * k);
            v.push_back({m + 0x20, R<u8>(m + 0x20), true});
            v.push_back({m + 0x58, R<u32>(m + 0x58), false});
            v.push_back({m + 0xb0, R<u32>(m + 0xb0), false});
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
/// thread's (tcb - 0x40, put back after), its recursive lock (+ 0x330 mutex, + 0x338 owner, + 0x340 depth); the body only with a world.
template <class Body>
void ManagerFrame(u64 p, Body body) {
    _mm_setcsr(_mm_getcsr() | 0x8000);
    const u64 tcb = GuestTcb();
    u64 saved = R<u64>(tcb - 0x40);
    if (saved == 0) {
        saved = R<u64>(Global(0x069ac2c0));
        W<u64>(tcb - 0x40, saved);
    }
    W<u64>(tcb - 0x40, R<u64>(p + 0x368));
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(p + 0x338) != self) {
        MutexLock(p + 0x330);
        W<u64>(p + 0x338, self);
    }
    W<u32>(p + 0x340, R<u32>(p + 0x340) + 1);
    if (R<u64>(p + 0x268) != 0) {
        body();
    }
    W<u32>(p + 0x340, R<u32>(p + 0x340) - 1);
    if (R<u32>(p + 0x340) == 0) {
        W<u64>(p + 0x338, 0);
        MutexUnlock(p + 0x330);
    }
    W<u64>(tcb - 0x40, saved);
}
/// The step description handed to the world's methods and the step callback: |time step + 0x39c|, + 0x3b8 low, "tiny step" (below
/// 1e-5, or not a number), + 0x3b8 high.
struct alignas(16) StepInfo {
    float dt;
    u32 a, tiny, b;
};
StepInfo Step(u64 p) {
    const float dt = std::fabs(R<float>(p + 0x39c));
    const u64 q = R<u64>(p + 0x3b8);
    return StepInfo{dt, static_cast<u32>(q), (dt >= R<float>(Global(0x024f19e4))) ? 0u : 1u, static_cast<u32>(q >> 32)};
}
/// 0x01db9040 (PhysicsUpdatePhase0): the world's update (virtual + 0x60 with the step), the job counter + 0x360 cleared, the update
/// callback (+ 0x20) told.
void PhysicsUpdate(u64 p) {
    ManagerFrame(p, [p] {
        StepInfo step = Step(p);
        NewEngine::HavokProbe::StepBegin();
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(p, 0x60))(p, reinterpret_cast<u64>(&step));
        NewEngine::HavokProbe::StepEnd();
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(p + 0x360)).store(0);
        if (const u64 cb = R<u64>(p + 0x20); cb != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(cb)(reinterpret_cast<u64>(&step));
        }
    });
}
/// 0x01db96a0 (PhysicsEnd): the world's end (virtual + 0x78), + 0x3b4 = 0.
void PhysicsEnd(u64 p) {
    ManagerFrame(p, [p] {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(p, 0x78))(p);
        W<u32>(p + 0x3b4, 0);
    });
}

// ----- call hooks -----
u64 PS4_SYSV_ABI SnoopPreHook(u64 s, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("snoop")) {
        engine_runs.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    snoop_groups.fetch_add(R<u32>(s + 0x40), std::memory_order_relaxed);
    if (Verify("snoop")) {
        SnoopChecked("PhysSnoopPre", s, SnoopPre);
    } else {
        SnoopPre(s);
    }
    snoop_pre_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI SnoopPostHook(u64 s, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("snoop")) {
        engine_runs.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (Verify("snoop")) {
        SnoopChecked("PhysSnoopPost", s, SnoopPost);
    } else {
        SnoopPost(s);
    }
    snoop_post_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI UpdateHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("update")) {
        engine_runs.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    PhysicsUpdate(p);
    update_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI EndHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("end")) {
        engine_runs.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    PhysicsEnd(p);
    end_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}


// ----- part 2: the step phases, characters, ragdolls -----
/// The manager and a copy of the step side by side (the engine's frame: manager at rbp - 0x48, the step right after it).
struct alignas(16) WithManager {
    u8 bytes[0x18]; // manager + 0, step + 8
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
        auto* p = R<Portions*>(payload + 0x10);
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
/// New engine (part "lean"): the walks of PhysicsBegin and the second round of PhysicsBeginPhase0 are some microseconds of work each. Sharing one out means waking
/// sleepers (a system call each) and waiting for whoever took a portion (who may be off its processor just then); the caller walking it alone is the game's own way for a short
/// list: the same function, the same entries, in their order.
bool Lean() {
    return NewEngine::Has(NewEngine::Part::Lean);
}
/// How long each walk took, shared out and alone (report "lean"): the key is the walk's job function, or 1 to 3 for the three of PhysicsBeginPhase0
struct WalkTime {
    std::atomic<u64> key{0}, entries{0};
    std::array<std::atomic<u64>, 2> ns{}, walks{}; ///< [walked alone]
};
std::array<WalkTime, 16> walk_times;
void NoteWalk(u64 key, bool alone, u64 ns, u32 entries) {
    for (WalkTime& w : walk_times) {
        u64 held = 0;
        if (w.key.compare_exchange_strong(held, key) || held == key) {
            w.ns[alone].fetch_add(ns, std::memory_order_relaxed), w.walks[alone].fetch_add(1, std::memory_order_relaxed), w.entries.store(entries, std::memory_order_relaxed);
            return;
        }
    }
}
template <class Walk>
void Share(u32 n, u32 task, u64 key, bool alone, Walk walk) {
    const u32 step = std::max(8u, (n + 19) / 20), helpers = alone ? 0 : NewEngine::BodyHelpers(task);
    const u64 from = NewEngine::Workers::Clock();
    if (helpers == 0) {
        walk(0u, n);
    } else {
        NewEngine::Workers::Each((n + step - 1) / step, [&](u32 i) { walk(i * step, std::min(n, (i + 1) * step)); }, helpers);
    }
    NoteWalk(key, alone, NewEngine::Workers::Clock() - from, n);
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
        const bool end_of_step = job == 0x01db8d80; // (PhysicsEndPhase0's walk is long enough to share)
        Share(n, end_of_step ? 2 : 0, job, !end_of_step && Lean(), walk);
        return;
    }
    if (Sliced()) {
        auto* p = new Portions;
        p->n = n, p->step = std::max(8u, (n + 19) / 20), p->count = (n + p->step - 1) / p->step;
        p->job = job, p->vtable = vtable, p->holder = holder, p->array = array;
        const u32 helpers = std::min(3u, p->count - 1);
        p->users.fetch_add(helpers, std::memory_order_relaxed);
        for (u32 k = 0; k < helpers; ++k) {
            Job(reinterpret_cast<u64>(&Portions::Help), 0, vtable, [&](u64 j) { W<u64>(j + 0x40, reinterpret_cast<u64>(p)); });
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
            W<u64>(j + 0x40, holder);
            W<u64>(j + 0x48, array);
            W<u32>(j + 0x50, k * q);
            W<u32>(j + 0x54, (k + 1) * q);
            W<u64>(j + 0x58, reinterpret_cast<u64>(&done));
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
/// 0x01db8e10 (PhysicsBeginPhase0): the world's pre-step (virtual + 0x150), the manager's flush (0x01db0cd0 with 1), virtual + 0x158,
/// the begin callback (+ 0x28), then under the job counter + 0x360 (0x015fed00 before and after, cleared between) the two body lists
/// (+ 0x270, + 0x288) told the step twice (0x01db8580 with the step, 0x01db8980 with the manager and a copy), then virtual + 0x58.
void BeginPhase0(u64 p) {
    ManagerFrame(p, [p] {
        StepInfo step = Step(p);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(p, 0x150))(p);
        CallA(0x01db0cd0, p, u64{1});
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(p, 0x158))(p);
        if (const u64 cb = R<u64>(p + 0x28); cb != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)()>(cb)();
        }
        CallA(0x015fed00, p + 0x360);
        u64 with_step = reinterpret_cast<u64>(&step);
        WithManager ctx{};
        std::memcpy(ctx.bytes, &p, 8);
        std::memcpy(reinterpret_cast<u8*>(&ctx) + 8, &step, 0x10);
        const u64 lists[2] = {p + 0x270, p + 0x288};
        if (BodiesOurs()) {
            // First round over both lists at once: a body (01f99af0) copies its place out of the physics world, a joint (01f9c330) looks whether its two bodies and itself are in it. Both only
            // read the world and write themselves. Second round: a body (01f99c30) may enter or leave the world and take its joints out, a joint (01f9c4c0) enters or leaves after that: bodies first
            const u32 first = R<u32>(lists[0] + 8), joints = R<u32>(lists[1] + 8);
            const u64 second = reinterpret_cast<u64>(&ctx) + 8;
            Share(first + joints, 1, 1, false, [&](u32 lo, u32 hi) {
                TellEach(lists[0], 0x30, with_step, lo, std::min(hi, first));
                TellEach(lists[1], 0x30, with_step, std::max(lo, first) - first, std::max(hi, first) - first);
            });
            Share(first, 1, 2, Lean(), [&](u32 lo, u32 hi) { TellEach(lists[0], 0x38, second, lo, hi); });
            Share(joints, 1, 3, Lean(), [&](u32 lo, u32 hi) { TellEach(lists[1], 0x38, second, lo, hi); });
        } else if (Sliced()) { // (the same four walks, each in portions; one after the other as in the game)
            for (const u64 list : lists) {
                Spread(0x01db88f0, 0x026eb210, reinterpret_cast<u64>(&with_step), list, R<u32>(list + 8), [&](u32 lo, u32 hi) { TellEach(list, 0x30, with_step, lo, hi); });
            }
            for (const u64 list : lists) {
                Spread(0x01db8cf0, 0x026eb230, reinterpret_cast<u64>(&ctx), list, R<u32>(list + 8), [&](u32 lo, u32 hi) { TellEach(list, 0x38, reinterpret_cast<u64>(&ctx) + 8, lo, hi); });
            }
        } else {
            CallA(0x01db8580, reinterpret_cast<u64>(&with_step), lists[0]);
            CallA(0x01db8580, reinterpret_cast<u64>(&with_step), lists[1]);
            CallA(0x01db8980, reinterpret_cast<u64>(&ctx), lists[0]);
            CallA(0x01db8980, reinterpret_cast<u64>(&ctx), lists[1]);
        }
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(p + 0x360)).store(0);
        CallA(0x015fed00, p + 0x360);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(p, 0x58))(p, reinterpret_cast<u64>(&step));
    });
}
/// 0x01db91b0 (PhysicsEndPhase0): the world's post-step (virtual + 0x68 with the step), the body list + 0x270 told the step (virtual
/// + 0x40 each; 20 or more: 4 jobs 0x01db8d80 over the first 4/5 in fifths, the rest here, then a wait for the 4), the world lock's
/// release 0x01e6d7e0 (App + 0x108), + 0x3bc + 1.
void EndPhase0(u64 p) {
    ManagerFrame(p, [p] {
        StepInfo step = Step(p);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(p, 0x68))(p, reinterpret_cast<u64>(&step));
        WithManager ctx{};
        std::memcpy(ctx.bytes, &p, 8);
        std::memcpy(reinterpret_cast<u8*>(&ctx) + 8, &step, 0x10);
        u32 done = 0;
        const u64 list = p + 0x270;
        const u32 n = R<u32>(p + 0x278);
        const u64 step_copy = reinterpret_cast<u64>(&ctx) + 8;
        const auto tell = [&](u32 i) {
            const u64 o = R<u64>(R<u64>(list) + 8ll * static_cast<s32>(i));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, 0x40))(o, step_copy);
        };
        if (n < 0x14) {
            for (u32 i = 0; i < n; ++i) {
                tell(i);
            }
        } else if (BodiesOurs() || Sliced()) {
            Spread(0x01db8d80, 0x026eb250, reinterpret_cast<u64>(&ctx), list, n, [&](u32 lo, u32 hi) { TellEach(list, 0x40, step_copy, lo, hi); });
        } else {
            const u32 fifth = n / 5;
            const u32 four = static_cast<u32>((u64{n} * 0xcccccccdull) >> 32) & 0xfffffffcu;
            const u32 bounds[5] = {0, fifth, fifth * 2, fifth * 3, four};
            for (u32 j = 0; j < 4; ++j) {
                Job(Global(0x01db8d80), 0, 0x026eb250, [&](u64 job) {
                    W<u64>(job + 0x40, reinterpret_cast<u64>(&ctx));
                    W<u64>(job + 0x48, list);
                    W<u32>(job + 0x50, bounds[j]);
                    W<u32>(job + 0x54, bounds[j + 1]);
                    W<u64>(job + 0x58, reinterpret_cast<u64>(&done));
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
            CallA(0x01e6d7e0, R<u64>(R<u64>(Global(App)) + 0x108));
        }
        W<u32>(p + 0x3bc, R<u32>(p + 0x3bc) + 1);
    });
}
/// A job group handle (index low, generation high) to its entry in the pool's table (pool + 0xa0, 0x28 each); 0 when stale.
u64 GroupEntry(u64 handle) {
    if (handle == 0) {
        return 0;
    }
    const u64 e = R<u64>(R<u64>(Global(JobPool)) + 0xa0) + 0x28ll * static_cast<s32>(handle);
    return R<u32>(e + 0x1c) == static_cast<u32>(handle >> 32) ? e : 0;
}
/// 0x01db97c0 (PhysicsCharacterPostProc): one job (0x01db9a70) per active character (+ 0xdc and + 0xe0 both 0) of the manager's list
/// (+ 0x3c8), chained by the characters' phase (+ 0xd8): a phase's jobs go into the previous phase's group and signal their own.
void CharacterPost(u64 p) {
    if (R<u32>(p + 0x3d0) == 0) {
        return;
    }
    const u64 first = CallA(0x01e45da0);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(GroupEntry(first) + 0x18)).fetch_add(1);
    u64 a = 0, b = first;
    u32 phase = 0;
    const u32 count = R<u32>(p + 0x3d0);
    for (u32 i = 0; i < count; ++i) {
        const u64 ch = R<u64>(R<u64>(p + 0x3c8) + 8ull * i);
        if (R<u32>(ch + 0xdc) != 0 || R<u32>(ch + 0xe0) != 0) {
            continue;
        }
        const u32 ph = R<u32>(ch + 0xd8);
        u64 signal, into;
        if (a != 0 && ph == phase) {
            signal = b;
            into = a;
        } else {
            phase = ph;
            signal = CallA(0x01e45da0);
            into = b;
        }
        const u64 entry = GroupEntry(signal);
        if (entry != 0) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(entry + 0x18)).fetch_add(1);
        }
        struct alignas(8) Description {
            u64 function;
            u32 zero, pad;
            u64 entry, zero2;
        } description{Global(0x01db9a70), 0, 0, entry, 0};
        const u32 dt = R<u32>(p + 0x39c);
        const u64 job = CallA(JobCreate, reinterpret_cast<u64>(&description));
        W<u64>(job + 0x38, 0);
        W<u64>(job + 0x30, Global(0x026eb270));
        W<u64>(job + 0x40, ch);
        W<u32>(job + 0x48, dt);
        const u64 owner = R<u64>(job + 0x10);
        W<u64>(job + 0x38, owner != 0 ? (u64{R<u32>(owner + 0x1c)} << 32) | R<u32>(owner + 0x20) : 0);
        u64 handle = job;
        CallA(0x01e46050, into, reinterpret_cast<u64>(&handle));
        SubmitJob(job);
        if (entry != 0) {
            CallA(0x01e4bd50, R<u64>(Global(JobPool)), entry);
        }
        a = into;
        b = signal;
    }
    if (const u64 e = GroupEntry(first); e != 0) {
        CallA(0x01e4bd50, R<u64>(Global(JobPool)), e);
    }
}
/// 0x01d110f0 (Task:PhysicsCharacterColliderFeedback): every character of the manager told the step time (virtual + 0x60).
void ColliderFeedback() {
    const u64 p = R<u64>(R<u64>(Global(App)) + 0xb0);
    const u32 n = R<u32>(p + 0x3d0);
    for (u32 i = 0; i < n; ++i) {
        const u64 ch = R<u64>(R<u64>(p + 0x3c8) + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(ch, 0x60))(ch, R<float>(p + 0x39c));
    }
}
/// A ragdoll's owner (+ 0x28) is an object of the class 0x069b02d0 (its class chain from + 0x18), active (+ 0x24 bit 0), and the
/// ragdoll has a body (+ 0x34, + 0x38).
bool RagdollLive(u64 r, u64 o) {
    if (o == 0) {
        return false;
    }
    const u64 target = R<u64>(Global(0x069b02d0));
    u64 c = R<u64>(o + 0x18);
    while (c != target) {
        c = R<u64>(c);
        if (c == 0) {
            return false;
        }
    }
    return (R<u8>(o + 0x24) & 1) != 0 && R<u32>(r + 0x34) != 0 && R<u32>(r + 0x38) != 0;
}
/// The engine's "time moves" test (|dt| >= 1e-05, 0x024f17d4 / d8 / dc); not a number counts as still.
bool Moving(float dt) {
    return std::fabs(dt) >= R<float>(Global(0x024f17d4));
}
/// 0x01d0fa50 (Task:RagdollStart): under the ragdoll list lock (App + 0xc0, list + 8): finished ragdolls (only the list holds them,
/// + 0x16 bit 1) dropped from the back; then the list sorted (0x01df5110) and each live one started (virtual + 0x48: owner, step time).
void RagdollStart() {
    const u64 m = R<u64>(R<u64>(Global(App)) + 0xc0);
    const u64 list = m + 8;
    ArrayLock(list);
    for (s32 i = static_cast<s32>(R<u32>(m + 0x10)) - 1; i >= 0; --i) {
        const u64 r = R<u64>(R<u64>(list) + 8ll * i);
        if (R<u32>(r + 8) != 1 || (R<u8>(r + 0x16) & 2) == 0) {
            continue;
        }
        const u64 slot = R<u64>(list) + 8ull * static_cast<u32>(i);
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
        const u64 at = R<u64>(m + 8) + 8ull * static_cast<u32>(i);
        CallA(0x024bf538, at, at + 8, u64{static_cast<u32>((R<u32>(m + 0x10) - static_cast<u32>(i)) * 8 - 8)});
        W<u32>(m + 0x10, R<u32>(m + 0x10) - 1);
    }
    ArrayUnlock(list);
    const float dt = R<float>(R<u64>(Global(App)) + 0x19c);
    ArrayLock(list);
    u32 n = R<u32>(m + 0x10);
    if (n >= 2) {
        CallA(0x024bd948, R<u64>(m + 8), u64{n}, u64{8}, Global(0x01df5110));
        n = R<u32>(m + 0x10);
    }
    for (u32 i = 0; i < n; ++i) {
        const u64 r = R<u64>(R<u64>(list) + 8ll * static_cast<s32>(i));
        if ((R<u8>(r + 0x44) & 1) != 0 || !Moving(dt)) {
            continue;
        }
        const u64 o = R<u64>(r + 0x28);
        if (!RagdollLive(r, o)) {
            continue;
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(r, 0x48))(r, o, dt);
        n = R<u32>(m + 0x10);
    }
    ArrayUnlock(list);
}
/// 0x01d0fe50 / 0x01d10120 (Task:RagdollPrePhysics / PostPhysics): under the list lock, each live ragdoll not held (+ 0x44 bit 1; for
/// post bit 2 and + 0x3c) told the step time (virtual + 0x50 / + 0x58).
void RagdollStep(bool post) {
    const u64 m = R<u64>(R<u64>(Global(App)) + 0xc0);
    const float dt = R<float>(R<u64>(Global(App)) + 0x19c);
    const u64 list = m + 8;
    ArrayLock(list);
    u32 n = R<u32>(m + 0x10);
    for (u32 i = 0; i < n; ++i) {
        const u64 r = R<u64>(R<u64>(list) + 8ll * static_cast<s32>(i));
        if ((R<u8>(r + 0x44) & (post ? 4 : 2)) != 0 || (post && R<u32>(r + 0x3c) != 0) || !Moving(dt)) {
            continue;
        }
        const u64 o = R<u64>(r + 0x28);
        if (!RagdollLive(r, o)) {
            continue;
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(r, post ? 0x58 : 0x50))(r, o, dt); // the owner too (rsi)
        n = R<u32>(m + 0x10);
    }
    ArrayUnlock(list);
}
std::atomic<u64> phase_runs{0}, character_runs{0}, ragdoll_runs{0};
/// result: the hooked function's return value (the engine's lock-guarded tasks return their unlock's old value, 1).
template <class F>
u64 Own(const char* part, std::atomic<u64>& counter, F f, u64 result = 0) {
    if (Off(part)) {
        engine_runs.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    f();
    counter.fetch_add(1, std::memory_order_relaxed);
    return Handled | result;
}
u64 PS4_SYSV_ABI BeginPhase0Hook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own("phases", phase_runs, [p] { BeginPhase0(p); });
}
u64 PS4_SYSV_ABI EndPhase0Hook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own("phases", phase_runs, [p] { EndPhase0(p); });
}
u64 PS4_SYSV_ABI CharacterPostHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own("character", character_runs, [p] { CharacterPost(p); });
}
u64 PS4_SYSV_ABI ColliderFeedbackHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("character", character_runs, [] { ColliderFeedback(); });
}
u64 PS4_SYSV_ABI RagdollStartHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("ragdoll", ragdoll_runs, [] { RagdollStart(); }, 1);
}
u64 PS4_SYSV_ABI RagdollPreHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("ragdoll", ragdoll_runs, [] { RagdollStep(false); }, 1);
}
u64 PS4_SYSV_ABI RagdollPostHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("ragdoll", ragdoll_runs, [] { RagdollStep(true); }, 1);
}

// ----- part 3: the penetration solver and the delayed ragdoll step (the post-physics block, 0x06832568) -----
u64 PostBlock(u32 at) {
    return R<u64>(R<u64>(Global(0x06832568)) + at);
}
/// 0x01250ec0 (Task:RBPenetrationSolverPreProcess): the solver (+ 0x120): pending entries (+ 0x28) moved into its list (+ 0x10,
/// 0x01aac5d0 each, then 0x01aac200), entries without a body (+ 0x30 == 0) dropped from the back (the last moved in), then each entry
/// with an owner (+ 0x28) and + 0x34 refreshed (owner virtual + 0x38, + 0x40 = owner + 0x140, + 0x50 = owner + 0x120, + 0x60 = 1),
/// else + 0x60 = 0.
void PenetrationPre() {
    const u64 s = PostBlock(0x120);
    ArrayLock(s + 0x28);
    {
        const u32 n = R<u32>(s + 0x30);
        u64 at = R<u64>(s + 0x28);
        for (u32 i = 0; i < n; ++i, at += 8) {
            CallA(0x01aac5d0, s + 0x10, at);
        }
    }
    CallA(0x01aac200, s + 0x28);
    ArrayUnlock(s + 0x28);
    ArrayLock(s + 0x10);
    for (s32 i = static_cast<s32>(R<u32>(s + 0x18)) - 1; i >= 0; --i) {
        if (R<u32>(R<u64>(R<u64>(s + 0x10) + 8ull * static_cast<u32>(i)) + 0x30) != 0) {
            continue;
        }
        const u32 count = R<u32>(s + 0x18);
        if (static_cast<u32>(i) < count - 1) {
            const u64 data = R<u64>(s + 0x10);
            const u64 slot = data + 8ull * static_cast<u32>(i);
            const u64 last = R<u64>(data + 8ull * (count - 1));
            const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(last);
            if (last != old) {
                if (last != 0 && R<u32>(last + 8) != 0xdeadc0deu) {
                    std::atomic_ref<u32>(*reinterpret_cast<u32*>(last + 8)).fetch_add(1);
                }
                Release(old);
            }
        }
        const u64 last_slot = R<u64>(s + 0x10) + 8ull * (R<u32>(s + 0x18) - 1);
        if (const u64 o = R<u64>(last_slot); o != 0) {
            W<u64>(last_slot, 0);
            Release(o);
        }
        W<u32>(s + 0x18, R<u32>(s + 0x18) - 1);
    }
    for (u32 i = 0; i < R<u32>(s + 0x18); ++i) {
        const u64 e = R<u64>(R<u64>(s + 0x10) + 8ll * static_cast<s32>(i));
        const u64 b = R<u64>(e + 0x28);
        if (b == 0 || R<u32>(e + 0x34) == 0) {
            W<u32>(e + 0x60, 0);
            continue;
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(b, 0x38))(b);
        std::memcpy(reinterpret_cast<void*>(e + 0x40), reinterpret_cast<const void*>(b + 0x140), 0x10);
        std::memcpy(reinterpret_cast<void*>(e + 0x50), reinterpret_cast<const void*>(b + 0x120), 0x10);
        W<u32>(e + 0x60, 1);
    }
    ArrayUnlock(s + 0x10);
}
/// 0x01251330 (Task:RBPenetrationSolverPostProcess): each solver entry resolved (0x01bff510) under the list lock.
void PenetrationPost() {
    const u64 s = PostBlock(0x120);
    ArrayLock(s + 0x10);
    for (u32 i = 0; i < R<u32>(s + 0x18); ++i) {
        CallA(0x01bff510, R<u64>(R<u64>(s + 0x10) + 8ll * static_cast<s32>(i)));
    }
    ArrayUnlock(s + 0x10);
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
/// 0x01256f90 (Task:DelayRagdollPostPhysicsTick): when its step time (+ 0x24) moves, under its lock (+ 0x38) each live ragdoll of its
/// list (+ 0xa0) not held (+ 0x44 bit 2) told the post-physics step late (virtual + 0x58: owner, step time).
void DelayRagdollPost() {
    const u64 d = PostBlock(0x98);
    if (!Moving(R<float>(d + 0x24))) {
        return;
    }
    SpinLock(d + 0x38);
    u32 n = R<u32>(d + 0xa8);
    for (u32 i = 0; i < n; ++i) {
        const u64 r = R<u64>(R<u64>(d + 0xa0) + 8ll * static_cast<s32>(i));
        if ((R<u8>(r + 0x44) & 4) != 0 || !Moving(R<float>(d + 0x24))) {
            continue;
        }
        const u64 o = R<u64>(r + 0x28);
        if (!RagdollLive(r, o)) {
            continue;
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(r, 0x58))(r, o, R<float>(d + 0x24));
        n = R<u32>(d + 0xa8);
    }
    SpinUnlock(d + 0x38);
}
std::atomic<u64> solver_runs{0}, delay_runs{0};
u64 PS4_SYSV_ABI PenetrationPreHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("solver_pre", solver_runs, [] { PenetrationPre(); }, 1);
}
u64 PS4_SYSV_ABI PenetrationPostHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("solver_post", solver_runs, [] { PenetrationPost(); }, 1);
}
u64 PS4_SYSV_ABI DelayRagdollPostHook(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Own("ragdoll", delay_runs, [] { DelayRagdollPost(); });
}

// ----- part 4: the watch tick -----
// Watch entries are linked into intrusive lists: + 0x38 the next entry, + 0x40 the slot that points at this one (a list head or the
// previous entry's + 0x38). Heads: + 0x20 (entries to (re)file), + 0x28 (entries to drop), + 0x30 (watched); + 0x38 the watched array.
void Unlink(u64 e, u32 link = 0x38) {
    const u64 next = R<u64>(e + link);
    if (next != 0) {
        W<u64>(next + link + 8, R<u64>(e + link + 8));
    }
    if (const u64 slot = R<u64>(e + link + 8); slot != 0) {
        W<u64>(slot, R<u64>(e + link));
    }
    W<u64>(e + link, 0);
    W<u64>(e + link + 8, 0);
}
void LinkFront(u64 head, u64 e, u32 link = 0x38) {
    u64 first = 0;
    if (R<u64>(head) != 0) {
        W<u64>(R<u64>(head) + link + 8, e + link);
        first = R<u64>(head);
    }
    W<u64>(e + link, first);
    W<u64>(e + link + 8, head);
    W<u64>(head, e);
}
/// The watched array (+ 0x38, count + 0x40, capacity + 0x44, allocator + 0x48) grown the engine's way and the entry appended.
void ArrayAppend(u64 a, u64 e) {
    const u32 n = R<u32>(a + 8);
    const u32 next = n + 1;
    W<u32>(a + 8, next);
    if (R<u32>(a + 0xc) < next) {
        u32 cap = std::min((next >> 1) + 1, 0x80000u) + next;
        if (cap >= 0x1fffffffu) {
            cap = 0x1fffffff;
        }
        W<u32>(a + 0xc, cap);
        const u64 data = R<u64>(a);
        u64 block;
        if (data != 0) {
            const u32 h = R<u32>(data - 0x10);
            const u64 owner = (h & 0xff) == 10 ? R<u64>(Global(0x069ac2c0) + 8ull * (h >> 16)) : 0;
            block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32)>(Vcall(owner, 0x28))(owner, data, cap << 3, 8, 1);
        } else {
            const u64 alloc = R<u64>(Global(0x069ac2c0) + 8ull * R<u32>(a + 0x10));
            block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(alloc, 0x20))(alloc, cap << 3, 8, 1);
        }
        W<u64>(a, block);
    }
    W<u64>(R<u64>(a) + 8ull * n, e);
}
/// 0x01dc7720 (RBSnoopTick body): under the watch mutex (+ 0x10) and the array lock (+ 0x38): entries to drop (+ 0x28) unlinked, released
/// when only the list held them, else watched (+ 0x30 and the array); under the spin lock + 0x54 entries to file (+ 0x20) go to drop when
/// only the list holds them, else watched; then watched entries only the array holds move to drop (the last array entry moved in);
/// + 0x50 = the watched count.
void SnoopTick(u64 s) {
    MutexLock(s + 0x10);
    W<u32>(s + 0x18, 1);
    ArrayLock(s + 0x38);
    for (u64 e = R<u64>(s + 0x28); e != 0;) {
        const u64 next = R<u64>(e + 0x38);
        Unlink(e);
        if (R<u32>(e + 8) == 1) {
            if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(e + 8)).fetch_sub(1) == 1) {
                if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
                    std::atomic_ref<u32>(*reinterpret_cast<u32*>(e + 8)).store(0xdeadc0deu);
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(e, 0x10))(e);
                } else {
                    CallA(DeferredDelete, e);
                }
            }
        } else {
            LinkFront(s + 0x30, e);
            ArrayAppend(s + 0x38, e);
        }
        e = next;
    }
    SpinLock(s + 0x54);
    for (u64 e = R<u64>(s + 0x20); e != 0;) {
        const u64 next = R<u64>(e + 0x38);
        Unlink(e);
        if (R<u32>(e + 8) == 1) {
            LinkFront(s + 0x28, e);
        } else {
            LinkFront(s + 0x30, e);
            ArrayAppend(s + 0x38, e);
        }
        e = next;
    }
    SpinUnlock(s + 0x54);
    u32 n = R<u32>(s + 0x40);
    for (u32 i = 0; i < n; ++i) {
        const u64 e = R<u64>(R<u64>(s + 0x38) + 8ll * static_cast<s32>(i));
        if (R<u32>(e + 8) != 1) {
            continue;
        }
        Unlink(e);
        LinkFront(s + 0x28, e);
        const u32 count = R<u32>(s + 0x40);
        if (count - 1 > i) {
            W<u64>(R<u64>(s + 0x38) + 8ull * i, R<u64>(R<u64>(s + 0x38) + 8ull * (count - 1)));
        }
        W<u32>(s + 0x40, count - 1);
        --n;
        --i;
    }
    W<u32>(s + 0x50, R<u32>(s + 0x40));
    ArrayUnlock(s + 0x38);
    W<u32>(s + 0x18, 0);
    MutexUnlock(s + 0x10);
}
std::atomic<u64> tick_runs{0};
u64 PS4_SYSV_ABI SnoopTickHook(u64 s, u64, u64, u64, u64, u64, u64, u64) {
    return Own("snoop_tick", tick_runs, [s] { SnoopTick(s); });
}

// ----- part 5: the character pre-step -----
/// A character shape taken out of its group (shape + 0x10: array, the shape's index + 8): the last moved into its place (its index
/// fixed), under the group's lock (0x01dacdf0 / + 0x14); then the shape handed to the character world (manager + 0x370, virtual + 0x80).
void ShapeRemove(u64 shape, u64 world, u64 group_lock = 0x01dacdf0, u32 method = 0x80) {
    const u64 group = R<u64>(shape + 0x10);
    CallA(group_lock, group);
    s32 count = R<s32>(group + 8);
    const u32 index = R<u32>(shape + 8);
    const u32 last = static_cast<u32>(count) - 1;
    if (index < last) {
        W<u64>(R<u64>(group) + 8ull * index, R<u64>(R<u64>(group) + 8ull * last));
        count = R<s32>(group + 8);
    }
    W<s32>(group + 8, count - 1);
    if (static_cast<s32>(index) < static_cast<s32>(last)) {
        W<u32>(R<u64>(R<u64>(group) + 8ll * static_cast<s32>(index)) + 8, index);
    }
    ArrayUnlock(group);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(world, method))(world, shape);
}
/// The last reference of a counted object dropped the engine's way (no 0xdeadc0de check before the decrement).
void DropLast(u64 o) {
    if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(o + 8)).fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(o + 8)).store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, 0x10))(o);
    } else {
        CallA(DeferredDelete, o);
    }
}
/// 0x01db48e0 (PhysicsCharacterPreProc): under the manager's frame (no world check) and its character array lock (+ 0x80): characters to
/// drop (+ 0x70) whose last holder is the list leave (their shape + 0x48 detached and removed) and are released, the others are kept
/// (+ 0x78, the array, the manager's character list + 0x3c8); under the spin lock + 0x9c characters to file (+ 0x68) go to drop or kept;
/// kept characters only the array holds move to drop (out of the array and the character list); + 0x98 = the count; then shapes with no
/// body (+ 0x20) of + 0x2a0 removed, the character list sorted (0x01db5380) and each character stepped (+ 0xd8 = + 0xd4, virtual + 0x58).
void CharacterPre(u64 p) {
    _mm_setcsr(_mm_getcsr() | 0x8000);
    const u64 tcb = GuestTcb();
    u64 saved = R<u64>(tcb - 0x40);
    if (saved == 0) {
        saved = R<u64>(Global(0x069ac2c0));
        W<u64>(tcb - 0x40, saved);
    }
    W<u64>(tcb - 0x40, R<u64>(p + 0x368));
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(p + 0x338) != self) {
        MutexLock(p + 0x330);
        W<u64>(p + 0x338, self);
    }
    W<u32>(p + 0x340, R<u32>(p + 0x340) + 1);
    CallA(0x01dacf20, p + 0x80);
    const auto keep = [p](u64 c) {
        LinkFront(p + 0x78, c);
        ArrayAppend(p + 0x80, c);
        ArrayAppend(R<u64>(R<u64>(Global(App)) + 0xb0) + 0x3c8, c);
    };
    for (u64 c = R<u64>(p + 0x70); c != 0;) {
        const u64 next = R<u64>(c + 0x38);
        Unlink(c);
        if (R<u32>(c + 8) == 1) {
            bool release = true;
            if (const u64 shape = R<u64>(c + 0x48); shape != 0) {
                if (const u64 body = R<u64>(shape + 0x20); body != 0) {
                    W<u64>(body + 0x48, 0);
                    W<u64>(shape + 0x20, 0);
                }
                ShapeRemove(shape, R<u64>(R<u64>(R<u64>(Global(App)) + 0xb0) + 0x370));
                release = R<u32>(c + 8) != 0xdeadc0deu;
            }
            if (release) {
                DropLast(c);
            }
        } else {
            keep(c);
        }
        c = next;
    }
    SpinLock(p + 0x9c);
    for (u64 c = R<u64>(p + 0x68); c != 0;) {
        const u64 next = R<u64>(c + 0x38);
        Unlink(c);
        if (R<u32>(c + 8) == 1) {
            LinkFront(p + 0x70, c);
        } else {
            keep(c);
        }
        c = next;
    }
    SpinUnlock(p + 0x9c);
    u32 n = R<u32>(p + 0x88);
    for (u32 i = 0; i < n; ++i) {
        const u64 c = R<u64>(R<u64>(p + 0x80) + 8ll * static_cast<s32>(i));
        if (R<u32>(c + 8) != 1) {
            continue;
        }
        Unlink(c);
        LinkFront(p + 0x70, c);
        const u32 count = R<u32>(p + 0x88);
        if (count - 1 > i) {
            W<u64>(R<u64>(p + 0x80) + 8ull * i, R<u64>(R<u64>(p + 0x80) + 8ull * (count - 1)));
        }
        W<u32>(p + 0x88, R<u32>(p + 0x88) - 1);
        const u64 m = R<u64>(R<u64>(Global(App)) + 0xb0);
        u32 mc = R<u32>(m + 0x3d0);
        u32 at = 0xffffffffu;
        for (u32 k = 0; k < mc; ++k) {
            if (R<u64>(R<u64>(m + 0x3c8) + 8ull * k) == c) {
                at = k;
                break;
            }
        }
        if (mc - 1 > at) {
            W<u64>(R<u64>(m + 0x3c8) + 8ull * at, R<u64>(R<u64>(m + 0x3c8) + 8ull * (mc - 1)));
            mc = R<u32>(m + 0x3d0);
        }
        W<u32>(m + 0x3d0, mc - 1);
        --n;
        --i;
    }
    W<u32>(p + 0x98, R<u32>(p + 0x88));
    ArrayUnlock(p + 0x80);
    const s32 shapes = R<s32>(p + 0x2a8);
    for (s32 i = 0; i < shapes; ++i) {
        const u64 shape = R<u64>(R<u64>(p + 0x2a0) + 8ll * i);
        if (R<u64>(shape + 0x20) == 0) {
            ShapeRemove(shape, R<u64>(p + 0x370));
        }
    }
    const u32 chars = R<u32>(p + 0x3d0);
    if (chars >= 2) {
        CallA(0x024bd948, R<u64>(p + 0x3c8), u64{chars}, u64{8}, Global(0x01db5380));
    }
    for (u32 i = 0; i < chars; ++i) {
        const u64 c = R<u64>(R<u64>(p + 0x3c8) + 8ll * static_cast<s32>(i));
        W<u32>(c + 0xd8, R<u32>(c + 0xd4));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(c, 0x58))(c, R<float>(p + 0x39c));
    }
    W<u32>(p + 0x340, R<u32>(p + 0x340) - 1);
    if (R<u32>(p + 0x340) == 0) {
        W<u64>(p + 0x338, 0);
        MutexUnlock(p + 0x330);
    }
    W<u64>(tcb - 0x40, saved);
}
std::atomic<u64> char_pre_runs{0};
u64 PS4_SYSV_ABI CharacterPreHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own("character_pre", char_pre_runs, [p] { CharacterPre(p); });
}

// ----- part 6: the physics start step -----
/// One of the manager's four rosters at `base`: + 0 entries to file, + 8 entries to drop, + 0x10 kept entries, + 0x18 the kept array
/// (its lock taken by `array_lock`, released at + 0x14), + 0x30 the count copy, + 0x34 the spin lock of the file list. Entries link at
/// + 0x28 / + 0x30. Entries to drop whose last holder is the list leave: their shape (`shape_at`, 0 = none) detached from its back
/// object (shape + `back_at`, whose `shape_at` is cleared), taken out of its group (`group_lock`) and handed to the world (virtual
/// `method`), then released; the others are kept. Entries to file go to drop (last holder) or kept; kept entries only the array holds
/// move to drop.
void Roster(u64 p, u32 base, u64 array_lock, u32 shape_at, u32 back_at, u64 group_lock, u32 method) {
    const u64 file = p + base, drop = p + base + 8, kept = p + base + 0x10, array = p + base + 0x18;
    CallA(array_lock, array);
    const auto keep = [&](u64 e) {
        LinkFront(kept, e, 0x28);
        ArrayAppend(array, e);
    };
    for (u64 e = R<u64>(drop); e != 0;) {
        const u64 next = R<u64>(e + 0x28);
        Unlink(e, 0x28);
        if (R<u32>(e + 8) == 1) {
            bool release = true;
            if (const u64 s = shape_at != 0 ? R<u64>(e + shape_at) : 0; s != 0) {
                if (const u64 back = R<u64>(s + back_at); back != 0) {
                    W<u64>(back + shape_at, 0);
                    W<u64>(s + back_at, 0);
                }
                ShapeRemove(s, R<u64>(R<u64>(R<u64>(Global(App)) + 0xb0) + 0x370), group_lock, method);
                release = R<u32>(e + 8) != 0xdeadc0deu;
            }
            if (release) {
                DropLast(e);
            }
        } else {
            keep(e);
        }
        e = next;
    }
    SpinLock(p + base + 0x34);
    for (u64 e = R<u64>(file); e != 0;) {
        const u64 next = R<u64>(e + 0x28);
        Unlink(e, 0x28);
        if (R<u32>(e + 8) == 1) {
            LinkFront(drop, e, 0x28);
        } else {
            keep(e);
        }
        e = next;
    }
    SpinUnlock(p + base + 0x34);
    u32 n = R<u32>(array + 8);
    const bool lean = Lean();
    for (u32 i = 0; i < n; ++i) {
        if (lean && i + 8 < R<u32>(array + 8)) { // (every entry's count is read: fetched ahead)
            _mm_prefetch(reinterpret_cast<const char*>(R<u64>(R<u64>(array) + 8ull * (i + 8)) + 8), _MM_HINT_T0);
        }
        const u64 e = R<u64>(R<u64>(array) + 8ll * static_cast<s32>(i));
        if (R<u32>(e + 8) != 1) {
            continue;
        }
        Unlink(e, 0x28);
        LinkFront(drop, e, 0x28);
        const u32 count = R<u32>(array + 8);
        if (count - 1 > i) {
            W<u64>(R<u64>(array) + 8ull * i, R<u64>(R<u64>(array) + 8ull * (count - 1)));
        }
        W<u32>(array + 8, R<u32>(array + 8) - 1);
        --n;
        --i;
    }
    W<u32>(p + base + 0x30, R<u32>(array + 8));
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
/// 0x01db2b50 (holder of the manager, list): the shapes of the flagged entries (+ 0x16 bit 1) made or refreshed (0x01db2880 with the manager). From 20 entries on the game
/// makes four jobs for this and yields until they are done, for a few entries with the flag; part "lean" walks the list here, as the game does a short one.
std::atomic<u64> flagged_entries{0}, flagged_seen{0};
void SpreadFlagged(u64 holder, u64 manager, u64 list) {
    const u32 n = R<u32>(list + 8);
    const bool alone = Lean();
    const u64 from = NewEngine::Workers::Clock();
    if (alone && n >= 0x14) {
        for (u32 i = 0; i < R<u32>(list + 8); ++i) {
            if (i + 8 < n) {
                _mm_prefetch(reinterpret_cast<const char*>(R<u64>(R<u64>(list) + 8ull * (i + 8)) + 0x16), _MM_HINT_T0);
            }
            const u64 e = R<u64>(R<u64>(list) + 8ull * i);
            flagged_entries.fetch_add(1, std::memory_order_relaxed);
            if ((R<u8>(e + 0x16) & 2) != 0) {
                flagged_seen.fetch_add(1, std::memory_order_relaxed);
                CallA(0x01db2880, manager, e);
            }
        }
    } else {
        CallA(0x01db2b50, holder, list);
    }
    NoteWalk(0x01db2b50, alone, NewEngine::Workers::Clock() - from, n);
}
/// 0x01db53b0 (PhysicsBegin, Task:PhysicsBegin through 0x01d10790): under the manager's frame, the world swapped when its source
/// changed (the source's last holder dropped; a world with no bodies + 0x20 removed, virtual + 0x80; a new one made from the source,
/// virtual + 0x78); with a world, the four rosters (bodies + 0x180, + 0x228, + 0x1b8, + 0x1f0) settled with the engine's list steps
/// between them, then eight walks over the manager's arrays (two through 0x01db2b50), and the manager's own begin (virtual + 0x50).
void PhysicsBegin(u64 p) {
    _mm_setcsr(_mm_getcsr() | 0x8000);
    W<u32>(p + 0x3bc, 0);
    const u64 tcb = GuestTcb();
    u64 saved = R<u64>(tcb - 0x40);
    if (saved == 0) {
        saved = R<u64>(Global(0x069ac2c0));
        W<u64>(tcb - 0x40, saved);
    }
    W<u64>(tcb - 0x40, R<u64>(p + 0x368));
    const u64 self = CallA(PthreadSelf);
    if (R<u64>(p + 0x338) != self) {
        MutexLock(p + 0x330);
        W<u64>(p + 0x338, self);
    }
    W<u32>(p + 0x340, R<u32>(p + 0x340) + 1);
    W<u32>(p + 0x3b4, 1);
    const u64 worlds = R<u64>(p + 0x370);
    if (const u64 d = R<u64>(p + 0x260); d != 0 && R<u32>(d + 8) == 1) {
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(p + 0x260)).exchange(0));
    }
    bool body = true;
    if (const u64 w = R<u64>(p + 0x268); w == 0 || R<u64>(w + 0x20) == 0) {
        if (w != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(worlds, 0x80))(worlds, w);
            W<u64>(p + 0x268, 0);
        }
        u64 made = 0;
        if (const u64 d = R<u64>(p + 0x260); d != 0) {
            made = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(worlds, 0x78))(worlds, d, 0);
        }
        if (made == 0) {
            body = false;
        } else {
            W<u64>(p + 0x268, made);
            W<u32>(R<u64>(p + 0x260) + 0x20, 0);
        }
    }
    if (body) {
        Roster(p, 0x180, 0x01dae550, 0x38, 0x18, 0x01dae420, 0x20);
        CallA(0x01db1c00, p + 0x148);
        CallA(0x01db1c00, p + 0x110);
        CallA(0x01db2240, p + 0x30);
        Roster(p, 0x228, 0x01dae680, 0, 0, 0, 0);
        CallA(0x01db2240, p + 0xa0);
        CallA(0x01db2240, p + 0xd8);
        Roster(p, 0x1b8, 0x01dad7d0, 0x48, 0x20, 0x01dad6a0, 0x50);
        Roster(p, 0x1f0, 0x01dada30, 0x40, 0x20, 0x01dad900, 0x68);
        u64 holder = p;
        const u64 h = reinterpret_cast<u64>(&holder);
        SpreadRange(0x01db2f80, 0x01db35e0, 0x026eb150, h, p + 0x48, R<u32>(p + 0x50));
        Spread(0x01db2ac0, 0x026eb110, h, p + 0x240, R<u32>(p + 0x248), [p](u32 lo, u32 hi) {
            for (u32 i = lo; i < hi; ++i) {
                const u64 e = R<u64>(R<u64>(p + 0x240) + 8ll * static_cast<s32>(i));
                W<u32>(e + 0x20, (R<u32>(e + 0x20) * 2) & 2);
            }
        });
        SpreadFlagged(h, p, p + 0x128);
        SpreadFlagged(h, p, p + 0x160);
        SpreadRange(0x01db3d00, 0x01db3e80, 0x026eb1b0, h, p + 0x48, R<u32>(p + 0x50));
        SpreadRange(0x01db3ed0, 0x01db4150, 0x026eb1d0, h, p + 0xb8, R<u32>(p + 0xc0));
        SpreadRange(0x01db37f0, 0x01db39f0, 0x026eb170, h, p + 0x1d0, R<u32>(p + 0x1d8));
        Spread(0x01db3a20, 0x026eb190, h, p + 0x208, R<u32>(p + 0x210), [p](u32 lo, u32 hi) {
            for (u32 i = lo; i < hi; ++i) {
                const u64 e = R<u64>(R<u64>(p + 0x208) + 8ll * static_cast<s32>(i));
                if ((R<u8>(e + 0x16) & 2) != 0 && (R<u8>(e + 0x20) & 3) != 0) {
                    CallA(0x01db3610, p, e);
                }
            }
        });
        SpreadRange(0x01db41a0, 0x01db48b0, 0x026eb1f0, h, p + 0xf0, R<u32>(p + 0xf8));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(p, 0x50))(p);
    }
    W<u32>(p + 0x340, R<u32>(p + 0x340) - 1);
    if (R<u32>(p + 0x340) == 0) {
        W<u64>(p + 0x338, 0);
        MutexUnlock(p + 0x330);
    }
    W<u64>(tcb - 0x40, saved);
}
std::atomic<u64> begin_runs{0};
/// The task reads the step's return value: the engine leaves its thread block there.
u64 PS4_SYSV_ABI PhysicsBeginHook(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    return Own("begin", begin_runs, [p] { PhysicsBegin(p); }, GuestTcb());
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

nlohmann::json LeanReport() {
    nlohmann::json walks = nlohmann::json::array();
    for (const WalkTime& w : walk_times) {
        if (const u64 key = w.key.load(); key != 0) {
            const auto mean = [&](u32 i) { return w.walks[i].load() != 0 ? static_cast<double>(w.ns[i].load()) / 1000.0 / static_cast<double>(w.walks[i].load()) : 0.0; };
            walks.push_back({{"walk", fmt::format("{:#x}", key)}, {"entries", w.entries.load()}, {"shared_us", mean(0)}, {"shared_walks", w.walks[0].load()}, {"alone_us", mean(1)}, {"alone_walks", w.walks[1].load()}});
        }
    }
    return {{"walks", walks}, {"flagged_list_entries_walked_here", flagged_entries.load()}, {"of_them_flagged", flagged_seen.load()}};
}
nlohmann::json Report() {
    nlohmann::json out;
    out["legacy"] = LegacyOn();
    out["ours"] = {{"snoop_pre", snoop_pre_runs.load()}, {"snoop_post", snoop_post_runs.load()}, {"update", update_runs.load()}, {"end", end_runs.load()}};
    out["engine"] = engine_runs.load();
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
