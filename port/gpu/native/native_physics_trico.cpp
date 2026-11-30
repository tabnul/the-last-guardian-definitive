// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A15, Trico's physics tasks: see native_physics_trico.h. Written from the engine's asm (the decompiler regroups float sums and
// drops arguments); every float expression keeps the asm's order and its NaN branches.

#pragma clang fp contract(off)

#include <intrin.h>

#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_physics_trico.h"

namespace Core::NativePhysicsTrico {
namespace {

namespace G = NativeGuest;
using G::App;
using G::CallA;
using G::Global;
using G::R;
using G::W;
using GuestHooks::MidContext;

constexpr u64 Handled = 1ull << 63;
constexpr u64 PostBlock = 0x06832568;

// ---- switches ----
bool EnvOne(const char* var) {
    const char* v = std::getenv(var);
    return v != nullptr && v[0] == '1';
}
bool EnvHas(const char* var, const char* part) {
    const char* v = std::getenv(var);
    return v != nullptr && (std::strstr(v, part) != nullptr || std::strstr(v, "all") != nullptr);
}
bool Off(const char* part) {
    static const bool all = EnvOne("TLG_LEGACY_PHYSICS") || EnvOne("TLG_LEGACY_TRICO_PHYSICS");
    return all || EnvHas("TLG_TRICO_PHYSICS_OFF", part);
}
bool Verify(const char* part) {
    return EnvHas("TLG_TRICO_PHYSICS_VERIFY", part);
}

// ---- float helpers in the engine's order ----
float K(u64 ghidra) {
    return R<float>(Global(ghidra));
}
float Rsqrt(float s) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(s)));
}
/// The engine's length from a squared length: ((r*r)*s + K018) * ((r*K01c)*s), 0 when s == 0 (r the hardware 1/sqrt estimate).
float Len(float s) {
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(0x024eb018);
    float b = r * K(0x024eb01c);
    b = b * s;
    const float v = a * b;
    return s == 0.0f ? 0.0f : v;
}
float MinSS(float a, float b) {
    return a < b ? a : b;
}
float MaxSS(float a, float b) {
    return a > b ? a : b;
}
float Abs(float v) {
    return std::bit_cast<float>(std::bit_cast<u32>(v) & R<u32>(Global(0x02507a50)));
}
float Neg(float v) {
    return std::bit_cast<float>(std::bit_cast<u32>(v) ^ R<u32>(Global(0x02507a40)));
}
u32 Bits(float v) {
    return std::bit_cast<u32>(v);
}

u64 Ext() {
    return R<u64>(R<u64>(Global(PostBlock)) + 0x58);
}

// ---- verify bookkeeping ----
std::atomic<u64> after_runs{0}, after_engine{0}, anim_runs{0}, anim_engine{0};
std::atomic<u64> checks{0}, diffs{0};
std::atomic<u64> springs{0}, springs_active{0}, impacts{0}, clamps{0}, links{0}, chains{0}, snaps{0};
std::atomic<u64> gather_runs{0}, gather_engine{0}, spear_steps{0}, spear_sticks{0}, spear_rays{0}, spear_mesh_hits{0}, spear_direct_hits{0};
void Count(std::atomic<u64>& c) {
    c.fetch_add(1, std::memory_order_relaxed);
}
std::mutex diff_mutex;
std::string first_diff;
std::map<std::string, u64> check_counts; ///< per check kind (verify runs only)
void Check(bool same, const char* what, u64 at) {
    checks.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock{diff_mutex};
        ++check_counts[what];
    }
    if (same) {
        return;
    }
    if (diffs.fetch_add(1, std::memory_order_relaxed) < 8) {
        std::lock_guard lock{diff_mutex};
        first_diff += fmt::format("[{} at {:#x}] ", what, at);
    }
}
float Xmm(const MidContext* c, int i) {
    float f;
    std::memcpy(&f, c->ymm[i], 4);
    return f;
}
bool SameBits(float a, float b) {
    return Bits(a) == Bits(b);
}

// =====================================================================================================================================================
// Task:TricoPhysicsExtTick_JustAfterPhysicsEnd (0x0124c710).
// Part 1 (when the step time is at least K000): the ext's spring set (+ 0x20, array + 0x10, lock + 0x24) entry by entry: the entry's body (+ 0x210,
// refreshed from the owner + 0x28) when it is a live body (+ 0xac | 2 == 3) and the entry not held (+ 0x120 bit 0): the stretch ratio, the stretch /
// squeeze / slack effect calls (0x018e43b0), the speed effects (a trail component and a burst object, oriented by the body's horizontal speed), the
// body's damping copied from the entry; then the entry's rest length (+ 0xb0) and active bit (+ 0x9c bit 0).
// Part 2: the ext's contact set (+ 0x40, lock + 0x24): pending adds / removals (+ 0x30, 16-byte entries) applied to its list (+ 0x10), then its message
// queue (+ 0x28) read: impact messages raise the entry's peak speed (+ 0x44) and count (+ 0x48), release messages count down and at the last one clamp the
// body's velocities to the entry's limits (+ 0x3c linear, + 0x40 angular).
// =====================================================================================================================================================

/// The stretch effect call the entry takes this step (0 none; 1 stretched, 2 squeezed, 3 slack) and its three arguments.
struct EffectPlan {
    bool active = false; ///< a live body and the entry not held
    int kind = 0;
    float a = 0.0f, b = 0.0f, c = 0.0f;
    bool slack = false; ///< the speed effects run (bl)
};
EffectPlan PlanEffects(u64 e) {
    EffectPlan p;
    const u64 body = R<u64>(e + 0x210);
    if (body == 0) {
        return p;
    }
    const u32 flags = R<u32>(e + 0x120);
    if ((flags & 1) != 0 || (R<u32>(body + 0xac) | 2) != 3) {
        return p;
    }
    p.active = true;
    const float x200 = R<float>(e + 0x200);
    const float x1e0 = R<float>(e + 0x1e0);
    float ratio = 0.0f;
    if (!(Neg(x200) > x1e0)) {
        ratio = K(0x024eb004);
        if (!(x1e0 > x200)) {
            ratio = (x200 + x1e0) / (x200 + x200);
        }
    }
    const float x208 = R<float>(e + 0x208);
    bool low = false;
    if (0.0f > x208 && !(0.0f >= R<float>(e + 0x20c))) {
        const float x204 = R<float>(e + 0x204);
        if (!(K(0x024eb008) > x204)) {
            low = !(x204 > K(0x024eb00c));
        }
    }
    bool high = false;
    if (x208 > 0.0f && K(0x024eb00c) > R<float>(e + 0x204)) {
        high = ratio >= K(0x024eb00c);
    }
    bool slack = false;
    if (!(x208 >= 0.0f) && !(K(0x024eb008) >= R<float>(e + 0x204))) {
        slack = !(ratio > K(0x024eb008));
    }
    p.slack = slack;
    const float x1c0 = R<float>(e + 0x1c0);
    if (0.0f >= x1c0 || (flags & 4) != 0) {
        return p;
    }
    float a = x208 * x1c0;
    a = Abs(a);
    const float b = K(0x024eb010) * R<float>(e + 0x1f4);
    const float c = R<float>(e + 0x1c4);
    if (high) {
        p.kind = 1;
        a = a * K(0x024eb008);
    } else if (low) {
        p.kind = 2;
        a = a * K(0x024eb014);
    } else if (slack) {
        p.kind = 3;
    }
    p.a = a;
    p.b = b;
    p.c = c;
    return p;
}

/// The speed effects' position (owner's + 0x120, + 0x128, + 0x12c with the entry's + 0xac bits as y) and the rotation about y that faces the body's
/// horizontal velocity (the engine's safe normalize with its defaults 0x0689c8d0 / 0x0689c960 below the thresholds 0x0689c900 / 908 / 90c).
struct SpeedVectors {
    alignas(16) float pos[4];
    alignas(16) float rot[4];
    float xx, zz, y; ///< x*x, z*z and y of the body's velocity (the full length test reuses them)
};
SpeedVectors SpeedOf(u64 e, u64 owner, u64 body) {
    SpeedVectors v{};
    const float x = R<float>(body + 0x130);
    const float z = R<float>(body + 0x138);
    const float y = R<float>(body + 0x134);
    const float xx = x * x;
    const float zz = z * z;
    const float hs = zz + xx;
    const float h = Len(hs);
    alignas(16) float fallback[4];
    std::memcpy(fallback, reinterpret_cast<const void*>(Global(0x0689c960)), 16);
    alignas(16) float spread[4] = {h, h, h, h};
    const u64 g8d0 = Global(0x0689c8d0);
    const float k900 = K(0x0689c900);
    const float k908 = K(0x0689c908);
    const float k90c = K(0x0689c90c);
    const float d0 = h < k900 ? R<float>(g8d0) : h;
    const float d2 = !(h >= k908) ? R<float>(g8d0 + 8) : spread[2];
    const float d3 = !(h >= k90c) ? R<float>(g8d0 + 0xc) : spread[3];
    alignas(16) float dir[4];
    dir[0] = x / d0;
    dir[1] = 0.0f;
    dir[2] = z / d2;
    dir[3] = K(0x024eb004) / d3;
    const float* pc = !(h >= k900) ? fallback : dir;
    const float* pd = !(h >= k908) ? fallback : dir;
    const float c = pd[2];
    const float one = K(0x024eb004);
    const float sign = !(0.0f >= pc[0]) ? one : K(0x024eb020);
    const float a = one - c;
    float m = MinSS(a, one);
    m = m * K(0x024eb010);
    const float s1 = Len(a < 0.0f ? 0.0f : m);
    const float b = c + one;
    float m2 = MinSS(b, one);
    m2 = m2 * K(0x024eb010);
    const float s2 = Len(b < 0.0f ? 0.0f : m2);
    v.rot[0] = 0.0f;
    v.rot[1] = s1 * sign;
    v.rot[2] = 0.0f;
    v.rot[3] = s2;
    W<u32>(reinterpret_cast<u64>(&v.pos[0]), R<u32>(owner + 0x120));
    W<u32>(reinterpret_cast<u64>(&v.pos[1]), R<u32>(e + 0xac));
    W<u32>(reinterpret_cast<u64>(&v.pos[2]), R<u32>(owner + 0x128));
    W<u32>(reinterpret_cast<u64>(&v.pos[3]), R<u32>(owner + 0x12c));
    v.xx = xx;
    v.zz = zz;
    v.y = y;
    return v;
}
/// The trail component target (name in the spring set + 0xc, class 0x069b1a20) and whether the trail runs (entry flag 0x20, the entry's + 0xc0 of class
/// 0x06888920 with + 0x40 set).
u64 TrailTarget(u64 set) {
    return G::NamedOfClass(R<u32>(set + 0xc), 0x069b1a20);
}
bool TrailRuns(u64 e, u32 flags, u64 target) {
    if ((flags & 0x20) == 0 || target == 0) {
        return false;
    }
    const u64 c0 = R<u64>(e + 0xc0);
    return c0 != 0 && G::IsClass(c0, 0x06888920) && R<u64>(c0 + 0x40) != 0;
}
/// The burst object's source (name + 0x1d8 at full speed, + 0x1d4 above the low mark; class 0x0688a7a0), 0 when no burst.
u64 BurstSource(u64 e, const SpeedVectors& v) {
    float s = v.y * v.y;
    s = s + v.xx;
    s = s + v.zz;
    const float len = Len(s);
    if (!(len >= R<float>(e + 0x1c8))) {
        return 0;
    }
    const u32 name = len >= R<float>(e + 0x1cc) ? R<u32>(e + 0x1d8) : R<u32>(e + 0x1d4);
    return G::NamedOfClass(name, 0x0688a7a0);
}
void EffectCall(u64 e, u64 owner, const EffectPlan& p) {
    alignas(16) u32 pos[4] = {R<u32>(owner + 0x120), R<u32>(owner + 0x124), R<u32>(owner + 0x128), R<u32>(owner + 0x12c)};
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float, float, float)>(Global(0x018e43b0))(e, reinterpret_cast<u64>(pos), p.a, p.b, p.c);
}
void PlaceAndStart(u64 o, SpeedVectors& v) {
    CallA(0x01d1d830, o, reinterpret_cast<u64>(v.pos));
    CallA(0x01d1dc90, o, reinterpret_cast<u64>(v.rot));
    CallA(0x01d1b720, o, R<u64>(Ext() + 0x60), u64{0});
}
void SpeedEffects(u64 e, u64 owner, u64 body, u64 set) {
    const u32 flags = R<u32>(e + 0x120);
    if ((flags & 0x60) == 0) {
        return;
    }
    SpeedVectors v = SpeedOf(e, owner, body);
    const u32 name = R<u32>(set + 0xc);
    G::NameRefRaw(name);
    const u64 target = TrailTarget(set);
    G::NameUnref(name);
    if (TrailRuns(e, flags, target)) {
        const u64 cls = R<u64>(target + 0x18);
        u64 trail = 0;
        if ((R<u8>(cls + 0x2c) & 2) == 0) {
            const u32 serial = std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(0x069ae924))).fetch_add(1) + 1;
            trail = CallA(0x01d8a050, cls, u64{1}, target, u64{serial});
            G::AddRef(trail);
        }
        u32 next = 0;
        u64 part = G::NextComponent(trail, 0x0689c898, next);
        if (part == 0) {
            part = G::ClassDefault(0x0689c898);
            CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(G::Vcall(trail, 0x28))(trail, part);
            G::WorldWriteUnlock();
        }
        W<u32>(part + 0x34, 1);
        PlaceAndStart(trail, v);
        G::Release(trail);
    }
    const u64 source = BurstSource(e, v);
    if (source == 0 || (flags & 0x40) == 0) {
        return;
    }
    const u64 burst = G::ClassDefault(0x06889730);
    CallA(0x019d0560, burst, source);
    CallA(0x01d1d830, burst, reinterpret_cast<u64>(v.pos));
    CallA(0x01d1dc90, burst, reinterpret_cast<u64>(v.rot));
    W<u8>(burst + 0x280, R<u8>(burst + 0x280) | 1);
    CallA(0x01d1b720, burst, R<u64>(Ext() + 0x60), u64{0});
}
/// The body's damping (+ 0xc4, + 0xbc) set from the entry (+ 0x1ec, + 0x1e8) once after a change (+ 0x1e4), and the entry's stretch (+ 0x1e0).
void TakeDamping(u64 e, u64 body) {
    if (R<u32>(e + 0x1e4) == 0) {
        return;
    }
    W<u32>(e + 0x1e4, 0);
    if (!(R<s8>(e + 0x120) < 0 && R<u32>(e + 0xe4) == 0)) {
        const float a = R<float>(e + 0x1ec);
        if (Abs(R<float>(body + 0xc4) - a) > K(0x024eb000)) {
            W<float>(body + 0xc4, a);
            W<u8>(body + 0x20, R<u8>(body + 0x20) | 2);
        }
        const float b = R<float>(e + 0x1e8);
        if (Abs(R<float>(body + 0xbc) - b) > K(0x024eb000)) {
            W<float>(body + 0xbc, b);
            W<u8>(body + 0x20, R<u8>(body + 0x20) | 2);
        }
    }
    W<float>(e + 0x1e0, R<u32>(e + 0xe4) != 0 ? R<float>(e + 0xa4) - R<float>(e + 0xb0) : K(0x024eb024));
}
float RestLength(u64 e) {
    float a = K(0x024eb028) + R<float>(e + 0x134);
    a = Abs(a);
    const float b = K(0x024eb010) * R<float>(e + 0x124);
    return a + b;
}
/// The entry's active bit (+ 0x9c bit 0) and rest length (+ 0xb0) from `active` (the body path ran) against the entry's own state.
void Settle(u64 e, bool active) {
    const bool on = R<u32>(e + 0x30) != 0 && (R<u8>(e + 0x9c) & 1) == 0 && R<u32>(e + 0xe0) == 0;
    if (active == on) {
        if (active) {
            W<float>(e + 0xb0, RestLength(e));
        }
        return;
    }
    const u32 bits = R<u32>(e + 0x9c);
    if (active) {
        W<u32>(e + 0x9c, bits & ~1u);
        W<float>(e + 0xb0, RestLength(e));
    } else {
        W<u32>(e + 0x9c, bits | 1);
    }
}
void SpringEntry(u64 e, u64 set) {
    const u64 owner = R<u64>(e + 0x28);
    CallA(0x01a98f60, e + 0x210, owner);
    const EffectPlan p = PlanEffects(e);
    Count(springs);
    if (p.active) {
        Count(springs_active);
        const u64 body = R<u64>(e + 0x210);
        if (p.kind != 0) {
            EffectCall(e, owner, p);
        }
        if (p.slack) {
            SpeedEffects(e, owner, body, set);
        }
        TakeDamping(e, body);
    }
    Settle(e, p.active);
}

