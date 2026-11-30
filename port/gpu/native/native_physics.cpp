// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A15: see native_physics.h. Written from the engine's code (0x01dc7d00, 0x01dc7f80, 0x01db9040, 0x01db96a0).

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_physics.h"

namespace Core::NativePhysics {
using namespace Core::NativeGuest;
namespace {

constexpr u64 Handled = 1ull << 63;

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_PHYSICS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool Listed(const char* env, const char* name) {
    const char* v = std::getenv(env);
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
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(p, 0x60))(p, reinterpret_cast<u64>(&step));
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
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out;
    out["legacy"] = LegacyOn();
    out["ours"] = {{"snoop_pre", snoop_pre_runs.load()}, {"snoop_post", snoop_post_runs.load()}, {"update", update_runs.load()}, {"end", end_runs.load()}};
    out["engine"] = engine_runs.load();
    out["snoop_groups"] = snoop_groups.load();
    out["verify"] = {{"snoop", {snoop_checks.load(), snoop_diffs.load()}}};
    std::lock_guard lock{diff_mutex};
    out["first_diff"] = first_diff;
    return out;
}

} // namespace Core::NativePhysics