/// A contact entry's velocities clamped to its limits (linear + 0x3c, angular + 0x40): `out` takes the scaled values of `rb`.
struct Clamped {
    bool lin = false, ang = false;
    float l[3], a[3];
    u32 lw = 0, aw = 0;
};
Clamped ClampOf(u64 e, u64 rb) {
    Clamped r;
    const float x = R<float>(rb + 0x130), y = R<float>(rb + 0x134), z = R<float>(rb + 0x138);
    const float ax = R<float>(rb + 0x140), ay = R<float>(rb + 0x144), az = R<float>(rb + 0x148);
    r.aw = R<u32>(rb + 0x14c);
    float s = y * y;
    s = s + x * x;
    s = s + z * z;
    const float len = Len(s);
    const float mx = R<float>(e + 0x3c);
    if (len > mx) {
        const float inv = K(0x024eb004) / len;
        r.lin = true;
        r.lw = R<u32>(rb + 0x13c);
        r.l[0] = (inv * x) * mx;
        r.l[1] = (inv * y) * mx;
        r.l[2] = (inv * z) * mx;
    }
    float s2 = ay * ay;
    s2 = s2 + ax * ax;
    s2 = s2 + az * az;
    const float len2 = Len(s2);
    const float mx2 = R<float>(e + 0x40);
    if (len2 > mx2) {
        const float inv = K(0x024eb004) / len2;
        r.ang = true;
        r.a[0] = (inv * ax) * mx2;
        r.a[1] = (inv * ay) * mx2;
        r.a[2] = (inv * az) * mx2;
    }
    return r;
}
void ClampWrite(u64 out, const Clamped& r) {
    if (r.lin) {
        W<float>(out + 0x130, r.l[0]);
        W<float>(out + 0x134, r.l[1]);
        W<float>(out + 0x138, r.l[2]);
        W<u32>(out + 0x13c, r.lw);
    }
    if (r.ang) {
        W<float>(out + 0x140, r.a[0]);
        W<float>(out + 0x144, r.a[1]);
        W<float>(out + 0x148, r.a[2]);
        W<u32>(out + 0x14c, r.aw);
    }
}
float ImpactPeak(u64 e, u64 msg) {
    const float x = R<float>(msg + 0xb0), y = R<float>(msg + 0xb4), z = R<float>(msg + 0xb8);
    float s = y * y;
    s = s + x * x;
    s = s + z * z;
    return MaxSS(Len(s), R<float>(e + 0x44));
}
/// The contact set's pending changes (+ 0x30: 16-byte entries, + 0 add flag, + 8 the object) applied to its list (+ 0x10), then emptied.
void ApplyPending(u64 q) {
    CallA(0x01c00b30, q + 0x30);
    const u32 n = R<u32>(q + 0x38);
    const u64 base = R<u64>(q + 0x30);
    for (u32 k = 0; k < n; ++k) {
        const u64 ent = base + 16ull * k;
        const u64 o = R<u64>(ent + 8);
        if (R<u32>(ent) != 0) {
            G::ArrayPush8(q + 0x10, o);
            G::AddRef(o);
            continue;
        }
        const u32 count = R<u32>(q + 0x18);
        const u64 data = R<u64>(q + 0x10);
        u32 i = 0;
        while (i < count && R<u64>(data + 8ull * i) != o) {
            ++i;
        }
        if (i >= count) {
            continue;
        }
        const u64 slot = data + 8ull * i;
        if (const u64 held = R<u64>(slot); held != 0) {
            W<u64>(slot, 0);
            G::Release(held);
        }
        const u64 now = R<u64>(q + 0x10);
        const u32 bytes = R<u32>(q + 0x18) * 8u - (8u * i + 8u);
        CallA(0x024bf538, now + 8ull * i, now + 8ull * i + 8, u64{bytes});
        W<u32>(q + 0x18, R<u32>(q + 0x18) - 1);
    }
    for (u32 k = 0; k < R<u32>(q + 0x38); ++k) {
        const u64 slot = R<u64>(q + 0x30) + 16ull * k + 8;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            G::Release(o);
        }
    }
    G::ShrinkToNothing(q + 0x30);
    G::ArrayUnlock(q + 0x30);
}
void ContactMessages(u64 q) {
    const u32 m = R<u32>(q + 0x18);
    u64 msg = 0;
    while (static_cast<u32>(CallA(0x013c8d70, R<u64>(q + 0x28), reinterpret_cast<u64>(&msg))) != 0) {
        for (u32 i = 0; i < m; ++i) {
            const u64 e = R<u64>(R<u64>(q + 0x10) + 8ll * static_cast<s32>(i));
            CallA(0x01a98f60, e + 0x50, R<u64>(e + 0x28));
            const u64 rb = R<u64>(e + 0x50);
            const u64 out = CallA(0x01c3f830, e);
            if (rb == 0 || out == 0 || R<u32>(msg + 0x10) != R<u32>(rb + 0xc)) {
                continue;
            }
            const u32 kind = R<u32>(msg + 0xc);
            if (kind == R<u32>(Global(0x0688f3bc))) {
                if (R<u32>(R<u64>(msg + 0x18) + 0xac) != 0) {
                    Count(impacts);
                    W<float>(e + 0x44, ImpactPeak(e, msg));
                    W<u32>(e + 0x48, R<u32>(e + 0x48) + 1);
                }
            } else if (kind == R<u32>(Global(0x0688f3c0))) {
                const s32 left = R<s32>(e + 0x48);
                W<s32>(e + 0x48, left - 1);
                if (left <= 1) {
                    if ((R<u8>(e + 0x34) & 1) == 0) {
                        Count(clamps);
                        ClampWrite(out, ClampOf(e, rb));
                    }
                    W<u64>(e + 0x44, 0);
                }
            }
            break;
        }
    }
    CallA(0x01777320, R<u64>(q + 0x28));
    if (msg != 0) {
        const u64 o = msg;
        msg = 0;
        G::Release(o);
    }
}
void JustAfterBody() {
    const u64 ext = Ext();
    if (!(K(0x024eb000) > R<float>(R<u64>(Global(App)) + 0x19c))) {
        const u64 set = R<u64>(ext + 0x20);
        CallA(0x01bfd920, set + 0x10);
        const u32 n = R<u32>(set + 0x18);
        for (u32 i = 0; i < n; ++i) {
            SpringEntry(R<u64>(R<u64>(set + 0x10) + 8ll * static_cast<s32>(i)), set);
        }
        G::ArrayUnlock(set + 0x10);
    }
    const u64 q = R<u64>(ext + 0x40);
    G::SpinLock(q + 0x24);
    ApplyPending(q);
    ContactMessages(q);
    G::SpinUnlock(q + 0x24);
}

// ---- just-after checks (mid hooks in the engine's task) ----
struct AfterCheckState {
    u64 entry = 0;
    EffectPlan plan;
    bool effect_seen = false;
    bool via_damping = false;
    // the damping step's result
    u32 e1e4 = 0;
    float e1e0 = 0.0f, bc4 = 0.0f, bbc = 0.0f;
    u8 b20 = 0;
    bool damping_ready = false;
    // the settle step's result
    u32 e9c = 0;
    float eb0 = 0.0f;
    bool settle_ready = false;
    // the speed effects
    SpeedVectors vectors{};
    bool trail_expected = false, burst_expected = false, trail_seen = false, burst_seen = false, speed_ready = false;
    // the contact clamp
    Clamped clamp{};
    u64 clamp_out = 0;
    bool clamp_ready = false;
};
thread_local AfterCheckState ac;

u64 PS4_SYSV_ABI AfterLoopTop(MidContext* c) { // 0x0124c7be, after the body refresh: r15 = entry
    if (!Verify("after")) {
        return 0;
    }
    ac = AfterCheckState{};
    ac.entry = c->r15;
    ac.plan = PlanEffects(c->r15);
    return 0;
}
void EffectSite(MidContext* c, int kind) {
    if (!Verify("after") || ac.entry != c->r15) {
        return;
    }
    ac.effect_seen = true;
    Check(ac.plan.kind == kind, "after: effect kind", c->rip);
    Check(SameBits(Xmm(c, 0), ac.plan.a) && SameBits(Xmm(c, 1), ac.plan.b) && SameBits(Xmm(c, 2), ac.plan.c), "after: effect arguments", c->rip);
}
u64 PS4_SYSV_ABI AfterEffectHigh(MidContext* c) { // 0x0124c982
    EffectSite(c, 1);
    return 0;
}
u64 PS4_SYSV_ABI AfterEffectLow(MidContext* c) { // 0x0124c9bf
    EffectSite(c, 2);
    return 0;
}
u64 PS4_SYSV_ABI AfterEffectSlack(MidContext* c) { // 0x0124ca38
    EffectSite(c, 3);
    return 0;
}
u64 PS4_SYSV_ABI AfterSpeed(MidContext* c) { // 0x0124ca68: the speed effects start (r15 entry, r14 owner, r8 body)
    if (!Verify("after") || ac.entry != c->r15) {
        return 0;
    }
    Check(ac.plan.slack, "after: speed effects not planned", c->rip);
    const u64 e = c->r15;
    const u32 flags = R<u32>(e + 0x120);
    const u64 set = R<u64>(Ext() + 0x20);
    ac.vectors = SpeedOf(e, c->r14, c->r8);
    ac.trail_expected = TrailRuns(e, flags, TrailTarget(set));
    ac.burst_expected = (flags & 0x40) != 0 && BurstSource(e, ac.vectors) != 0;
    ac.speed_ready = true;
    return 0;
}
void PlaceSite(MidContext* c, bool trail) {
    if (!Verify("after") || !ac.speed_ready) {
        return;
    }
    (trail ? ac.trail_seen : ac.burst_seen) = true;
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - 0x40), ac.vectors.pos, 16) == 0, "after: effect position", c->rip);
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - 0x60), ac.vectors.rot, 16) == 0, "after: effect rotation", c->rip);
}
u64 PS4_SYSV_ABI AfterTrailPlace(MidContext* c) { // 0x0124d02c
    PlaceSite(c, true);
    return 0;
}
u64 PS4_SYSV_ABI AfterBurstPlace(MidContext* c) { // 0x0124d32d
    PlaceSite(c, false);
    return 0;
}
u64 PS4_SYSV_ABI AfterDamping(MidContext* c) { // 0x0124d380: the active path's damping step (r15 entry, r8 body)
    if (!Verify("after") || ac.entry != c->r15) {
        return 0;
    }
    Check(ac.plan.active, "after: active path not planned", c->rip);
    if (ac.speed_ready) {
        Check(ac.trail_seen == ac.trail_expected, "after: trail choice", c->rip);
        Check(ac.burst_seen == ac.burst_expected, "after: burst choice", c->rip);
    }
    const u64 e = c->r15, body = c->r8;
    // ours on copies: the entry and body fields the step reads and writes
    alignas(16) u8 ecopy[0x220], bcopy[0xd0];
    std::memcpy(ecopy, reinterpret_cast<const void*>(e), sizeof(ecopy));
    std::memcpy(bcopy, reinterpret_cast<const void*>(body), sizeof(bcopy));
    TakeDamping(reinterpret_cast<u64>(ecopy), reinterpret_cast<u64>(bcopy));
    ac.e1e4 = R<u32>(reinterpret_cast<u64>(ecopy) + 0x1e4);
    ac.e1e0 = R<float>(reinterpret_cast<u64>(ecopy) + 0x1e0);
    ac.bc4 = R<float>(reinterpret_cast<u64>(bcopy) + 0xc4);
    ac.bbc = R<float>(reinterpret_cast<u64>(bcopy) + 0xbc);
    ac.b20 = R<u8>(reinterpret_cast<u64>(bcopy) + 0x20);
    ac.damping_ready = true;
    ac.via_damping = true;
    return 0;
}
u64 PS4_SYSV_ABI AfterSettle(MidContext* c) { // 0x0124d450: the settle step (r10 active, cl damping ran)
    if (!Verify("after") || ac.entry != c->r15) {
        return 0;
    }
    const u64 e = c->r15;
    Check((c->r10 & 0xffffffffu) == (ac.plan.active ? 1u : 0u) && ((c->rcx & 0xff) != 0) == ac.via_damping, "after: path", c->rip);
    if (ac.damping_ready) {
        const u64 body = R<u64>(e + 0x210);
        Check(R<u32>(e + 0x1e4) == ac.e1e4 && SameBits(R<float>(e + 0x1e0), ac.e1e0) && SameBits(R<float>(body + 0xc4), ac.bc4) &&
                  SameBits(R<float>(body + 0xbc), ac.bbc) && R<u8>(body + 0x20) == ac.b20,
              "after: damping", c->rip);
    }
    alignas(16) u8 ecopy[0x220];
    std::memcpy(ecopy, reinterpret_cast<const void*>(e), sizeof(ecopy));
    Settle(reinterpret_cast<u64>(ecopy), ac.plan.active);
    ac.e9c = R<u32>(reinterpret_cast<u64>(ecopy) + 0x9c);
    ac.eb0 = R<float>(reinterpret_cast<u64>(ecopy) + 0xb0);
    ac.settle_ready = true;
    return 0;
}
u64 PS4_SYSV_ABI AfterLoopEnd(MidContext* c) { // 0x0124d4ea
    if (!Verify("after") || ac.entry != c->r15) {
        return 0;
    }
    Check(ac.effect_seen == (ac.plan.kind != 0), "after: effect call", c->rip);
    if (ac.settle_ready) {
        Check(R<u32>(c->r15 + 0x9c) == ac.e9c && SameBits(R<float>(c->r15 + 0xb0), ac.eb0), "after: settle", c->rip);
    }
    ac.entry = 0;
    return 0;
}
u64 PS4_SYSV_ABI AfterImpact(MidContext* c) { // 0x0124d9e7: xmm0 = the new peak (rbx entry, [rbp - 0xd0] the message)
    if (!Verify("after")) {
        return 0;
    }
    Check(SameBits(Xmm(c, 0), ImpactPeak(c->rbx, R<u64>(c->rbp - 0xd0))), "after: impact peak", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI AfterClampStart(MidContext* c) { // 0x0124dac0 (rbx entry, r13 body, rax output)
    if (!Verify("after")) {
        return 0;
    }
    ac.clamp = ClampOf(c->rbx, c->r13);
    ac.clamp_out = c->rax;
    ac.clamp_ready = true;
    return 0;
}
u64 PS4_SYSV_ABI AfterClampEnd(MidContext* c) { // 0x0124dc2a
    if (!Verify("after") || !ac.clamp_ready) {
        return 0;
    }
    ac.clamp_ready = false;
    const u64 out = ac.clamp_out;
    const Clamped& r = ac.clamp;
    bool same = true;
    if (r.lin) {
        same = same && SameBits(R<float>(out + 0x130), r.l[0]) && SameBits(R<float>(out + 0x134), r.l[1]) && SameBits(R<float>(out + 0x138), r.l[2]) &&
               R<u32>(out + 0x13c) == r.lw;
    }
    if (r.ang) {
        same = same && SameBits(R<float>(out + 0x140), r.a[0]) && SameBits(R<float>(out + 0x144), r.a[1]) && SameBits(R<float>(out + 0x148), r.a[2]) &&
               R<u32>(out + 0x14c) == r.aw;
    }
    Check(same, "after: velocity clamp", c->rip);
    return 0;
}

// =====================================================================================================================================================
// Task:TricoPhysicsExtTick_AnimationPostPhysicsTick (0x01249ed0).
// Part 1: the ext's link set (+ 0x10, 0x60-byte entries from the back, lock + 0x24): a live link (+ 0x34 & 3 == 2, + 0x30) between two live objects
// (its ends + 0x38 / + 0x40, each end's object + 0x28) places the second end's body at the entry's local matrix (+ 0x20) times the first end's world matrix.
// Part 2: each object of the ext's per-frame set (+ 0x38) told the step (virtual + 0x48).
// Part 3 (when the step time is at least K(0x024eafec)): the ext's chain set (+ 0x18, 0xf0-byte entries): each live chained body (+ 0xd8) is placed at its
// chain node; when it moved far or fast (or was recently grabbed, + 0xe0) its joints are snapped and messages sent, else its joints follow by the
// offset; + 0xe0 counts down.
// =====================================================================================================================================================

struct M4 {
    alignas(16) float m[16];
};
/// The engine's 4x4 product (row i of `a` times `b`): (a1*b1 + a0*b0) + (a2*b2 + a3*b3) per element.
M4 Mul(u64 a, u64 b) {
    M4 out{};
    for (int i = 0; i < 4; ++i) {
        const float a0 = R<float>(a + 16ull * i), a1 = R<float>(a + 16ull * i + 4), a2 = R<float>(a + 16ull * i + 8), a3 = R<float>(a + 16ull * i + 12);
        for (int k = 0; k < 4; ++k) {
            const float b0 = R<float>(b + 4ull * k), b1 = R<float>(b + 16 + 4ull * k), b2 = R<float>(b + 32 + 4ull * k), b3 = R<float>(b + 48 + 4ull * k);
            const float t1 = a1 * b1;
            const float t0 = a0 * b0;
            const float t2 = a2 * b2;
            const float t3 = a3 * b3;
            const float s01 = t1 + t0;
            const float s23 = t2 + t3;
            out.m[4 * i + k] = s01 + s23;
        }
    }
    return out;
}
/// The engine's inlined point transform: `p` (x, y, z at p, p + 4, p + 8) minus the rotation of `v` by quaternion `q` in its exact operation order;
/// the fourth word is `p`'s.
struct P4 {
    alignas(16) float v[4];
};
P4 RotOff(const float q[4], const float v[3], u64 p) {
    const float q0 = q[0], q1 = q[1], q2 = q[2], q3 = q[3];
    const float v0 = v[0], v1 = v[1], v2 = v[2];
    float t0 = q3 * v0;
    t0 = t0 - q2 * v1;
    t0 = t0 + v2 * q1;
    float t1 = q2 * v0;
    t1 = t1 - v2 * q0;
    t1 = t1 + q3 * v1;
    float t2 = v1 * q0;
    t2 = t2 - q1 * v0;
    t2 = q3 * v2 + t2;
    float t3 = Neg(q0 * v0);
    t3 = t3 - (q2 * v2 + q1 * v1);
    P4 r;
    float o0 = R<float>(p) - t3 * q0;
    o0 = o0 - t1 * q2;
    o0 = o0 + (t2 * q1 + t0 * q3);
    float o1 = R<float>(p + 4) - t3 * q1;
    o1 = o1 - t2 * q0;
    o1 = o1 + (t1 * q3 + t0 * q2);
    float o2 = (t2 * q3 - t3 * q2) + R<float>(p + 8);
    o2 = t1 * q0 + o2;
    o2 = o2 - t0 * q1;
    r.v[0] = o0;
    r.v[1] = o1;
    r.v[2] = o2;
    W<u32>(reinterpret_cast<u64>(&r.v[3]), R<u32>(p + 0xc));
    return r;
}
u64 World() {
    return R<u64>(R<u64>(Global(App)) + 0x108);
}
void LockedCall(u64 f, u64 o) {
    G::WorldReadLock(World());
    CallA(f, o);
    G::WorldReadUnlock(World());
}
/// A body's world matrix brought up to date (0x01d1b320), its transform applied (0x01d1c3b0) and its state pushed (0x01d1c410), each under the world's
/// read lock as the engine takes it.
void Sync(u64 o) {
    LockedCall(0x01d1b320, o);
}
void Apply(u64 o) {
    LockedCall(0x01d1c3b0, o);
}
void Push(u64 o) {
    G::WorldReadLock(World());
    CallA(0x01d1c410, o, u64{0});
    G::WorldReadUnlock(World());
}
/// The first component of `o` of the class in `class_global` (from index 0).
u64 FirstComponent(u64 o, u64 class_global) {
    u32 next = 0;
    return G::NextComponent(o, class_global, next);
}
bool NameHas(u64 o, u64 text_global) {
    return std::strstr(G::NameTextOf(R<u32>(o + 0x210)), reinterpret_cast<const char*>(Global(text_global))) != nullptr;
}

void LinkSet(u64 ext) {
    const u64 set = R<u64>(ext + 0x10);
    CallA(0x01a992d0, set + 0x10);
    const s32 n = static_cast<s32>(R<u32>(set + 0x18));
    for (s32 i = n - 1; i >= 0; --i) {
        const u64 obj = R<u64>(R<u64>(set + 0x10) + 0x60ull * i);
        if ((R<u32>(obj + 0x34) & 3) != 2 || R<u32>(obj + 0x30) == 0) {
            continue;
        }
        CallA(0x01a98f60, obj + 0x40, R<u64>(obj + 0x28));
        const u64 c = R<u64>(obj + 0x40);
        const u64 a = R<u64>(obj + 0x38);
        const u64 moved = c != 0 ? R<u64>(c + 0x28) : 0;
        const u64 anchor = a != 0 ? R<u64>(a + 0x28) : 0;
        if (moved == 0 || anchor == 0 || (R<u32>(moved + 0x24) & 1) == 0 || (R<u8>(anchor + 0x24) & 1) == 0) {
            continue;
        }
        Count(links);
        Sync(anchor);
        M4 m = Mul(R<u64>(set + 0x10) + 0x60ull * i + 0x20, anchor + 0x70);
        Sync(moved);
        CallA(0x01d1e960, moved, reinterpret_cast<u64>(m.m), u64{0});
        Apply(moved);
        Push(moved);
    }
    G::ArrayUnlock(set + 0x10);
}
void StepSet(u64 ext) {
    const u64 set = R<u64>(ext + 0x38);
    CallA(0x01bfc0e0, set + 0x10);
    const u32 n = R<u32>(set + 0x18);
    for (u32 i = 0; i < n; ++i) {
        G::VcallVoid(R<u64>(R<u64>(set + 0x10) + 8ll * static_cast<s32>(i)), 0x48);
    }
    G::ArrayUnlock(set + 0x10);
}

/// The message manager (App + 0xb0): its recursive lock (+ 0x348 mutex, + 0x350 owner, + 0x358 depth) and its record buffer (+ 0x388, used + 0x390,
/// room + 0x394): 0x20-byte records {vtable, size 0x18 | type << 32... as the engine writes them, name}.
void MgrLock(u64 mgr) {
    const u64 self = CallA(G::PthreadSelf);
    if (R<u64>(mgr + 0x350) != self) {
        CallA(G::MutexLock, mgr + 0x348);
        W<u64>(mgr + 0x350, self);
    }
    W<s32>(mgr + 0x358, R<s32>(mgr + 0x358) + 1);
}
void MgrUnlock(u64 mgr) {
    W<s32>(mgr + 0x358, R<s32>(mgr + 0x358) - 1);
    if (R<s32>(mgr + 0x358) == 0) {
        W<u64>(mgr + 0x350, 0);
        CallA(G::MutexUnlock, mgr + 0x348);
    }
}
void MgrRecord(u32 name, bool released) {
    const u64 mgr = R<u64>(R<u64>(Global(App)) + 0xb0);
    MgrLock(mgr);
    const u64 q = R<u64>(mgr + 0x390);
    const u32 used = static_cast<u32>(q);
    const u32 next = used + 0x20;
    if (next < static_cast<u32>(q >> 32)) {
        const u64 rec = R<u64>(mgr + 0x388) + used;
        W<u64>(rec + 8, released ? 0x1800000006ull : 0x1800000001ull);
        W<u64>(rec, Global(0x026d3e38));
        G::NameRefRaw(name);
        W<u32>(rec + 0x10, name);
        W<u64>(rec, Global(released ? 0x026d7478 : 0x026df300));
        if (released) {
            W<u32>(rec + 0x14, 0);
        }
        W<u32>(mgr + 0x390, next);
    }
    MgrUnlock(mgr);
}
u32 HeldName(u64 comp) {
    const u32 id = R<u32>(comp + 0xc);
    if (id != 0) {
        G::NameRefRaw(id);
    }
    return id;
}
/// A component's grab / release notes: a type 1 record, a 0x50 message posted to the manager (0x014ee4b0), a type 6 record; each under its own
/// reference to the component's name (+ 0xc).
void Notify(u64 comp) {
    const u32 a = HeldName(comp);
    MgrRecord(a, false);
    G::NameUnref(a);
    alignas(16) u8 msg[0x50] = {};
    W<u64>(reinterpret_cast<u64>(msg), Global(0x026d3e18));
    W<u32>(reinterpret_cast<u64>(msg) + 0xc, 0x50);
    W<u32>(reinterpret_cast<u64>(msg) + 0x40, 3);
    const u32 b = HeldName(comp);
    W<u32>(reinterpret_cast<u64>(msg) + 0x10, b);
    CallA(0x014ee4b0, R<u64>(R<u64>(Global(App)) + 0xb0), reinterpret_cast<u64>(msg), u64{1});
    W<u64>(reinterpret_cast<u64>(msg), Global(0x026d3e38));
    if (b != 0) {
        G::NameUnref(b);
        W<u32>(reinterpret_cast<u64>(msg) + 0x10, 0);
    }
    const u32 c = HeldName(comp);
    MgrRecord(c, true);
    G::NameUnref(c);
}
/// An instance of a constraint target (0x01d8a050 with a fresh serial), 0 when the target's class makes none (+ 0x2c bit 1).
u64 Instance(u64 t) {
    const u64 cls = R<u64>(t + 0x18);
    if ((R<u8>(cls + 0x2c) & 2) != 0) {
        return 0;
    }
    const u32 serial = std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(0x069ae924))).fetch_add(1) + 1;
    return CallA(0x01d8a050, cls, u64{1}, t, u64{serial});
}
/// The body's constraint components (class 0x069aeb28) re-targeted: kind 4 / 5 one target (+ 0x80), kind 6 three (+ 0x80, + 0x90, + 0x88 in that
/// order). The engine's search resumes two slots after a found one (it skips the next slot); kept.
void Constraints(u64 b2) {
    G::CallA(0x0120d030, b2 + 0x30);
    u64 found = 0;
    u32 resume = 0;
    {
        const u64 wanted = R<u64>(Global(0x069aeb28));
        for (u32 k = 0, n = R<u32>(b2 + 0x60); k < n; ++k) {
            const u64 c = R<u64>(R<u64>(b2 + 0x58) + 8ull * k);
            if (c != 0 && (R<u64>(c + 0x18) == wanted || G::IsClass(c, 0x069aeb28))) {
                found = c;
                resume = k + 1;
                break;
            }
        }
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(b2 + 0x30)).fetch_sub(1);
    while (found != 0) {
        const u64 node = R<u64>(found + 0x60);
        const u32 kind = R<u32>(node + 0x38);
        if (kind == 4) {
            if (const u64 t = R<u64>(node + 0x80); t != 0) {
                CallA(0x01aa0530, node, Instance(t));
            }
        } else if (kind == 5) {
            if (const u64 t = R<u64>(node + 0x80); t != 0) {
                CallA(0x01aa0600, node, Instance(t));
            }
        } else if (kind == 6) {
            const u64 ta = R<u64>(node + 0x80), tb = R<u64>(node + 0x88), tc = R<u64>(node + 0x90);
            if (ta != 0) {
                CallA(0x01aa02c0, node, Instance(ta));
            }
            if (tc != 0) {
                CallA(0x01aa0390, node, Instance(tc));
            }
            if (tb != 0) {
                CallA(0x01aa0460, node, Instance(tb));
            }
        }
        const u64 wanted = R<u64>(Global(0x069aeb28));
        ++resume;
        G::CallA(0x0120d030, b2 + 0x30);
        found = 0;
        for (u32 k = resume, n = R<u32>(b2 + 0x60); k < n; ++k) {
            const u64 c = R<u64>(R<u64>(b2 + 0x58) + 8ull * k);
            if (c != 0 && (R<u64>(c + 0x18) == wanted || G::IsClass(c, 0x069aeb28))) {
                found = c;
                resume = k + 1;
                break;
            }
        }
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(b2 + 0x30)).fetch_sub(1);
    }
}

/// The chain step's offset of the body (its new place minus its old one, before it is moved).
struct ChainPlace {
    P4 pos;
    float d[3];
};
ChainPlace ChainPlaceOf(u64 obj, u64 b2, const float q[4], u64 node) {
    ChainPlace c;
    const float v[3] = {R<float>(obj + 0x50), R<float>(obj + 0x54), R<float>(obj + 0x58)};
    c.pos = RotOff(q, v, node);
    c.d[0] = c.pos.v[0] - R<float>(b2 + 0x120);
    c.d[1] = c.pos.v[1] - R<float>(b2 + 0x124);
    c.d[2] = c.pos.v[2] - R<float>(b2 + 0x128);
    return c;
}
/// The snap test: recently grabbed (+ 0xe0 > 0), spinning (|angular|^2 > K(0x024eaff0)), far from its owner (> K(0x024eaff4)) or fast (> K(0x024eaffc)).
bool Snaps(u64 obj, s32 grabbed, const P4& pos, const float d[3]) {
    bool snap = grabbed > 0;
    if (grabbed <= 0) {
        const u64 rb = R<u64>(obj + 0x80);
        const float ax = R<float>(rb + 0x140), ay = R<float>(rb + 0x144), az = R<float>(rb + 0x148);
        float s = ay * ay;
        s = s + ax * ax;
        s = s + az * az;
        snap = s > K(0x024eaff0) ? true : snap;
    }
    if (!snap) {
        const u64 o = R<u64>(obj + 0x28);
        const float e0 = pos.v[0] - R<float>(o + 0x120);
        const float e1 = pos.v[1] - R<float>(o + 0x124);
        const float e2 = pos.v[2] - R<float>(o + 0x128);
        float s = e1 * e1;
        s = s + e0 * e0;
        s = s + e2 * e2;
        snap = s > K(0x024eaff4) ? true : snap;
    }
    if (!snap) {
        const float inv = K(0x024eaff8) / R<float>(R<u64>(Global(App)) + 0x19c);
        const float f0 = inv * d[0], f1 = inv * d[1], f2 = inv * d[2];
        float s = f1 * f1;
        s = s + f0 * f0;
        s = s + f2 * f2;
        snap = s > K(0x024eaffc);
    }
    return snap;
}
/// A joint that may follow: not a "break" joint, or one whose breaker (class 0x0688c6d8) is intact (+ 0x34 bit 0 clear, + 0x38 set).
bool JointFollows(u64 j) {
    if (!NameHas(j, 0x0259902b)) {
        return true;
    }
    const u64 b = FirstComponent(j, 0x0688c6d8);
    return b != 0 && (R<u8>(b + 0x34) & 1) == 0 && R<u64>(b + 0x38) != 0;
}
P4 Followed(u64 j, const float d[3]) {
    P4 p;
    p.v[0] = R<float>(j + 0x120) + d[0];
    p.v[1] = R<float>(j + 0x124) + d[1];
    p.v[2] = R<float>(j + 0x128) + d[2];
    W<u32>(reinterpret_cast<u64>(&p.v[3]), R<u32>(j + 0x12c));
    return p;
}
void FollowJoints(u64 obj, const float d[3]) {
    const u64 js = R<u64>(R<u64>(obj + 0x28) + 0x38);
    G::WorldReadLock(World());
    const u32 n = R<u32>(js + 0x48);
    for (u32 k = 0; k < n; ++k) {
        const u64 j = R<u64>(R<u64>(js + 0x40) + 8ll * static_cast<s32>(k));
        alignas(16) u8 orig[16];
        std::memcpy(orig, reinterpret_cast<const void*>(j + 0x120), 16);
        if (!JointFollows(j)) {
            continue;
        }
        P4 p = Followed(j, d);
        CallA(0x01d1d830, j, reinterpret_cast<u64>(p.v));
        Apply(j);
        Push(j);
        CallA(0x01d1d830, j, reinterpret_cast<u64>(orig));
        Apply(j);
    }
    G::WorldReadUnlock(World());
}
/// The snapped body's place from its grab node (0x01a9e4e0 of + 0x48) and its own rotation (+ 0x140).
P4 SnapPlace(u64 b2, u64 node) {
    float q[4];
    std::memcpy(q, reinterpret_cast<const void*>(b2 + 0x140), 16);
    const float v[3] = {R<float>(node + 0x50), R<float>(node + 0x54), R<float>(node + 0x58)};
    return RotOff(q, v, b2 + 0x120);
}
/// A snapped joint's matrix: the body's matrix, for "weight" joints with the translation moved by the rotation's (0x013731a0) offset.
M4 JointMatrix(u64 j, const M4& m, u64 b2, const float* o) {
    M4 r = m;
    if (std::strstr(G::NameTextOf(R<u32>(j + 0x210)), reinterpret_cast<const char*>(Global(0x024da3d7))) == nullptr) {
        return r;
    }
    float t0 = r.m[12] - o[0];
    t0 = t0 + o[12];
    float t1 = r.m[13] - o[1];
    t1 = t1 + o[13];
    float t2 = r.m[14] - o[2];
    t2 = t2 + o[14];
    r.m[12] = t0;
    r.m[13] = t1;
    r.m[14] = t2;
    W<u32>(reinterpret_cast<u64>(&r.m[15]), 0x3f800000u);
    (void)b2;
    return r;
}
void SnapJoints(u64 obj, u64 b2) {
    Notify(FirstComponent(b2, 0x069af960));
    const u64 node = CallA(0x01a9e4e0, obj + 0x48);
    alignas(16) float q[4];
    std::memcpy(q, reinterpret_cast<const void*>(b2 + 0x140), 16);
    P4 pos = SnapPlace(b2, node);
    M4 m{};
    CallA(0x01270c50, reinterpret_cast<u64>(m.m), reinterpret_cast<u64>(q), reinterpret_cast<u64>(pos.v));
    const u64 js = R<u64>(R<u64>(obj + 0x28) + 0x38);
    Sync(js);
    G::WorldReadLock(World());
    const u32 n = R<u32>(js + 0x48);
    for (u32 k = 0; k < n; ++k) {
        const u64 j = R<u64>(R<u64>(js + 0x40) + 8ll * static_cast<s32>(k));
        if (!JointFollows(j)) {
            continue;
        }
        const u64 grip = FirstComponent(j, 0x069af960);
        if (grip == 0) {
            continue;
        }
        alignas(16) float o[16] = {};
        if (std::strstr(G::NameTextOf(R<u32>(j + 0x210)), reinterpret_cast<const char*>(Global(0x024da3d7))) != nullptr) {
            alignas(16) float qq[4];
            std::memcpy(qq, reinterpret_cast<const void*>(b2 + 0x140), 16);
            CallA(0x013731a0, reinterpret_cast<u64>(o), reinterpret_cast<u64>(qq));
        }
        M4 jm = JointMatrix(j, m, b2, o);
        CallA(0x01d1e960, j, reinterpret_cast<u64>(jm.m), u64{1});
        Apply(j);
        Push(j);
        Notify(grip);
    }
    Apply(js);
    Push(js);
    G::WorldReadUnlock(World());
    Constraints(b2);
}
void ChainEntry(u64 base) {
    const u64 obj = R<u64>(base + 0xd0);
    const u64 owner = R<u64>(obj + 0x28);
    if (owner == 0 || (R<u32>(obj + 0x34) & 1) != 0 || (R<u8>(owner + 0x24) & 1) == 0) {
        return;
    }
    const u64 b2 = R<u64>(base + 0xd8);
    if (b2 == 0) {
        return;
    }
    const u64 counter = base + 0xe0;
    const s32 grabbed = R<s32>(counter);
    const u64 chain = R<u64>(base + 0xc8);
    s32 left = grabbed;
    if (R<u64>(chain + 0x10) != 0 && R<u32>(chain + 0x38) != 0) {
        Count(chains);
        const u64 node = R<u64>(chain + 0x30);
        alignas(16) u32 qin[4] = {Bits(R<float>(node + 0x10)) ^ R<u32>(Global(0x02507a30)), Bits(R<float>(node + 0x14)) ^ R<u32>(Global(0x02507a30)),
                                  Bits(R<float>(node + 0x18)) ^ R<u32>(Global(0x02507a30)), R<u32>(node + 0x1c)};
        alignas(16) float q[4] = {};
        CallA(0x01a9ffe0, reinterpret_cast<u64>(q), reinterpret_cast<u64>(qin), b2);
        ChainPlace c = ChainPlaceOf(obj, b2, q, node);
        M4 m{};
        CallA(0x01270c50, reinterpret_cast<u64>(m.m), reinterpret_cast<u64>(q), reinterpret_cast<u64>(c.pos.v));
        CallA(0x01d1e960, b2, reinterpret_cast<u64>(m.m), u64{1});
        const u64 post = R<u64>(R<u64>(Global(PostBlock)) + 0x98);
        u64 at = post + 0x28;
        if ((R<u8>(post + 0x134) & 1) != 0) {
            const u64 app = R<u64>(Global(App));
            at = app + 8ull * R<u32>(app + 0x88) + 0x58;
        }
        CallA(0x01ce5bd0, R<u64>(at) + 0x31e30, chain);
        if (grabbed <= 0) {
            CallA(0x01a98f60, obj + 0x80, R<u64>(obj + 0x28));
        }
        if (Snaps(obj, grabbed, c.pos, c.d)) {
            Count(snaps);
            SnapJoints(obj, b2);
        } else {
            FollowJoints(obj, c.d);
        }
        left = R<s32>(counter);
    }
    s32 v = static_cast<s32>(static_cast<u32>(left) - 1u);
    W<s32>(counter, v < 0 ? 0 : v);
}
void ChainSet(u64 ext) {
    const u64 set = R<u64>(ext + 0x18);
    CallA(0x01a9f030, set + 0x10);
    const u32 n = R<u32>(set + 0x18);
    for (u32 i = 0; i < n; ++i) {
        ChainEntry(R<u64>(set + 0x10) + 0xf0ull * static_cast<s32>(i));
    }
    G::ArrayUnlock(set + 0x10);
}
void AnimPostBody() {
    const u64 ext = Ext();
    LinkSet(ext);
    StepSet(ext);
    if (!(K(0x024eafec) > R<float>(R<u64>(Global(App)) + 0x19c))) {
        ChainSet(ext);
    }
}

// ---- anim-post checks ----
struct AnimCheckState {
    u64 link = 0;
    bool link_expected = false, link_seen = false;
    bool chain_ready = false;
    ChainPlace chain{};
    u64 chain_obj = 0;
    P4 snap_pos{};
    bool snap_ready = false;
};
thread_local AnimCheckState an;

u64 PS4_SYSV_ABI AnimLinkTop(MidContext* c) { // 0x01249f6e, after the end refresh: rbx = the link object
    if (!Verify("anim")) {
        return 0;
    }
    const u64 obj = c->rbx;
    an.link = obj;
    const u64 cc = R<u64>(obj + 0x40);
    const u64 a = R<u64>(obj + 0x38);
    const u64 moved = cc != 0 ? R<u64>(cc + 0x28) : 0;
    const u64 anchor = a != 0 ? R<u64>(a + 0x28) : 0;
    an.link_expected = moved != 0 && anchor != 0 && (R<u32>(moved + 0x24) & 1) != 0 && (R<u8>(anchor + 0x24) & 1) != 0;
    an.link_seen = false;
    return 0;
}
u64 PS4_SYSV_ABI AnimLinkPlace(MidContext* c) { // 0x0124a33d: [rbp - 0x140] the matrix for the moved end (r15 the entry offset)
    if (!Verify("anim")) {
        return 0;
    }
    an.link_seen = true;
    const u64 entry = R<u64>(R<u64>(c->rbp - 0x1f0)) + c->r15;
    const u64 obj = R<u64>(entry);
    const u64 anchor = R<u64>(R<u64>(obj + 0x38) + 0x28);
    const M4 m = Mul(entry + 0x20, anchor + 0x70);
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - 0x140), m.m, 64) == 0, "anim: link matrix", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI AnimLinkEnd(MidContext* c) { // 0x0124a410
    if (!Verify("anim") || an.link == 0) {
        return 0;
    }
    Check(an.link_seen == an.link_expected, "anim: link choice", c->rip);
    an.link = 0;
    return 0;
}
u64 PS4_SYSV_ABI AnimChainPlace(MidContext* c) { // 0x0124a71c: [rbp - 0x1d0] the body's new place (r12 obj, r14 chain, r15 body, q at rbp - 0x1b0)
    if (!Verify("anim")) {
        return 0;
    }
    float q[4];
    std::memcpy(q, reinterpret_cast<const void*>(c->rbp - 0x1b0), 16);
    an.chain = ChainPlaceOf(c->r12, c->r15, q, R<u64>(c->r14 + 0x30));
    an.chain_obj = c->r12;
    an.chain_ready = true;
    const u64 at = c->rbp - 0x1d0;
    Check(SameBits(R<float>(at), an.chain.pos.v[0]) && SameBits(R<float>(at + 4), an.chain.pos.v[1]) && SameBits(R<float>(at + 8), an.chain.pos.v[2]) &&
              (c->rax & 0xffffffffu) == R<u32>(reinterpret_cast<u64>(&an.chain.pos.v[3])),
          "anim: chain place", c->rip);
    return 0;
}
void ChainBranch(MidContext* c, bool snapped) {
    if (!Verify("anim") || !an.chain_ready) {
        return;
    }
    an.chain_ready = false;
    const u64 obj = an.chain_obj;
    const u64 base_counter = R<u64>(c->rbp - 0x200);
    Check(SameBits(R<float>(c->rbp - 0x218), an.chain.d[0]) && SameBits(R<float>(c->rbp - 0x220), an.chain.d[1]) &&
              SameBits(R<float>(c->rbp - 0x228), an.chain.d[2]),
          "anim: chain offset", c->rip);
    Check(Snaps(obj, R<s32>(base_counter), an.chain.pos, an.chain.d) == snapped, "anim: snap choice", c->rip);
}
u64 PS4_SYSV_ABI AnimFollowHead(MidContext* c) { // 0x0124a902
    ChainBranch(c, false);
    return 0;
}
u64 PS4_SYSV_ABI AnimSnapHead(MidContext* c) { // 0x0124ac27
    ChainBranch(c, true);
    return 0;
}
u64 PS4_SYSV_ABI AnimFollowJoint(MidContext* c) { // 0x0124aabe: [rbp - 0x1e0] the joint's followed place (r14 joint)
    if (!Verify("anim")) {
        return 0;
    }
    const float d[3] = {R<float>(c->rbp - 0x218), R<float>(c->rbp - 0x220), R<float>(c->rbp - 0x228)};
    const P4 p = Followed(c->r14, d);
    const u64 at = c->rbp - 0x1e0;
    Check(SameBits(R<float>(at), p.v[0]) && SameBits(R<float>(at + 4), p.v[1]) && SameBits(R<float>(at + 8), p.v[2]) &&
              (c->r15 & 0xffffffffu) == R<u32>(reinterpret_cast<u64>(&p.v[3])),
          "anim: follow place", c->rip);
    Check(JointFollows(c->r14), "anim: follow choice", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI AnimSnapPre(MidContext* c) { // 0x0124afe5: rax the grab node, r13 the body
    if (!Verify("anim")) {
        return 0;
    }
    an.snap_pos = SnapPlace(c->r13, c->rax);
    an.snap_ready = true;
    return 0;
}
u64 PS4_SYSV_ABI AnimSnapPlace(MidContext* c) { // 0x0124b136: [rbp - 0x1a0] the snapped place
    if (!Verify("anim") || !an.snap_ready) {
        return 0;
    }
    an.snap_ready = false;
    const u64 at = c->rbp - 0x1a0;
    Check(SameBits(R<float>(at), an.snap_pos.v[0]) && SameBits(R<float>(at + 4), an.snap_pos.v[1]) && SameBits(R<float>(at + 8), an.snap_pos.v[2]) &&
              (c->rax & 0xffffffffu) == R<u32>(reinterpret_cast<u64>(&an.snap_pos.v[3])),
          "anim: snap place", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI AnimSnapJoint(MidContext* c) { // 0x0124b5ea: [rbp - 0xb0] the joint's matrix (r15 joint, the body matrix at rbp - 0x70, o at rbp - 0xf0)
    if (!Verify("anim")) {
        return 0;
    }
    M4 m{};
    std::memcpy(m.m, reinterpret_cast<const void*>(c->rbp - 0x70), 64);
    const M4 jm = JointMatrix(c->r15, m, 0, reinterpret_cast<const float*>(c->rbp - 0xf0));
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - 0xb0), jm.m, 64) == 0, "anim: joint matrix", c->rip);
    Check(JointFollows(c->r15) && FirstComponent(c->r15, 0x069af960) != 0, "anim: joint choice", c->rip);
    return 0;
}

// =====================================================================================================================================================
// GatherScene_PhysicsStart body (0x01aa06d0): the spear manager (the ext's + 0x18; `m` below). Its spear entries (+ 0x10, 0xf0 bytes each, lock
// + 0x24) are added / removed from the pending list (+ 0x88, lock + 0x9c); its watched objects (+ 0x70) likewise from + 0xa0 (lock + 0xb4). With
// the step running, each live spear in flight is raycast (the ray submitted to the physics manager), stuck into what it hit (0x01aa5070) when
// the hit's material allows, or pulled out of what it sticks in when shaken hard; the hit lists (+ 0x28, + 0x40) stick spears at triangle hits.
// Entry fields: + 0 / + 4 ray state, + 0x10 ray start, + 0x20 ray end, + 0x40 hit time, + 0x44, + 0x90, + 0xa8 hit object, + 0xb0, + 0xc0 ray
// result, + 0xc8 hit record, + 0xd0 the spear, + 0xd8 the stick, + 0xe0 stick kind, + 0xe4 material kind.
// =====================================================================================================================================================

constexpr u32 SpearSize = 0xf0;
u64 SpearAt(u64 m, u32 i) {
    return R<u64>(m + 0x10) + u64{SpearSize} * static_cast<s32>(i);
}
/// The engine's array grow (count + min(count / 2 + 1, cap_step) + 0, at most 0x1fffffff) for `elem`-byte elements aligned `align`.
void GrowArray(u64 a, u32 count, u32 cap_step, u32 elem, u32 align, u64 fallback_alloc) {
    u32 step = (count >> 1) + 1;
    step = step < cap_step ? step : cap_step;
    u32 cap = step + count;
    cap = cap < 0x1fffffffu ? cap : 0x1fffffffu;
    W<u32>(a + 0xc, cap);
    const u64 data = R<u64>(a);
    u64 fresh;
    if (data != 0) {
        const u32 header = R<u32>(data - 0x10);
        const u64 owner = (header & 0xff) == 10 ? G::AllocatorAt(header >> 16) : 0;
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, 0x28))(owner, data, u64{cap * elem}, align, 1);
    } else {
        const u64 owner = fallback_alloc != 0 ? fallback_alloc : G::AllocatorAt(R<u32>(a + 0x10));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, 0x20))(owner, u64{cap * elem}, align, 1);
    }
    W<u64>(a, fresh);
}
/// A 16-byte pending list (+ 0: count lo / room hi at + 8, allocator + 0x10) emptied: objects released, count 0, the block shrunk by the allocator
/// whose index is the block header's upper half (the engine skips the header kind test here).
void PendingClear(u64 a) {
    for (u32 k = 0; k < R<u32>(a + 8); ++k) {
        const u64 slot = R<u64>(a) + 16ull * k + 8;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            G::Release(o);
        }
    }
    const u32 room = R<u32>(a + 0xc);
    W<u32>(a + 8, 0);
    if (room == 0) {
        return;
    }
    W<u32>(a + 0xc, 0);
    const u64 data = R<u64>(a);
    u64 fresh;
    if (data != 0) {
        const u64 owner = G::AllocatorAt(R<u16>(data - 0xe));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, 0x28))(owner, data, 0, 8, 1);
    } else {
        const u64 owner = G::AllocatorAt(R<u32>(a + 0x10));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, 0x20))(owner, 0, 8, 1);
    }
    W<u64>(a, fresh);
}
/// A zero-filled engine object from operator new (0x024bd918) with its vtable, a 0x10-byte header and three empty arrays whose allocator slots
/// take the thread's allocator index (the constructors the engine inlines here).
u64 NewListObject(u32 size, u64 vtable, std::initializer_list<u32> alloc_slots) {
    const u64 o = CallA(0x024bd918, u64{size});
    std::memset(reinterpret_cast<void*>(o), 0, size);
    W<u64>(o, Global(vtable));
    for (const u32 at : alloc_slots) {
        W<u32>(o + at, G::ThreadAllocatorIndex());
        W<u32>(o + at + 4, 0);
    }
    return o;
}
void SpearsPending(u64 m) {
    const u64 pend = m + 0x88;
    CallA(0x01a9ddc0, pend);
    const u32 n = R<u32>(m + 0x90);
    const u64 base = R<u64>(m + 0x88);
    for (u32 k = 0; k < n; ++k) {
        const u64 rec = base + 16ull * k;
        const u64 sp = R<u64>(rec + 8);
        if (R<u32>(rec) == 0) {
            if (sp == 0 || R<u32>(m + 0x18) == 0) {
                continue;
            }
            const u32 count = R<u32>(m + 0x18);
            u32 i = 0;
            while (i < count && R<u64>(SpearAt(m, i) + 0xd0) != sp) {
                ++i;
            }
            if (i >= count) {
                continue;
            }
            if (const u64 st = R<u64>(SpearAt(m, i) + 0xd8); st != 0) {
                W<u8>(st + 0x24, R<u8>(st + 0x24) | 0x80);
                CallA(0x01abc230, R<u64>(R<u64>(R<u64>(R<u64>(Global(PostBlock)) + 0x108) + 0x38) + 0x68), u64{R<u32>(sp + 0xc)});
            }
            CallA(0x01a9f030, m + 0x10);
            const u32 last = R<u32>(m + 0x18) - 1;
            if (i < last) {
                const u64 d = SpearAt(m, i), s = SpearAt(m, last);
                W<u64>(d, R<u64>(s));
                std::memcpy(reinterpret_cast<void*>(d + 0x10), reinterpret_cast<const void*>(s + 0x10), 0x30);
                W<u32>(d + 0x40, R<u32>(s + 0x40));
                W<u32>(d + 0x44, R<u32>(s + 0x44));
                std::memcpy(reinterpret_cast<void*>(d + 0x50), reinterpret_cast<const void*>(s + 0x50), 0x40);
                W<u64>(d + 0x90, R<u64>(s + 0x90));
                std::memcpy(reinterpret_cast<void*>(d + 0x98), reinterpret_cast<const void*>(s + 0x98), 0x10);
                G::SwapRef(d + 0xa8, R<u64>(s + 0xa8));
                W<u64>(d + 0xb0, R<u64>(s + 0xb0));
                G::SwapRef(d + 0xc0, R<u64>(s + 0xc0));
                G::SwapRef(d + 0xc8, R<u64>(s + 0xc8));
                G::SwapRef(d + 0xd0, R<u64>(s + 0xd0));
                G::SwapRef(d + 0xd8, R<u64>(s + 0xd8));
                W<u64>(d + 0xe0, R<u64>(s + 0xe0));
            }
            CallA(0x01a9d2c0, SpearAt(m, R<u32>(m + 0x18) - 1));
            W<u32>(m + 0x18, R<u32>(m + 0x18) - 1);
            G::ArrayUnlock(m + 0x10);
            continue;
        }
        // a new spear entry: built on our stack by the entry constructor, with its two result lists, copied into the array, then destroyed
        alignas(16) u8 e[0x100] = {};
        const u64 E = reinterpret_cast<u64>(e);
        CallA(0x01282f20, E);
        std::memset(e + 0xc0, 0, 0x20);
        G::SwapRef(E + 0xc0, NewListObject(0x70, 0x026d4ec8, {0x20, 0x38, 0x68}));
        G::SwapRef(E + 0xc8, NewListObject(0x60, 0x026d0f60, {0x28, 0x40, 0x58}));
        W<u32>(E + 0xe0, 0);
        W<u32>(E + 0x40, 0xbf800000u);
        G::SwapRef(E + 0xa8, 0);
        W<u64>(E + 0x90, 0);
        W<u32>(E + 0x44, 0xffffffffu);
        W<u64>(E + 0xb0, 0);
        G::SwapRef(E + 0xd0, sp);
        CallA(0x015847c0, R<u64>(E + 0xc0));
        CallA(0x01a9e4e0, sp + 0x48);
        CallA(0x01a9f030, m + 0x10);
        const u32 at = R<u32>(m + 0x18);
        W<u32>(m + 0x18, at + 1);
        if (at + 1 > R<u32>(m + 0x1c)) {
            GrowArray(m + 0x10, at + 1, 0x4444, SpearSize, 0x10, 0);
        }
        const u64 d = R<u64>(m + 0x10) + u64{SpearSize} * at;
        W<u64>(d, R<u64>(E));
        std::memcpy(reinterpret_cast<void*>(d + 0x10), e + 0x10, 0x30);
        W<u64>(d + 0x40, R<u64>(E + 0x40));
        std::memcpy(reinterpret_cast<void*>(d + 0x50), e + 0x50, 0x40);
        W<u64>(d + 0xa0, R<u64>(E + 0xa0));
        std::memcpy(reinterpret_cast<void*>(d + 0x90), e + 0x90, 0x10);
        W<u64>(d + 0xa8, R<u64>(E + 0xa8));
        G::AddRef(R<u64>(E + 0xa8));
        W<u64>(d + 0xb0, R<u64>(E + 0xb0));
        for (const u32 f : {0xc0u, 0xc8u, 0xd0u, 0xd8u}) {
            W<u64>(d + f, R<u64>(E + f));
            G::AddRef(R<u64>(E + f));
        }
        W<u64>(d + 0xe0, R<u64>(E + 0xe0));
        G::ArrayUnlock(m + 0x10);
        CallA(0x01a9d2c0, E);
    }
    PendingClear(pend);
    G::ArrayUnlock(pend);
}
void WatchedPending(u64 m) {
    const u64 pend = m + 0xa0;
    CallA(0x01a9e1d0, pend);
    const u32 n = R<u32>(m + 0xa8);
    const u64 base = R<u64>(m + 0xa0);
    for (u32 k = 0; k < n; ++k) {
        const u64 rec = base + 16ull * k;
        const u64 o = R<u64>(rec + 8);
        if (R<u32>(rec) != 0) {
            G::ArrayPush8(m + 0x70, o);
            G::AddRef(o);
            continue;
        }
        const u32 count = R<u32>(m + 0x78);
        if (count == 0) {
            continue;
        }
        u32 i = 0;
        while (i < count && R<u64>(R<u64>(m + 0x70) + 8ull * i) != o) {
            ++i;
        }
        if (i >= count) {
            continue;
        }
        if (i < count - 1) {
            G::SwapRef(R<u64>(m + 0x70) + 8ull * i, R<u64>(R<u64>(m + 0x70) + 8ull * (count - 1)));
        }
        const u64 slot = R<u64>(m + 0x70) + 8ull * (R<u32>(m + 0x78) - 1);
        if (const u64 held = R<u64>(slot); held != 0) {
            W<u64>(slot, 0);
            G::Release(held);
        }
        W<u32>(m + 0x78, R<u32>(m + 0x78) - 1);
    }
    PendingClear(pend);
    G::ArrayUnlock(pend);
}
/// The sum of the spears' stuck flags (+ 0x7c byte), under the entry lock.
u32 StuckCount(u64 m) {
    CallA(0x01a9f030, m + 0x10);
    u32 total = 0;
    const s32 n = R<s32>(m + 0x18);
    for (s32 i = 0; i < n; ++i) {
        total += R<u8>(R<u64>(SpearAt(m, static_cast<u32>(i)) + 0xd0) + 0x7c);
    }
    G::ArrayUnlock(m + 0x10);
    return total;
}
/// A hit triangle's material word (the mesh's + 0x38 table: + 0x50 inline, else the shared block's + 0x30) field from a global (shift lo, width hi).
u32 MaterialField(u64 mesh, u32 tri, u64 field_global) {
    const u64 shared = R<u64>(mesh + 0x38);
    const u64 at = (shared == 0 || R<u32>(mesh + 0x40) - 1 < 2) ? mesh + 0x50 : R<u64>(shared + 0x20) + 0x30;
    const u32 word = R<u32>(R<u64>(at) + 4ull * tri);
    const u64 f = R<u64>(Global(field_global));
    const u32 shift = static_cast<u32>(f) & 31;
    const u32 width = static_cast<u32>(f >> 32) & 31;
    return (word >> shift) & ((1u << width) - 1u);
}
/// The material kind a spear sticks with for triangle `tri` of the hit object's surface component (class 0x06833540): -1 when it does not stick
/// (no surface, not stickable, a blocked surface kind 3 / 4 / 0x14 / 0x15, a kind outside 0xb0e04900, or a triangle in the 0x025afa00 table).
s32 StickKind(u64 surface_owner, u32 tri) {
    const u64 comp = FirstComponent(surface_owner, 0x06833540);
    if (comp == 0) {
        return -1;
    }
    const u64 mesh = R<u64>(comp + 0x38);
    if (MaterialField(mesh, tri, 0x068335e0) == 0) {
        return -1;
    }
    const u32 b = MaterialField(mesh, tri, 0x06833608);
    if (b <= 0x15 && ((0x300018u >> b) & 1) != 0) {
        return -1;
    }
    const u32 kind = MaterialField(mesh, tri, 0x068335b8);
    if (kind > 0x1f || ((0xb0e04900u >> kind) & 1) == 0) {
        return -1;
    }
    for (u32 k = 0; k <= 0x3d; ++k) {
        if (R<u32>(Global(0x025afa00) + 4ull * k) == tri) {
            return -1;
        }
    }
    return static_cast<s32>(kind);
}
u64 SelectedScene() {
    const u64 post = R<u64>(R<u64>(Global(PostBlock)) + 0x98);
    if ((R<u8>(post + 0x134) & 1) == 0) {
        return R<u64>(post + 0x28);
    }
    const u64 app = R<u64>(Global(App));
    return R<u64>(app + 8ull * R<u32>(app + 0x88) + 0x58);
}
float LenG(float s) { // the same fast length with the gather's constants (0x024f041c / 0x024f0420 / 0x024f0434)
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(0x024f041c);
    float b = r * K(0x024f0420);
    b = b * s;
    const float v = a * b;
    return s == K(0x024f0434) ? 0.0f : v;
}
struct ScriptArg {
    u32 type, pad;
    u64 value;
};
void Script(u64 name_global, u32 count, ScriptArg* args) {
    CallA(0x01ad4610, Global(name_global), u64{count}, reinterpret_cast<u64>(args), u64{0});
}
void SpearStuckNote(u64 owner) {
    ScriptArg a[1] = {{2, 0, reinterpret_cast<u64>(G::NameTextOf(R<u32>(owner + 0xc)))}};
    Script(0x02582e31, 1, a);
}
/// The stick start: the ray direction normalized (the engine's fast 1/sqrt) and the hit point on the ray result (its + 0x10 segment at + 0x58's t).
struct StickStart {
    alignas(16) float pos[4];
    alignas(16) float dir[4];
};
StickStart StickStartOf(u64 e) {
    StickStart s{};
    const float d0 = R<float>(e + 0x10) - R<float>(e + 0x20);
    const float d1 = R<float>(e + 0x14) - R<float>(e + 0x24);
    const float d2 = R<float>(e + 0x18) - R<float>(e + 0x28);
    float sq = d1 * d1;
    sq = sq + d0 * d0;
    sq = sq + d2 * d2;
    const float r = Rsqrt(sq);
    float a = r * r;
    a = a * sq;
    a = a + K(0x024f041c);
    const float inv = a * (r * K(0x024f0420));
    s.dir[0] = inv * d0;
    s.dir[1] = inv * d1;
    s.dir[2] = inv * d2;
    W<u32>(reinterpret_cast<u64>(&s.dir[3]), R<u32>(e + 0x1c));
    const u64 res = R<u64>(e + 0xc0);
    const u64 seg = R<u64>(res + 0x10);
    const float t = R<float>(R<u64>(res + 0x58) + 0xc);
    s.pos[0] = t * R<float>(seg + 0x10) + R<float>(seg);
    s.pos[1] = t * R<float>(seg + 0x14) + R<float>(seg + 4);
    s.pos[2] = t * R<float>(seg + 0x18) + R<float>(seg + 8);
    W<u32>(reinterpret_cast<u64>(&s.pos[3]), R<u32>(seg + 0xc));
    return s;
}
/// The dropped-items region object (named "Region[common_dropped_items]", class 0x069a1f80) that a stuck spear's body is handed to.
void HandToRegion(u64 sp) {
    const u32 id = G::InternFixed(Global(0x0258c11b), 0x1c);
    bool none = true;
    u64 region = 0;
    if (R<u64>(Global(0x069a1f80)) != 0) {
        const u64 o = G::NamedLive(id);
        if (o != 0 && G::IsClass(o, 0x069a1f80)) {
            none = false;
            region = o;
            G::AddRef(o);
        }
    }
    G::NameUnref(id);
    if (const u64 ent = CallA(0x01a9cbb0, R<u64>(sp + 0x28)); ent != 0) {
        G::AddRef(ent);
        if (const u64 body = R<u64>(ent + 0x28); body != 0) {
            G::AddRef(body);
            if (!none) {
                const u64 grp = R<u64>(body + 0x38);
                u64 comp = 0, list = 0;
                if (grp != 0) {
                    G::AddRef(grp);
                    comp = FirstComponent(grp, 0x0689b9a8);
                    if (comp != 0) {
                        G::AddRef(comp);
                        list = CallA(0x0197e2e0, R<u64>(R<u64>(Global(PostBlock)) + 0x80), comp);
                        if (list != 0) {
                            G::AddRef(list);
                            CallA(0x01580b60, list + 0x30);
                            for (u32 k = 0, n = R<u32>(list + 0x38); k < n; ++k) {
                                if (R<u64>(R<u64>(list + 0x30) + 8ull * k) == body) {
                                    CallA(0x014ee620, list + 0x30, u64{k});
                                    break;
                                }
                            }
                            G::ArrayUnlock(list + 0x30);
                        }
                    }
                }
                W<u8>(body + 0x25, R<u8>(body + 0x25) | 8);
                CallA(0x01d1cc10, body, region, u64{1});
                W<u8>(sp + 0x35, R<u8>(sp + 0x35) | 2);
                G::Release(list);
                G::Release(comp);
                G::Release(grp);
            }
            G::Release(body);
        }
        G::Release(ent);
    }
    if (!none) {
        G::Release(region);
    }
}
void ResetRay(u64 e) {
    W<u32>(e, 0);
    W<u32>(e + 4, 0);
    W<u32>(e + 0x40, 0xbf800000u);
    G::SwapRef(e + 0xa8, 0);
    W<u64>(e + 0x90, 0);
    W<u32>(e + 0x44, 0xffffffffu);
    W<u64>(e + 0xb0, 0);
}
void StickAtRayHit(u64 m, u64 e, u64 sp, u64 owner, u64 rb, u32 tri, u32 kind) {
    StickStart s = StickStartOf(e);
    const u64 stick = CallA(0x01aa5070, reinterpret_cast<u64>(s.pos), reinterpret_cast<u64>(s.dir), rb, R<u64>(rb + 0x28), sp, u64{0});
    G::SwapRef(e + 0xd8, stick);
    W<u32>(e + 0xe4, kind);
    const u64 names = R<u64>(R<u64>(Global(0x068337c0)) + 0x28);
    const u64 table = R<u64>(names) + 0x68;
    const u64 kind_text = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(G::Vcall(table, 0x28))(table, u64{kind}, Global(0x025a08de));
    ScriptArg a[3] = {{2, 0, Global(0x025a5c7b)}, {2, 0, reinterpret_cast<u64>(G::NameTextOf(R<u32>(owner + 0xc)))}, {2, 0, kind_text}};
    Script(0x02582de4, 3, a);
    Script(0x02582e18, 3, a);
    SpearStuckNote(owner);
    if ((R<u8>(sp + 0x34) & 8) == 0) {
        HandToRegion(sp);
    }
    const u64 res = R<u64>(e + 0xc0);
    const u64 hit = R<u64>(res + 0x58);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(0x01aa5bc0))(R<u64>(e + 0xc8), R<u64>(R<u64>(res + 0x28)), u64{R<u32>(hit + 0x70)},
                                                                                         R<float>(hit + 0x60), R<float>(hit + 0x64));
    alignas(16) u32 note[4] = {R<u32>(R<u64>(R<u64>(e + 0xc0) + 0x58) + 0x70), R<u32>(R<u64>(R<u64>(e + 0xc0) + 0x58) + 0x60),
                               R<u32>(R<u64>(R<u64>(e + 0xc0) + 0x58) + 0x64), R<u32>(sp + 0xc)};
    CallA(0x01abc0d0, R<u64>(R<u64>(R<u64>(R<u64>(Global(PostBlock)) + 0x108) + 0x38) + 0x68), reinterpret_cast<u64>(note));
    W<u32>(e + 0x40, 0xbf800000u);
    G::SwapRef(e + 0xa8, 0);
    W<u64>(e + 0x90, 0);
    W<u32>(e + 0x44, 0xffffffffu);
    W<u64>(e + 0xb0, 0);
    CallA(0x015847c0, R<u64>(e + 0xc0));
    (void)m;
    (void)tri;
}
/// The ray of a spear in flight: from its owner's place plus the rotated tip offset (+ 0x3c), along its velocity times + 0x40 * K(0x024f0428) *
/// the step; the entry's ray state set to 0x400000 and the entry handed to the physics manager's ray queue (App + 0xb0, virtual + 0x80).
struct RayPlan {
    float start[3], end[3];
    u32 w;
};
RayPlan RayOf(u64 sp, u64 owner, u64 rb) {
    RayPlan r{};
    const float v0 = R<float>(rb + 0x130), v1 = R<float>(rb + 0x134), v2 = R<float>(rb + 0x138);
    r.w = R<u32>(owner + 0x12c);
    const float p0 = R<float>(owner + 0x120), p1 = R<float>(owner + 0x124), p2 = R<float>(owner + 0x128);
    alignas(16) float q[4];
    std::memcpy(q, reinterpret_cast<const void*>(owner + 0x140), 16);
    alignas(16) float off[4] = {R<float>(sp + 0x3c), 0.0f, 0.0f, 0.0f};
    W<u32>(reinterpret_cast<u64>(&off[3]), 0x3f800000u);
    alignas(16) float out[4] = {};
    const float s = R<float>(sp + 0x40);
    CallA(0x01272150, reinterpret_cast<u64>(out), reinterpret_cast<u64>(off), reinterpret_cast<u64>(q));
    float f = s * K(0x024f0428);
    f = f * R<float>(R<u64>(Global(App)) + 0x19c);
    r.start[0] = out[0] + p0;
    r.start[1] = out[1] + p1;
    r.start[2] = out[2] + p2;
    r.end[0] = f * v0 + r.start[0];
    r.end[1] = f * v1 + r.start[1];
    r.end[2] = f * v2 + r.start[2];
    return r;
}
void CastRay(u64 e, u64 sp, u64 owner, u64 rb) {
    const RayPlan r = RayOf(sp, owner, rb);
    ResetRay(e);
    W<float>(e + 0x10, r.start[0]);
    W<float>(e + 0x14, r.start[1]);
    W<float>(e + 0x18, r.start[2]);
    W<u32>(e + 0x1c, r.w);
    W<float>(e + 0x20, r.end[0]);
    W<float>(e + 0x24, r.end[1]);
    W<float>(e + 0x28, r.end[2]);
    W<u32>(e + 0x2c, r.w);
    W<u32>(e, 0x400000);
    const u64 mgr = R<u64>(R<u64>(Global(App)) + 0xb0);
    CallA(0x0120d030, mgr + 0x360);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(G::Vcall(mgr, 0x80))(mgr, e);
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(mgr + 0x360)).fetch_sub(1);
}
/// Before casting: when the spear flies at Trico (the "Condor" GPU raycast target, class 0x069ae2e0 under a 0x069b02d0 object), its ray also goes to
/// the GPU raycast list of the entry's ray result (+ 0xc0's + 0x10, 32-byte records) with its own speed scale (+ 0x44).
void GpuRay(u64 e, u64 sp, u64 owner, u64 rb) {
    u64 target = 0;
    const u64 rb_owner = R<u64>(rb + 0x28);
    const u64 res = R<u64>(e + 0xc0);
    if (rb_owner != 0 && G::IsClass(rb_owner, 0x069b02c8)) {
        target = R<u64>(rb_owner + 0x38);
    }
    CallA(0x015847c0, res);
    const u32 condor = G::StaticName(0x0688d108, 0x0688d110, 0x025a5c7b, 6);
    G::StaticName(0x0688d118, 0x0688d120, 0x02582e53, 0x10);
    u64 top = target;
    if (R<u64>(Global(0x069ae2e0)) != 0) {
        const u64 o = R<u64>(Global(G::NameTableAt) + 0x20ull * condor + 0x18);
        if (o != 0 && ((R<u16>(o + 0x16) & 4) != 0 || (R<u8>(G::GuestTcb() - 0x38) & 1) != 0) && G::IsClass(o, 0x069ae2e0)) {
            top = CallA(0x01d73160, o);
        }
    }
    if (top == 0 || !G::IsClass(top, 0x069b02d0)) {
        return;
    }
    u64 t = R<u64>(top + 0x38);
    while (t != 0 && !G::IsClass(t, 0x069ae2e0)) {
        t = R<u64>(t + 0x38);
    }
    if (t == 0 || CallA(0x01d73160, t) != top || R<u32>(t + 0xc) != condor) {
        return;
    }
    u32 it1 = 0;
    for (;;) {
        const u64 c1 = CallA(0x01d1d340, t, R<u64>(Global(0x069b1a20)), reinterpret_cast<u64>(&it1));
        if (c1 == 0) {
            return;
        }
        u32 it2 = 0;
        for (;;) {
            const u64 c2 = CallA(0x01d1d340, c1, R<u64>(Global(0x069ae2d8)), reinterpret_cast<u64>(&it2));
            if (c2 == 0) {
                break;
            }
            const u64 comp = FirstComponent(c2, 0x069b1e28);
            if (comp == 0 || (R<u8>(comp + 0x39) & 8) == 0) {
                continue;
            }
            u64 slot = comp;
            G::AddRef(comp);
            CallA(0x017f3d30, res + 0x28, reinterpret_cast<u64>(&slot));
            if (comp != 0) {
                slot = 0;
                G::Release(comp);
            }
            const u64 list = R<u64>(e + 0xc0);
            if (R<u32>(list + 0x30) != 0) {
                const float v0 = R<float>(rb + 0x130), v1 = R<float>(rb + 0x134), v2 = R<float>(rb + 0x138);
                const u32 w = R<u32>(owner + 0x12c);
                const float p0 = R<float>(owner + 0x120), p1 = R<float>(owner + 0x124), p2 = R<float>(owner + 0x128);
                alignas(16) float q[4];
                std::memcpy(q, reinterpret_cast<const void*>(owner + 0x140), 16);
                alignas(16) float off[4] = {R<float>(sp + 0x3c), 0.0f, 0.0f, 0.0f};
                W<u32>(reinterpret_cast<u64>(&off[3]), 0x3f800000u);
                const float s = R<float>(sp + 0x44);
                alignas(16) float out[4] = {};
                CallA(0x01272150, reinterpret_cast<u64>(out), reinterpret_cast<u64>(off), reinterpret_cast<u64>(q));
                const float a0 = p0 + out[0], a1 = p1 + out[1], a2 = p2 + out[2];
                const float f = s * R<float>(R<u64>(Global(App)) + 0x19c);
                const float b0 = f * v0, b1 = f * v1, b2 = f * v2;
                const u32 at = R<u32>(list + 0x18);
                W<u32>(list + 0x18, at + 1);
                if (at + 1 > R<u32>(list + 0x1c)) {
                    GrowArray(list + 0x10, at + 1, 0x20000, 0x20, 0x10, 0);
                }
                const u64 rec = R<u64>(list + 0x10) + 0x20ull * at;
                W<float>(rec, a0);
                W<float>(rec + 4, a1);
                W<float>(rec + 8, a2);
                W<u32>(rec + 0xc, w);
                W<float>(rec + 0x10, b0);
                W<float>(rec + 0x14, b1);
                W<float>(rec + 0x18, b2);
                W<u32>(rec + 0x1c, w);
                CallA(0x01ce5a10, SelectedScene() + 0x31e30, list);
            }
            return;
        }
    }
}
/// The distance-ordered list of resting spears (8-byte {index, distance} records, farthest first), used to cap them at 20.
struct RestList {
    u64 data = 0;
    u32 count = 0, room = 0;
    u64 alloc_slot = 0;
};
void RestInsert(RestList& l, u32 index, float dist) {
    u32 k = 0;
    for (; k < l.count; ++k) {
        if (dist > R<float>(l.data + 8ull * k + 4)) {
            break;
        }
    }
    const u32 n = l.count + 1;
    if (n > l.room) {
        u32 step = (n >> 1) + 1;
        step = step < 0x80000 ? step : 0x80000;
        u32 cap = step + n;
        cap = cap < 0x1fffffffu ? cap : 0x1fffffffu;
        l.room = cap;
        if (l.data != 0) {
            const u32 header = R<u32>(l.data - 0x10);
            const u64 owner = (header & 0xff) == 10 ? G::AllocatorAt(header >> 16) : 0;
            l.data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, 0x28))(owner, l.data, u64{cap * 8}, 4, 1);
        } else {
            const u64 owner = R<u64>(l.alloc_slot);
            l.data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, 0x20))(owner, u64{cap * 8}, 4, 1);
        }
    }
    if (k < l.count) {
        CallA(0x024bf538, l.data + 8ull * k + 8, l.data + 8ull * k, u64{static_cast<u32>((l.count - k) * 8)});
    }
    W<u32>(l.data + 8ull * k, index);
    W<float>(l.data + 8ull * k + 4, dist);
    l.count = n;
}
void SpearStep(u64 m, u32 i, RestList* rest) {
    const u64 e = SpearAt(m, i);
    const u64 sp = R<u64>(e + 0xd0);
    const u64 owner = R<u64>(sp + 0x28);
    if (owner == 0 || (R<u32>(sp + 0x34) & 1) != 0 || (R<u8>(owner + 0x24) & 1) == 0) {
        return;
    }
    CallA(0x01a98f60, sp + 0x80, owner);
    const u64 rb = R<u64>(sp + 0x80);
    if (rb == 0 || R<u32>(rb + 0x58) == 0) {
        return;
    }
    if (R<u64>(e + 0xd8) != 0) {
        // stuck: pulled out when shaken past one of the manager's thresholds (+ 0x58, 16 bytes: + 4 linear, + 8 angular, + 0xc used)
        if ((R<u32>(sp + 0x34) & 0xf2) == 0 && StuckCount(m) >= 6 && R<u32>(m + 0x60) != 0) {
            const float v0 = R<float>(rb + 0x130), v1 = R<float>(rb + 0x134), a1 = R<float>(rb + 0x144);
            float lin = v1 * v1;
            lin = lin + v0 * v0;
            lin = lin + R<float>(rb + 0x138) * R<float>(rb + 0x138);
            float ang = a1 * a1;
            ang = ang + R<float>(rb + 0x140) * R<float>(rb + 0x140);
            ang = ang + R<float>(rb + 0x148) * R<float>(rb + 0x148);
            for (u32 k = 0; k < R<u32>(m + 0x60); ++k) {
                const u64 thr = R<u64>(m + 0x58) + 16ull * k;
                if (R<u8>(thr + 0xc) != 0 || !(ang > R<float>(thr + 8) || lin > R<float>(thr + 4))) {
                    continue;
                }
                const u64 o = CallA(0x01a9cbb0, R<u64>(sp + 0x28));
                const u64 hash = CallA(0x01e45080, Global(0x02582d50));
                const u32 id = static_cast<u32>(CallA(0x01e45240, Global(0x02582d50), hash & 0xffffffffu, u64{0xe}, u64{1}));
                G::NameSet(o + 0x7c, id);
                CallA(0x01953380, o);
                G::NameUnref(id);
                if (R<u8>(sp + 0x7c) != 0) {
                    for (u32 j = 0, n = R<u32>(m + 0x18); j < n; ++j) {
                        if (R<u64>(SpearAt(m, j) + 0xd0) == sp) {
                            CallA(0x01a9f160, m, u64{j}, u64{1});
                            break;
                        }
                    }
                }
                W<u8>(thr + 0xc, 1);
                return;
            }
        }
        if (R<u64>(e + 0xd8) == 0) {
            return;
        }
        const u64 hitrec = R<u64>(e + 0xc8);
        if (R<u64>(hitrec + 0x10) == 0 || R<u32>(hitrec + 0x38) == 0) {
            return;
        }
        CallA(0x01ce5bd0, SelectedScene() + 0x31e30, hitrec);
        return;
    }
    // in flight
    bool reset = (R<u32>(sp + 0x34) & 0x40) != 0 || StuckCount(m) > 9;
    if (!reset) {
        const float t = R<float>(e + 0x40);
        const u64 hitobj = R<u64>(e + 0xa8);
        const u64 res = R<u64>(e + 0xc0);
        if (!(0.0f > t) && !(t >= K(0x024f0418)) && hitobj != 0 && R<u32>(hitobj + 0x50) == 0 &&
            R<u64>(R<u64>(hitobj + 0x28) + 0x18) == R<u64>(Global(0x069b02c8)) && R<u32>(res + 0x60) != 0) {
            const u32 tri = R<u32>(R<u64>(res + 0x58) + 0x70);
            const s32 kind = StickKind(R<u64>(R<u64>(R<u64>(res + 0x28)) + 0x28), tri);
            if (kind >= 0) {
                Count(spear_sticks);
                StickAtRayHit(m, e, sp, owner, rb, tri, static_cast<u32>(kind));
                return;
            }
        }
        if ((R<u8>(sp + 0x34) & 1) == 0) {
            float dot = R<float>(owner + 0xc0) * R<float>(rb + 0x134);
            dot = dot + R<float>(owner + 0xb0) * R<float>(rb + 0x130);
            dot = dot + R<float>(owner + 0xd0) * R<float>(rb + 0x138);
            if (dot > R<float>(sp + 0x38)) {
                const float t2 = R<float>(e + 0x40);
                if (!(0.0f > t2) && !(t2 > K(0x024f0418))) {
                    GpuRay(e, sp, owner, rb);
                }
                Count(spear_rays);
                CastRay(e, sp, owner, rb);
                return;
            }
        }
    }
    ResetRay(e);
    CallA(0x015847c0, R<u64>(e + 0xc0));
    if (rest == nullptr) {
        return;
    }
    const float v0 = R<float>(rb + 0x130), v1 = R<float>(rb + 0x134);
    float s = v1 * v1;
    s = s + v0 * v0;
    s = s + R<float>(rb + 0x138) * R<float>(rb + 0x138);
    if (LenG(s) >= K(0x024f0424) || (R<u8>(sp + 0x34) & 0xf4) != 0) {
        return;
    }
    const u64 player = R<u64>(R<u64>(R<u64>(Global(PostBlock)) + 0x40) + 0x98);
    const float d0 = R<float>(player + 0x120) - R<float>(owner + 0x120);
    const float d1 = R<float>(player + 0x124) - R<float>(owner + 0x124);
    const float d2 = R<float>(player + 0x128) - R<float>(owner + 0x128);
    float dd = d1 * d1;
    dd = dd + d0 * d0;
    dd = dd + d2 * d2;
    RestInsert(*rest, i, LenG(dd));
}
/// The engine's "too far / unseen" test (0x01697140 with K(0x024f0418), K(0x024f042c)): true marks the object for removal.
bool Unseen(u64 o) {
    const u64 r = reinterpret_cast<u64(PS4_SYSV_ABI*)(float, float, u64, u64, u64)>(Global(0x01697140))(
        K(0x024f0418), K(0x024f042c), R<u64>(R<u64>(Global(PostBlock)) + 0x40), R<u64>(o + 0x28),
        reinterpret_cast<u64>(G::NameTextOf(R<u32>(o + 0xc))));
    const float a = R<float>(r + 0x50);
    return K(0x024f0418) != a && !std::isnan(a) && !(0.0f < R<float>(r + 0xd8)) && !std::isnan(R<float>(r + 0xd8));
}
void WatchedStep(u64 m) {
    const u32 n = R<u32>(m + 0x78);
    for (u32 k = 0; k < n; ++k) {
        const u64 o = R<u64>(R<u64>(m + 0x70) + 8ll * static_cast<s32>(k));
        const u32 kind = R<u32>(o + 0x34);
        CallA(0x01a98f60, o + 0x40, R<u64>(o + 0x28));
        const u64 rb = R<u64>(o + 0x40);
        if (rb == 0 || R<u32>(rb + 0x58) == 0 || kind == 0 || R<u32>(rb + 0xac) != 1) {
            continue;
        }
        u32 rest = 0;
        if (R<u32>(o + 0x38) == 1) {
            rest = R<u32>(rb + 0x150);
        } else if (R<u32>(o + 0x38) == 0) {
            const float v0 = R<float>(rb + 0x130), v1 = R<float>(rb + 0x134);
            float s = v1 * v1;
            s = s + v0 * v0;
            s = s + R<float>(rb + 0x138) * R<float>(rb + 0x138);
            rest = !(LenG(s) >= K(0x024f0424)) ? 1 : 0;
        } else {
            continue;
        }
        if (rest == 0) {
            continue;
        }
        const u32 now = R<u32>(o + 0x34);
        if (now == 2) {
            const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
            CallA(0x018ca1b0, world, rb);
            CallA(0x018ca1b0, R<u64>(R<u64>(Global(App)) + 0x108), o);
        } else if (now == 1) {
            if (Unseen(o)) {
                const u64 b = R<u64>(o + 0x28);
                W<u8>(b + 0x24, R<u8>(b + 0x24) | 0x80);
            }
        }
    }
}
/// The ray-triangle search over a hit record's mesh (Moller-Trumbore in the engine's operation order; no u + v <= 1 test, as the engine).
struct TriHit {
    s32 tri = -1;
    float t, u = 0.0f, v = 0.0f, hit[3];
};
TriHit TriangleHit(u64 node, u64 mesh) {
    TriHit h;
    h.t = K(0x024f0430);
    h.hit[0] = h.hit[1] = h.hit[2] = K(0x024f0430);
    const float o0 = R<float>(node + 0xf0), o1 = R<float>(node + 0xf4), o2 = R<float>(node + 0xf8);
    alignas(16) float rm[16] = {};
    CallA(0x013731a0, reinterpret_cast<u64>(rm), node + 0x110);
    const float g0 = K(0x0688d020), g1 = K(0x0688d024), g2 = K(0x0688d028);
    float D0 = g1 * rm[4];
    D0 = D0 + g0 * rm[0];
    D0 = D0 + g2 * rm[8];
    float D2 = g1 * rm[6];
    D2 = D2 + g0 * rm[2];
    D2 = D2 + g2 * rm[10];
    float D1 = g1 * rm[5];
    D1 = D1 + g0 * rm[1];
    D1 = D1 + g2 * rm[9];
    const u64 bufs = R<u64>(R<u64>(mesh + 0x88) != 0 ? mesh + 0x88 : mesh + 0x80);
    const u32 count = R<u32>(mesh + 0x5c);
    if (count == 0) {
        return h;
    }
    const u32 base = R<u32>(mesh + 0x50);
    const u32 start = R<u32>(mesh + 0x54);
    const u64 vs = R<u64>(bufs + 0x48), is = R<u64>(bufs + 0x50);
    const u32 istride = R<u32>(is + 0x44), vstride = R<u32>(vs + 0x44);
    const auto block = [](u64 s) {
        const u64 shared = R<u64>(s + 0x38);
        return R<u64>((shared == 0 || R<u32>(s + 0x40) - 1 < 2) ? s + 0x50 : R<u64>(shared + 0x20) + 0x30);
    };
    u32 at = 0;
    s32 tri = 0;
    for (u32 k = 0; k < count; k += 3, at += 3 * istride, ++tri) {
        const u64 idx = block(is);
        const u32 i0 = R<u16>(idx + static_cast<u32>(start * istride + at)) + base;
        const u32 i1 = R<u16>(idx + static_cast<u32>((start + 1) * istride + at)) + base;
        const u32 i2 = R<u16>(idx + static_cast<u32>((start + 2) * istride + at)) + base;
        const u64 vd = block(vs);
        const u64 A = vd + static_cast<u32>(i2 * vstride), B = vd + static_cast<u32>(i1 * vstride), C = vd + static_cast<u32>(i0 * vstride);
        const float a0 = R<float>(A), a1 = R<float>(A + 4), a2 = R<float>(A + 8);
        const float e1z = R<float>(B + 8) - a2, e1x = R<float>(B) - a0, e1y = R<float>(B + 4) - a1;
        const float e2x = R<float>(C) - a0, e2y = R<float>(C + 4) - a1, e2z = R<float>(C + 8) - a2;
        const float P0 = e2z * D1 - e2y * D2;
        const float P1 = e2x * D2 - e2z * D0;
        const float P2 = e2y * D0 - e2x * D1;
        float det = P0 * e1x;
        det = det + P2 * e1z;
        det = det + P1 * e1y;
        if (!(Abs(det) > K(0x024f0414))) {
            continue;
        }
        const float inv = K(0x024f0418) / det;
        const float T0 = o0 - a0, T1 = o1 - a1, T2 = o2 - a2;
        float uu = P0 * T0;
        uu = uu + P2 * T2;
        uu = uu + P1 * T1;
        const float u = inv * uu;
        if (!(u >= K(0x024f0434)) || u > K(0x024f0418)) {
            continue;
        }
        const float Q0 = e1z * T1 - e1y * T2;
        const float Q2 = e1y * T0 - e1x * T1;
        const float Q1 = e1x * T2 - e1z * T0;
        float vv = Q0 * D0;
        vv = vv + Q2 * D2;
        vv = vv + Q1 * D1;
        const float v = inv * vv;
        if (!(v >= K(0x024f0434)) || v > K(0x024f0418)) {
            continue;
        }
        float tt = Q1 * e2y;
        tt = tt + Q0 * e2x;
        tt = tt + e2z * Q2;
        const float t = inv * tt;
        if (!(t >= K(0x024f0434)) || t >= h.t) {
            continue;
        }
        h.t = t;
        h.tri = tri;
        h.u = u;
        h.v = v;
        h.hit[2] = t * D2 + o2;
        h.hit[1] = t * D1 + o1;
        h.hit[0] = t * D0 + o0;
    }
    return h;
}
/// The stick placed at a triangle hit: the hit point through the target's matrix (+ 0x70 rows), the direction against the node's + 0x70 normal.
StickStart HitPlacement(const TriHit& h, u64 node, u64 target_matrix_owner) {
    StickStart s{};
    const u64 M = R<u64>(target_matrix_owner + 0x28);
    const float h0 = h.hit[0], h1 = h.hit[1], h2 = h.hit[2];
    float p0 = h1 * R<float>(M + 0x80);
    p0 = p0 + h0 * R<float>(M + 0x70);
    p0 = p0 + h2 * R<float>(M + 0x90);
    p0 = p0 + R<float>(M + 0xa0);
    float p1 = h1 * R<float>(M + 0x84);
    p1 = p1 + h0 * R<float>(M + 0x74);
    p1 = p1 + h2 * R<float>(M + 0x94);
    p1 = p1 + R<float>(M + 0xa4);
    float p2 = h1 * R<float>(M + 0x88);
    p2 = p2 + h0 * R<float>(M + 0x78);
    p2 = p2 + h2 * R<float>(M + 0x98);
    p2 = p2 + R<float>(M + 0xa8);
    s.pos[0] = p0;
    s.pos[1] = p1;
    s.pos[2] = p2;
    W<u32>(reinterpret_cast<u64>(&s.pos[3]), 0x3f800000u);
    s.dir[0] = Neg(R<float>(node + 0x70));
    s.dir[1] = Neg(R<float>(node + 0x74));
    s.dir[2] = Neg(R<float>(node + 0x78));
    W<u32>(reinterpret_cast<u64>(&s.dir[3]), 0x3f800000u);
    return s;
}
s32 SpearIndex(u64 m, u64 sp) {
    const s32 n = R<s32>(m + 0x18);
    for (s32 i = 0; i < n; ++i) {
        if (R<u64>(SpearAt(m, static_cast<u32>(i)) + 0xd0) == sp) {
            return i;
        }
    }
    return -1;
}
void Unstick(u64 m, u64 sp) {
    if (sp == 0 || R<u8>(sp + 0x7c) == 0) {
        return;
    }
    for (u32 j = 0, n = R<u32>(m + 0x18); j < n; ++j) {
        if (R<u64>(SpearAt(m, j) + 0xd0) == sp) {
            CallA(0x01a9f160, m, u64{j}, u64{0});
            return;
        }
    }
}
void MeshHits(u64 m) {
    const u32 n = R<u32>(m + 0x30);
    for (u32 k = 0; k < n; ++k) {
        const u64 rec = R<u64>(m + 0x28) + 0x28ull * static_cast<s32>(k);
        const u64 sp = R<u64>(rec), node = R<u64>(rec + 8), mesh = R<u64>(rec + 0x18), other = R<u64>(rec + 0x20);
        const s32 idx = SpearIndex(m, sp);
        if (idx < 0) {
            continue;
        }
        Unstick(m, sp);
        const TriHit h = TriangleHit(node, mesh);
        if (h.tri < 0) {
            continue;
        }
        const u64 e = R<u64>(m + 0x10) + u64{SpearSize} * idx;
        const u64 owner = R<u64>(sp + 0x28);
        CallA(0x01a98f60, sp + 0x80, owner);
        const u64 rb = R<u64>(sp + 0x80);
        StickStart s = HitPlacement(h, node, other);
        alignas(16) float q[4] = {};
        CallA(0x012705b0, reinterpret_cast<u64>(q), node + 0x70);
        CallA(0x01d1dc90, owner, reinterpret_cast<u64>(q));
        G::VcallVoid(owner, 0x38);
        const u64 stick = CallA(0x01aa5070, reinterpret_cast<u64>(s.pos), reinterpret_cast<u64>(s.dir), rb, owner, sp, u64{1});
        G::SwapRef(e + 0xd8, stick);
        W<u32>(e + 0xe0, 0xf);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(0x01aa5bc0))(R<u64>(e + 0xc8), other != 0 ? other : mesh,
                                                                                             u64{static_cast<u32>(h.tri)}, h.u, h.v);
        const s32 kind = StickKind(R<u64>(R<u64>(R<u64>(e + 0xc8) + 0x10) + 0x28), static_cast<u32>(h.tri));
        W<u32>(e + 0xe4, kind >= 0 ? static_cast<u32>(kind) : 0xbu);
        W<u8>(sp + 0x34, R<u8>(sp + 0x34) | 8);
        SpearStuckNote(owner);
        Count(spear_mesh_hits);
    }
    W<u32>(m + 0x30, 0);
}
void DirectHits(u64 m) {
    const u32 n = R<u32>(m + 0x48);
    for (u32 k = 0; k < n; ++k) {
        const u64 rec = R<u64>(m + 0x40) + 0x20ull * static_cast<s32>(k);
        const u64 sp = R<u64>(rec);
        const u64 hit = R<u64>(rec + 8);
        const u32 tri = R<u32>(rec + 0x10);
        const u64 owner = R<u64>(sp + 0x28);
        CallA(0x01a98f60, sp + 0x80, owner);
        const s32 idx = SpearIndex(m, sp);
        if (idx < 0) {
            continue;
        }
        const u64 rb = R<u64>(sp + 0x80);
        Unstick(m, sp);
        const u64 e = R<u64>(m + 0x10) + u64{SpearSize} * idx;
        StickStart s{};
        std::memcpy(s.dir, reinterpret_cast<const void*>(Global(0x0688d030)), 16);
        const u64 stick = CallA(0x01aa5070, reinterpret_cast<u64>(s.pos), reinterpret_cast<u64>(s.dir), rb, owner, sp, u64{1});
        G::SwapRef(e + 0xd8, stick);
        W<u32>(e + 0xe0, 0xa);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(0x01aa5bc0))(R<u64>(e + 0xc8), hit, u64{tri}, R<float>(rec + 0x14),
                                                                                             R<float>(rec + 0x18));
        const s32 kind = StickKind(R<u64>(R<u64>(R<u64>(e + 0xc8) + 0x10) + 0x28), tri);
        W<u32>(e + 0xe4, kind >= 0 ? static_cast<u32>(kind) : 0xbu);
        if (R<u8>(rec + 0x1c) != 0) {
            W<u8>(sp + 0x34, R<u8>(sp + 0x34) | 8);
        }
        SpearStuckNote(owner);
        Count(spear_direct_hits);
    }
    W<u32>(m + 0x48, 0);
}
void GatherBody(u64 m) {
    SpearsPending(m);
    WatchedPending(m);
    for (s32 i = R<s32>(m + 0x18) - 1; i >= 0; --i) {
        if (R<u32>(R<u64>(SpearAt(m, static_cast<u32>(i)) + 0xd0) + 8) == 1) {
            CallA(0x01a9f160, m, u64{static_cast<u32>(i)}, u64{0});
        }
    }
    if (!(K(0x024f0414) > R<float>(R<u64>(Global(App)) + 0x19c))) {
        const u32 n = R<u32>(m + 0x18);
        RestList rest;
        RestList* list = nullptr;
        rest.alloc_slot = Global(0x069ac2c0) + 8ull * G::ThreadAllocatorIndex();
        if (n > 0x14) {
            const u64 owner = R<u64>(rest.alloc_slot);
            rest.data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, 0x20))(owner, u64{n * 8}, 4, 1);
            rest.room = n;
            list = &rest;
        }
        for (u32 i = 0; i < n; ++i) {
            Count(spear_steps);
            SpearStep(m, i, list);
        }
        if (list != nullptr && rest.count != 0) {
            s32 excess = static_cast<s32>(n) - 0x14;
            for (u32 k = 1; excess > 0; ++k) {
                const u64 sp = R<u64>(SpearAt(m, k - 1) + 0xd0);
                if (Unseen(sp)) {
                    if (const u64 o = CallA(0x01a9cbb0, R<u64>(sp + 0x28)); o != 0) {
                        --excess;
                        const u64 b = R<u64>(o + 0x28);
                        W<u32>(b + 0x24, R<u32>(b + 0x24) | 0x80);
                    }
                }
                if (k >= rest.count) {
                    break;
                }
            }
        }
        WatchedStep(m);
        G::FreeBlock(rest.data);
    }
    for (u64 at = 0; at != 0x480; at += 0x60) {
        const u64 g = Global(0x0688cb20) + at;
        const u64 o = R<u64>(g);
        if (o != 0 && R<u32>(o + 8) == 1 && (R<u8>(o + 0x16) & 2) != 0) {
            CallA(0x01a9d600, g);
        }
    }
    MeshHits(m);
    DirectHits(m);
}

// ---- gather checks ----
struct GatherCheckState {
    RayPlan ray{};
    u64 entry = 0;
    bool ray_ready = false;
};
thread_local GatherCheckState gc;
u64 GatherEntryOf(const MidContext* c) {
    return R<u64>(c->rbp - 0x1d0) + R<u64>(c->rbp - 0x200);
}
u64 PS4_SYSV_ABI GatherRayStart(MidContext* c) { // 0x01aa214d: rax rigid body, r12 owner, r13 spear
    if (!Verify("gather")) {
        return 0;
    }
    gc.ray = RayOf(c->r13, c->r12, c->rax);
    gc.entry = GatherEntryOf(c);
    gc.ray_ready = true;
    return 0;
}
u64 PS4_SYSV_ABI GatherRayCast(MidContext* c) { // 0x01aa2460: r15 the entry about to be queued
    if (!Verify("gather") || !gc.ray_ready) {
        return 0;
    }
    gc.ray_ready = false;
    const u64 e = c->r15;
    const RayPlan& r = gc.ray;
    Check(e == gc.entry && SameBits(R<float>(e + 0x10), r.start[0]) && SameBits(R<float>(e + 0x14), r.start[1]) && SameBits(R<float>(e + 0x18), r.start[2]) &&
              SameBits(R<float>(e + 0x20), r.end[0]) && SameBits(R<float>(e + 0x24), r.end[1]) && SameBits(R<float>(e + 0x28), r.end[2]) &&
              R<u32>(e + 0x1c) == r.w && R<u32>(e + 0x2c) == r.w && R<u32>(e) == 0x400000,
          "gather: ray", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI GatherStick(MidContext* c) { // 0x01aa27b6: [rbp - 0x150] stick place, [rbp - 0x140] direction (r10 + rdi the entry)
    if (!Verify("gather")) {
        return 0;
    }
    const StickStart s = StickStartOf(c->r10 + c->rdi);
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - 0x140), s.dir, 16) == 0 &&
              std::memcmp(reinterpret_cast<const void*>(c->rbp - 0x150), s.pos, 12) == 0,
          "gather: stick start", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI GatherTriangle(MidContext* c) { // 0x01aa474a: the triangle search result for hit record [rbp - 0x250]
    if (!Verify("gather")) {
        return 0;
    }
    const u64 m = R<u64>(c->rbp - 0x1e0);
    const u64 rec = R<u64>(m + 0x28) + 0x28ull * static_cast<s32>(R<u32>(c->rbp - 0x250));
    const TriHit h = TriangleHit(R<u64>(rec + 8), R<u64>(rec + 0x18));
    Check(h.tri == R<s32>(c->rbp - 0x210) && SameBits(h.t, R<float>(c->rbp - 0x208)) && SameBits(h.u, R<float>(c->rbp - 0x228)) &&
              SameBits(h.v, R<float>(c->rbp - 0x230)) && SameBits(h.hit[0], R<float>(c->rbp - 0x248)) && SameBits(h.hit[1], R<float>(c->rbp - 0x240)) &&
              SameBits(h.hit[2], R<float>(c->rbp - 0x238)),
          "gather: triangle hit", c->rip);
    return 0;
}

} // namespace

u64 PS4_SYSV_ABI JustAfter(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("after") || Verify("after")) {
        after_engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    JustAfterBody();
    after_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled | 1;
}

u64 PS4_SYSV_ABI Gather(u64 m, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("gather") || Verify("gather")) {
        gather_engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    GatherBody(m);
    gather_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled | 1;
}

u64 PS4_SYSV_ABI AnimPost(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("anim") || Verify("anim")) {
        anim_engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    AnimPostBody();
    anim_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled | 1;
}

u64 FindHandler(const char* name) {
    const std::string n = name;
    struct Entry {
        const char* name;
        u64 handler;
    };
    static const Entry table[] = {
        {"trico_after", reinterpret_cast<u64>(&JustAfter)},
        {"trico_gather", reinterpret_cast<u64>(&Gather)},
        {"trico_gather_v_ray0", reinterpret_cast<u64>(&GatherRayStart)},
        {"trico_gather_v_ray1", reinterpret_cast<u64>(&GatherRayCast)},
        {"trico_gather_v_stick", reinterpret_cast<u64>(&GatherStick)},
        {"trico_gather_v_tri", reinterpret_cast<u64>(&GatherTriangle)},
        {"trico_after_v_top", reinterpret_cast<u64>(&AfterLoopTop)},
        {"trico_after_v_high", reinterpret_cast<u64>(&AfterEffectHigh)},
        {"trico_after_v_low", reinterpret_cast<u64>(&AfterEffectLow)},
        {"trico_after_v_slack", reinterpret_cast<u64>(&AfterEffectSlack)},
        {"trico_after_v_speed", reinterpret_cast<u64>(&AfterSpeed)},
        {"trico_after_v_trail", reinterpret_cast<u64>(&AfterTrailPlace)},
        {"trico_after_v_burst", reinterpret_cast<u64>(&AfterBurstPlace)},
        {"trico_after_v_damping", reinterpret_cast<u64>(&AfterDamping)},
        {"trico_after_v_settle", reinterpret_cast<u64>(&AfterSettle)},
        {"trico_after_v_end", reinterpret_cast<u64>(&AfterLoopEnd)},
        {"trico_after_v_impact", reinterpret_cast<u64>(&AfterImpact)},
        {"trico_after_v_clamp0", reinterpret_cast<u64>(&AfterClampStart)},
        {"trico_after_v_clamp1", reinterpret_cast<u64>(&AfterClampEnd)},
        {"trico_anim_v_link_top", reinterpret_cast<u64>(&AnimLinkTop)},
        {"trico_anim_v_link_place", reinterpret_cast<u64>(&AnimLinkPlace)},
        {"trico_anim_v_link_end", reinterpret_cast<u64>(&AnimLinkEnd)},
        {"trico_anim_v_chain_place", reinterpret_cast<u64>(&AnimChainPlace)},
        {"trico_anim_v_follow_head", reinterpret_cast<u64>(&AnimFollowHead)},
        {"trico_anim_v_snap_head", reinterpret_cast<u64>(&AnimSnapHead)},
        {"trico_anim_v_follow_joint", reinterpret_cast<u64>(&AnimFollowJoint)},
        {"trico_anim_v_snap_pre", reinterpret_cast<u64>(&AnimSnapPre)},
        {"trico_anim_v_snap_place", reinterpret_cast<u64>(&AnimSnapPlace)},
        {"trico_anim_v_snap_joint", reinterpret_cast<u64>(&AnimSnapJoint)},
    };
    for (const Entry& e : table) {
        if (n == e.name) {
            return e.handler;
        }
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out;
    out["after"] = {{"ours", after_runs.load()}, {"engine", after_engine.load()}};
    out["anim"] = {{"ours", anim_runs.load()}, {"engine", anim_engine.load()}};
    out["gather"] = {{"ours", gather_runs.load()},          {"engine", gather_engine.load()},  {"spear_steps", spear_steps.load()},
                     {"sticks", spear_sticks.load()},       {"rays", spear_rays.load()},       {"mesh_hits", spear_mesh_hits.load()},
                     {"direct_hits", spear_direct_hits.load()}};
    out["verify"] = {{"checks", checks.load()}, {"diffs", diffs.load()}};
    out["paths"] = {{"springs", springs.load()},  {"springs_active", springs_active.load()}, {"impacts", impacts.load()}, {"clamps", clamps.load()},
                    {"links", links.load()},      {"chains", chains.load()},                 {"snaps", snaps.load()}};
    std::lock_guard lock{diff_mutex};
    out["first_diff"] = first_diff;
    out["check_counts"] = check_counts;
    return out;
}

} // namespace Core::NativePhysicsTrico
