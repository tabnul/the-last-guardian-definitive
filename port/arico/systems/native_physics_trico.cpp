// SPDX-License-Identifier: GPL-2.0-or-later
// Trico's physics tasks: see native_physics_trico.h. Written from the engine's asm (the decompiler regroups float sums and
// drops arguments); every float expression keeps the asm's order and its NaN branches.

#pragma clang fp contract(off)

#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"
#include "arico/diag/picks.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/binding/play_state.h"
#include "arico/binding/camera.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/delayed_tasks.h"
#include "arico/binding/draw_item.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/instancing.h"
#include "arico/binding/mesh.h"
#include "arico/binding/mesh_tests.h"
#include "arico/binding/physics_body.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/query_mesh.h"
#include "arico/binding/breakable_marker.h"
#include "arico/binding/ray_probe.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/spears.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/trico_physics.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/system_places.h"
#include "arico/systems/native_physics_trico.h"

namespace Core::Vkb {
bool BoundInfo(u64 view, u64& submit, u32& stage_slot, u32& pgm);
u64 GraphicsSubmits();
}

namespace Core::NativePhysicsTrico {
using namespace Core::Binding;
namespace {

namespace G = NativeGuest;
using At::App;
using G::CallA;
using G::Global;
using G::R;
using G::W;
using GuestHooks::MidContext;

constexpr u64 Handled = 1ull << 63;

// ---- switches ----
bool EnvOne(Core::Diag::Name var) {
    return Core::Diag::On(var, false, Core::Diag::Off::NotOne);
}
/// On unless the variable is set to 0 (switches made default on).
bool EnvNotZero(Core::Diag::Name var) {
    return Core::Diag::On(var, true);
}
bool EnvHas(Core::Diag::Name var, const char* part) {
    const char* v = Core::Diag::Raw(var);
    return v != nullptr && (std::strstr(v, part) != nullptr || std::strstr(v, "all") != nullptr);
}
bool Verify(const char* part) {
    return EnvHas("TLG_TRICO_PHYSICS_VERIFY", part);
}

// ---- float helpers in the engine's order ----
float K(u64 address) {
    return R<float>(Global(address));
}
float Rsqrt(float s) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(s)));
}
/// The engine's length from a squared length: ((r*r)*s + K018) * ((r*K01c)*s), 0 when s == 0 (r the hardware 1/sqrt estimate).
float Len(float s) {
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(At::NumberMinus3_2);
    float b = r * K(At::NumberMinus0_5_2);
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
    return std::bit_cast<float>(std::bit_cast<u32>(v) & R<u32>(Global(At::TricoAbsMask)));
}
float Neg(float v) {
    return std::bit_cast<float>(std::bit_cast<u32>(v) ^ R<u32>(Global(At::TricoSignMask)));
}
u32 Bits(float v) {
    return std::bit_cast<u32>(v);
}

u64 Ext() {
    return R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, trico_physics));
}

// ---- verify bookkeeping ----
std::atomic<u64> after_runs{0}, after_engine{0}, anim_runs{0}, anim_engine{0};
std::atomic<u64> checks{0}, diffs{0};
std::atomic<u64> springs{0}, springs_active{0}, impacts{0}, clamps{0}, links{0}, chains{0}, snaps{0};
std::atomic<u64> before_runs{0}, before_engine{0}, gather_runs{0}, gather_engine{0}, spear_steps{0}, spear_sticks{0}, spear_rays{0}, spear_mesh_hits{0}, spear_direct_hits{0};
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
// Task:TricoPhysicsExtTick_JustAfterPhysicsEnd.
// Part 1 (when the step time is at least K000): the ext's spring set (+ 0x20, array + 0x10, lock + 0x24) entry by entry: the entry's body (+ 0x210,
// refreshed from the owner + 0x28) when it is a live body (+ 0xac | 2 == 3) and the entry not held (+ 0x120 bit 0): the stretch ratio, the stretch /
// squeeze / slack effect calls (PlayEffectAt), the speed effects (a trail component and a burst object, oriented by the body's horizontal speed), the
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
    const u64 body = R<u64>(e + offsetof(SwingEntry, body));
    if (body == 0) {
        return p;
    }
    const u32 flags = R<u32>(e + offsetof(SwingEntry, flags));
    if ((flags & 1) != 0 || (R<u32>(body + offsetof(RigidBody, motion_kind)) | 2) != 3) {
        return p;
    }
    p.active = true;
    const float x200 = R<float>(e + offsetof(SwingEntry, half_span));
    const float x1e0 = R<float>(e + offsetof(SwingEntry, stretch));
    float ratio = 0.0f;
    if (!(Neg(x200) > x1e0)) {
        ratio = K(At::Number1_3);
        if (!(x1e0 > x200)) {
            ratio = (x200 + x1e0) / (x200 + x200);
        }
    }
    const float x208 = R<float>(e + offsetof(SwingEntry, curve_start));
    bool low = false;
    if (0.0f > x208 && !(0.0f >= R<float>(e + offsetof(SwingEntry, curve_end)))) {
        const float x204 = R<float>(e + offsetof(SwingEntry, curve_ratio));
        if (!(K(At::Number0_2) > x204)) {
            low = !(x204 > K(At::Number0_8));
        }
    }
    bool high = false;
    if (x208 > 0.0f && K(At::Number0_8) > R<float>(e + offsetof(SwingEntry, curve_ratio))) {
        high = ratio >= K(At::Number0_8);
    }
    bool slack = false;
    if (!(x208 >= 0.0f) && !(K(At::Number0_2) >= R<float>(e + offsetof(SwingEntry, curve_ratio)))) {
        slack = !(ratio > K(At::Number0_2));
    }
    p.slack = slack;
    const float x1c0 = R<float>(e + offsetof(SwingEntry, effect_strength));
    if (0.0f >= x1c0 || (flags & 4) != 0) {
        return p;
    }
    float a = x208 * x1c0;
    a = Abs(a);
    const float b = K(At::Number0_5) * R<float>(e + offsetof(SwingEntry, frame_range));
    const float c = R<float>(e + offsetof(SwingEntry, effect_argument));
    if (high) {
        p.kind = 1;
        a = a * K(At::Number0_2);
    } else if (low) {
        p.kind = 2;
        a = a * K(At::Number0_1);
    } else if (slack) {
        p.kind = 3;
    }
    p.a = a;
    p.b = b;
    p.c = c;
    return p;
}

/// The speed effects' position (owner's + 0x120, + 0x128, + 0x12c with the entry's + 0xac bits as y) and the rotation about y that faces the body's
/// horizontal velocity (the engine's safe normalize with its defaults SafeNormalizeDefault / StillRotation below the thresholds NormalizeThresholdFirst / 908 / 90c).
struct SpeedVectors {
    alignas(16) float pos[4];
    alignas(16) float rot[4];
    float xx, zz, y; ///< x*x, z*z and y of the body's velocity (the full length test reuses them)
};
SpeedVectors SpeedOf(u64 e, u64 owner, u64 body) {
    SpeedVectors v{};
    const float x = R<float>(body + offsetof(RigidBody, linear_velocity));
    const float z = R<float>(body + offsetof(RigidBody, linear_velocity[2]));
    const float y = R<float>(body + offsetof(RigidBody, linear_velocity[1]));
    const float xx = x * x;
    const float zz = z * z;
    const float hs = zz + xx;
    const float h = Len(hs);
    alignas(16) float fallback[4];
    std::memcpy(fallback, reinterpret_cast<const void*>(Global(At::StillRotation)), 16);
    alignas(16) float spread[4] = {h, h, h, h};
    const u64 g8d0 = Global(At::SafeNormalizeDefault);
    const float k900 = K(At::NormalizeThresholdFirst);
    const float k908 = K(At::NormalizeThresholdSecond);
    const float k90c = K(At::NormalizeThresholdThird);
    const float d0 = h < k900 ? R<float>(g8d0) : h;
    const float d2 = !(h >= k908) ? R<float>(ItemAt<float>(g8d0, 2)) : spread[2];
    const float d3 = !(h >= k90c) ? R<float>(ItemAt<float>(g8d0, 3)) : spread[3];
    alignas(16) float dir[4];
    dir[0] = x / d0;
    dir[1] = 0.0f;
    dir[2] = z / d2;
    dir[3] = K(At::Number1_3) / d3;
    const float* pc = !(h >= k900) ? fallback : dir;
    const float* pd = !(h >= k908) ? fallback : dir;
    const float c = pd[2];
    const float one = K(At::Number1_3);
    const float sign = !(0.0f >= pc[0]) ? one : K(At::NumberMinus1_2);
    const float a = one - c;
    float m = MinSS(a, one);
    m = m * K(At::Number0_5);
    const float s1 = Len(a < 0.0f ? 0.0f : m);
    const float b = c + one;
    float m2 = MinSS(b, one);
    m2 = m2 * K(At::Number0_5);
    const float s2 = Len(b < 0.0f ? 0.0f : m2);
    v.rot[0] = 0.0f;
    v.rot[1] = s1 * sign;
    v.rot[2] = 0.0f;
    v.rot[3] = s2;
    W<u32>(reinterpret_cast<u64>(&v.pos[0]), R<u32>(owner + offsetof(SceneNode, position)));
    W<u32>(reinterpret_cast<u64>(&v.pos[1]), R<u32>(e + offsetof(SwingEntry, effect_height)));
    W<u32>(reinterpret_cast<u64>(&v.pos[2]), R<u32>(owner + offsetof(SceneNode, position[2])));
    W<u32>(reinterpret_cast<u64>(&v.pos[3]), R<u32>(owner + offsetof(SceneNode, position[3])));
    v.xx = xx;
    v.zz = zz;
    v.y = y;
    return v;
}
/// The trail component target (name in the spring set + 0xc, class RigEntityClass) and whether the trail runs (entry flag 0x20, the entry's + 0xc0 of class
/// TrailClass with + 0x40 set).
u64 TrailTarget(u64 set) {
    return G::NamedOfClass(R<u32>(set + offsetof(ObjectSet, name)), At::RigEntityClass);
}
bool TrailRuns(u64 e, u32 flags, u64 target) {
    if ((flags & 0x20) == 0 || target == 0) {
        return false;
    }
    const u64 c0 = R<u64>(e + offsetof(SwingEntry, trail_component));
    return c0 != 0 && G::IsClass(c0, At::TrailClass) && R<u64>(c0 + offsetof(TrailComponent, trail)) != 0;
}
/// The burst object's source (name + 0x1d8 at full speed, + 0x1d4 above the low mark; class BurstSourceClass), 0 when no burst.
u64 BurstSource(u64 e, const SpeedVectors& v) {
    float s = v.y * v.y;
    s = s + v.xx;
    s = s + v.zz;
    const float len = Len(s);
    if (!(len >= R<float>(e + offsetof(SwingEntry, burst_speed)))) {
        return 0;
    }
    const u32 name = len >= R<float>(e + offsetof(SwingEntry, full_burst_speed)) ? R<u32>(e + offsetof(SwingEntry, full_burst_name)) : R<u32>(e + offsetof(SwingEntry, burst_name));
    return G::NamedOfClass(name, At::BurstSourceClass);
}
void EffectCall(u64 e, u64 owner, const EffectPlan& p) {
    alignas(16) u32 pos[4] = {R<u32>(owner + offsetof(SceneNode, position)), R<u32>(owner + offsetof(SceneNode, position[1])), R<u32>(owner + offsetof(SceneNode, position[2])), R<u32>(owner + offsetof(SceneNode, position[3]))};
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float, float, float)>(Global(At::PlayEffectAt))(e, reinterpret_cast<u64>(pos), p.a, p.b, p.c);
}
void PlaceAndStart(u64 o, SpeedVectors& v) {
    CallA(At::PlaceNode, o, reinterpret_cast<u64>(v.pos));
    CallA(At::TurnNode, o, reinterpret_cast<u64>(v.rot));
    CallA(At::CameraSetUp, o, R<u64>(Ext() + offsetof(TricoPhysics, effects_parent)), u64{0});
}
void SpeedEffects(u64 e, u64 owner, u64 body, u64 set) {
    const u32 flags = R<u32>(e + offsetof(SwingEntry, flags));
    if ((flags & 0x60) == 0) {
        return;
    }
    SpeedVectors v = SpeedOf(e, owner, body);
    const u32 name = R<u32>(set + offsetof(ObjectSet, name));
    G::NameRefRaw(name);
    const u64 target = TrailTarget(set);
    G::NameUnref(name);
    if (TrailRuns(e, flags, target)) {
        const u64 cls = R<u64>(target + offsetof(SceneNode, class_record));
        u64 trail = 0;
        if ((R<u8>(cls + offsetof(ClassRecord, flags)) & 2) == 0) {
            const u32 serial = std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::LastObjectSerial))).fetch_add(1) + 1;
            trail = CallA(At::CreatePooledObject, cls, u64{1}, target, u64{serial});
            G::AddRef(trail);
        }
        u32 next = 0;
        u64 part = G::NextComponent(trail, At::TrailPartClass, next);
        if (part == 0) {
            part = G::ClassDefault(At::TrailPartClass);
            CallA(At::WorldWriteLock, R<u64>(R<u64>(Global(App)) + offsetof(GameApp, world)));
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(G::Vcall(trail, offsetof(SceneNodeFunctions, attach)))(trail, part);
            G::WorldWriteUnlock();
        }
        W<u32>(part + offsetof(EffectPart, start_wanted), 1);
        PlaceAndStart(trail, v);
        G::Release(trail);
    }
    const u64 source = BurstSource(e, v);
    if (source == 0 || (flags & 0x40) == 0) {
        return;
    }
    const u64 burst = G::ClassDefault(At::TricoParticleClass);
    CallA(At::ParticleBurstFrom, burst, source);
    CallA(At::PlaceNode, burst, reinterpret_cast<u64>(v.pos));
    CallA(At::TurnNode, burst, reinterpret_cast<u64>(v.rot));
    W<u8>(burst + offsetof(BurstEffect, start_bits), R<u8>(burst + offsetof(BurstEffect, start_bits)) | 1);
    CallA(At::CameraSetUp, burst, R<u64>(Ext() + offsetof(TricoPhysics, effects_parent)), u64{0});
}
/// The body's damping (+ 0xc4, + 0xbc) set from the entry (+ 0x1ec, + 0x1e8) once after a change (+ 0x1e4), and the entry's stretch (+ 0x1e0).
void TakeDamping(u64 e, u64 body) {
    if (R<u32>(e + offsetof(SwingEntry, dampings_kept)) == 0) {
        return;
    }
    W<u32>(e + offsetof(SwingEntry, dampings_kept), 0);
    if (!(R<s8>(e + offsetof(SwingEntry, flags)) < 0 && R<u32>(e + offsetof(SwingEntry, curve_on)) == 0)) {
        const float a = R<float>(e + offsetof(SwingEntry, kept_second_damping));
        if (Abs(R<float>(body + offsetof(RigidBody, second_damping)) - a) > K(At::Number0_0001)) {
            W<float>(body + offsetof(RigidBody, second_damping), a);
            W<u8>(body + offsetof(RigidBody, change_marks), R<u8>(body + offsetof(RigidBody, change_marks)) | 2);
        }
        const float b = R<float>(e + offsetof(SwingEntry, kept_first_damping));
        if (Abs(R<float>(body + offsetof(RigidBody, first_damping)) - b) > K(At::Number0_0001)) {
            W<float>(body + offsetof(RigidBody, first_damping), b);
            W<u8>(body + offsetof(RigidBody, change_marks), R<u8>(body + offsetof(RigidBody, change_marks)) | 2);
        }
    }
    W<float>(e + offsetof(SwingEntry, stretch), R<u32>(e + offsetof(SwingEntry, curve_on)) != 0 ? R<float>(e + offsetof(SwingEntry, length)) - R<float>(e + offsetof(SwingEntry, rest_length)) : K(At::NumberMinus3_40282E38));
}
float RestLength(u64 e) {
    float a = K(At::Number0_01) + R<float>(e + offsetof(SwingEntry, range_middle));
    a = Abs(a);
    const float b = K(At::Number0_5) * R<float>(e + offsetof(SwingEntry, range));
    return a + b;
}
/// The entry's active bit (+ 0x9c bit 0) and rest length (+ 0xb0) from `active` (the body path ran) against the entry's own state.
void Settle(u64 e, bool active) {
    const bool on = R<u32>(e + offsetof(SwingEntry, enabled)) != 0 && (R<u8>(e + offsetof(SwingEntry, state_bits)) & 1) == 0 && R<u32>(e + offsetof(SwingEntry, settle_block)) == 0;
    if (active == on) {
        if (active) {
            W<float>(e + offsetof(SwingEntry, rest_length), RestLength(e));
        }
        return;
    }
    const u32 bits = R<u32>(e + offsetof(SwingEntry, state_bits));
    if (active) {
        W<u32>(e + offsetof(SwingEntry, state_bits), bits & ~1u);
        W<float>(e + offsetof(SwingEntry, rest_length), RestLength(e));
    } else {
        W<u32>(e + offsetof(SwingEntry, state_bits), bits | 1);
    }
}
void SpringEntry(u64 e, u64 set) {
    const u64 owner = R<u64>(e + offsetof(SwingEntry, node));
    CallA(At::SwingEntryAttach, e + offsetof(SwingEntry, body), owner);
    const EffectPlan p = PlanEffects(e);
    Count(springs);
    if (p.active) {
        Count(springs_active);
        const u64 body = R<u64>(e + offsetof(SwingEntry, body));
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
    const float x = R<float>(rb + offsetof(RigidBody, linear_velocity)), y = R<float>(rb + offsetof(RigidBody, linear_velocity[1])), z = R<float>(rb + offsetof(RigidBody, linear_velocity[2]));
    const float ax = R<float>(rb + offsetof(RigidBody, angular_velocity)), ay = R<float>(rb + offsetof(RigidBody, angular_velocity[1])), az = R<float>(rb + offsetof(RigidBody, angular_velocity[2]));
    r.aw = R<u32>(rb + offsetof(RigidBody, angular_velocity[3]));
    float s = y * y;
    s = s + x * x;
    s = s + z * z;
    const float len = Len(s);
    const float mx = R<float>(e + offsetof(ContactEntry, speed_limit));
    if (len > mx) {
        const float inv = K(At::Number1_3) / len;
        r.lin = true;
        r.lw = R<u32>(rb + offsetof(RigidBody, linear_velocity[3]));
        r.l[0] = (inv * x) * mx;
        r.l[1] = (inv * y) * mx;
        r.l[2] = (inv * z) * mx;
    }
    float s2 = ay * ay;
    s2 = s2 + ax * ax;
    s2 = s2 + az * az;
    const float len2 = Len(s2);
    const float mx2 = R<float>(e + offsetof(ContactEntry, turn_limit));
    if (len2 > mx2) {
        const float inv = K(At::Number1_3) / len2;
        r.ang = true;
        r.a[0] = (inv * ax) * mx2;
        r.a[1] = (inv * ay) * mx2;
        r.a[2] = (inv * az) * mx2;
    }
    return r;
}
void ClampWrite(u64 out, const Clamped& r) {
    if (r.lin) {
        W<float>(out + offsetof(RigidBody, linear_velocity), r.l[0]);
        W<float>(out + offsetof(RigidBody, linear_velocity[1]), r.l[1]);
        W<float>(out + offsetof(RigidBody, linear_velocity[2]), r.l[2]);
        W<u32>(out + offsetof(RigidBody, linear_velocity[3]), r.lw);
    }
    if (r.ang) {
        W<float>(out + offsetof(RigidBody, angular_velocity), r.a[0]);
        W<float>(out + offsetof(RigidBody, angular_velocity[1]), r.a[1]);
        W<float>(out + offsetof(RigidBody, angular_velocity[2]), r.a[2]);
        W<u32>(out + offsetof(RigidBody, angular_velocity[3]), r.aw);
    }
}
float ImpactPeak(u64 e, u64 msg) {
    const float x = R<float>(msg + offsetof(ContactMessage, velocity)), y = R<float>(msg + offsetof(ContactMessage, velocity[1])), z = R<float>(msg + offsetof(ContactMessage, velocity[2]));
    float s = y * y;
    s = s + x * x;
    s = s + z * z;
    return MaxSS(Len(s), R<float>(e + offsetof(ContactEntry, peak_speed)));
}
/// The contact set's pending changes (+ 0x30: 16-byte entries, + 0 add flag, + 8 the object) applied to its list (+ 0x10), then emptied.
void ApplyPending(u64 q) {
    CallA(At::ContactPendingClear, q + offsetof(ContactSet, pending));
    const u32 n = R<u32>(q + offsetof(ContactSet, pending.count));
    const u64 base = R<u64>(q + offsetof(ContactSet, pending.data));
    for (u32 k = 0; k < n; ++k) {
        const u64 ent = base + sizeof(PendingChange) * k;
        const u64 o = R<u64>(ent + offsetof(PendingChange, object));
        if (R<u32>(ent) != 0) {
            G::ArrayPush8(q + offsetof(ContactSet, entries), o);
            G::AddRef(o);
            continue;
        }
        const u32 count = R<u32>(q + offsetof(ContactSet, entries.count));
        const u64 data = R<u64>(q + offsetof(ContactSet, entries.data));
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
        const u64 now = R<u64>(q + offsetof(ContactSet, entries.data));
        const u32 bytes = R<u32>(q + offsetof(ContactSet, entries.count)) * 8u - (8u * i + 8u);
        CallA(At::Memmove, now + 8ull * i, now + 8ull * i + 8, u64{bytes});
        W<u32>(q + offsetof(ContactSet, entries.count), R<u32>(q + offsetof(ContactSet, entries.count)) - 1);
    }
    for (u32 k = 0; k < R<u32>(q + offsetof(ContactSet, pending.count)); ++k) {
        const u64 slot = R<u64>(q + offsetof(ContactSet, pending.data)) + sizeof(PendingChange) * k + offsetof(PendingChange, object);
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            G::Release(o);
        }
    }
    G::ShrinkToNothing(q + offsetof(ContactSet, pending));
    G::ArrayUnlock(q + offsetof(ContactSet, pending));
}
void ContactMessages(u64 q) {
    const u32 m = R<u32>(q + offsetof(ContactSet, entries.count));
    u64 msg = 0;
    while (static_cast<u32>(CallA(At::PopEvent, R<u64>(q + offsetof(ContactSet, messages)), reinterpret_cast<u64>(&msg))) != 0) {
        for (u32 i = 0; i < m; ++i) {
            const u64 e = R<u64>(R<u64>(q + offsetof(ContactSet, entries.data)) + 8ll * static_cast<s32>(i));
            CallA(At::SwingEntryAttach, e + offsetof(ContactEntry, body), R<u64>(e + offsetof(ContactEntry, node)));
            const u64 rb = R<u64>(e + offsetof(ContactEntry, body));
            const u64 out = CallA(At::MakeContactMessage, e);
            if (rb == 0 || out == 0 || R<u32>(msg + offsetof(ContactMessage, body_name)) != R<u32>(rb + offsetof(RigidBody, name))) {
                continue;
            }
            const u32 kind = R<u32>(msg + offsetof(ContactMessage, kind));
            if (kind == R<u32>(Global(At::ContactBeganMessage))) {
                if (R<u32>(R<u64>(msg + offsetof(ContactMessage, other_body)) + offsetof(RigidBody, motion_kind)) != 0) {
                    Count(impacts);
                    W<float>(e + offsetof(ContactEntry, peak_speed), ImpactPeak(e, msg));
                    W<u32>(e + offsetof(ContactEntry, contact_count), R<u32>(e + offsetof(ContactEntry, contact_count)) + 1);
                }
            } else if (kind == R<u32>(Global(At::ContactEndedMessage))) {
                const s32 left = R<s32>(e + offsetof(ContactEntry, contact_count));
                W<s32>(e + offsetof(ContactEntry, contact_count), left - 1);
                if (left <= 1) {
                    if ((R<u8>(e + offsetof(ContactEntry, state_bits)) & 1) == 0) {
                        Count(clamps);
                        ClampWrite(out, ClampOf(e, rb));
                    }
                    W<u64>(e + offsetof(ContactEntry, peak_speed), 0);
                }
            }
            break;
        }
    }
    CallA(At::ContactMessagesStep, R<u64>(q + offsetof(ContactSet, messages)));
    if (msg != 0) {
        const u64 o = msg;
        msg = 0;
        G::Release(o);
    }
}
void JustAfterBody() {
    const u64 ext = Ext();
    if (!(K(At::Number0_0001) > R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step)))) {
        const u64 set = R<u64>(ext + offsetof(TricoPhysics, swing_set));
        CallA(At::SettleBodySet, set + offsetof(ObjectSet, entries));
        const u32 n = R<u32>(set + offsetof(ObjectSet, entries.count));
        for (u32 i = 0; i < n; ++i) {
            SpringEntry(R<u64>(R<u64>(set + offsetof(ObjectSet, entries.data)) + 8ll * static_cast<s32>(i)), set);
        }
        G::ArrayUnlock(set + offsetof(ObjectSet, entries));
    }
    const u64 q = R<u64>(ext + offsetof(TricoPhysics, contact_set));
    G::SpinLock(q + offsetof(ContactSet, entries.lock));
    ApplyPending(q);
    ContactMessages(q);
    G::SpinUnlock(q + offsetof(ContactSet, entries.lock));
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

u64 PS4_SYSV_ABI AfterLoopTop(MidContext* c) { // after the body refresh: r15 = entry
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
u64 PS4_SYSV_ABI AfterEffectHigh(MidContext* c) {
    EffectSite(c, 1);
    return 0;
}
u64 PS4_SYSV_ABI AfterEffectLow(MidContext* c) {
    EffectSite(c, 2);
    return 0;
}
u64 PS4_SYSV_ABI AfterEffectSlack(MidContext* c) {
    EffectSite(c, 3);
    return 0;
}
u64 PS4_SYSV_ABI AfterSpeed(MidContext* c) { // the speed effects start (r15 entry, r14 owner, r8 body)
    if (!Verify("after") || ac.entry != c->r15) {
        return 0;
    }
    Check(ac.plan.slack, "after: speed effects not planned", c->rip);
    const u64 e = c->r15;
    const u32 flags = R<u32>(e + offsetof(SwingEntry, flags));
    const u64 set = R<u64>(Ext() + offsetof(TricoPhysics, swing_set));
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
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - EffectPositionBelowFrame), ac.vectors.pos, 16) == 0, "after: effect position", c->rip);
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - EffectRotationBelowFrame), ac.vectors.rot, 16) == 0, "after: effect rotation", c->rip);
}
u64 PS4_SYSV_ABI AfterTrailPlace(MidContext* c) {
    PlaceSite(c, true);
    return 0;
}
u64 PS4_SYSV_ABI AfterBurstPlace(MidContext* c) {
    PlaceSite(c, false);
    return 0;
}
u64 PS4_SYSV_ABI AfterDamping(MidContext* c) { // the active path's damping step (r15 entry, r8 body)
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
    alignas(16) u8 ecopy[sizeof(SwingEntry)], bcopy[0xd0];
    std::memcpy(ecopy, reinterpret_cast<const void*>(e), sizeof(ecopy));
    std::memcpy(bcopy, reinterpret_cast<const void*>(body), sizeof(bcopy));
    TakeDamping(reinterpret_cast<u64>(ecopy), reinterpret_cast<u64>(bcopy));
    ac.e1e4 = R<u32>(reinterpret_cast<u64>(ecopy) + offsetof(SwingEntry, dampings_kept));
    ac.e1e0 = R<float>(reinterpret_cast<u64>(ecopy) + offsetof(SwingEntry, stretch));
    ac.bc4 = R<float>(reinterpret_cast<u64>(bcopy) + offsetof(RigidBody, second_damping));
    ac.bbc = R<float>(reinterpret_cast<u64>(bcopy) + offsetof(RigidBody, first_damping));
    ac.b20 = R<u8>(reinterpret_cast<u64>(bcopy) + offsetof(RigidBody, change_marks));
    ac.damping_ready = true;
    ac.via_damping = true;
    return 0;
}
u64 PS4_SYSV_ABI AfterSettle(MidContext* c) { // the settle step (r10 active, cl damping ran)
    if (!Verify("after") || ac.entry != c->r15) {
        return 0;
    }
    const u64 e = c->r15;
    Check((c->r10 & 0xffffffffu) == (ac.plan.active ? 1u : 0u) && ((c->rcx & 0xff) != 0) == ac.via_damping, "after: path", c->rip);
    if (ac.damping_ready) {
        const u64 body = R<u64>(e + offsetof(SwingEntry, body));
        Check(R<u32>(e + offsetof(SwingEntry, dampings_kept)) == ac.e1e4 && SameBits(R<float>(e + offsetof(SwingEntry, stretch)), ac.e1e0) && SameBits(R<float>(body + offsetof(RigidBody, second_damping)), ac.bc4) &&
                  SameBits(R<float>(body + offsetof(RigidBody, first_damping)), ac.bbc) && R<u8>(body + offsetof(RigidBody, change_marks)) == ac.b20,
              "after: damping", c->rip);
    }
    alignas(16) u8 ecopy[sizeof(SwingEntry)];
    std::memcpy(ecopy, reinterpret_cast<const void*>(e), sizeof(ecopy));
    Settle(reinterpret_cast<u64>(ecopy), ac.plan.active);
    ac.e9c = R<u32>(reinterpret_cast<u64>(ecopy) + offsetof(SwingEntry, state_bits));
    ac.eb0 = R<float>(reinterpret_cast<u64>(ecopy) + offsetof(SwingEntry, rest_length));
    ac.settle_ready = true;
    return 0;
}
u64 PS4_SYSV_ABI AfterLoopEnd(MidContext* c) {
    if (!Verify("after") || ac.entry != c->r15) {
        return 0;
    }
    Check(ac.effect_seen == (ac.plan.kind != 0), "after: effect call", c->rip);
    if (ac.settle_ready) {
        Check(R<u32>(c->r15 + offsetof(SwingEntry, state_bits)) == ac.e9c && SameBits(R<float>(c->r15 + offsetof(SwingEntry, rest_length)), ac.eb0), "after: settle", c->rip);
    }
    ac.entry = 0;
    return 0;
}
u64 PS4_SYSV_ABI AfterImpact(MidContext* c) { // xmm0 = the new peak (rbx entry, [rbp - 0xd0] the message)
    if (!Verify("after")) {
        return 0;
    }
    Check(SameBits(Xmm(c, 0), ImpactPeak(c->rbx, R<u64>(c->rbp - ImpactMessageBelowFrame))), "after: impact peak", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI AfterClampStart(MidContext* c) { // (rbx entry, r13 body, rax output)
    if (!Verify("after")) {
        return 0;
    }
    ac.clamp = ClampOf(c->rbx, c->r13);
    ac.clamp_out = c->rax;
    ac.clamp_ready = true;
    return 0;
}
u64 PS4_SYSV_ABI AfterClampEnd(MidContext* c) {
    if (!Verify("after") || !ac.clamp_ready) {
        return 0;
    }
    ac.clamp_ready = false;
    const u64 out = ac.clamp_out;
    const Clamped& r = ac.clamp;
    bool same = true;
    if (r.lin) {
        same = same && SameBits(R<float>(out + offsetof(RigidBody, linear_velocity)), r.l[0]) && SameBits(R<float>(out + offsetof(RigidBody, linear_velocity[1])), r.l[1]) && SameBits(R<float>(out + offsetof(RigidBody, linear_velocity[2])), r.l[2]) &&
               R<u32>(out + offsetof(RigidBody, linear_velocity[3])) == r.lw;
    }
    if (r.ang) {
        same = same && SameBits(R<float>(out + offsetof(RigidBody, angular_velocity)), r.a[0]) && SameBits(R<float>(out + offsetof(RigidBody, angular_velocity[1])), r.a[1]) && SameBits(R<float>(out + offsetof(RigidBody, angular_velocity[2])), r.a[2]) &&
               R<u32>(out + offsetof(RigidBody, angular_velocity[3])) == r.aw;
    }
    Check(same, "after: velocity clamp", c->rip);
    return 0;
}

// =====================================================================================================================================================
// Task:TricoPhysicsExtTick_AnimationPostPhysicsTick.
// Part 1: the ext's link set (+ 0x10, 0x60-byte entries from the back, lock + 0x24): a live link (+ 0x34 & 3 == 2, + 0x30) between two live objects
// (its ends + 0x38 / + 0x40, each end's object + 0x28) places the second end's body at the entry's local matrix (+ 0x20) times the first end's world matrix.
// Part 2: each object of the ext's per-frame set (+ 0x38) told the step (virtual + 0x48).
// Part 3 (when the step time is at least K(Number1EMinus05_3)): the ext's chain set (+ 0x18, 0xf0-byte entries): each live chained body (+ 0xd8) is placed at its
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
        const float a0 = R<float>(a + sizeof(Float4) * i), a1 = R<float>(ItemAt<float>(a + sizeof(Float4) * i, 1)), a2 = R<float>(ItemAt<float>(a + sizeof(Float4) * i, 2)), a3 = R<float>(ItemAt<float>(a + sizeof(Float4) * i, 3));
        for (int k = 0; k < 4; ++k) {
            const float b0 = R<float>(b + 4ull * k), b1 = R<float>(ItemAt<float>(b, 4) + 4ull * k), b2 = R<float>(ItemAt<float>(b, 8) + 4ull * k), b3 = R<float>(ItemAt<float>(b, 12) + 4ull * k);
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
    float o1 = R<float>(ItemAt<float>(p, 1)) - t3 * q1;
    o1 = o1 - t2 * q0;
    o1 = o1 + (t1 * q3 + t0 * q2);
    float o2 = (t2 * q3 - t3 * q2) + R<float>(ItemAt<float>(p, 2));
    o2 = t1 * q0 + o2;
    o2 = o2 - t0 * q1;
    r.v[0] = o0;
    r.v[1] = o1;
    r.v[2] = o2;
    W<u32>(reinterpret_cast<u64>(&r.v[3]), R<u32>(ItemAt<float>(p, 3)));
    return r;
}
u64 World() {
    return R<u64>(R<u64>(Global(App)) + offsetof(GameApp, world));
}
void LockedCall(u64 f, u64 o) {
    G::WorldReadLock(World());
    CallA(f, o);
    G::WorldReadUnlock(World());
}
/// A body's world matrix brought up to date (SyncNodeTransform), its transform applied (Refresh) and its state pushed (RefreshNodeTree), each under the world's
/// read lock as the engine takes it.
void Sync(u64 o) {
    LockedCall(At::SyncNodeTransform, o);
}
void Apply(u64 o) {
    LockedCall(At::Refresh, o);
}
void Push(u64 o) {
    G::WorldReadLock(World());
    CallA(At::RefreshNodeTree, o, u64{0});
    G::WorldReadUnlock(World());
}
/// The first component of `o` of the class in `class_global` (from index 0).
u64 FirstComponent(u64 o, u64 class_global) {
    u32 next = 0;
    return G::NextComponent(o, class_global, next);
}
bool NameHas(u64 o, u64 text_global) {
    return std::strstr(G::NameTextOf(R<u32>(o + offsetof(SceneNode, part_name))), reinterpret_cast<const char*>(Global(text_global))) != nullptr;
}

void LinkSet(u64 ext) {
    const u64 set = R<u64>(ext + offsetof(TricoPhysics, link_set));
    CallA(At::SettleLinkSet, set + offsetof(ObjectSet, entries));
    const s32 n = static_cast<s32>(R<u32>(set + offsetof(ObjectSet, entries.count)));
    for (s32 i = n - 1; i >= 0; --i) {
        const u64 obj = R<u64>(R<u64>(set + offsetof(ObjectSet, entries.data)) + sizeof(LinkEntry) * i);
        if ((R<u32>(obj + offsetof(LinkObject, state_bits)) & 3) != 2 || R<u32>(obj + offsetof(LinkObject, enabled)) == 0) {
            continue;
        }
        CallA(At::SwingEntryAttach, obj + offsetof(LinkObject, second_body), R<u64>(obj + offsetof(LinkObject, node)));
        const u64 c = R<u64>(obj + offsetof(LinkObject, second_body));
        const u64 a = R<u64>(obj + offsetof(LinkObject, first_body));
        const u64 moved = c != 0 ? R<u64>(c + offsetof(RigidBody, node)) : 0;
        const u64 anchor = a != 0 ? R<u64>(a + offsetof(RigidBody, node)) : 0;
        if (moved == 0 || anchor == 0 || (R<u32>(moved + offsetof(SceneNode, state_flags)) & 1) == 0 || (R<u8>(anchor + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        Count(links);
        Sync(anchor);
        M4 m = Mul(R<u64>(set + offsetof(ObjectSet, entries.data)) + sizeof(LinkEntry) * i + offsetof(LinkEntry, local_matrix), anchor + offsetof(SceneNode, local_to_world));
        Sync(moved);
        CallA(At::PlaceNodeByMatrix, moved, reinterpret_cast<u64>(m.m), u64{0});
        Apply(moved);
        Push(moved);
    }
    G::ArrayUnlock(set + offsetof(ObjectSet, entries));
}
void StepSet(u64 ext) {
    const u64 set = R<u64>(ext + offsetof(TricoPhysics, step_set));
    CallA(At::SettleStepSet, set + offsetof(ObjectSet, entries));
    const u32 n = R<u32>(set + offsetof(ObjectSet, entries.count));
    for (u32 i = 0; i < n; ++i) {
        G::VcallVoid(R<u64>(R<u64>(set + offsetof(ObjectSet, entries.data)) + 8ll * static_cast<s32>(i)), offsetof(StepEntryFunctions, step));
    }
    G::ArrayUnlock(set + offsetof(ObjectSet, entries));
}

/// The message manager (App + 0xb0): its recursive lock (+ 0x348 mutex, + 0x350 owner, + 0x358 depth) and its record buffer (+ 0x388, used + 0x390,
/// room + 0x394): 0x20-byte records {vtable, size 0x18 | type << 32... as the engine writes them, name}.
void MgrLock(u64 mgr) {
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(mgr + offsetof(PhysicsManager, command_lock.holder)) != self) {
        CallA(At::MutexLock, mgr + offsetof(PhysicsManager, command_lock));
        W<u64>(mgr + offsetof(PhysicsManager, command_lock.holder), self);
    }
    W<s32>(mgr + offsetof(PhysicsManager, command_lock.depth), R<s32>(mgr + offsetof(PhysicsManager, command_lock.depth)) + 1);
}
void MgrUnlock(u64 mgr) {
    W<s32>(mgr + offsetof(PhysicsManager, command_lock.depth), R<s32>(mgr + offsetof(PhysicsManager, command_lock.depth)) - 1);
    if (R<s32>(mgr + offsetof(PhysicsManager, command_lock.depth)) == 0) {
        W<u64>(mgr + offsetof(PhysicsManager, command_lock.holder), 0);
        CallA(At::MutexUnlock, mgr + offsetof(PhysicsManager, command_lock));
    }
}
void MgrRecord(u32 name, bool released) {
    const u64 mgr = R<u64>(R<u64>(Global(App)) + offsetof(GameApp, physics_manager));
    MgrLock(mgr);
    const u64 q = R<u64>(mgr + offsetof(PhysicsManager, command_bytes));
    const u32 used = static_cast<u32>(q);
    const u32 next = used + NameCommandBytes;
    if (next < static_cast<u32>(q >> 32)) {
        const u64 rec = R<u64>(mgr + offsetof(PhysicsManager, command_data)) + used;
        W<u64>(rec + offsetof(PhysicsCommand, kind), released ? 0x1800000006ull : 0x1800000001ull);
        W<u64>(rec, Global(At::PhysicsCommandFunctions));
        G::NameRefRaw(name);
        W<u32>(rec + offsetof(PhysicsCommand, name), name);
        W<u64>(rec, Global(released ? At::ReleaseCommandFunctions : At::HoldCommandFunctions));
        if (released) {
            W<u32>(rec + offsetof(LinkCommand, second_name), 0);
        }
        W<u32>(mgr + offsetof(PhysicsManager, command_bytes), next);
    }
    MgrUnlock(mgr);
}
u32 HeldName(u64 comp) {
    const u32 id = R<u32>(comp + offsetof(RigidBody, name));
    if (id != 0) {
        G::NameRefRaw(id);
    }
    return id;
}
/// A component's grab / release notes: a type 1 record, a 0x50 message posted to the manager (PhysicsNotify), a type 6 record; each under its own
/// reference to the component's name (+ 0xc).
void Notify(u64 comp) {
    const u32 a = HeldName(comp);
    MgrRecord(a, false);
    G::NameUnref(a);
    alignas(16) u8 msg[ActionCommandBytes] = {};
    W<u64>(reinterpret_cast<u64>(msg), Global(At::PhysicsMessageFunctions));
    W<u32>(reinterpret_cast<u64>(msg) + offsetof(PhysicsCommand, byte_count), ActionCommandBytes);
    W<u32>(reinterpret_cast<u64>(msg) + offsetof(PhysicsCommand, action), 3);
    const u32 b = HeldName(comp);
    W<u32>(reinterpret_cast<u64>(msg) + offsetof(PhysicsCommand, name), b);
    CallA(At::PhysicsNotify, R<u64>(R<u64>(Global(App)) + offsetof(GameApp, physics_manager)), reinterpret_cast<u64>(msg), u64{1});
    W<u64>(reinterpret_cast<u64>(msg), Global(At::PhysicsCommandFunctions));
    if (b != 0) {
        G::NameUnref(b);
        W<u32>(reinterpret_cast<u64>(msg) + offsetof(PhysicsCommand, name), 0);
    }
    const u32 c = HeldName(comp);
    MgrRecord(c, true);
    G::NameUnref(c);
}
/// An instance of a constraint target (CreatePooledObject with a fresh serial), 0 when the target's class makes none (+ 0x2c bit 1).
u64 Instance(u64 t) {
    const u64 cls = R<u64>(t + offsetof(CountedObject, class_record));
    if ((R<u8>(cls + offsetof(ClassRecord, flags)) & 2) != 0) {
        return 0;
    }
    const u32 serial = std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::LastObjectSerial))).fetch_add(1) + 1;
    return CallA(At::CreatePooledObject, cls, u64{1}, t, u64{serial});
}
/// The body's constraint components (class ConstraintClassRecord) re-targeted: kind 4 / 5 one target (+ 0x80), kind 6 three (+ 0x80, + 0x90, + 0x88 in that
/// order). The engine's search resumes two slots after a found one (it skips the next slot); kept.
void Constraints(u64 b2) {
    G::CallA(At::ReaderLock, b2 + offsetof(SceneNode, component_lock));
    u64 found = 0;
    u32 resume = 0;
    {
        const u64 wanted = R<u64>(Global(At::ConstraintClassRecord));
        for (u32 k = 0, n = R<u32>(b2 + offsetof(SceneNode, components.count)); k < n; ++k) {
            const u64 c = R<u64>(R<u64>(b2 + offsetof(SceneNode, components.data)) + 8ull * k);
            if (c != 0 && (R<u64>(c + offsetof(CountedObject, class_record)) == wanted || G::IsClass(c, At::ConstraintClassRecord))) {
                found = c;
                resume = k + 1;
                break;
            }
        }
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(b2 + offsetof(SceneNode, component_lock))).fetch_sub(1);
    while (found != 0) {
        const u64 node = R<u64>(found + offsetof(ConstraintComponent, constraint));
        const u32 kind = R<u32>(node + offsetof(Constraint, kind));
        if (kind == 4) {
            if (const u64 t = R<u64>(node + offsetof(Constraint, targets)); t != 0) {
                CallA(At::ConstraintKindA, node, Instance(t));
            }
        } else if (kind == 5) {
            if (const u64 t = R<u64>(node + offsetof(Constraint, targets)); t != 0) {
                CallA(At::ConstraintKindB, node, Instance(t));
            }
        } else if (kind == 6) {
            const u64 ta = R<u64>(node + offsetof(Constraint, targets)), tb = R<u64>(node + offsetof(Constraint, targets[1])), tc = R<u64>(node + offsetof(Constraint, targets[2]));
            if (ta != 0) {
                CallA(At::ConstraintKindC, node, Instance(ta));
            }
            if (tc != 0) {
                CallA(At::ConstraintKindD, node, Instance(tc));
            }
            if (tb != 0) {
                CallA(At::ConstraintKindE, node, Instance(tb));
            }
        }
        const u64 wanted = R<u64>(Global(At::ConstraintClassRecord));
        ++resume;
        G::CallA(At::ReaderLock, b2 + offsetof(SceneNode, component_lock));
        found = 0;
        for (u32 k = resume, n = R<u32>(b2 + offsetof(SceneNode, components.count)); k < n; ++k) {
            const u64 c = R<u64>(R<u64>(b2 + offsetof(SceneNode, components.data)) + 8ull * k);
            if (c != 0 && (R<u64>(c + offsetof(CountedObject, class_record)) == wanted || G::IsClass(c, At::ConstraintClassRecord))) {
                found = c;
                resume = k + 1;
                break;
            }
        }
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(b2 + offsetof(SceneNode, component_lock))).fetch_sub(1);
    }
}

/// The chain step's offset of the body (its new place minus its old one, before it is moved).
struct ChainPlace {
    P4 pos;
    float d[3];
};
ChainPlace ChainPlaceOf(u64 obj, u64 b2, const float q[4], u64 node) {
    ChainPlace c;
    const float v[3] = {R<float>(obj + offsetof(SpearObject, grab_offset)), R<float>(obj + offsetof(SpearObject, grab_offset[1])), R<float>(obj + offsetof(SpearObject, grab_offset[2]))};
    c.pos = RotOff(q, v, node);
    c.d[0] = c.pos.v[0] - R<float>(b2 + offsetof(SceneNode, position));
    c.d[1] = c.pos.v[1] - R<float>(b2 + offsetof(SceneNode, position[1]));
    c.d[2] = c.pos.v[2] - R<float>(b2 + offsetof(SceneNode, position[2]));
    return c;
}
/// The snap test: recently grabbed (+ 0xe0 > 0), spinning (|angular|^2 > K(Number1600)), far from its owner (> K(Number2_56)) or fast (> K(Number625)).
bool Snaps(u64 obj, s32 grabbed, const P4& pos, const float d[3]) {
    bool snap = grabbed > 0;
    if (grabbed <= 0) {
        const u64 rb = R<u64>(obj + offsetof(SpearObject, body));
        const float ax = R<float>(rb + offsetof(RigidBody, angular_velocity)), ay = R<float>(rb + offsetof(RigidBody, angular_velocity[1])), az = R<float>(rb + offsetof(RigidBody, angular_velocity[2]));
        float s = ay * ay;
        s = s + ax * ax;
        s = s + az * az;
        snap = s > K(At::Number1600) ? true : snap;
    }
    if (!snap) {
        const u64 o = R<u64>(obj + offsetof(SpearObject, node));
        const float e0 = pos.v[0] - R<float>(o + offsetof(SceneNode, position));
        const float e1 = pos.v[1] - R<float>(o + offsetof(SceneNode, position[1]));
        const float e2 = pos.v[2] - R<float>(o + offsetof(SceneNode, position[2]));
        float s = e1 * e1;
        s = s + e0 * e0;
        s = s + e2 * e2;
        snap = s > K(At::Number2_56) ? true : snap;
    }
    if (!snap) {
        const float inv = K(At::Number1_2) / R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step));
        const float f0 = inv * d[0], f1 = inv * d[1], f2 = inv * d[2];
        float s = f1 * f1;
        s = s + f0 * f0;
        s = s + f2 * f2;
        snap = s > K(At::Number625);
    }
    return snap;
}
/// A joint that may follow: not a "break" joint, or one whose breaker (class JointBreakerClass) is intact (+ 0x34 bit 0 clear, + 0x38 set).
bool JointFollows(u64 j) {
    if (!NameHas(j, At::TextBreak)) {
        return true;
    }
    const u64 b = FirstComponent(j, At::JointBreakerClass);
    return b != 0 && (R<u8>(b + offsetof(BreakableJoint, state_bits)) & 1) == 0 && R<u64>(b + offsetof(BreakableJoint, hold)) != 0;
}
P4 Followed(u64 j, const float d[3]) {
    P4 p;
    p.v[0] = R<float>(j + offsetof(SceneNode, position)) + d[0];
    p.v[1] = R<float>(j + offsetof(SceneNode, position[1])) + d[1];
    p.v[2] = R<float>(j + offsetof(SceneNode, position[2])) + d[2];
    W<u32>(reinterpret_cast<u64>(&p.v[3]), R<u32>(j + offsetof(SceneNode, position[3])));
    return p;
}
void FollowJoints(u64 obj, const float d[3]) {
    const u64 js = R<u64>(R<u64>(obj + offsetof(SpearObject, node)) + offsetof(SceneNode, parent));
    G::WorldReadLock(World());
    const u32 n = R<u32>(js + offsetof(SceneNode, children.count));
    for (u32 k = 0; k < n; ++k) {
        const u64 j = R<u64>(R<u64>(js + offsetof(SceneNode, children.data)) + 8ll * static_cast<s32>(k));
        alignas(16) u8 orig[16];
        std::memcpy(orig, reinterpret_cast<const void*>(j + offsetof(SceneNode, position)), 16);
        if (!JointFollows(j)) {
            continue;
        }
        P4 p = Followed(j, d);
        CallA(At::PlaceNode, j, reinterpret_cast<u64>(p.v));
        Apply(j);
        Push(j);
        CallA(At::PlaceNode, j, reinterpret_cast<u64>(orig));
        Apply(j);
    }
    G::WorldReadUnlock(World());
}
/// The snapped body's place from its grab node (GrabNodeOf of + 0x48) and its own rotation (+ 0x140).
P4 SnapPlace(u64 b2, u64 node) {
    float q[4];
    std::memcpy(q, reinterpret_cast<const void*>(b2 + offsetof(SceneNode, rotation)), 16);
    const float v[3] = {R<float>(node + offsetof(GrabNode, offset)), R<float>(node + offsetof(GrabNode, offset[1])), R<float>(node + offsetof(GrabNode, offset[2]))};
    return RotOff(q, v, b2 + offsetof(SceneNode, position));
}
/// A snapped joint's matrix: the body's matrix, for "weight" joints with the translation moved by the rotation's (TurnByRotation) offset.
M4 JointMatrix(u64 j, const M4& m, u64 b2, const float* o) {
    M4 r = m;
    if (std::strstr(G::NameTextOf(R<u32>(j + offsetof(SceneNode, part_name))), reinterpret_cast<const char*>(Global(At::TextWeight))) == nullptr) {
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
    Notify(FirstComponent(b2, At::ChainBodyClass));
    const u64 node = CallA(At::GrabNodeOf, obj + offsetof(SpearObject, grab_node));
    alignas(16) float q[4];
    std::memcpy(q, reinterpret_cast<const void*>(b2 + offsetof(SceneNode, rotation)), 16);
    P4 pos = SnapPlace(b2, node);
    M4 m{};
    CallA(At::MatrixFromRotationPosition, reinterpret_cast<u64>(m.m), reinterpret_cast<u64>(q), reinterpret_cast<u64>(pos.v));
    const u64 js = R<u64>(R<u64>(obj + offsetof(SpearObject, node)) + offsetof(SceneNode, parent));
    Sync(js);
    G::WorldReadLock(World());
    const u32 n = R<u32>(js + offsetof(SceneNode, children.count));
    for (u32 k = 0; k < n; ++k) {
        const u64 j = R<u64>(R<u64>(js + offsetof(SceneNode, children.data)) + 8ll * static_cast<s32>(k));
        if (!JointFollows(j)) {
            continue;
        }
        const u64 grip = FirstComponent(j, At::ChainBodyClass);
        if (grip == 0) {
            continue;
        }
        alignas(16) float o[16] = {};
        if (std::strstr(G::NameTextOf(R<u32>(j + offsetof(SceneNode, part_name))), reinterpret_cast<const char*>(Global(At::TextWeight))) != nullptr) {
            alignas(16) float qq[4];
            std::memcpy(qq, reinterpret_cast<const void*>(b2 + offsetof(SceneNode, rotation)), 16);
            CallA(At::TurnByRotation, reinterpret_cast<u64>(o), reinterpret_cast<u64>(qq));
        }
        M4 jm = JointMatrix(j, m, b2, o);
        CallA(At::PlaceNodeByMatrix, j, reinterpret_cast<u64>(jm.m), u64{1});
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
    const u64 obj = R<u64>(base + offsetof(SpearEntry, spear));
    const u64 owner = R<u64>(obj + offsetof(SpearObject, node));
    if (owner == 0 || (R<u32>(obj + offsetof(SpearObject, state_bits)) & 1) != 0 || (R<u8>(owner + offsetof(SceneNode, state_flags)) & 1) == 0) {
        return;
    }
    const u64 b2 = R<u64>(base + offsetof(SpearEntry, stick));
    if (b2 == 0) {
        return;
    }
    const u64 counter = base + offsetof(SpearEntry, snap_frames);
    const s32 grabbed = R<s32>(counter);
    const u64 chain = R<u64>(base + offsetof(SpearEntry, hang_test));
    s32 left = grabbed;
    if (R<u64>(chain + offsetof(ItemTestGroup, own_mesh)) != 0 && R<u32>(chain + offsetof(ItemTestGroup, items.count)) != 0) {
        Count(chains);
        const u64 node = R<u64>(chain + offsetof(ItemTestGroup, items.data));
        alignas(16) u32 qin[4] = {Bits(R<float>(node + offsetof(HangPlace, rotation))) ^ R<u32>(Global(At::HangRotationSignMask)), Bits(R<float>(node + offsetof(HangPlace, rotation[1]))) ^ R<u32>(Global(At::HangRotationSignMask)),
                                  Bits(R<float>(node + offsetof(HangPlace, rotation[2]))) ^ R<u32>(Global(At::HangRotationSignMask)), R<u32>(node + offsetof(HangPlace, rotation[3]))};
        alignas(16) float q[4] = {};
        CallA(At::JointRotation, reinterpret_cast<u64>(q), reinterpret_cast<u64>(qin), b2);
        ChainPlace c = ChainPlaceOf(obj, b2, q, node);
        M4 m{};
        CallA(At::MatrixFromRotationPosition, reinterpret_cast<u64>(m.m), reinterpret_cast<u64>(q), reinterpret_cast<u64>(c.pos.v));
        CallA(At::PlaceNodeByMatrix, b2, reinterpret_cast<u64>(m.m), u64{1});
        const u64 post = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, delayed_tasks));
        u64 at = post + offsetof(DelayedTasks, current_view);
        if ((R<u8>(post + offsetof(DelayedTasks, gather_flags)) & 1) != 0) {
            const u64 app = R<u64>(Global(App));
            at = app + 8ull * R<u32>(app + offsetof(GameApp, frame_data_index)) + offsetof(GameApp, frame_data);
        }
        CallA(At::PushToObjectList, R<u64>(at) + offsetof(FrameData, ray_test_groups), chain);
        if (grabbed <= 0) {
            CallA(At::SwingEntryAttach, obj + offsetof(SpearObject, body), R<u64>(obj + offsetof(SpearObject, node)));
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
    const u64 set = R<u64>(ext + offsetof(TricoPhysics, spear_set));
    CallA(At::SettleSpearSet, set + offsetof(SpearSet, entries));
    const u32 n = R<u32>(set + offsetof(SpearSet, entries.count));
    for (u32 i = 0; i < n; ++i) {
        ChainEntry(R<u64>(set + offsetof(SpearSet, entries.data)) + sizeof(SpearEntry) * static_cast<s32>(i));
    }
    G::ArrayUnlock(set + offsetof(SpearSet, entries));
}
void AnimPostBody() {
    const u64 ext = Ext();
    LinkSet(ext);
    StepSet(ext);
    if (!(K(At::Number1EMinus05_3) > R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step)))) {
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

u64 PS4_SYSV_ABI AnimLinkTop(MidContext* c) { // after the end refresh: rbx = the link object
    if (!Verify("anim")) {
        return 0;
    }
    const u64 obj = c->rbx;
    an.link = obj;
    const u64 cc = R<u64>(obj + offsetof(LinkObject, second_body));
    const u64 a = R<u64>(obj + offsetof(LinkObject, first_body));
    const u64 moved = cc != 0 ? R<u64>(cc + offsetof(RigidBody, node)) : 0;
    const u64 anchor = a != 0 ? R<u64>(a + offsetof(RigidBody, node)) : 0;
    an.link_expected = moved != 0 && anchor != 0 && (R<u32>(moved + offsetof(SceneNode, state_flags)) & 1) != 0 && (R<u8>(anchor + offsetof(SceneNode, state_flags)) & 1) != 0;
    an.link_seen = false;
    return 0;
}
u64 PS4_SYSV_ABI AnimLinkPlace(MidContext* c) { // [rbp - 0x140] the matrix for the moved end (r15 the entry offset)
    if (!Verify("anim")) {
        return 0;
    }
    an.link_seen = true;
    const u64 entry = R<u64>(R<u64>(c->rbp - LinkArrayBelowFrame)) + c->r15;
    const u64 obj = R<u64>(entry);
    const u64 anchor = R<u64>(R<u64>(obj + offsetof(LinkObject, first_body)) + offsetof(RigidBody, node));
    const M4 m = Mul(entry + offsetof(LinkEntry, local_matrix), anchor + offsetof(SceneNode, local_to_world));
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - LinkMatrixBelowFrame), m.m, 64) == 0, "anim: link matrix", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI AnimLinkEnd(MidContext* c) {
    if (!Verify("anim") || an.link == 0) {
        return 0;
    }
    Check(an.link_seen == an.link_expected, "anim: link choice", c->rip);
    an.link = 0;
    return 0;
}
u64 PS4_SYSV_ABI AnimChainPlace(MidContext* c) { // [rbp - 0x1d0] the body's new place (r12 obj, r14 chain, r15 body, q at rbp - 0x1b0)
    if (!Verify("anim")) {
        return 0;
    }
    float q[4];
    std::memcpy(q, reinterpret_cast<const void*>(c->rbp - ChainRotationBelowFrame), 16);
    an.chain = ChainPlaceOf(c->r12, c->r15, q, R<u64>(c->r14 + offsetof(ItemTestGroup, items)));
    an.chain_obj = c->r12;
    an.chain_ready = true;
    const u64 at = c->rbp - ChainPlaceBelowFrame;
    Check(SameBits(R<float>(at), an.chain.pos.v[0]) && SameBits(R<float>(ItemAt<float>(at, 1)), an.chain.pos.v[1]) && SameBits(R<float>(ItemAt<float>(at, 2)), an.chain.pos.v[2]) &&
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
    const u64 base_counter = R<u64>(c->rbp - ChainCounterBelowFrame);
    Check(SameBits(R<float>(c->rbp - ChainMovedXBelowFrame), an.chain.d[0]) && SameBits(R<float>(c->rbp - ChainMovedYBelowFrame), an.chain.d[1]) &&
              SameBits(R<float>(c->rbp - ChainMovedZBelowFrame), an.chain.d[2]),
          "anim: chain offset", c->rip);
    Check(Snaps(obj, R<s32>(base_counter), an.chain.pos, an.chain.d) == snapped, "anim: snap choice", c->rip);
}
u64 PS4_SYSV_ABI AnimFollowHead(MidContext* c) {
    ChainBranch(c, false);
    return 0;
}
u64 PS4_SYSV_ABI AnimSnapHead(MidContext* c) {
    ChainBranch(c, true);
    return 0;
}
u64 PS4_SYSV_ABI AnimFollowJoint(MidContext* c) { // [rbp - 0x1e0] the joint's followed place (r14 joint)
    if (!Verify("anim")) {
        return 0;
    }
    const float d[3] = {R<float>(c->rbp - ChainMovedXBelowFrame), R<float>(c->rbp - ChainMovedYBelowFrame), R<float>(c->rbp - ChainMovedZBelowFrame)};
    const P4 p = Followed(c->r14, d);
    const u64 at = c->rbp - JointPlaceBelowFrame;
    Check(SameBits(R<float>(at), p.v[0]) && SameBits(R<float>(ItemAt<float>(at, 1)), p.v[1]) && SameBits(R<float>(ItemAt<float>(at, 2)), p.v[2]) &&
              (c->r15 & 0xffffffffu) == R<u32>(reinterpret_cast<u64>(&p.v[3])),
          "anim: follow place", c->rip);
    Check(JointFollows(c->r14), "anim: follow choice", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI AnimSnapPre(MidContext* c) { // rax the grab node, r13 the body
    if (!Verify("anim")) {
        return 0;
    }
    an.snap_pos = SnapPlace(c->r13, c->rax);
    an.snap_ready = true;
    return 0;
}
u64 PS4_SYSV_ABI AnimSnapPlace(MidContext* c) { // [rbp - 0x1a0] the snapped place
    if (!Verify("anim") || !an.snap_ready) {
        return 0;
    }
    an.snap_ready = false;
    const u64 at = c->rbp - SnapPlaceBelowFrame;
    Check(SameBits(R<float>(at), an.snap_pos.v[0]) && SameBits(R<float>(ItemAt<float>(at, 1)), an.snap_pos.v[1]) && SameBits(R<float>(ItemAt<float>(at, 2)), an.snap_pos.v[2]) &&
              (c->rax & 0xffffffffu) == R<u32>(reinterpret_cast<u64>(&an.snap_pos.v[3])),
          "anim: snap place", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI AnimSnapJoint(MidContext* c) { // [rbp - 0xb0] the joint's matrix (r15 joint, the body matrix at rbp - 0x70, o at rbp - 0xf0)
    if (!Verify("anim")) {
        return 0;
    }
    M4 m{};
    std::memcpy(m.m, reinterpret_cast<const void*>(c->rbp - SnapBodyMatrixBelowFrame), 64);
    const M4 jm = JointMatrix(c->r15, m, 0, reinterpret_cast<const float*>(c->rbp - SnapOffsetBelowFrame));
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - SnapJointMatrixBelowFrame), jm.m, 64) == 0, "anim: joint matrix", c->rip);
    Check(JointFollows(c->r15) && FirstComponent(c->r15, At::ChainBodyClass) != 0, "anim: joint choice", c->rip);
    return 0;
}

// =====================================================================================================================================================
// The scene gather's physics start body: the spear manager (the ext's + 0x18; `m` below). Its spear entries (+ 0x10, 0xf0 bytes each, lock
// + 0x24) are added / removed from the pending list (+ 0x88, lock + 0x9c); its watched objects (+ 0x70) likewise from + 0xa0 (lock + 0xb4). With
// the step running, each live spear in flight is raycast (the ray submitted to the physics manager), stuck into what it hit (MakeStickAt) when
// the hit's material allows, or pulled out of what it sticks in when shaken hard; the hit lists (+ 0x28, + 0x40) stick spears at triangle hits.
// Entry fields: + 0 / + 4 ray state, + 0x10 ray start, + 0x20 ray end, + 0x40 hit time, + 0x44, + 0x90, + 0xa8 hit object, + 0xb0, + 0xc0 ray
// result, + 0xc8 hit record, + 0xd0 the spear, + 0xd8 the stick, + 0xe0 stick kind, + 0xe4 material kind.
// =====================================================================================================================================================

constexpr u32 SpearSize = 0xf0;
u64 SpearAt(u64 m, u32 i) {
    return R<u64>(m + offsetof(SpearSet, entries.data)) + u64{SpearSize} * static_cast<s32>(i);
}
/// The engine's array grow (count + min(count / 2 + 1, cap_step) + 0, at most 0x1fffffff) for `elem`-byte elements aligned `align`.
void GrowArray(u64 a, u32 count, u32 cap_step, u32 elem, u32 align, u64 fallback_alloc) {
    u32 step = (count >> 1) + 1;
    step = step < cap_step ? step : cap_step;
    u32 cap = step + count;
    cap = cap < 0x1fffffffu ? cap : 0x1fffffffu;
    W<u32>(a + offsetof(GameArray, capacity), cap);
    const u64 data = R<u64>(a);
    u64 fresh;
    if (data != 0) {
        const u64 owner = G::AllocatorOf(data);
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, u64{cap * elem}, align, 1);
    } else {
        const u64 owner = fallback_alloc != 0 ? fallback_alloc : G::AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, u64{cap * elem}, align, 1);
    }
    W<u64>(a, fresh);
}
/// A 16-byte pending list (+ 0: count lo / room hi at + 8, allocator + 0x10) emptied: objects released, count 0, the block shrunk by the allocator
/// whose index is the block header's upper half (the engine skips the header kind test here).
void PendingClear(u64 a) {
    for (u32 k = 0; k < R<u32>(a + offsetof(GameArray, count)); ++k) {
        const u64 slot = R<u64>(a) + sizeof(PendingChange) * k + offsetof(PendingChange, object);
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            G::Release(o);
        }
    }
    const u32 room = R<u32>(a + offsetof(GameArray, capacity));
    W<u32>(a + offsetof(GameArray, count), 0);
    if (room == 0) {
        return;
    }
    W<u32>(a + offsetof(GameArray, capacity), 0);
    const u64 data = R<u64>(a);
    u64 fresh;
    if (data != 0) {
        const u64 owner = G::AllocatorAt(G::AllocatorIndexOf(data));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, 0, 8, 1);
    } else {
        const u64 owner = G::AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, 0, 8, 1);
    }
    W<u64>(a, fresh);
}
/// A zero-filled engine object from operator new (OperatorNew) with its vtable, a 0x10-byte header and three empty arrays whose allocator slots
/// take the thread's allocator index (the constructors the engine inlines here).
u64 NewListObject(u32 size, u64 vtable, std::initializer_list<u32> alloc_slots) {
    const u64 o = CallA(At::OperatorNew, u64{size});
    std::memset(reinterpret_cast<void*>(o), 0, size);
    W<u64>(o, Global(vtable));
    for (const u32 at : alloc_slots) {
        W<u32>(o + at, G::ThreadAllocatorIndex());
        W<u32>(o + at + (offsetof(Binding::GameArray, lock) - offsetof(Binding::GameArray, allocator)), 0);
    }
    return o;
}
void SpearsPending(u64 m) {
    const u64 pend = m + offsetof(SpearSet, pending_spears);
    CallA(At::SpearPendingClear, pend);
    const u32 n = R<u32>(m + offsetof(SpearSet, pending_spears.count));
    const u64 base = R<u64>(m + offsetof(SpearSet, pending_spears.data));
    for (u32 k = 0; k < n; ++k) {
        const u64 rec = base + sizeof(PendingChange) * k;
        const u64 sp = R<u64>(rec + offsetof(PendingChange, object));
        if (R<u32>(rec) == 0) {
            if (sp == 0 || R<u32>(m + offsetof(SpearSet, entries.count)) == 0) {
                continue;
            }
            const u32 count = R<u32>(m + offsetof(SpearSet, entries.count));
            u32 i = 0;
            while (i < count && R<u64>(SpearAt(m, i) + offsetof(SpearEntry, spear)) != sp) {
                ++i;
            }
            if (i >= count) {
                continue;
            }
            if (const u64 st = R<u64>(SpearAt(m, i) + offsetof(SpearEntry, stick)); st != 0) {
                W<u8>(st + offsetof(SceneNode, state_flags), R<u8>(st + offsetof(SceneNode, state_flags)) | 0x80);
                CallA(At::GameStateSpearNote, R<u64>(R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data)) + offsetof(SaveData, counters)) + offsetof(PlayCounters, spear_marks)), u64{R<u32>(sp + offsetof(SpearObject, name))});
            }
            CallA(At::SettleSpearSet, m + offsetof(SpearSet, entries));
            const u32 last = R<u32>(m + offsetof(SpearSet, entries.count)) - 1;
            if (i < last) {
                const u64 d = SpearAt(m, i), s = SpearAt(m, last);
                W<u64>(d, R<u64>(s));
                std::memcpy(reinterpret_cast<void*>(d + offsetof(SpearEntry, ray)), reinterpret_cast<const void*>(s + offsetof(SpearEntry, ray)), sizeof(Float4) * 3);
                W<u32>(d + offsetof(SpearEntry, ray.hit_fraction), R<u32>(s + offsetof(SpearEntry, ray.hit_fraction)));
                W<u32>(d + offsetof(SpearEntry, ray.hit_triangle), R<u32>(s + offsetof(SpearEntry, ray.hit_triangle)));
                std::memcpy(reinterpret_cast<void*>(d + offsetof(SpearEntry, ray.hit_corners)), reinterpret_cast<const void*>(s + offsetof(SpearEntry, ray.hit_corners)), 0x40);
                W<u64>(d + offsetof(SpearEntry, ray.hit_words[0]), R<u64>(s + offsetof(SpearEntry, ray.hit_words[0])));
                std::memcpy(reinterpret_cast<void*>(d + offsetof(SpearEntry, ray.hit_words[1])), reinterpret_cast<const void*>(s + offsetof(SpearEntry, ray.hit_words[1])), 0x10);
                G::SwapRef(d + offsetof(SpearEntry, ray.result), R<u64>(s + offsetof(SpearEntry, ray.result)));
                W<u64>(d + offsetof(SpearEntry, ray.asker), R<u64>(s + offsetof(SpearEntry, ray.asker)));
                G::SwapRef(d + offsetof(SpearEntry, ray_tests), R<u64>(s + offsetof(SpearEntry, ray_tests)));
                G::SwapRef(d + offsetof(SpearEntry, hang_test), R<u64>(s + offsetof(SpearEntry, hang_test)));
                G::SwapRef(d + offsetof(SpearEntry, spear), R<u64>(s + offsetof(SpearEntry, spear)));
                G::SwapRef(d + offsetof(SpearEntry, stick), R<u64>(s + offsetof(SpearEntry, stick)));
                W<u64>(d + offsetof(SpearEntry, snap_frames), R<u64>(s + offsetof(SpearEntry, snap_frames)));
            }
            CallA(At::SpearConstruct, SpearAt(m, R<u32>(m + offsetof(SpearSet, entries.count)) - 1));
            W<u32>(m + offsetof(SpearSet, entries.count), R<u32>(m + offsetof(SpearSet, entries.count)) - 1);
            G::ArrayUnlock(m + offsetof(SpearSet, entries));
            continue;
        }
        // a new spear entry: built on our stack by the entry constructor, with its two result lists, copied into the array, then destroyed
        alignas(16) u8 e[0x100] = {};
        const u64 E = reinterpret_cast<u64>(e);
        CallA(At::SpearEntryStart, E);
        std::memset(e + offsetof(SpearEntry, ray_tests), 0, offsetof(SpearEntry, snap_frames) - offsetof(SpearEntry, ray_tests));
        G::SwapRef(E + offsetof(SpearEntry, ray_tests), NewListObject(sizeof(RayTestGroup), At::RayTestGroupFunctions, {offsetof(RayTestGroup, rays.allocator), offsetof(RayTestGroup, meshes.allocator), offsetof(RayTestGroup, results.allocator)}));
        G::SwapRef(E + offsetof(SpearEntry, hang_test), NewListObject(sizeof(ItemTestGroup), At::ItemTestGroupFunctions, {offsetof(ItemTestGroup, meshes.allocator), offsetof(ItemTestGroup, items.allocator), offsetof(ItemTestGroup, results.allocator)}));
        W<u32>(E + offsetof(SpearEntry, snap_frames), 0);
        W<u32>(E + offsetof(SpearEntry, ray.hit_fraction), 0xbf800000u);
        G::SwapRef(E + offsetof(SpearEntry, ray.result), 0);
        W<u64>(E + offsetof(SpearEntry, ray.hit_words[0]), 0);
        W<u32>(E + offsetof(SpearEntry, ray.hit_triangle), 0xffffffffu);
        W<u64>(E + offsetof(SpearEntry, ray.asker), 0);
        G::SwapRef(E + offsetof(SpearEntry, spear), sp);
        CallA(At::RayTestsReset, R<u64>(E + offsetof(SpearEntry, ray_tests)));
        CallA(At::GrabNodeOf, sp + offsetof(SpearObject, grab_node));
        CallA(At::SettleSpearSet, m + offsetof(SpearSet, entries));
        const u32 at = R<u32>(m + offsetof(SpearSet, entries.count));
        W<u32>(m + offsetof(SpearSet, entries.count), at + 1);
        if (at + 1 > R<u32>(m + offsetof(SpearSet, entries.capacity))) {
            GrowArray(m + offsetof(SpearSet, entries), at + 1, 0x4444, SpearSize, 0x10, 0);
        }
        const u64 d = R<u64>(m + offsetof(SpearSet, entries.data)) + u64{SpearSize} * at;
        W<u64>(d, R<u64>(E));
        std::memcpy(reinterpret_cast<void*>(d + offsetof(SpearEntry, ray)), e + offsetof(SpearEntry, ray), sizeof(Float4) * 3);
        W<u64>(d + offsetof(SpearEntry, ray.hit_fraction), R<u64>(E + offsetof(SpearEntry, ray.hit_fraction)));
        std::memcpy(reinterpret_cast<void*>(d + offsetof(SpearEntry, ray.hit_corners)), e + offsetof(SpearEntry, ray.hit_corners), 0x40);
        W<u64>(d + offsetof(SpearEntry, ray.hit_extra), R<u64>(E + offsetof(SpearEntry, ray.hit_extra)));
        std::memcpy(reinterpret_cast<void*>(d + offsetof(SpearEntry, ray.hit_words[0])), e + offsetof(SpearEntry, ray.hit_words[0]), 0x10);
        W<u64>(d + offsetof(SpearEntry, ray.result), R<u64>(E + offsetof(SpearEntry, ray.result)));
        G::AddRef(R<u64>(E + offsetof(SpearEntry, ray.result)));
        W<u64>(d + offsetof(SpearEntry, ray.asker), R<u64>(E + offsetof(SpearEntry, ray.asker)));
        for (const u32 f : {u32{offsetof(SpearEntry, ray_tests)}, u32{offsetof(SpearEntry, hang_test)}, u32{offsetof(SpearEntry, spear)}, u32{offsetof(SpearEntry, stick)}}) {
            W<u64>(d + f, R<u64>(E + f));
            G::AddRef(R<u64>(E + f));
        }
        W<u64>(d + offsetof(SpearEntry, snap_frames), R<u64>(E + offsetof(SpearEntry, snap_frames)));
        G::ArrayUnlock(m + offsetof(SpearSet, entries));
        CallA(At::SpearConstruct, E);
    }
    PendingClear(pend);
    G::ArrayUnlock(pend);
}
void WatchedPending(u64 m) {
    const u64 pend = m + offsetof(SpearSet, pending_watched);
    CallA(At::WatchedPendingClear, pend);
    const u32 n = R<u32>(m + offsetof(SpearSet, pending_watched.count));
    const u64 base = R<u64>(m + offsetof(SpearSet, pending_watched.data));
    for (u32 k = 0; k < n; ++k) {
        const u64 rec = base + sizeof(PendingChange) * k;
        const u64 o = R<u64>(rec + offsetof(PendingChange, object));
        if (R<u32>(rec) != 0) {
            G::ArrayPush8(m + offsetof(SpearSet, watched), o);
            G::AddRef(o);
            continue;
        }
        const u32 count = R<u32>(m + offsetof(SpearSet, watched.count));
        if (count == 0) {
            continue;
        }
        u32 i = 0;
        while (i < count && R<u64>(R<u64>(m + offsetof(SpearSet, watched.data)) + 8ull * i) != o) {
            ++i;
        }
        if (i >= count) {
            continue;
        }
        if (i < count - 1) {
            G::SwapRef(R<u64>(m + offsetof(SpearSet, watched.data)) + 8ull * i, R<u64>(R<u64>(m + offsetof(SpearSet, watched.data)) + 8ull * (count - 1)));
        }
        const u64 slot = R<u64>(m + offsetof(SpearSet, watched.data)) + 8ull * (R<u32>(m + offsetof(SpearSet, watched.count)) - 1);
        if (const u64 held = R<u64>(slot); held != 0) {
            W<u64>(slot, 0);
            G::Release(held);
        }
        W<u32>(m + offsetof(SpearSet, watched.count), R<u32>(m + offsetof(SpearSet, watched.count)) - 1);
    }
    PendingClear(pend);
    G::ArrayUnlock(pend);
}
/// The sum of the spears' stuck flags (+ 0x7c byte), under the entry lock.
u32 StuckCount(u64 m) {
    CallA(At::SettleSpearSet, m + offsetof(SpearSet, entries));
    u32 total = 0;
    const s32 n = R<s32>(m + offsetof(SpearSet, entries.count));
    for (s32 i = 0; i < n; ++i) {
        total += R<u8>(R<u64>(SpearAt(m, static_cast<u32>(i)) + offsetof(SpearEntry, spear)) + offsetof(SpearObject, stuck));
    }
    G::ArrayUnlock(m + offsetof(SpearSet, entries));
    return total;
}
/// A hit triangle's material word (the mesh's + 0x38 table: + 0x50 inline, else the shared block's + 0x30) field from a global (shift lo, width hi).
u32 MaterialField(u64 mesh, u32 tri, u64 field_global) {
    const u64 shared = R<u64>(mesh + offsetof(VertexBuffer, owner));
    const u64 at = (shared == 0 || R<u32>(mesh + offsetof(VertexBuffer, storage_kind)) - 1 < 2) ? mesh + offsetof(VertexBuffer, data) : R<u64>(shared + offsetof(BufferOwner, buffer)) + offsetof(MappedBuffer, data);
    const u32 word = R<u32>(R<u64>(at) + 4ull * tri);
    const u64 f = R<u64>(Global(field_global));
    const u32 shift = static_cast<u32>(f) & 31;
    const u32 width = static_cast<u32>(f >> 32) & 31;
    return (word >> shift) & ((1u << width) - 1u);
}
/// The material kind a spear sticks with for triangle `tri` of the hit object's surface component (class SurfaceClass): -1 when it does not stick
/// (no surface, not stickable, a blocked surface kind 3 / 4 / 0x14 / 0x15, a kind outside 0xb0e04900, or a triangle in the NonStickTriangles table).
s32 StickKind(u64 surface_owner, u32 tri) {
    const u64 comp = FirstComponent(surface_owner, At::SurfaceClass);
    if (comp == 0) {
        return -1;
    }
    const u64 mesh = R<u64>(comp + offsetof(SurfaceComponent, surface_data));
    if (MaterialField(mesh, tri, At::SurfaceStickableField) == 0) {
        return -1;
    }
    const u32 b = MaterialField(mesh, tri, At::BlockedSurfaceField);
    if (b <= 0x15 && ((0x300018u >> b) & 1) != 0) {
        return -1;
    }
    const u32 kind = MaterialField(mesh, tri, At::SurfaceKindField);
    if (kind > 0x1f || ((0xb0e04900u >> kind) & 1) == 0) {
        return -1;
    }
    for (u32 k = 0; k <= 0x3d; ++k) {
        if (R<u32>(Global(At::NonStickTriangles) + 4ull * k) == tri) {
            return -1;
        }
    }
    return static_cast<s32>(kind);
}
u64 SelectedScene() {
    const u64 post = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, delayed_tasks));
    if ((R<u8>(post + offsetof(DelayedTasks, gather_flags)) & 1) == 0) {
        return R<u64>(post + offsetof(DelayedTasks, current_view));
    }
    const u64 app = R<u64>(Global(App));
    return R<u64>(app + 8ull * R<u32>(app + offsetof(GameApp, frame_data_index)) + offsetof(GameApp, frame_data));
}
float LenG(float s) { // the same fast length with the gather's constants (NumberMinus3_16 / NumberMinus0_5_16 / Number0_11)
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(At::NumberMinus3_16);
    float b = r * K(At::NumberMinus0_5_16);
    b = b * s;
    const float v = a * b;
    return s == K(At::Number0_11) ? 0.0f : v;
}
struct ScriptArg {
    u32 type, pad;
    u64 value;
};
void Script(u64 name_global, u32 count, ScriptArg* args) {
    CallA(At::LuaCallNamed, Global(name_global), u64{count}, reinterpret_cast<u64>(args), u64{0});
}
void SpearStuckNote(u64 owner) {
    ScriptArg a[1] = {{2, 0, reinterpret_cast<u64>(G::NameTextOf(R<u32>(owner + offsetof(SceneNode, name))))}};
    Script(At::TextAi2GazeUtilCallbacksSpearStuck, 1, a);
}
/// The stick start: the ray direction normalized (the engine's fast 1/sqrt) and the hit point on the ray result (its + 0x10 segment at + 0x58's t).
struct StickStart {
    alignas(16) float pos[4];
    alignas(16) float dir[4];
};
StickStart StickStartOf(u64 e) {
    StickStart s{};
    const float d0 = R<float>(e + offsetof(SpearEntry, ray.start)) - R<float>(e + offsetof(SpearEntry, ray.end));
    const float d1 = R<float>(e + offsetof(SpearEntry, ray.start[1])) - R<float>(e + offsetof(SpearEntry, ray.end[1]));
    const float d2 = R<float>(e + offsetof(SpearEntry, ray.start[2])) - R<float>(e + offsetof(SpearEntry, ray.end[2]));
    float sq = d1 * d1;
    sq = sq + d0 * d0;
    sq = sq + d2 * d2;
    const float r = Rsqrt(sq);
    float a = r * r;
    a = a * sq;
    a = a + K(At::NumberMinus3_16);
    const float inv = a * (r * K(At::NumberMinus0_5_16));
    s.dir[0] = inv * d0;
    s.dir[1] = inv * d1;
    s.dir[2] = inv * d2;
    W<u32>(reinterpret_cast<u64>(&s.dir[3]), R<u32>(e + offsetof(SpearEntry, ray.start[3])));
    const u64 res = R<u64>(e + offsetof(SpearEntry, ray_tests));
    const u64 seg = R<u64>(res + offsetof(RayTestGroup, rays.data));
    const float t = R<float>(R<u64>(res + offsetof(RayTestGroup, results.data)) + offsetof(RayTestResult, distance));
    s.pos[0] = t * R<float>(seg + offsetof(TestRay, direction)) + R<float>(seg);
    s.pos[1] = t * R<float>(seg + offsetof(TestRay, direction[1])) + R<float>(seg + offsetof(TestRay, start[1]));
    s.pos[2] = t * R<float>(seg + offsetof(TestRay, direction[2])) + R<float>(seg + offsetof(TestRay, start[2]));
    W<u32>(reinterpret_cast<u64>(&s.pos[3]), R<u32>(seg + offsetof(TestRay, start[3])));
    return s;
}
/// The dropped-items region object (named "Region[common_dropped_items]", class NamedClass) that a stuck spear's body is handed to.
void HandToRegion(u64 sp) {
    const u32 id = G::InternFixed(Global(At::TextRegionCommonDroppedItems), 0x1c);
    bool none = true;
    u64 region = 0;
    if (R<u64>(Global(At::NamedClass)) != 0) {
        const u64 o = G::NamedLive(id);
        if (o != 0 && G::IsClass(o, At::NamedClass)) {
            none = false;
            region = o;
            G::AddRef(o);
        }
    }
    G::NameUnref(id);
    if (const u64 ent = CallA(At::SpearEntityOf, R<u64>(sp + offsetof(SpearObject, node))); ent != 0) {
        G::AddRef(ent);
        if (const u64 body = R<u64>(ent + offsetof(RegionEntry, node)); body != 0) {
            G::AddRef(body);
            if (!none) {
                const u64 grp = R<u64>(body + offsetof(SceneNode, parent));
                u64 comp = 0, list = 0;
                if (grp != 0) {
                    G::AddRef(grp);
                    comp = FirstComponent(grp, At::HandGroupClass);
                    if (comp != 0) {
                        G::AddRef(comp);
                        list = CallA(At::RegionListOf, R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, ordered_task)), comp);
                        if (list != 0) {
                            G::AddRef(list);
                            CallA(At::RegionNodeCount, list + offsetof(RegionList, nodes));
                            for (u32 k = 0, n = R<u32>(list + offsetof(RegionList, nodes.count)); k < n; ++k) {
                                if (R<u64>(R<u64>(list + offsetof(RegionList, nodes.data)) + 8ull * k) == body) {
                                    CallA(At::RegionNodeAt, list + offsetof(RegionList, nodes), u64{k});
                                    break;
                                }
                            }
                            G::ArrayUnlock(list + offsetof(RegionList, nodes));
                        }
                    }
                }
                W<u8>(body + offsetof(SceneNode, state_flags[1]), R<u8>(body + offsetof(SceneNode, state_flags[1])) | 8);
                CallA(At::LinkNodePosition, body, region, u64{1});
                W<u8>(Binding::ItemAt<u8>(sp + offsetof(SpearObject, state_bits), 1), R<u8>(Binding::ItemAt<u8>(sp + offsetof(SpearObject, state_bits), 1)) | 2);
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
    W<u32>(e + offsetof(SpearEntry, ray_wait), 0);
    W<u32>(e + offsetof(SpearEntry, ray.hit_fraction), 0xbf800000u);
    G::SwapRef(e + offsetof(SpearEntry, ray.result), 0);
    W<u64>(e + offsetof(SpearEntry, ray.hit_words[0]), 0);
    W<u32>(e + offsetof(SpearEntry, ray.hit_triangle), 0xffffffffu);
    W<u64>(e + offsetof(SpearEntry, ray.asker), 0);
}
void StickAtRayHit(u64 m, u64 e, u64 sp, u64 owner, u64 rb, u32 tri, u32 kind) {
    StickStart s = StickStartOf(e);
    const u64 stick = CallA(At::MakeStickAt, reinterpret_cast<u64>(s.pos), reinterpret_cast<u64>(s.dir), rb, R<u64>(rb + offsetof(RigidBody, node)), sp, u64{0});
    G::SwapRef(e + offsetof(SpearEntry, stick), stick);
    W<u32>(e + offsetof(SpearEntry, material_kind), kind);
    const u64 names = R<u64>(R<u64>(Global(At::MaterialManagerObject)) + offsetof(MaterialManager, library));
    const u64 table = R<u64>(names) + offsetof(MaterialLibrary, kind_names);
    const u64 kind_text = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(G::Vcall(table, offsetof(KindTableFunctions, name_of)))(table, u64{kind}, Global(At::TextERROR));
    ScriptArg a[3] = {{2, 0, Global(At::CondorName)}, {2, 0, reinterpret_cast<u64>(G::NameTextOf(R<u32>(owner + offsetof(SceneNode, name))))}, {2, 0, kind_text}};
    Script(At::TextAi2PhysicsEventHandlerCondorSoldierSpearOnStick, 3, a);
    Script(At::TextEffectHitEventHitSpear, 3, a);
    SpearStuckNote(owner);
    if ((R<u8>(sp + offsetof(SpearObject, state_bits)) & 8) == 0) {
        HandToRegion(sp);
    }
    const u64 res = R<u64>(e + offsetof(SpearEntry, ray_tests));
    const u64 hit = R<u64>(res + offsetof(RayTestGroup, results.data));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(At::HangTestStart))(R<u64>(e + offsetof(SpearEntry, hang_test)), R<u64>(R<u64>(res + offsetof(RayTestGroup, meshes.data))), u64{R<u32>(hit + offsetof(RayTestResult, ids[2]))},
                                                                                         R<float>(hit + offsetof(RayTestResult, u)), R<float>(hit + offsetof(RayTestResult, v)));
    alignas(16) u32 note[4] = {R<u32>(R<u64>(R<u64>(e + offsetof(SpearEntry, ray_tests)) + offsetof(RayTestGroup, results.data)) + offsetof(RayTestResult, ids[2])), R<u32>(R<u64>(R<u64>(e + offsetof(SpearEntry, ray_tests)) + offsetof(RayTestGroup, results.data)) + offsetof(RayTestResult, u)),
                               R<u32>(R<u64>(R<u64>(e + offsetof(SpearEntry, ray_tests)) + offsetof(RayTestGroup, results.data)) + offsetof(RayTestResult, v)), R<u32>(sp + offsetof(SpearObject, name))};
    CallA(At::GameStateSpearHang, R<u64>(R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data)) + offsetof(SaveData, counters)) + offsetof(PlayCounters, spear_marks)), reinterpret_cast<u64>(note));
    W<u32>(e + offsetof(SpearEntry, ray.hit_fraction), 0xbf800000u);
    G::SwapRef(e + offsetof(SpearEntry, ray.result), 0);
    W<u64>(e + offsetof(SpearEntry, ray.hit_words[0]), 0);
    W<u32>(e + offsetof(SpearEntry, ray.hit_triangle), 0xffffffffu);
    W<u64>(e + offsetof(SpearEntry, ray.asker), 0);
    CallA(At::RayTestsReset, R<u64>(e + offsetof(SpearEntry, ray_tests)));
    (void)m;
    (void)tri;
}
/// The ray of a spear in flight: from its owner's place plus the rotated tip offset (+ 0x3c), along its velocity times + 0x40 * K(Number800) *
/// the step; the entry's ray state set to 0x400000 and the entry handed to the physics manager's ray queue (App + 0xb0, virtual + 0x80).
struct RayPlan {
    float start[3], end[3];
    u32 w;
};
RayPlan RayOf(u64 sp, u64 owner, u64 rb) {
    RayPlan r{};
    const float v0 = R<float>(rb + offsetof(RigidBody, linear_velocity)), v1 = R<float>(rb + offsetof(RigidBody, linear_velocity[1])), v2 = R<float>(rb + offsetof(RigidBody, linear_velocity[2]));
    r.w = R<u32>(owner + offsetof(SceneNode, position[3]));
    const float p0 = R<float>(owner + offsetof(SceneNode, position)), p1 = R<float>(owner + offsetof(SceneNode, position[1])), p2 = R<float>(owner + offsetof(SceneNode, position[2]));
    alignas(16) float q[4];
    std::memcpy(q, reinterpret_cast<const void*>(owner + offsetof(SceneNode, rotation)), 16);
    alignas(16) float off[4] = {R<float>(sp + offsetof(SpearObject, tip_offset)), 0.0f, 0.0f, 0.0f};
    W<u32>(reinterpret_cast<u64>(&off[3]), 0x3f800000u);
    alignas(16) float out[4] = {};
    const float s = R<float>(sp + offsetof(SpearObject, ray_length_scale));
    CallA(At::RotateVector, reinterpret_cast<u64>(out), reinterpret_cast<u64>(off), reinterpret_cast<u64>(q));
    float f = s * K(At::Number800);
    f = f * R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step));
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
    W<float>(e + offsetof(SpearEntry, ray.start), r.start[0]);
    W<float>(e + offsetof(SpearEntry, ray.start[1]), r.start[1]);
    W<float>(e + offsetof(SpearEntry, ray.start[2]), r.start[2]);
    W<u32>(e + offsetof(SpearEntry, ray.start[3]), r.w);
    W<float>(e + offsetof(SpearEntry, ray.end), r.end[0]);
    W<float>(e + offsetof(SpearEntry, ray.end[1]), r.end[1]);
    W<float>(e + offsetof(SpearEntry, ray.end[2]), r.end[2]);
    W<u32>(e + offsetof(SpearEntry, ray.end[3]), r.w);
    W<u32>(e, 0x400000);
    const u64 mgr = R<u64>(R<u64>(Global(App)) + offsetof(GameApp, physics_manager));
    CallA(At::ReaderLock, mgr + offsetof(PhysicsManager, read_lock));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(G::Vcall(mgr, offsetof(PhysicsManagerFunctions, cast)))(mgr, e);
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(mgr + offsetof(PhysicsManager, read_lock))).fetch_sub(1);
}
/// Before casting: when the spear flies at Trico (the "Condor" GPU raycast target, class AnimEntityClass under a HolderClass object), its ray also goes to
/// the GPU raycast list of the entry's ray result (+ 0xc0's + 0x10, 32-byte records) with its own speed scale (+ 0x44).
void GpuRay(u64 e, u64 sp, u64 owner, u64 rb) {
    u64 target = 0;
    const u64 rb_owner = R<u64>(rb + offsetof(RigidBody, node));
    const u64 res = R<u64>(e + offsetof(SpearEntry, ray_tests));
    if (rb_owner != 0 && G::IsClass(rb_owner, At::BodyOwnedByParentClass)) {
        target = R<u64>(rb_owner + offsetof(SceneNode, parent));
    }
    CallA(At::RayTestsReset, res);
    const u32 condor = G::StaticName(At::RayCondorName, At::RayCondorNameReady, At::CondorName, 6);
    G::StaticName(At::RaySecondName, At::RaySecondNameReady, At::TextGpuRaycastTarget, 0x10);
    u64 top = target;
    if (R<u64>(Global(At::AnimEntityClass)) != 0) {
        const u64 o = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * condor + offsetof(NameEntry, object));
        if (o != 0 && ((R<u16>(o + offsetof(CountedObject, state_bits)) & 4) != 0 || G::ThreadLoads()) && G::IsClass(o, At::AnimEntityClass)) {
            top = CallA(At::TopParentOf, o);
        }
    }
    if (top == 0 || !G::IsClass(top, At::HolderClass)) {
        return;
    }
    u64 t = R<u64>(top + offsetof(SceneNode, parent));
    while (t != 0 && !G::IsClass(t, At::AnimEntityClass)) {
        t = R<u64>(t + offsetof(SceneNode, parent));
    }
    if (t == 0 || CallA(At::TopParentOf, t) != top || R<u32>(t + offsetof(SceneNode, name)) != condor) {
        return;
    }
    u32 it1 = 0;
    for (;;) {
        const u64 c1 = CallA(At::NextComponentOfClass, t, R<u64>(Global(At::RigEntityClass)), reinterpret_cast<u64>(&it1));
        if (c1 == 0) {
            return;
        }
        u32 it2 = 0;
        for (;;) {
            const u64 c2 = CallA(At::NextComponentOfClass, c1, R<u64>(Global(At::RayTargetClassRecord)), reinterpret_cast<u64>(&it2));
            if (c2 == 0) {
                break;
            }
            const u64 comp = FirstComponent(c2, At::SkinnedClass);
            if (comp == 0 || (R<u8>(comp + offsetof(StickComponent, stick_bits)) & 8) == 0) {
                continue;
            }
            u64 slot = comp;
            G::AddRef(comp);
            CallA(At::RayMeshAdd, res + offsetof(RayTestGroup, meshes), reinterpret_cast<u64>(&slot));
            if (comp != 0) {
                slot = 0;
                G::Release(comp);
            }
            const u64 list = R<u64>(e + offsetof(SpearEntry, ray_tests));
            if (R<u32>(list + offsetof(RayTestGroup, meshes.count)) != 0) {
                const float v0 = R<float>(rb + offsetof(RigidBody, linear_velocity)), v1 = R<float>(rb + offsetof(RigidBody, linear_velocity[1])), v2 = R<float>(rb + offsetof(RigidBody, linear_velocity[2]));
                const u32 w = R<u32>(owner + offsetof(SceneNode, position[3]));
                const float p0 = R<float>(owner + offsetof(SceneNode, position)), p1 = R<float>(owner + offsetof(SceneNode, position[1])), p2 = R<float>(owner + offsetof(SceneNode, position[2]));
                alignas(16) float q[4];
                std::memcpy(q, reinterpret_cast<const void*>(owner + offsetof(SceneNode, rotation)), 16);
                alignas(16) float off[4] = {R<float>(sp + offsetof(SpearObject, tip_offset)), 0.0f, 0.0f, 0.0f};
                W<u32>(reinterpret_cast<u64>(&off[3]), 0x3f800000u);
                const float s = R<float>(sp + offsetof(SpearObject, gpu_ray_scale));
                alignas(16) float out[4] = {};
                CallA(At::RotateVector, reinterpret_cast<u64>(out), reinterpret_cast<u64>(off), reinterpret_cast<u64>(q));
                const float a0 = p0 + out[0], a1 = p1 + out[1], a2 = p2 + out[2];
                const float f = s * R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step));
                const float b0 = f * v0, b1 = f * v1, b2 = f * v2;
                const u32 at = R<u32>(list + offsetof(RayTestGroup, rays.count));
                W<u32>(list + offsetof(RayTestGroup, rays.count), at + 1);
                if (at + 1 > R<u32>(list + offsetof(RayTestGroup, rays.capacity))) {
                    GrowArray(list + offsetof(RayTestGroup, rays), at + 1, 0x20000, sizeof(TestRay), 0x10, 0);
                }
                const u64 rec = R<u64>(list + offsetof(RayTestGroup, rays.data)) + sizeof(TestRay) * at;
                W<float>(rec, a0);
                W<float>(rec + offsetof(TestRay, start[1]), a1);
                W<float>(rec + offsetof(TestRay, start[2]), a2);
                W<u32>(rec + offsetof(TestRay, start[3]), w);
                W<float>(rec + offsetof(TestRay, direction), b0);
                W<float>(rec + offsetof(TestRay, direction[1]), b1);
                W<float>(rec + offsetof(TestRay, direction[2]), b2);
                W<u32>(rec + offsetof(TestRay, length), w);
                CallA(At::PushAddedObject, SelectedScene() + offsetof(FrameData, ray_test_groups), list);
            }
            return;
        }
    }
}
/// The distance-ordered list of resting spears (8-byte {index, distance} records, farthest first), used to cap them at 20.
struct RestItem {
    u32 index;
    float distance;
};
static_assert(sizeof(RestItem) == 0x8);
struct RestList {
    u64 data = 0;
    u32 count = 0, room = 0;
    u64 alloc_slot = 0;
};
void RestInsert(RestList& l, u32 index, float dist) {
    u32 k = 0;
    for (; k < l.count; ++k) {
        if (dist > R<float>(l.data + sizeof(RestItem) * k + offsetof(RestItem, distance))) {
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
            const u64 owner = G::AllocatorOf(l.data);
            l.data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, l.data, u64{cap * 8}, 4, 1);
        } else {
            const u64 owner = R<u64>(l.alloc_slot);
            l.data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, u64{cap * 8}, 4, 1);
        }
    }
    if (k < l.count) {
        CallA(At::Memmove, l.data + 8ull * k + 8, l.data + 8ull * k, u64{static_cast<u32>((l.count - k) * 8)});
    }
    W<u32>(l.data + sizeof(RestItem) * k + offsetof(RestItem, index), index);
    W<float>(l.data + sizeof(RestItem) * k + offsetof(RestItem, distance), dist);
    l.count = n;
}
void SpearStep(u64 m, u32 i, RestList* rest) {
    const u64 e = SpearAt(m, i);
    const u64 sp = R<u64>(e + offsetof(SpearEntry, spear));
    const u64 owner = R<u64>(sp + offsetof(SpearObject, node));
    if (owner == 0 || (R<u32>(sp + offsetof(SpearObject, state_bits)) & 1) != 0 || (R<u8>(owner + offsetof(SceneNode, state_flags)) & 1) == 0) {
        return;
    }
    CallA(At::SwingEntryAttach, sp + offsetof(SpearObject, body), owner);
    const u64 rb = R<u64>(sp + offsetof(SpearObject, body));
    if (rb == 0 || R<u32>(rb + offsetof(RigidBody, enabled)) == 0) {
        return;
    }
    if (R<u64>(e + offsetof(SpearEntry, stick)) != 0) {
        // stuck: pulled out when shaken past one of the manager's thresholds (+ 0x58, 16 bytes: + 4 linear, + 8 angular, + 0xc used)
        if ((R<u32>(sp + offsetof(SpearObject, state_bits)) & 0xf2) == 0 && StuckCount(m) >= 6 && R<u32>(m + offsetof(SpearSet, pull_thresholds.count)) != 0) {
            const float v0 = R<float>(rb + offsetof(RigidBody, linear_velocity)), v1 = R<float>(rb + offsetof(RigidBody, linear_velocity[1])), a1 = R<float>(rb + offsetof(RigidBody, angular_velocity[1]));
            float lin = v1 * v1;
            lin = lin + v0 * v0;
            lin = lin + R<float>(rb + offsetof(RigidBody, linear_velocity[2])) * R<float>(rb + offsetof(RigidBody, linear_velocity[2]));
            float ang = a1 * a1;
            ang = ang + R<float>(rb + offsetof(RigidBody, angular_velocity)) * R<float>(rb + offsetof(RigidBody, angular_velocity));
            ang = ang + R<float>(rb + offsetof(RigidBody, angular_velocity[2])) * R<float>(rb + offsetof(RigidBody, angular_velocity[2]));
            for (u32 k = 0; k < R<u32>(m + offsetof(SpearSet, pull_thresholds.count)); ++k) {
                const u64 thr = R<u64>(m + offsetof(SpearSet, pull_thresholds.data)) + sizeof(PullThreshold) * k;
                if (R<u8>(thr + offsetof(PullThreshold, used)) != 0 || !(ang > R<float>(thr + offsetof(PullThreshold, turn_speed)) || lin > R<float>(thr + offsetof(PullThreshold, speed)))) {
                    continue;
                }
                const u64 o = CallA(At::SpearEntityOf, R<u64>(sp + offsetof(SpearObject, node)));
                const u64 hash = CallA(At::NameHash, Global(At::TextEventPullOut));
                const u32 id = static_cast<u32>(CallA(At::NameId, Global(At::TextEventPullOut), hash & 0xffffffffu, u64{0xe}, u64{1}));
                G::NameSet(o + offsetof(BreakableMarker, shown_part), id);
                CallA(At::StepBreakable, o);
                G::NameUnref(id);
                if (R<u8>(sp + offsetof(SpearObject, stuck)) != 0) {
                    for (u32 j = 0, n = R<u32>(m + offsetof(SpearSet, entries.count)); j < n; ++j) {
                        if (R<u64>(SpearAt(m, j) + offsetof(SpearEntry, spear)) == sp) {
                            CallA(At::SpearRemoveAt, m, u64{j}, u64{1});
                            break;
                        }
                    }
                }
                W<u8>(thr + offsetof(PullThreshold, used), 1);
                return;
            }
        }
        if (R<u64>(e + offsetof(SpearEntry, stick)) == 0) {
            return;
        }
        const u64 hitrec = R<u64>(e + offsetof(SpearEntry, hang_test));
        if (R<u64>(hitrec + offsetof(ItemTestGroup, own_mesh)) == 0 || R<u32>(hitrec + offsetof(ItemTestGroup, items.count)) == 0) {
            return;
        }
        CallA(At::PushToObjectList, SelectedScene() + offsetof(FrameData, ray_test_groups), hitrec);
        return;
    }
    // in flight
    bool reset = (R<u32>(sp + offsetof(SpearObject, state_bits)) & 0x40) != 0 || StuckCount(m) > 9;
    if (!reset) {
        const float t = R<float>(e + offsetof(SpearEntry, ray.hit_fraction));
        const u64 hitobj = R<u64>(e + offsetof(SpearEntry, ray.result));
        const u64 res = R<u64>(e + offsetof(SpearEntry, ray_tests));
        if (!(0.0f > t) && !(t >= K(At::Number1_17)) && hitobj != 0 && R<u32>(hitobj + offsetof(ProbeResult, no_stick)) == 0 &&
            R<u64>(R<u64>(hitobj + offsetof(ProbeResult, node)) + offsetof(SceneNode, class_record)) == R<u64>(Global(At::BodyOwnedByParentClass)) && R<u32>(res + offsetof(RayTestGroup, results.count)) != 0) {
            const u32 tri = R<u32>(R<u64>(res + offsetof(RayTestGroup, results.data)) + offsetof(RayTestResult, ids[2]));
            const s32 kind = StickKind(R<u64>(R<u64>(R<u64>(res + offsetof(RayTestGroup, meshes.data))) + offsetof(DrawItem, node)), tri);
            if (kind >= 0) {
                Count(spear_sticks);
                StickAtRayHit(m, e, sp, owner, rb, tri, static_cast<u32>(kind));
                return;
            }
        }
        if ((R<u8>(sp + offsetof(SpearObject, state_bits)) & 1) == 0) {
            float dot = R<float>(owner + offsetof(SceneNode, world_to_local[4])) * R<float>(rb + offsetof(RigidBody, linear_velocity[1]));
            dot = dot + R<float>(owner + offsetof(SceneNode, world_to_local)) * R<float>(rb + offsetof(RigidBody, linear_velocity));
            dot = dot + R<float>(owner + offsetof(SceneNode, world_to_local[8])) * R<float>(rb + offsetof(RigidBody, linear_velocity[2]));
            if (dot > R<float>(sp + offsetof(SpearObject, cast_speed))) {
                const float t2 = R<float>(e + offsetof(SpearEntry, ray.hit_fraction));
                if (!(0.0f > t2) && !(t2 > K(At::Number1_17))) {
                    GpuRay(e, sp, owner, rb);
                }
                Count(spear_rays);
                CastRay(e, sp, owner, rb);
                return;
            }
        }
    }
    ResetRay(e);
    CallA(At::RayTestsReset, R<u64>(e + offsetof(SpearEntry, ray_tests)));
    if (rest == nullptr) {
        return;
    }
    const float v0 = R<float>(rb + offsetof(RigidBody, linear_velocity)), v1 = R<float>(rb + offsetof(RigidBody, linear_velocity[1]));
    float s = v1 * v1;
    s = s + v0 * v0;
    s = s + R<float>(rb + offsetof(RigidBody, linear_velocity[2])) * R<float>(rb + offsetof(RigidBody, linear_velocity[2]));
    if (LenG(s) >= K(At::Number0_01_3) || (R<u8>(sp + offsetof(SpearObject, state_bits)) & 0xf4) != 0) {
        return;
    }
    const u64 player = R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, player_manager)) + offsetof(PlayerManager, player_node));
    const float d0 = R<float>(player + offsetof(SceneNode, position)) - R<float>(owner + offsetof(SceneNode, position));
    const float d1 = R<float>(player + offsetof(SceneNode, position[1])) - R<float>(owner + offsetof(SceneNode, position[1]));
    const float d2 = R<float>(player + offsetof(SceneNode, position[2])) - R<float>(owner + offsetof(SceneNode, position[2]));
    float dd = d1 * d1;
    dd = dd + d0 * d0;
    dd = dd + d2 * d2;
    RestInsert(*rest, i, LenG(dd));
}
/// The engine's "too far / unseen" test (IsTooFarOrUnseen with K(Number1_17), K(Number30)): true marks the object for removal.
bool Unseen(u64 o) {
    const u64 r = reinterpret_cast<u64(PS4_SYSV_ABI*)(float, float, u64, u64, u64)>(Global(At::IsTooFarOrUnseen))(
        K(At::Number1_17), K(At::Number30), R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, player_manager)), R<u64>(o + offsetof(RestingObject, node)),
        reinterpret_cast<u64>(G::NameTextOf(R<u32>(o + offsetof(RestingObject, name)))));
    const float a = R<float>(r + offsetof(SightAnswer, distance));
    return K(At::Number1_17) != a && !std::isnan(a) && !(0.0f < R<float>(r + offsetof(SightAnswer, seen_part))) && !std::isnan(R<float>(r + offsetof(SightAnswer, seen_part)));
}
void WatchedStep(u64 m) {
    const u32 n = R<u32>(m + offsetof(SpearSet, watched.count));
    for (u32 k = 0; k < n; ++k) {
        const u64 o = R<u64>(R<u64>(m + offsetof(SpearSet, watched.data)) + 8ll * static_cast<s32>(k));
        const u32 kind = R<u32>(o + offsetof(RestingObject, rest_action));
        CallA(At::SwingEntryAttach, o + offsetof(RestingObject, body), R<u64>(o + offsetof(RestingObject, node)));
        const u64 rb = R<u64>(o + offsetof(RestingObject, body));
        if (rb == 0 || R<u32>(rb + offsetof(RigidBody, enabled)) == 0 || kind == 0 || R<u32>(rb + offsetof(RigidBody, motion_kind)) != 1) {
            continue;
        }
        u32 rest = 0;
        if (R<u32>(o + offsetof(RestingObject, rest_test)) == 1) {
            rest = R<u32>(rb + offsetof(RigidBody, at_rest));
        } else if (R<u32>(o + offsetof(RestingObject, rest_test)) == 0) {
            const float v0 = R<float>(rb + offsetof(RigidBody, linear_velocity)), v1 = R<float>(rb + offsetof(RigidBody, linear_velocity[1]));
            float s = v1 * v1;
            s = s + v0 * v0;
            s = s + R<float>(rb + offsetof(RigidBody, linear_velocity[2])) * R<float>(rb + offsetof(RigidBody, linear_velocity[2]));
            rest = !(LenG(s) >= K(At::Number0_01_3)) ? 1 : 0;
        } else {
            continue;
        }
        if (rest == 0) {
            continue;
        }
        const u32 now = R<u32>(o + offsetof(RestingObject, rest_action));
        if (now == 2) {
            const u64 world = R<u64>(R<u64>(Global(App)) + offsetof(GameApp, world));
            CallA(At::WorldRemoveBody, world, rb);
            CallA(At::WorldRemoveBody, R<u64>(R<u64>(Global(App)) + offsetof(GameApp, world)), o);
        } else if (now == 1) {
            if (Unseen(o)) {
                const u64 b = R<u64>(o + offsetof(RestingObject, node));
                W<u8>(b + offsetof(SceneNode, state_flags), R<u8>(b + offsetof(SceneNode, state_flags)) | 0x80);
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
    h.t = K(At::Number3_40282E38_2);
    h.hit[0] = h.hit[1] = h.hit[2] = K(At::Number3_40282E38_2);
    const float o0 = R<float>(node + offsetof(SceneNode, local_position)), o1 = R<float>(node + offsetof(SceneNode, local_position[1])), o2 = R<float>(node + offsetof(SceneNode, local_position[2]));
    alignas(16) float rm[16] = {};
    CallA(At::TurnByRotation, reinterpret_cast<u64>(rm), node + offsetof(SceneNode, local_rotation));
    const float g0 = K(At::TriangleForwardX), g1 = K(At::TriangleForwardY), g2 = K(At::TriangleForwardZ);
    float D0 = g1 * rm[4];
    D0 = D0 + g0 * rm[0];
    D0 = D0 + g2 * rm[8];
    float D2 = g1 * rm[6];
    D2 = D2 + g0 * rm[2];
    D2 = D2 + g2 * rm[10];
    float D1 = g1 * rm[5];
    D1 = D1 + g0 * rm[1];
    D1 = D1 + g2 * rm[9];
    const u64 bufs = R<u64>(R<u64>(mesh + offsetof(DrawItem, preferred_model)) != 0 ? mesh + offsetof(DrawItem, preferred_model) : mesh + offsetof(DrawItem, model));
    const u32 count = R<u32>(mesh + offsetof(DrawItem, index_count));
    if (count == 0) {
        return h;
    }
    const u32 base = R<u32>(mesh + offsetof(DrawItem, first_vertex));
    const u32 start = R<u32>(mesh + offsetof(DrawItem, first_index));
    const u64 vs = R<u64>(bufs + offsetof(MeshBuffer, vertex_buffer)), is = R<u64>(bufs + offsetof(MeshBuffer, index_buffer));
    const u32 istride = R<u32>(is + offsetof(VertexBuffer, stride)), vstride = R<u32>(vs + offsetof(VertexBuffer, stride));
    const auto block = [](u64 s) {
        const u64 shared = R<u64>(s + offsetof(VertexBuffer, owner));
        return R<u64>((shared == 0 || R<u32>(s + offsetof(VertexBuffer, storage_kind)) - 1 < 2) ? s + offsetof(VertexBuffer, data) : R<u64>(shared + offsetof(BufferOwner, buffer)) + offsetof(MappedBuffer, data));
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
        const float a0 = R<float>(A), a1 = R<float>(ItemAt<float>(A, 1)), a2 = R<float>(ItemAt<float>(A, 2));
        const float e1z = R<float>(ItemAt<float>(B, 2)) - a2, e1x = R<float>(B) - a0, e1y = R<float>(ItemAt<float>(B, 1)) - a1;
        const float e2x = R<float>(C) - a0, e2y = R<float>(ItemAt<float>(C, 1)) - a1, e2z = R<float>(ItemAt<float>(C, 2)) - a2;
        const float P0 = e2z * D1 - e2y * D2;
        const float P1 = e2x * D2 - e2z * D0;
        const float P2 = e2y * D0 - e2x * D1;
        float det = P0 * e1x;
        det = det + P2 * e1z;
        det = det + P1 * e1y;
        if (!(Abs(det) > K(At::Number1EMinus05_14))) {
            continue;
        }
        const float inv = K(At::Number1_17) / det;
        const float T0 = o0 - a0, T1 = o1 - a1, T2 = o2 - a2;
        float uu = P0 * T0;
        uu = uu + P2 * T2;
        uu = uu + P1 * T1;
        const float u = inv * uu;
        if (!(u >= K(At::Number0_11)) || u > K(At::Number1_17)) {
            continue;
        }
        const float Q0 = e1z * T1 - e1y * T2;
        const float Q2 = e1y * T0 - e1x * T1;
        const float Q1 = e1x * T2 - e1z * T0;
        float vv = Q0 * D0;
        vv = vv + Q2 * D2;
        vv = vv + Q1 * D1;
        const float v = inv * vv;
        if (!(v >= K(At::Number0_11)) || v > K(At::Number1_17)) {
            continue;
        }
        float tt = Q1 * e2y;
        tt = tt + Q0 * e2x;
        tt = tt + e2z * Q2;
        const float t = inv * tt;
        if (!(t >= K(At::Number0_11)) || t >= h.t) {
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
    const u64 M = R<u64>(target_matrix_owner + offsetof(DrawItem, node));
    const float h0 = h.hit[0], h1 = h.hit[1], h2 = h.hit[2];
    float p0 = h1 * R<float>(M + offsetof(SceneNode, local_to_world[4]));
    p0 = p0 + h0 * R<float>(M + offsetof(SceneNode, local_to_world));
    p0 = p0 + h2 * R<float>(M + offsetof(SceneNode, local_to_world[8]));
    p0 = p0 + R<float>(M + offsetof(SceneNode, local_to_world[0xc]));
    float p1 = h1 * R<float>(M + offsetof(SceneNode, local_to_world[5]));
    p1 = p1 + h0 * R<float>(M + offsetof(SceneNode, local_to_world[1]));
    p1 = p1 + h2 * R<float>(M + offsetof(SceneNode, local_to_world[9]));
    p1 = p1 + R<float>(M + offsetof(SceneNode, local_to_world[0xd]));
    float p2 = h1 * R<float>(M + offsetof(SceneNode, local_to_world[6]));
    p2 = p2 + h0 * R<float>(M + offsetof(SceneNode, local_to_world[2]));
    p2 = p2 + h2 * R<float>(M + offsetof(SceneNode, local_to_world[0xa]));
    p2 = p2 + R<float>(M + offsetof(SceneNode, local_to_world[0xe]));
    s.pos[0] = p0;
    s.pos[1] = p1;
    s.pos[2] = p2;
    W<u32>(reinterpret_cast<u64>(&s.pos[3]), 0x3f800000u);
    s.dir[0] = Neg(R<float>(node + offsetof(SceneNode, local_to_world)));
    s.dir[1] = Neg(R<float>(node + offsetof(SceneNode, local_to_world[1])));
    s.dir[2] = Neg(R<float>(node + offsetof(SceneNode, local_to_world[2])));
    W<u32>(reinterpret_cast<u64>(&s.dir[3]), 0x3f800000u);
    return s;
}
s32 SpearIndex(u64 m, u64 sp) {
    const s32 n = R<s32>(m + offsetof(SpearSet, entries.count));
    for (s32 i = 0; i < n; ++i) {
        if (R<u64>(SpearAt(m, static_cast<u32>(i)) + offsetof(SpearEntry, spear)) == sp) {
            return i;
        }
    }
    return -1;
}
void Unstick(u64 m, u64 sp) {
    if (sp == 0 || R<u8>(sp + offsetof(SpearObject, stuck)) == 0) {
        return;
    }
    for (u32 j = 0, n = R<u32>(m + offsetof(SpearSet, entries.count)); j < n; ++j) {
        if (R<u64>(SpearAt(m, j) + offsetof(SpearEntry, spear)) == sp) {
            CallA(At::SpearRemoveAt, m, u64{j}, u64{0});
            return;
        }
    }
}
void MeshHits(u64 m) {
    const u32 n = R<u32>(m + offsetof(SpearSet, mesh_hits.count));
    for (u32 k = 0; k < n; ++k) {
        const u64 rec = R<u64>(m + offsetof(SpearSet, mesh_hits.data)) + sizeof(SpearMeshHit) * static_cast<s32>(k);
        const u64 sp = R<u64>(rec), node = R<u64>(rec + offsetof(SpearMeshHit, node)), mesh = R<u64>(rec + offsetof(SpearMeshHit, mesh)), other = R<u64>(rec + offsetof(SpearMeshHit, target_mesh));
        const s32 idx = SpearIndex(m, sp);
        if (idx < 0) {
            continue;
        }
        Unstick(m, sp);
        const TriHit h = TriangleHit(node, mesh);
        if (h.tri < 0) {
            continue;
        }
        const u64 e = R<u64>(m + offsetof(SpearSet, entries.data)) + u64{SpearSize} * idx;
        const u64 owner = R<u64>(sp + offsetof(SpearObject, node));
        CallA(At::SwingEntryAttach, sp + offsetof(SpearObject, body), owner);
        const u64 rb = R<u64>(sp + offsetof(SpearObject, body));
        StickStart s = HitPlacement(h, node, other);
        alignas(16) float q[4] = {};
        CallA(At::QuaternionFromMatrix, reinterpret_cast<u64>(q), node + offsetof(SceneNode, local_to_world));
        CallA(At::TurnNode, owner, reinterpret_cast<u64>(q));
        G::VcallVoid(owner, offsetof(SceneNodeFunctions, placement_changed));
        const u64 stick = CallA(At::MakeStickAt, reinterpret_cast<u64>(s.pos), reinterpret_cast<u64>(s.dir), rb, owner, sp, u64{1});
        G::SwapRef(e + offsetof(SpearEntry, stick), stick);
        W<u32>(e + offsetof(SpearEntry, snap_frames), 0xf);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(At::HangTestStart))(R<u64>(e + offsetof(SpearEntry, hang_test)), other != 0 ? other : mesh,
                                                                                             u64{static_cast<u32>(h.tri)}, h.u, h.v);
        const s32 kind = StickKind(R<u64>(R<u64>(R<u64>(e + offsetof(SpearEntry, hang_test)) + offsetof(ItemTestGroup, own_mesh)) + offsetof(DrawItem, node)), static_cast<u32>(h.tri));
        W<u32>(e + offsetof(SpearEntry, material_kind), kind >= 0 ? static_cast<u32>(kind) : 0xbu);
        W<u8>(sp + offsetof(SpearObject, state_bits), R<u8>(sp + offsetof(SpearObject, state_bits)) | 8);
        SpearStuckNote(owner);
        Count(spear_mesh_hits);
    }
    W<u32>(m + offsetof(SpearSet, mesh_hits.count), 0);
}
void DirectHits(u64 m) {
    const u32 n = R<u32>(m + offsetof(SpearSet, direct_hits.count));
    for (u32 k = 0; k < n; ++k) {
        const u64 rec = R<u64>(m + offsetof(SpearSet, direct_hits.data)) + sizeof(SpearDirectHit) * static_cast<s32>(k);
        const u64 sp = R<u64>(rec);
        const u64 hit = R<u64>(rec + offsetof(SpearDirectHit, mesh));
        const u32 tri = R<u32>(rec + offsetof(SpearDirectHit, triangle));
        const u64 owner = R<u64>(sp + offsetof(SpearObject, node));
        CallA(At::SwingEntryAttach, sp + offsetof(SpearObject, body), owner);
        const s32 idx = SpearIndex(m, sp);
        if (idx < 0) {
            continue;
        }
        const u64 rb = R<u64>(sp + offsetof(SpearObject, body));
        Unstick(m, sp);
        const u64 e = R<u64>(m + offsetof(SpearSet, entries.data)) + u64{SpearSize} * idx;
        StickStart s{};
        std::memcpy(s.dir, reinterpret_cast<const void*>(Global(At::DefaultStickDirection)), 16);
        const u64 stick = CallA(At::MakeStickAt, reinterpret_cast<u64>(s.pos), reinterpret_cast<u64>(s.dir), rb, owner, sp, u64{1});
        G::SwapRef(e + offsetof(SpearEntry, stick), stick);
        W<u32>(e + offsetof(SpearEntry, snap_frames), 0xa);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float)>(Global(At::HangTestStart))(R<u64>(e + offsetof(SpearEntry, hang_test)), hit, u64{tri}, R<float>(rec + offsetof(SpearDirectHit, u)),
                                                                                             R<float>(rec + offsetof(SpearDirectHit, v)));
        const s32 kind = StickKind(R<u64>(R<u64>(R<u64>(e + offsetof(SpearEntry, hang_test)) + offsetof(ItemTestGroup, own_mesh)) + offsetof(DrawItem, node)), tri);
        W<u32>(e + offsetof(SpearEntry, material_kind), kind >= 0 ? static_cast<u32>(kind) : 0xbu);
        if (R<u8>(rec + offsetof(SpearDirectHit, marks_spear)) != 0) {
            W<u8>(sp + offsetof(SpearObject, state_bits), R<u8>(sp + offsetof(SpearObject, state_bits)) | 8);
        }
        SpearStuckNote(owner);
        Count(spear_direct_hits);
    }
    W<u32>(m + offsetof(SpearSet, direct_hits.count), 0);
}
void GatherBody(u64 m) {
    SpearsPending(m);
    WatchedPending(m);
    for (s32 i = R<s32>(m + offsetof(SpearSet, entries.count)) - 1; i >= 0; --i) {
        if (R<u32>(R<u64>(SpearAt(m, static_cast<u32>(i)) + offsetof(SpearEntry, spear)) + offsetof(SpearObject, references)) == 1) {
            CallA(At::SpearRemoveAt, m, u64{static_cast<u32>(i)}, u64{0});
        }
    }
    if (!(K(At::Number1EMinus05_14) > R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step)))) {
        const u32 n = R<u32>(m + offsetof(SpearSet, entries.count));
        RestList rest;
        RestList* list = nullptr;
        rest.alloc_slot = Global(At::Allocators) + 8ull * G::ThreadAllocatorIndex();
        if (n > 0x14) {
            const u64 owner = R<u64>(rest.alloc_slot);
            rest.data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, u64{n * 8}, 4, 1);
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
                const u64 sp = R<u64>(SpearAt(m, k - 1) + offsetof(SpearEntry, spear));
                if (Unseen(sp)) {
                    if (const u64 o = CallA(At::SpearEntityOf, R<u64>(sp + offsetof(SpearObject, node))); o != 0) {
                        --excess;
                        const u64 b = R<u64>(o + offsetof(NamedComponent, node));
                        W<u32>(b + offsetof(SceneNode, state_flags), R<u32>(b + offsetof(SceneNode, state_flags)) | 0x80);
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
    for (u64 at = 0; at != BodyPartEntries * sizeof(LinkEntry); at += sizeof(LinkEntry)) {
        const u64 g = Global(At::BodyPartTable) + at;
        const u64 o = R<u64>(g);
        if (o != 0 && R<u32>(o + offsetof(CountedObject, references)) == 1 && (R<u8>(o + offsetof(CountedObject, state_bits)) & 2) != 0) {
            CallA(At::GatherSpearBody, g);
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
    return R<u64>(c->rbp - SpearEntriesBelowFrame) + R<u64>(c->rbp - SpearEntryOffsetBelowFrame);
}
u64 PS4_SYSV_ABI GatherRayStart(MidContext* c) { // rax rigid body, r12 owner, r13 spear
    if (!Verify("gather")) {
        return 0;
    }
    gc.ray = RayOf(c->r13, c->r12, c->rax);
    gc.entry = GatherEntryOf(c);
    gc.ray_ready = true;
    return 0;
}
u64 PS4_SYSV_ABI GatherRayCast(MidContext* c) { // r15 the entry about to be queued
    if (!Verify("gather") || !gc.ray_ready) {
        return 0;
    }
    gc.ray_ready = false;
    const u64 e = c->r15;
    const RayPlan& r = gc.ray;
    Check(e == gc.entry && SameBits(R<float>(e + offsetof(SpearEntry, ray.start)), r.start[0]) && SameBits(R<float>(e + offsetof(SpearEntry, ray.start[1])), r.start[1]) && SameBits(R<float>(e + offsetof(SpearEntry, ray.start[2])), r.start[2]) &&
              SameBits(R<float>(e + offsetof(SpearEntry, ray.end)), r.end[0]) && SameBits(R<float>(e + offsetof(SpearEntry, ray.end[1])), r.end[1]) && SameBits(R<float>(e + offsetof(SpearEntry, ray.end[2])), r.end[2]) &&
              R<u32>(e + offsetof(SpearEntry, ray.start[3])) == r.w && R<u32>(e + offsetof(SpearEntry, ray.end[3])) == r.w && R<u32>(e) == 0x400000,
          "gather: ray", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI GatherStick(MidContext* c) { // [rbp - 0x150] stick place, [rbp - 0x140] direction (r10 + rdi the entry)
    if (!Verify("gather")) {
        return 0;
    }
    const StickStart s = StickStartOf(c->r10 + c->rdi);
    Check(std::memcmp(reinterpret_cast<const void*>(c->rbp - StickDirectionBelowFrame), s.dir, 16) == 0 &&
              std::memcmp(reinterpret_cast<const void*>(c->rbp - StickPlaceBelowFrame), s.pos, sizeof(float) * 3) == 0,
          "gather: stick start", c->rip);
    return 0;
}
u64 PS4_SYSV_ABI GatherTriangle(MidContext* c) { // the triangle search result for hit record [rbp - 0x250]
    if (!Verify("gather")) {
        return 0;
    }
    const u64 m = R<u64>(c->rbp - SpearSetBelowFrame);
    const u64 rec = R<u64>(m + offsetof(SpearSet, mesh_hits.data)) + sizeof(SpearMeshHit) * static_cast<s32>(R<u32>(c->rbp - MeshHitIndexBelowFrame));
    const TriHit h = TriangleHit(R<u64>(rec + offsetof(SpearMeshHit, node)), R<u64>(rec + offsetof(SpearMeshHit, mesh)));
    Check(h.tri == R<s32>(c->rbp - TriangleBelowFrame) && SameBits(h.t, R<float>(c->rbp - TriangleDepthBelowFrame)) && SameBits(h.u, R<float>(c->rbp - TriangleUBelowFrame)) &&
              SameBits(h.v, R<float>(c->rbp - TriangleVBelowFrame)) && SameBits(h.hit[0], R<float>(c->rbp - TriangleHitXBelowFrame)) && SameBits(h.hit[1], R<float>(c->rbp - TriangleHitYBelowFrame)) &&
              SameBits(h.hit[2], R<float>(c->rbp - TriangleHitZBelowFrame)),
          "gather: triangle hit", c->rip);
    return 0;
}

// =====================================================================================================================================================
// Just-before (JustBeforePhysicsStart's body; rdi = the ext): the ext's messages, then its managers in the engine's order (B: + 0x50 list,
// C: + 0x10 link pairs, D: + 0x20 swings, E: the timer list, F: + 0x28 pushes, G: + 0x30 force fields, H: + 0x38 set, J: + 0x48 set).
// =====================================================================================================================================================

/// A physics command record reserved in the message manager's buffer (call under MgrLock): its address, 0 when the buffer is full.
u64 RecordAt(u64 mgr, u32 size) {
    const u64 q = R<u64>(mgr + offsetof(PhysicsManager, command_bytes));
    const u32 used = static_cast<u32>(q);
    const u32 next = used + size;
    if (next >= static_cast<u32>(q >> 32)) {
        return 0;
    }
    W<u32>(mgr + offsetof(PhysicsManager, command_bytes), next);
    return R<u64>(mgr + offsetof(PhysicsManager, command_data)) + used;
}
/// A name reference taken as the engine does before a record (0 stays 0).
u32 NameHold(u64 o) {
    const u32 id = R<u32>(o + offsetof(RigidBody, name));
    if (id != 0) {
        G::NameRefRaw(id);
    }
    return id;
}
/// A world-read-locked call of a one-argument engine function (SyncNodeTransform / Refresh).
void WorldCall(u64 f, u64 a) {
    G::WorldReadLock(World());
    CallA(f, a);
    G::WorldReadUnlock(World());
}
/// A 16-byte pending list {op, object} emptied with its objects released (the count read again each step), then shrunk (header kind tested).
void Pending16Clear(u64 a) {
    for (u32 k = 0; k < R<u32>(a + offsetof(GameArray, count)); ++k) {
        const u64 slot = R<u64>(a) + sizeof(PendingChange) * k + offsetof(PendingChange, object);
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            G::Release(o);
        }
    }
    G::ShrinkToNothing(a);
}
/// An atomic slot cleared and its old object released.
void SlotClear(u64 slot) {
    G::Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(0));
}

// ---- A: the ext's message queue (+ 0x58): each message to its handler from the table at PhysicsMessageHandlers (11 x {key, handler}) ----
void BeforeMessages(u64 p) {
    alignas(16) u64 msg[2] = {0, 0};
    const u64 slot = reinterpret_cast<u64>(&msg[0]);
    while (static_cast<u32>(CallA(At::PopEvent, R<u64>(p + offsetof(TricoPhysics, messages)), slot)) != 0) {
        const u32 key = R<u32>(msg[0] + offsetof(ContactMessage, kind));
        const u64 table = Global(At::PhysicsMessageHandlers);
        for (u32 i = 0; i < 11; ++i) {
            if (key == R<u32>(table + sizeof(MessageHandler) * i)) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(table + sizeof(MessageHandler) * i + offsetof(MessageHandler, function)))(msg[0]);
                break;
            }
        }
    }
    if (const u64 o = msg[0]; o != 0) {
        msg[0] = 0;
        G::Release(o);
    }
}

// ---- B: the + 0x50 list: pending adds / removes (+ 0x28, {op, object}), then each object's step (ListBEntryStep) ----
void BeforeListB(u64 p) {
    const u64 m = R<u64>(p + offsetof(TricoPhysics, early_set));
    G::SpinLock(m + offsetof(ObjectSet, entries.lock));
    CallA(At::ListBPendingClear, m + offsetof(ObjectSet, pending));
    const u32 pn = R<u32>(m + offsetof(ObjectSet, pending.count));
    const u64 pd = R<u64>(m + offsetof(ObjectSet, pending.data));
    for (u32 k = 0; k < pn; ++k) {
        const u64 e = pd + sizeof(PendingChange) * k;
        const u64 o = R<u64>(e + offsetof(PendingChange, object));
        if (R<u32>(e) != 0) {
            G::ArrayPush8(m + offsetof(ObjectSet, entries), o);
            G::AddRef(o);
            continue;
        }
        const u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
        TLG_C_PATH_EXPECTED("a15_trico_before_list_remove", "+ 0x50 list pending remove of {:#x}", o);
        for (u32 i = 0; i < n; ++i) {
            const u64 items = R<u64>(m + offsetof(ObjectSet, entries.data));
            if (R<u64>(items + 8ull * i) != o) {
                continue;
            }
            if (o != 0) {
                W<u64>(items + 8ull * i, 0);
                G::Release(o);
            }
            const u64 d = R<u64>(m + offsetof(ObjectSet, entries.data));
            CallA(At::Memmove, d + 8ull * i, d + 8ull * i + 8, u64{(R<u32>(m + offsetof(ObjectSet, entries.count)) - i - 1) * 8u});
            W<u32>(m + offsetof(ObjectSet, entries.count), R<u32>(m + offsetof(ObjectSet, entries.count)) - 1);
            break;
        }
    }
    Pending16Clear(m + offsetof(ObjectSet, pending));
    G::ArrayUnlock(m + offsetof(ObjectSet, pending));
    const u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
    for (u32 i = 0; i < n; ++i) {
        CallA(At::ListBEntryStep, R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ull * i));
    }
    G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
}

// ---- C: the + 0x10 link pairs (0x60-byte entries {link, end a, end b, two matrices}) ----
constexpr u32 PairSize = 0x60;
/// A pair's record (type 8, 0x60 bytes): both ends' names and the entry's two matrices, for the physics side.
void PairRecord(u64 e, u64 a, u64 b) {
    const u32 nb = NameHold(b);
    const u32 na = NameHold(a);
    alignas(16) u8 mats[0x40];
    std::memcpy(mats, reinterpret_cast<const void*>(e + offsetof(LinkEntry, local_matrix)), 0x40);
    const u64 mgr = R<u64>(R<u64>(Global(App)) + offsetof(GameApp, physics_manager));
    MgrLock(mgr);
    if (const u64 rec = RecordAt(mgr, sizeof(LinkCommand)); rec != 0) {
        W<u64>(rec + offsetof(LinkCommand, kind), 0x6000000008ull);
        W<u64>(rec, Global(At::PhysicsCommandFunctions));
        G::NameRefRaw(na);
        W<u32>(rec + offsetof(LinkCommand, name), na);
        W<u64>(rec, Global(At::LinkCommandFunctions));
        G::NameRefRaw(nb);
        W<u32>(rec + offsetof(LinkCommand, second_name), nb);
        std::memcpy(reinterpret_cast<void*>(rec + offsetof(LinkCommand, matrix)), mats, 0x40);
    }
    MgrUnlock(mgr);
    G::NameUnref(nb);
    G::NameUnref(na);
}
void BeforePairs(u64 p) {
    const u64 m = R<u64>(p + offsetof(TricoPhysics, link_set));
    CallA(At::SettleLinkSet, m + offsetof(ObjectSet, entries));
    CallA(At::PairPendingClear, m + offsetof(ObjectSet, pending));
    const u32 pn = R<u32>(m + offsetof(ObjectSet, pending.count));
    const u64 pd = R<u64>(m + offsetof(ObjectSet, pending.data));
    for (u32 k = 0; k < pn; ++k) {
        const u64 link = R<u64>(pd + 8ull * k);
        const u32 at = R<u32>(m + offsetof(ObjectSet, entries.count));
        W<u32>(m + offsetof(ObjectSet, entries.count), at + 1);
        if (at + 1 > R<u32>(m + offsetof(ObjectSet, entries.capacity))) {
            GrowArray(m + offsetof(ObjectSet, entries), at + 1, 0xaaaa, PairSize, 0x10, 0);
        }
        const u64 e = R<u64>(m + offsetof(ObjectSet, entries.data)) + u64{PairSize} * at;
        W<u64>(e, link);
        G::AddRef(link);
        W<u64>(e + offsetof(LinkEntry, second_body), 0);
        W<u64>(e + offsetof(LinkEntry, first_body), 0);
        std::memset(reinterpret_cast<void*>(e + offsetof(LinkEntry, local_matrix)), 0, 0x40); // the engine copies an unset stack block here; pass 2 writes it before use
    }
    G::ReleaseAllAndShrink(m + offsetof(ObjectSet, pending));
    G::ArrayUnlock(m + offsetof(ObjectSet, pending));
    u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
    for (s32 i = static_cast<s32>(n) - 1; i >= 0; --i) {
        const u32 iu = static_cast<u32>(i);
        if (R<u32>(R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + u64{PairSize} * iu) + offsetof(LinkObject, enabled)) != 0) {
            continue;
        }
        if (const u64 a = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + u64{PairSize} * iu + offsetof(LinkEntry, second_body)); a != 0) {
            CallA(At::PairEntryTell, a, R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + u64{PairSize} * iu + offsetof(LinkEntry, first_body)));
            n = R<u32>(m + offsetof(ObjectSet, entries.count));
        }
        if (iu < n - 1) {
            const u64 d = R<u64>(m + offsetof(ObjectSet, entries.data));
            const u64 dst = d + u64{PairSize} * iu;
            const u64 src = d + u64{PairSize} * (n - 1);
            for (u32 f = 0; f < offsetof(LinkEntry, first_body) + sizeof(u64); f += 8) {
                G::SwapRef(dst + f, R<u64>(src + f));
            }
            std::memcpy(reinterpret_cast<void*>(dst + offsetof(LinkEntry, local_matrix)), reinterpret_cast<const void*>(src + offsetof(LinkEntry, local_matrix)), 0x40);
            n = R<u32>(m + offsetof(ObjectSet, entries.count));
        }
        CallA(At::PairEntryDrop, R<u64>(m + offsetof(ObjectSet, entries.data)) + u64{PairSize} * (n - 1));
        n = R<u32>(m + offsetof(ObjectSet, entries.count)) - 1;
        W<u32>(m + offsetof(ObjectSet, entries.count), n);
    }
    if (static_cast<s32>(n) <= 0) {
        G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
        return;
    }
    // pass 1: each link's ends refreshed (SwingEntryAttach), an end that changed told (PairEntryTell)
    for (u32 i = 0; i < n; ++i) {
        const u64 l = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + u64{PairSize} * i);
        CallA(At::SwingEntryAttach, l + offsetof(LinkObject, second_body), R<u64>(l + offsetof(LinkObject, node)));
        const u64 x = R<u64>(l + offsetof(LinkObject, second_body));
        if (x == 0) {
            continue;
        }
        const u64 c = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + u64{PairSize} * i + offsetof(LinkEntry, first_body));
        if (c == 0) {
            continue;
        }
        const u64 s = R<u64>(l + offsetof(LinkObject, first_body));
        if (s == c && (R<u8>(l + offsetof(LinkObject, state_bits)) & 1) == 0) {
            if (s == 0) {
                continue;
            }
            if (R<u32>(s + offsetof(RigidBody, live)) == 0) {
                CallA(At::PairEntryTell, x, s);
                SlotClear(l + offsetof(LinkObject, first_body));
                continue;
            }
            if (R<u32>(x + offsetof(RigidBody, live)) != 0) {
                continue;
            }
            CallA(At::PairEntryTell, x, s);
            continue;
        }
        CallA(At::PairEntryTell, x, c);
    }
    // pass 2: live pairs place their bodies (records for the physics side), dead ones drop their ends
    for (u32 i = 0; i < n; ++i) {
        const u64 off = u64{PairSize} * i;
        const u64 l = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + off);
        CallA(At::SwingEntryAttach, l + offsetof(LinkObject, second_body), R<u64>(l + offsetof(LinkObject, node)));
        u64 d = R<u64>(m + offsetof(ObjectSet, entries.data));
        const u64 x = R<u64>(l + offsetof(LinkObject, second_body));
        const u64 l2 = R<u64>(d + off);
        const u64 s = R<u64>(l2 + offsetof(LinkObject, first_body));
        const u64 ba = x != 0 ? R<u64>(x + offsetof(RigidBody, node)) : 0;
        const u64 bb = s != 0 ? R<u64>(s + offsetof(RigidBody, node)) : 0;
        if (ba == 0 || (R<u32>(l2 + offsetof(LinkObject, state_bits)) & 1) != 0 || bb == 0 || (R<u32>(ba + offsetof(SceneNode, state_flags)) & 1) == 0 || (R<u8>(bb + offsetof(SceneNode, state_flags)) & 1) == 0) {
            SlotClear(d + off + offsetof(LinkEntry, second_body));
            SlotClear(R<u64>(m + offsetof(ObjectSet, entries.data)) + off + offsetof(LinkEntry, first_body));
            continue;
        }
        if (R<u64>(d + off + offsetof(LinkEntry, second_body)) != x || R<u64>(d + off + offsetof(LinkEntry, first_body)) != s) {
            WorldCall(At::SyncNodeTransform, bb);
            WorldCall(At::SyncNodeTransform, ba);
            const M4 r = Mul(ba + offsetof(SceneNode, local_to_world), bb + offsetof(SceneNode, world_to_local));
            std::memcpy(reinterpret_cast<void*>(R<u64>(m + offsetof(ObjectSet, entries.data)) + off + offsetof(LinkEntry, local_matrix)), r.m, 0x40);
            d = R<u64>(m + offsetof(ObjectSet, entries.data));
        }
        const u64 e = d + off;
        const u64 xa = R<u64>(x + offsetof(RigidBody, node));
        u64 sb = 0;
        if (xa != 0 && (sb = R<u64>(s + offsetof(RigidBody, node))) != 0) {
            u32 kind = R<u32>(s + offsetof(RigidBody, motion_kind));
            if (R<u32>(x + offsetof(RigidBody, motion_kind)) != kind) {
                W<u32>(x + offsetof(RigidBody, motion_kind), kind);
                W<u8>(x + offsetof(RigidBody, change_marks), R<u8>(x + offsetof(RigidBody, change_marks)) | 0x10);
                kind = R<u32>(s + offsetof(RigidBody, motion_kind));
            }
            if (kind - 1 < 3) {
                PairRecord(e, x, s);
                kind = R<u32>(s + offsetof(RigidBody, motion_kind));
            }
            if ((kind | 2) == 2) {
                const M4 w = Mul(e + offsetof(LinkEntry, local_matrix), sb + offsetof(SceneNode, local_to_world));
                CallA(At::PlaceNodeByMatrix, xa, reinterpret_cast<u64>(w.m), u64{0});
                G::VcallVoid(xa, offsetof(SceneNodeFunctions, placement_changed));
            }
        }
        G::SwapRef(R<u64>(m + offsetof(ObjectSet, entries.data)) + off + offsetof(LinkEntry, second_body), x);
        G::SwapRef(R<u64>(m + offsetof(ObjectSet, entries.data)) + off + offsetof(LinkEntry, first_body), s);
    }
    G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
}

// ---- D: the + 0x20 swing set (the springs the just-after task reads): pending adds (SwingInsert) / removes, then per live entry its swing turn, axis
// and curve; E: the timer list (PhysicsTimers) counted on under the same lock ----
/// The engine's fast length with constants k0 / k1: ((r*r)*s + k0) * ((r*k1)*s), 0 when s == 0.
float LenK(float s, u64 k0, u64 k1) {
    const float r = Rsqrt(s);
    float a = r * r;
    float b = r * K(k1);
    a = a * s;
    b = b * s;
    a = a + K(k0);
    const float v = a * b;
    return s == 0.0f ? 0.0f : v;
}
__m128 Vec(u64 address) {
    return _mm_loadu_ps(reinterpret_cast<const float*>(Global(address)));
}
/// The engine's per-lane v / d by reciprocal estimate and one refinement: v * (r + r * (1 - d * r)), r = rcpps(d).
__m128 DivRcp(__m128 v, __m128 d) {
    const __m128 r = _mm_rcp_ps(d);
    __m128 t = _mm_mul_ps(d, r);
    t = _mm_sub_ps(Vec(At::ReciprocalTwo), t);
    t = _mm_mul_ps(r, t);
    t = _mm_add_ps(r, t);
    return _mm_mul_ps(v, t);
}
void SwingTurn(u64 e) {
    alignas(16) float q[4] = {R<float>(e + offsetof(SwingEntry, rotation)), R<float>(e + offsetof(SwingEntry, rotation[1])), R<float>(e + offsetof(SwingEntry, rotation[2])), R<float>(e + offsetof(SwingEntry, rotation[3]))};
    const float hi = R<float>(e + offsetof(SwingEntry, turn_high));
    const float lo = MinSS(hi, R<float>(e + offsetof(SwingEntry, turn_low)));
    const float top = MaxSS(lo, hi);
    if (top + lo > K(At::Number1EMinus05_15) && top - lo > K(At::Number0_0001_3)) {
        const float span = lo - top;
        const s32 r = static_cast<s32>(CallA(At::LibRandom));
        float a = span * K(At::Number9_31323EMinus10_3);
        a = a * static_cast<float>(r);
        a = a + top;
        const u32 kind = R<u32>(e + offsetof(SwingEntry, turn_axis_kind));
        alignas(16) float axis[4];
        if (kind == 0) {
            axis[0] = K(At::Number1_18);
            axis[1] = axis[2] = axis[3] = 0.0f;
        } else {
            _mm_store_ps(axis, Vec(kind == 1 ? At::SwingFirstAxis : At::SwingSecondAxis));
        }
        alignas(16) float turn[4];
        alignas(16) float out[4];
        reinterpret_cast<void(PS4_SYSV_ABI*)(float, float, float, float, u64)>(Global(At::QuaternionFromAxisAngle))(axis[0], axis[1], axis[2], a,
                                                                                                    reinterpret_cast<u64>(turn));
        CallA(At::RotateVector, reinterpret_cast<u64>(out), reinterpret_cast<u64>(q), reinterpret_cast<u64>(turn));
        std::memcpy(q, out, 16);
    }
    float s = q[0] * q[0];
    const float zz = q[2] * q[2];
    const float yy = q[1] * q[1];
    s = s + zz;
    s = yy + s;
    const float len = LenK(s, At::LengthLimitFirst, At::LengthLimitSecond);
    const bool small = !(len >= K(At::Number1EMinus05_15));
    alignas(16) float d[4] = {len, len, len, len};
    const float* dv = small ? reinterpret_cast<const float*>(Global(At::LimbDefaultNumbers)) : d;
    alignas(16) float nq[4] = {q[0] / dv[0], q[1] / dv[1], q[2] / dv[2], q[3] / dv[3]};
    const float* res = small ? reinterpret_cast<const float*>(Global(At::SwingFirstAxis)) : nq;
    W<float>(e + offsetof(SwingEntry, turned_rotation), res[0]);
    W<float>(e + offsetof(SwingEntry, turned_rotation[1]), res[1]);
    W<float>(e + offsetof(SwingEntry, turned_rotation[2]), res[2]);
    W<float>(e + offsetof(SwingEntry, turned_rotation[3]), q[3]);
    const __m128 v = _mm_loadu_ps(reinterpret_cast<const float*>(e + offsetof(SwingEntry, axis)));
    alignas(16) float vv[4];
    _mm_store_ps(vv, v);
    float s2 = vv[0] * vv[0];
    const float y2 = vv[1] * vv[1];
    s2 = y2 + s2;
    const float z2 = vv[2] * vv[2];
    s2 = s2 + z2;
    const float len2 = LenK(s2, At::LengthLimitFirst, At::LengthLimitSecond);
    const bool small2 = !(len2 >= K(At::Number1EMinus05_15));
    alignas(16) float nv[4];
    _mm_store_ps(nv, DivRcp(v, small2 ? Vec(At::ReciprocalTwo) : _mm_set1_ps(len2)));
    const float* res2 = small2 ? reinterpret_cast<const float*>(Global(At::SwingFirstAxis)) : nv;
    W<float>(e + offsetof(SwingEntry, unit_axis), res2[0]);
    W<float>(e + offsetof(SwingEntry, unit_axis[1]), res2[1]);
    W<float>(e + offsetof(SwingEntry, unit_axis[2]), res2[2]);
    W<float>(e + offsetof(SwingEntry, unit_axis[3]), vv[3]);
    W<u32>(e + offsetof(SwingEntry, marks), 0);
}
float AbsBits(float v) {
    return std::bit_cast<float>(std::bit_cast<u32>(v) & R<u32>(Global(At::SwingAbsMask)));
}
void SwingCurve(u64 e, u64 body) {
    const float h = R<float>(e + offsetof(SwingEntry, range)) * K(At::Number0_5_8);
    const float d = R<float>(e + offsetof(SwingEntry, length)) - R<float>(e + offsetof(SwingEntry, rest_length));
    const float c = R<float>(e + offsetof(SwingEntry, range_middle));
    const float hc = h - c;
    const float ch = c - h;
    float t = 0.0f;
    if (d >= ch) {
        t = K(At::Number1_18);
        if (!(d > hc)) {
            t = (hc + d) / (hc + hc);
        }
    }
    W<float>(e + offsetof(SwingEntry, frame_range), R<float>(e + offsetof(SwingEntry, range)));
    W<float>(e + offsetof(SwingEntry, frame_stretch), d);
    W<u32>(e + offsetof(SwingEntry, middle_offset), std::bit_cast<u32>(c) ^ R<u32>(Global(At::SwingSignMask)));
    W<float>(e + offsetof(SwingEntry, half_span), hc);
    W<float>(e + offsetof(SwingEntry, curve_ratio), t);
    W<u32>(e + offsetof(SwingEntry, curve_start), 0);
    W<u32>(e + offsetof(SwingEntry, curve_end), 0);
    W<u32>(e + offsetof(SwingEntry, measured), 1);
    u32 flags = R<u32>(e + offsetof(SwingEntry, flags));
    if ((flags & 2) != 0) {
        return;
    }
    const float b4 = R<float>(body + offsetof(RigidBody, second_damping));
    const float b3 = R<float>(body + offsetof(RigidBody, first_damping));
    float v2 = 0.0f;
    float v1 = b4 * R<float>(e + offsetof(SwingEntry, damping_factor));
    if (!(t >= K(At::Number1_18))) {
        const float tt = t + t;
        const float p = b4 - v1;
        float n = v1 - b4;
        float w = tt + K(At::LengthLimitFirst);
        n = n * K(At::Number3_3);
        const float t2 = t * t;
        const float pt = p * tt;
        n = pt + n;
        w = w * t2;
        w = w * b3;
        n = n * t2;
        v2 = w + b3;
        v1 = n + b4;
    }
    if (AbsBits(b3 - v2) > K(At::Number0_0001_3)) {
        W<float>(body + offsetof(RigidBody, first_damping), v2);
        W<u8>(body + offsetof(RigidBody, change_marks), R<u8>(body + offsetof(RigidBody, change_marks)) | 2);
        flags = R<u32>(e + offsetof(SwingEntry, flags));
    }
    W<float>(e + offsetof(SwingEntry, curve_place), t);
    W<float>(e + offsetof(SwingEntry, curve_first_damping), v2);
    if ((flags & 8) == 0) {
        return;
    }
    if (AbsBits(R<float>(body + offsetof(RigidBody, second_damping)) - v1) > K(At::Number0_0001_3)) {
        W<float>(body + offsetof(RigidBody, second_damping), v1);
        W<u8>(body + offsetof(RigidBody, change_marks), R<u8>(body + offsetof(RigidBody, change_marks)) | 2);
    }
    W<float>(e + offsetof(SwingEntry, curve_second_damping), v1);
}
void Timers(float dt) {
    const u32 n = R<u32>(Global(At::PhysicsTimerCount));
    if (n == 0 || !(dt > 0.0f)) {
        return;
    }
    for (u32 i = 0; i < n; ++i) {
        const u64 o = R<u64>(R<u64>(Global(At::PhysicsTimers)) + 8ll * static_cast<s32>(i));
        const u64 x = R<u64>(o + offsetof(ChildCycler, node));
        if (x == 0) {
            continue;
        }
        s32 v = 0;
        bool reset = false;
        float t = R<float>(o + offsetof(ChildCycler, time));
        if (0.0f > t) {
            reset = true;
        } else {
            t = t + dt;
            W<float>(o + offsetof(ChildCycler, time), t);
            float f = t + K(At::Number0_0001_3);
            f = f * K(At::Number30_2);
            v = _mm_cvtt_ss2si(_mm_set_ss(std::floor(f)));
            W<s32>(o + offsetof(ChildCycler, step), v);
            const u32 kind = R<u32>(o + offsetof(ChildCycler, at_end));
            const s32 lim = R<s32>(x + offsetof(SceneNode, children.count));
            if (kind == 1) {
                if (v >= lim) {
                    W<u8>(x + offsetof(SceneNode, state_flags), R<u8>(x + offsetof(SceneNode, state_flags)) | 0x80);
                    v = R<s32>(o + offsetof(ChildCycler, step));
                }
            } else if (kind == 2 && v >= lim) {
                reset = true;
            }
        }
        if (reset) {
            W<u64>(o + offsetof(ChildCycler, time), 0);
            v = 0;
        }
        W<s32>(x + offsetof(SceneNode, shown_region), v);
    }
}
void BeforeSwings(u64 p, float dt) {
    const u64 m = R<u64>(p + offsetof(TricoPhysics, swing_set));
    CallA(At::SwingPendingClear, m + offsetof(ObjectSet, pending));
    const u32 pn = R<u32>(m + offsetof(ObjectSet, pending.count));
    const u64 pd = R<u64>(m + offsetof(ObjectSet, pending.data));
    for (u32 k = 0; k < pn; ++k) {
        const u64 o = R<u64>(pd + sizeof(PendingChange) * k + offsetof(PendingChange, object));
        if (R<u32>(pd + sizeof(PendingChange) * k) != 0) {
            alignas(16) u64 local[2] = {o, 0};
            G::AddRef(o);
            CallA(At::SwingInsert, m + offsetof(ObjectSet, entries), reinterpret_cast<u64>(&local[0]));
            local[0] = 0;
            G::Release(o);
            continue;
        }
        CallA(At::SettleBodySet, m + offsetof(ObjectSet, entries));
        G::AddRef(o);
        s32 at = -1;
        const u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
        const u64 items = R<u64>(m + offsetof(ObjectSet, entries.data));
        for (u32 i = 0; i < n; ++i) {
            if (R<u64>(items + 8ull * i) == o) {
                at = static_cast<s32>(i);
                break;
            }
        }
        G::Release(o);
        if (at >= 0) {
            const u32 last = R<u32>(m + offsetof(ObjectSet, entries.count)) - 1;
            if (static_cast<u32>(at) < last) {
                const u64 d = R<u64>(m + offsetof(ObjectSet, entries.data));
                G::SwapRef(d + 8ull * static_cast<u32>(at), R<u64>(d + 8ull * last));
            }
            const u64 d = R<u64>(m + offsetof(ObjectSet, entries.data));
            const u32 l2 = R<u32>(m + offsetof(ObjectSet, entries.count)) - 1;
            if (const u64 x = R<u64>(d + 8ull * l2); x != 0) {
                W<u64>(d + 8ull * l2, 0);
                G::Release(x);
            }
            W<u32>(m + offsetof(ObjectSet, entries.count), R<u32>(m + offsetof(ObjectSet, entries.count)) - 1);
        }
        G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
    }
    Pending16Clear(m + offsetof(ObjectSet, pending));
    G::ArrayUnlock(m + offsetof(ObjectSet, pending));
    if (!(dt >= K(At::Number0_0001_3))) {
        return;
    }
    CallA(At::SettleBodySet, m + offsetof(ObjectSet, entries));
    const u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 e = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ll * static_cast<s32>(i));
        CallA(At::SwingEntryAttach, e + offsetof(SwingEntry, body), R<u64>(e + offsetof(SwingEntry, node)));
        const u64 body = R<u64>(e + offsetof(SwingEntry, body));
        std::memset(reinterpret_cast<void*>(e + offsetof(SwingEntry, measured)), 0, sizeof(Float4) * 2);
        if (body == 0 || (R<u32>(e + offsetof(SwingEntry, flags)) & 1) != 0 || (R<u32>(body + offsetof(RigidBody, motion_kind)) | 2) != 3) {
            continue;
        }
        const u32 curve = R<u32>(e + offsetof(SwingEntry, curve_on));
        if ((R<u8>(e + offsetof(SwingEntry, marks)) & 1) != 0) {
            SwingTurn(e);
        }
        W<u32>(e + offsetof(SwingEntry, dampings_kept), 1);
        W<u32>(e + offsetof(SwingEntry, kept_second_damping), R<u32>(body + offsetof(RigidBody, second_damping)));
        W<u32>(e + offsetof(SwingEntry, kept_first_damping), R<u32>(body + offsetof(RigidBody, first_damping)));
        if (curve == 0) {
            W<u32>(e + offsetof(SwingEntry, curve_place), 0);
            continue;
        }
        SwingCurve(e, body);
    }
    CallA(At::SwingsSettled);
    Timers(dt);
    G::ArrayUnlock(Global(At::PhysicsTimers));
    G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
}

// ---- F: the + 0x28 push set: pending adds / removes, then (step time not below K(Number1EMinus05_15)) each live entry's push (+ 0x60 direction times the
// strength, at the entry's local point + 0x100 placed by its owner's matrix) sent to the physics side: message 5 (PushManagerAdd) + record 7 ----
/// A thread-allocator block grown to `cap` elements of `elem` bytes (the engine's local list: header owner when set, else the thread's allocator).
u64 LocalGrow(u64 data, u32 cap, u32 elem, u32 alloc) {
    if (data != 0) {
        const u64 owner = G::AllocatorOf(data);
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, u64{cap * elem}, 0x10, 1);
    }
    const u64 owner = G::AllocatorAt(alloc);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, u64{cap * elem}, 0x10, 1);
}
/// A type-7 record (0x20 bytes, vtable NameCommandFunctions) naming `name` (its own reference), for the physics side.
void Record7(u64 mgr, u32 name) {
    MgrLock(mgr);
    if (const u64 rec = RecordAt(mgr, NameCommandBytes); rec != 0) {
        W<u64>(rec + offsetof(PhysicsCommand, kind), 0x1800000007ull);
        W<u64>(rec, Global(At::PhysicsCommandFunctions));
        G::NameRefRaw(name);
        W<u32>(rec + offsetof(PhysicsCommand, name), name);
        W<u64>(rec, Global(At::NameCommandFunctions));
    }
    MgrUnlock(mgr);
}
void BeforePushes(u64 p) {
    const u64 m = R<u64>(p + offsetof(TricoPhysics, push_set));
    G::SpinLock(m + offsetof(ObjectSet, entries.lock));
    CallA(At::PushPendingClear, m + offsetof(ObjectSet, pending));
    const u32 pn = R<u32>(m + offsetof(ObjectSet, pending.count));
    const u64 pd = R<u64>(m + offsetof(ObjectSet, pending.data));
    for (u32 k = 0; k < pn; ++k) {
        const u64 o = R<u64>(pd + sizeof(PendingChange) * k + offsetof(PendingChange, object));
        if (R<u32>(pd + sizeof(PendingChange) * k) != 0) {
            G::ArrayPush8(m + offsetof(ObjectSet, entries), o);
            G::AddRef(o);
            continue;
        }
        const u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
        const u64 items = R<u64>(m + offsetof(ObjectSet, entries.data));
        s32 at = -1;
        for (u32 i = 0; i < n; ++i) {
            if (R<u64>(items + 8ull * i) == o) {
                at = static_cast<s32>(i);
                break;
            }
        }
        if (at < 0) {
            continue;
        }
        if (static_cast<u32>(at) < n - 1) {
            G::SwapRef(items + 8ull * static_cast<u32>(at), R<u64>(items + 8ull * (n - 1)));
        }
        const u64 d = R<u64>(m + offsetof(ObjectSet, entries.data));
        const u32 last = R<u32>(m + offsetof(ObjectSet, entries.count)) - 1;
        if (const u64 x = R<u64>(d + 8ull * last); x != 0) {
            W<u64>(d + 8ull * last, 0);
            G::Release(x);
        }
        W<u32>(m + offsetof(ObjectSet, entries.count), R<u32>(m + offsetof(ObjectSet, entries.count)) - 1);
    }
    Pending16Clear(m + offsetof(ObjectSet, pending));
    G::ArrayUnlock(m + offsetof(ObjectSet, pending));
    if (K(At::Number1EMinus05_15) > R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step))) {
        G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
        return;
    }
    const u32 alloc = G::ThreadAllocatorIndex();
    const u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
    if (n == 0) {
        G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
        return;
    }
    const u64 mgr = R<u64>(R<u64>(Global(App)) + offsetof(GameApp, physics_manager));
    u64 list = 0;
    u32 count = 0, cap = 0;
    for (u32 i = 0; i < n; ++i) {
        const u64 e = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ll * static_cast<s32>(i));
        if (R<u32>(e + offsetof(PushEntry, enabled)) == 0) {
            continue;
        }
        const u64 rb = R<u64>(e + offsetof(PushEntry, node));
        CallA(At::SwingEntryAttach, e + offsetof(PushEntry, body), rb);
        const u64 body = R<u64>(e + offsetof(PushEntry, body));
        if (body == 0 || R<u32>(body + offsetof(RigidBody, motion_kind)) != 1) {
            continue;
        }
        const float x0 = R<float>(e + offsetof(PushEntry, strength)) * R<float>(e + offsetof(PushEntry, strength_factor));
        const float x1 = R<float>(e + offsetof(PushEntry, highest_strength));
        W<u32>(e + offsetof(PushEntry, state_bits), R<u32>(e + offsetof(PushEntry, state_bits)) | 0x40000);
        const float s = (0.0f <= x1) ? MinSS(x1, x0) : x0;
        if (s > K(At::Number1EMinus05_15)) {
            const float b = R<float>(e + offsetof(PushEntry, local_point[1])), a = R<float>(e + offsetof(PushEntry, local_point)), c = R<float>(e + offsetof(PushEntry, local_point[2]));
            const float f0 = s * R<float>(e + offsetof(PushEntry, direction)), f1 = s * R<float>(e + offsetof(PushEntry, direction[1])), f2 = s * R<float>(e + offsetof(PushEntry, direction[2]));
            const u32 w = R<u32>(e + offsetof(PushEntry, direction[3]));
            float p0 = a * R<float>(rb + offsetof(SceneNode, local_to_world));
            const float t80 = b * R<float>(rb + offsetof(SceneNode, local_to_world[4]));
            const float t90 = c * R<float>(rb + offsetof(SceneNode, local_to_world[8]));
            const float t88 = b * R<float>(rb + offsetof(SceneNode, local_to_world[6]));
            p0 = t80 + p0;
            p0 = p0 + t90;
            p0 = p0 + R<float>(rb + offsetof(SceneNode, local_to_world[0xc]));
            float p1 = a * R<float>(rb + offsetof(SceneNode, local_to_world[1]));
            const float t84 = b * R<float>(rb + offsetof(SceneNode, local_to_world[5]));
            float p2 = a * R<float>(rb + offsetof(SceneNode, local_to_world[2]));
            const float t98 = c * R<float>(rb + offsetof(SceneNode, local_to_world[0xa]));
            p1 = t84 + p1;
            const float t94 = c * R<float>(rb + offsetof(SceneNode, local_to_world[9]));
            p2 = t88 + p2;
            p2 = p2 + t98;
            p2 = p2 + R<float>(rb + offsetof(SceneNode, local_to_world[0xe]));
            p1 = p1 + t94;
            p1 = p1 + R<float>(rb + offsetof(SceneNode, local_to_world[0xd]));
            const u32 at = count;
            ++count;
            if (count > cap) {
                u32 step = (count >> 1) + 1;
                step = step < 0x15555 ? step : 0x15555;
                cap = step + count;
                cap = cap < 0x1fffffffu ? cap : 0x1fffffffu;
                list = LocalGrow(list, cap, sizeof(PushRecord), alloc);
            }
            const u64 r = list + sizeof(PushRecord) * at;
            W<u64>(r, body);
            W<float>(r + offsetof(PushRecord, force), f0);
            W<float>(r + offsetof(PushRecord, force[1]), f1);
            W<float>(r + offsetof(PushRecord, force[2]), f2);
            W<u32>(r + offsetof(PushRecord, force[3]), w);
            W<float>(r + offsetof(PushRecord, point), p0);
            W<float>(r + offsetof(PushRecord, point[1]), p1);
            W<float>(r + offsetof(PushRecord, point[2]), p2);
            W<u32>(r + offsetof(PushRecord, point[3]), 0x3f800000u);
        }
        W<float>(e + offsetof(PushEntry, last_strength), s);
    }
    for (u32 j = 0; j < count; ++j) {
        const u64 r = list + sizeof(PushRecord) * j;
        alignas(16) u8 msg[sizeof(PushCommand)] = {};
        const u64 mp = reinterpret_cast<u64>(msg);
        W<u64>(mp, Global(At::PushCommandFunctions));
        W<u32>(mp + offsetof(PushCommand, kind), 5);
        W<u32>(mp + offsetof(PushCommand, byte_count), sizeof(PushCommand));
        const u32 name = NameHold(R<u64>(r));
        W<u32>(mp + offsetof(PushCommand, name), name);
        std::memcpy(msg + offsetof(PushCommand, force), reinterpret_cast<const void*>(r + offsetof(PushRecord, force)), sizeof(Float4) * 2);
        CallA(At::PushManagerAdd, mgr, mp, u64{1});
        const u32 name2 = NameHold(R<u64>(r));
        Record7(mgr, name2);
        G::NameUnref(name2);
        W<u64>(mp, Global(At::PhysicsCommandFunctions));
        if (name != 0) {
            G::NameUnref(name);
            W<u32>(mp + offsetof(PushCommand, name), 0);
        }
    }
    G::FreeBlock(list);
    G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
}

float Neg2(float v);

// ---- G: the + 0x30 force fields (0x80 each at + 0x28; new ones at + 0x58 added by FieldAdd): each started field (+ 0x70 <= 0) pushes each entry's
// body by its shape (+ 0: 0 sphere, 1 box, 2 cylinder, 3 cone in the ground plane; size + 4 ..) and direction kind (+ 0x1c: 0 fixed, 1 flat axis,
// 2 radial, 3 flat radial, 4 cone-limited radial); the push goes out as message 3 (FieldManagerAdd) + record 7; fields end when + 0x6c runs out ----
float FSin(float x) { // libc _FSin(x, 1, 0) as the engine calls it
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, s32)>(Global(At::LibQuarterSine))(x, 1, 0);
}
struct FieldDir {
    u32 x, y, z, w; ///< bit patterns as the engine carries them in edi / r8d / r9d / eax
};
/// LenK whose zero test compares with K(Number0_12) (the radial direction kinds).
float LenE(float s) {
    const float r = Rsqrt(s);
    float a = r * r;
    float b = r * K(At::LengthLimitSecond);
    a = a * s;
    a = a + K(At::LengthLimitFirst);
    b = b * s;
    const float v = a * b;
    return s == K(At::Number0_12) ? 0.0f : v;
}
/// 1 / length refinement without a zero test: ((r*r)*s + K4c0) * (r*K4c4).
float InvLen(float s) {
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(At::LengthLimitFirst);
    const float b = r * K(At::LengthLimitSecond);
    return a * b;
}
FieldDir DirOf(const float* v, u32 w) {
    return {Bits(v[0]), Bits(v[1]), Bits(v[2]), w};
}
/// The direction kinds (+ 0x1c) for field F and owner rb; false = the engine's default (0, 1, 0, 0).
bool FieldDirection(u64 F, u64 rb, FieldDir& out) {
    const u32 kind = R<u32>(F + offsetof(ForceField, direction_kind));
    const float* ones = reinterpret_cast<const float*>(Global(At::ReciprocalTwo));
    switch (kind) {
    case 0:
        out = {R<u32>(F + offsetof(ForceField, direction)), R<u32>(F + offsetof(ForceField, direction[1])), R<u32>(F + offsetof(ForceField, direction[2])), 0x3f800000u};
        return true;
    case 1: {
        const float f50 = R<float>(F + offsetof(ForceField, axis)), f58 = R<float>(F + offsetof(ForceField, axis[2])), f28 = R<float>(F + offsetof(ForceField, direction[2])), f24 = R<float>(F + offsetof(ForceField, direction[1]));
        float s = f50 * f50;
        const float zz = f58 * f58;
        s = zz + s;
        const float len = LenK(s, At::LengthLimitFirst, At::LengthLimitSecond);
        const bool small = !(len >= K(At::Number1EMinus05_15));
        const float* d = small ? reinterpret_cast<const float*>(Global(At::LimbDefaultNumbers)) : nullptr;
        alignas(16) float h[4];
        if (small) {
            std::memcpy(h, reinterpret_cast<const void*>(F + offsetof(ForceField, axis)), 16);
        } else {
            (void)d;
            h[0] = f50 / len;
            h[1] = 0.0f;
            h[2] = f58 / len;
            h[3] = K(At::Number1_18) / len;
        }
        if (small) {
            // the engine divides by the table only to throw the result away; h is the field's own + 0x50
        }
        const float a = f28 * h[0];
        const float c = f28 * h[2];
        float s2 = f24 * f24;
        const float cc = c * c;
        const float aa = a * a;
        s2 = cc + s2;
        s2 = s2 + aa;
        const float len2 = LenK(s2, At::LengthLimitFirst, At::LengthLimitSecond);
        const bool small2 = !(len2 >= K(At::Number1EMinus05_15));
        alignas(16) float res[4];
        _mm_store_ps(res, DivRcp(_mm_setr_ps(a, f24, c, K(At::Number1_18)), small2 ? _mm_loadu_ps(ones) : _mm_set1_ps(len2)));
        if (small2) {
            out = {R<u32>(F + offsetof(ForceField, axis)), R<u32>(F + offsetof(ForceField, axis[1])), R<u32>(F + offsetof(ForceField, axis[2])), 0x3f800000u};
        } else {
            out = DirOf(res, 0x3f800000u);
        }
        return true;
    }
    case 2: {
        const float x = R<float>(rb + offsetof(SceneNode, position)) - R<float>(F + offsetof(ForceField, centre));
        const float y = R<float>(rb + offsetof(SceneNode, position[1])) - R<float>(F + offsetof(ForceField, centre[1]));
        const float z = R<float>(rb + offsetof(SceneNode, position[2])) - R<float>(F + offsetof(ForceField, centre[2]));
        const float w = R<float>(rb + offsetof(SceneNode, position[3]));
        float s = x * x;
        const float yy = y * y;
        s = yy + s;
        const float zz = z * z;
        s = s + zz;
        const float len = LenE(s);
        const bool small = !(len >= K(At::Number1EMinus05_15));
        alignas(16) float res[4];
        _mm_store_ps(res, DivRcp(_mm_setr_ps(x, y, z, w), small ? _mm_loadu_ps(ones) : _mm_set1_ps(len)));
        const float* r = small ? reinterpret_cast<const float*>(Global(At::SwingFirstAxis)) : res;
        out = DirOf(r, Bits(w));
        return true;
    }
    case 3: {
        const float a = R<float>(rb + offsetof(SceneNode, position)) - R<float>(F + offsetof(ForceField, centre));
        const float b = R<float>(rb + offsetof(SceneNode, position[2])) - R<float>(F + offsetof(ForceField, centre[2]));
        const float na = R<float>(F + offsetof(ForceField, centre)) - R<float>(rb + offsetof(SceneNode, position));
        const float nb = R<float>(F + offsetof(ForceField, centre[2])) - R<float>(rb + offsetof(SceneNode, position[2]));
        float pa = (0.0f < a) ? a : na;
        float pb = (0.0f < b) ? b : nb;
        pa = pa * pa;
        pb = pb * pb;
        const float s = pb + pa;
        const float len = LenK(s, At::LengthLimitFirst, At::LengthLimitSecond);
        float ax, cz, w;
        if (len >= K(At::Number1EMinus05_15)) {
            ax = a;
            cz = b;
            w = K(At::Number1_18);
        } else {
            u8& flip = *reinterpret_cast<u8*>(Global(At::FieldSideFlip));
            const u8 dl = flip;
            ax = dl != 0 ? 1.0f : 0.0f;
            cz = dl != 0 ? 0.0f : 1.0f;
            w = 0.0f;
            flip = static_cast<u8>(dl ^ 1);
        }
        float s2 = cz * cz;
        const float aa = ax * ax;
        s2 = s2 + aa;
        const float len2 = LenE(s2);
        const bool small = !(len2 >= K(At::Number1EMinus05_15));
        const float* d = small ? reinterpret_cast<const float*>(Global(At::LimbDefaultNumbers)) : nullptr;
        alignas(16) float t[4];
        t[0] = ax / (small ? d[0] : len2);
        t[1] = 0.0f;
        t[2] = cz / (small ? d[2] : len2);
        t[3] = w / (small ? d[3] : len2);
        const float* r = small ? reinterpret_cast<const float*>(Global(At::SwingFirstAxis)) : t;
        out = DirOf(r, Bits(w));
        return true;
    }
    case 4: {
        const float r120 = R<float>(rb + offsetof(SceneNode, position)), r128 = R<float>(rb + offsetof(SceneNode, position[2])), r124 = R<float>(rb + offsetof(SceneNode, position[1])), r12c = R<float>(rb + offsetof(SceneNode, position[3]));
        const float lo = MaxSS(0.0f, R<float>(F + offsetof(ForceField, low_angle)));
        const float f30 = MinSS(R<float>(F + offsetof(ForceField, high_angle)), K(At::Number180));
        const float f20 = R<float>(F + offsetof(ForceField, direction)), f24 = R<float>(F + offsetof(ForceField, direction[1])), f28 = R<float>(F + offsetof(ForceField, direction[2]));
        alignas(16) const float fdir[4] = {f20, f24, f28, 1.0f};
        const float x = r120 - R<float>(F + offsetof(ForceField, centre));
        const float z = r128 - R<float>(F + offsetof(ForceField, centre[2]));
        const float y = r124 - R<float>(F + offsetof(ForceField, centre[1]));
        float s = x * x;
        const float zz = z * z;
        const float yy = y * y;
        s = s + zz;
        s = s + yy;
        const float len = LenK(s, At::LengthLimitFirst, At::LengthLimitSecond);
        const bool small = !(len >= K(At::Number1EMinus05_15));
        const float hi = MaxSS(lo, f30);
        alignas(16) float res[4];
        _mm_store_ps(res, DivRcp(_mm_setr_ps(x, y, z, r12c), small ? _mm_loadu_ps(ones) : _mm_set1_ps(len)));
        const float* n = small ? fdir : res;
        const float nx = n[0], ny = n[1], nz = n[2];
        const float t0 = nx * f20;
        float dot = nz * f28;
        const float t2 = ny * f24;
        dot = dot + t0;
        float clo = K(At::Number1_18);
        if (lo > K(At::Number1EMinus05_15)) {
            clo = 0.0f;
            if (!(lo >= K(At::Number180_2))) {
                clo = FSin(lo * K(At::Number0_0174533_2));
            }
        }
        float chi = K(At::Number1_18);
        dot = dot + t2;
        if (hi > K(At::Number1EMinus05_15)) {
            chi = 0.0f;
            if (!(hi >= K(At::Number180_2))) {
                chi = FSin(hi * K(At::Number0_0174533_2));
            }
        }
        const bool le_lo = !(dot > clo);
        if (dot >= chi && le_lo) {
            out = {Bits(nx), Bits(ny), Bits(nz), Bits(r12c)};
            return true;
        }
        float ax, ay, az;
        float g = AbsBits(dot);
        g = g + K(At::NumberMinus1_8);
        g = AbsBits(g);
        if (g >= K(At::Number1EMinus05_15)) {
            const float b1 = ny * f28;
            const float b3 = nx * f24;
            float c0 = nz * f24;
            const float b2 = nz * f20;
            c0 = c0 - b1;
            float c1 = nx * f28;
            c1 = c1 - b2;
            float c2 = ny * f20;
            c2 = c2 - b3;
            float q = c0 * c0;
            const float q1 = c1 * c1;
            q = q + q1;
            const float q2 = c2 * c2;
            q = q + q2;
            const float k = InvLen(q);
            ax = k * c0;
            ay = k * c1;
            az = k * c2;
        } else {
            float e0 = f20 + K(At::NumberMinus1_8);
            float q = f24 * f24;
            const float q2 = f28 * f28;
            q = q + q2;
            e0 = e0 * e0;
            q = e0 + q;
            float ox = R<float>(F + offsetof(ForceField, centre)), oz;
            if (q > K(At::Number1EMinus05_15)) {
                ox = ox + K(At::Number0_01_4);
                oz = R<float>(F + offsetof(ForceField, centre[2]));
            } else {
                oz = K(At::Number0_01_4) + R<float>(F + offsetof(ForceField, centre[2]));
            }
            const float px = r120 - ox;
            const float pz = r128 - oz;
            const float py = r124 - R<float>(F + offsetof(ForceField, centre[1]));
            float s3 = px * px;
            const float pzz = pz * pz;
            s3 = s3 + pzz;
            const float pyy = py * py;
            s3 = s3 + pyy;
            const float k = InvLen(s3);
            const float ky = k * py, kz = k * pz, kx = k * px;
            float c0 = kz * f24;
            const float m4 = ky * f28;
            float c1a = kz * f20;
            float c2 = ky * f20;
            c0 = c0 - m4;
            const float m5 = kx * f28;
            const float m6 = kx * f24;
            const float c1 = m5 - c1a;
            c2 = c2 - m6;
            float q3 = c0 * c0;
            const float q4 = c1 * c1;
            q3 = q4 + q3;
            const float q5 = c2 * c2;
            q3 = q3 + q5;
            const float k2 = InvLen(q3);
            ax = k2 * c0;
            ay = k2 * c1;
            az = k2 * c2;
        }
        float angle = (clo < dot) ? lo : hi;
        angle = angle * K(At::Number0_0174533_2);
        alignas(16) float qv[4];
        reinterpret_cast<void(PS4_SYSV_ABI*)(float, float, float, float, u64)>(Global(At::QuaternionFromAxisAngle))(ax, ay, az, angle, reinterpret_cast<u64>(qv));
        const float q0 = qv[0], q1 = qv[1], q2 = qv[2], q3 = qv[3];
        float A = q3 * f20;
        A = A - q2 * f24;
        A = A + q1 * f28;
        float B = q2 * f20;
        B = B - q0 * f28;
        B = B + q3 * f24;
        float C = q0 * f24;
        C = C - q1 * f20;
        C = q3 * f28 + C;
        float D = Neg2(f24 * q1);
        D = D - (q2 * f28 + q0 * f20);
        float X = C * q1 - (B * q2 + D * q0);
        X = A * q3 + X;
        float Y = B * q3 - (C * q0 + D * q1);
        Y = A * q2 + Y;
        float Z = B * q0 + (C * q3 - D * q2);
        Z = Z - A * q1;
        float Wv = A * q0 + (C * q2 + B * q1);
        Wv = D * q3 + Wv;
        out = {Bits(X), Bits(Y), Bits(Z), Bits(Wv)};
        return true;
    }
    default:
        return false;
    }
}

float Neg2(float v) {
    return std::bit_cast<float>(std::bit_cast<u32>(v) ^ R<u32>(Global(At::SwingSignMask)));
}
/// Lanes 0 / 1 of `v` made positive where 0 < lane (else sign flipped), lanes 2 / 3 by lane 1's test: the engine's packed abs.
__m128 PackedAbs(__m128 v) {
    alignas(16) float a[4], n[4], r[4];
    _mm_store_ps(a, v);
    _mm_store_ps(n, _mm_xor_ps(v, Vec(At::SwingSignMask)));
    const bool m0 = 0.0f < a[0], m1 = 0.0f < a[1];
    r[0] = m0 ? a[0] : n[0];
    r[1] = m1 ? a[1] : n[1];
    r[2] = m1 ? a[2] : n[2];
    r[3] = m1 ? a[3] : n[3];
    return _mm_load_ps(r);
}
/// The box shape's inside margin (TurnIntoFrame turns the offset into the box's frame by angle -F + 0x10): min over the three axes of |size| - |offset|,
/// and the largest |size|; false when outside.
__attribute__((target("sse4.1"))) bool BoxMargin(u64 F, u64 rb, float& margin, float& biggest) {
    const __m128 m = Vec(At::SwingSignMask);
    alignas(16) float dv[4];
    {
        alignas(16) float p[4] = {R<float>(rb + offsetof(SceneNode, position)), R<float>(rb + offsetof(SceneNode, position[1])), 0.0f, 0.0f};
        _mm_store_ps(dv, _mm_sub_ps(_mm_loadu_ps(reinterpret_cast<const float*>(F + offsetof(ForceField, centre))), _mm_load_ps(p)));
    }
    const __m128 d = _mm_load_ps(dv);
    const float dz0 = R<float>(F + offsetof(ForceField, centre[2])) - R<float>(rb + offsetof(SceneNode, position[2]));
    alignas(16) float o[4];
    {
        const __m128 arg = _mm_xor_ps(_mm_set_ss(R<float>(F + offsetof(ForceField, turn))), m);
        reinterpret_cast<void(PS4_SYSV_ABI*)(__m128, u64)>(Global(At::TurnIntoFrame))(arg, reinterpret_cast<u64>(o));
    }
    const __m128 o0 = _mm_set_ss(o[0]), o1 = _mm_set_ss(o[1]), o2 = _mm_set_ss(o[2]), o3 = _mm_set_ss(o[3]);
    const __m128 dz = _mm_set_ss(dz0);
    __m128 x0 = _mm_movehdup_ps(d);                       // (d1, d1, d3, d3)
    __m128 x2 = _mm_mul_ss(o3, d);                        // o3*d0
    __m128 x4 = _mm_insert_ps(dz, d, 0x1c);               // (dz, d0, 0, 0)
    __m128 x10 = dz;
    const __m128 x7 = _mm_insert_ps(o2, o0, 0x10);        // (o2, o0, 0, 0)
    __m128 x3 = _mm_mul_ss(o2, x0);                       // o2*d1
    __m128 x6 = _mm_mul_ss(o2, x10);                      // o2*dz
    x2 = _mm_sub_ss(x2, x3);
    x3 = _mm_mul_ss(o1, dz);
    const __m128 x9 = _mm_add_ss(x2, x3);                 // P
    x3 = _mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(o))); // (o0, o1, 0, 0)
    x2 = _mm_insert_ps(x0, dz, 0x10);                     // (d1, dz, d3, d3)
    x0 = _mm_mul_ss(x0, o1);
    x3 = _mm_mul_ps(x3, x4);
    x4 = _mm_insert_ps(o3, o3, 0x10);                     // (o3, o3, 0, 0)
    x0 = _mm_xor_ps(x0, m);
    x2 = _mm_mul_ps(x4, x2);
    x4 = _mm_mul_ps(x7, d);
    __m128 x5 = _mm_mul_ss(_mm_set_ss(o[0]), d);         // o0*d0
    x3 = _mm_sub_ps(x4, x3);
    x5 = _mm_add_ss(x6, x5);
    x4 = _mm_xor_ps(o1, m);                               // (-o1, m1, m2, m3)
    x2 = _mm_add_ps(x3, x2);                              // V
    x3 = _mm_xor_ps(x7, m);                               // (-o2, -o0, ..)
    x10 = _mm_sub_ss(x0, x5);                             // Q
    x6 = _mm_insert_ps(x4, o3, 0x10);                     // (-o1, o3, ..)
    const __m128 x11 = _mm_movehdup_ps(x3);               // (-o0, -o0, ..)
    x0 = _mm_shuffle_ps(x2, x2, 0xe1);                    // (V1, V0, V2, V3)
    x5 = _mm_moveldup_ps(x10);
    x4 = _mm_insert_ps(x11, x4, 0x10);                    // (-o0, -o1, ..)
    x0 = _mm_mul_ps(x0, x6);
    x6 = _mm_insert_ps(o3, x3, 0x1c);                     // (o3, -o2, 0, 0)
    x3 = _mm_mul_ss(x10, x3);                             // Q*(-o2)
    x4 = _mm_mul_ps(x5, x4);
    x5 = _mm_moveldup_ps(x9);
    x5 = _mm_mul_ps(x5, x6);
    x6 = _mm_mul_ps(x2, x7);
    x4 = _mm_sub_ps(x4, x6);
    x0 = _mm_addsub_ps(x4, x0);
    x4 = _mm_add_ps(x0, x5);
    x0 = _mm_sub_ps(x0, x5);
    x0 = _mm_blend_ps(x4, x0, 0x2);
    x4 = PackedAbs(x0);                                   // |R0|, |R1|
    const __m128 size = PackedAbs(_mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(F + offsetof(ForceField, size))))); // |F4|, |F8|
    x0 = _mm_movehdup_ps(x2);
    __m128 x1 = _mm_mul_ss(x2, x11);                      // V0*(-o0)
    x2 = _mm_mul_ss(x9, o1);                              // P*o1
    x0 = _mm_mul_ss(x0, o3);                              // V1*o3
    x0 = _mm_add_ss(x0, x3);
    x0 = _mm_sub_ss(x0, x1);
    const __m128 ab = Vec(At::SwingAbsMask);
    x0 = _mm_sub_ss(x0, x2);                              // Rz
    x1 = _mm_and_ps(x0, ab);
    x0 = _mm_and_ps(_mm_set_ss(R<float>(F + offsetof(ForceField, size[2]))), ab);  // |Fc|
    x2 = _mm_sub_ps(size, x4);
    x1 = _mm_sub_ss(x0, x1);
    x1 = _mm_set_ss(MinSS(_mm_cvtss_f32(x2), _mm_cvtss_f32(x1)));
    x2 = _mm_movehdup_ps(x2);
    margin = MinSS(_mm_cvtss_f32(x2), _mm_cvtss_f32(x1));
    if (!(margin > 0.0f)) {
        return false;
    }
    alignas(16) float sz[4];
    _mm_store_ps(sz, size);
    biggest = MaxSS(MaxSS(sz[0], sz[1]), _mm_cvtss_f32(x0));
    return true;
}
/// The field's falloff: ((K4dc + F68) * ratio + K4bc) * F34.
float Falloff(u64 F, float ratio) {
    float a = K(At::NumberMinus1_8) + R<float>(F + offsetof(ForceField, edge_strength));
    a = a * ratio;
    a = a + K(At::Number1_18);
    return a * R<float>(F + offsetof(ForceField, strength));
}
/// One entry's push from field F: the magnitude by shape, the direction by kind; false = no push. dir defaults (0, 1, 0, 0).
bool FieldPush(u64 F, u64 rb, float& mag, FieldDir& dir) {
    mag = 0.0f;
    dir = {0, 0x3f800000u, 0, 0};
    const u32 shape = R<u32>(F);
    const float r = R<float>(F + offsetof(ForceField, size));
    float dist = 0.0f;
    switch (shape) {
    case 0: {
        float x = R<float>(F + offsetof(ForceField, centre)) - R<float>(rb + offsetof(SceneNode, position));
        float y = R<float>(F + offsetof(ForceField, centre[1])) - R<float>(rb + offsetof(SceneNode, position[1]));
        float z = R<float>(F + offsetof(ForceField, centre[2])) - R<float>(rb + offsetof(SceneNode, position[2]));
        x = x * x;
        y = y * y;
        float s = y + x;
        z = z * z;
        s = s + z;
        const float len = LenK(s, At::LengthLimitFirst, At::LengthLimitSecond);
        dist = (0.0f < s) ? len : 0.0f;
        if (dist >= r) {
            return false; // the engine's default with magnitude 0
        }
        mag = Falloff(F, dist / r);
        break;
    }
    case 1: {
        float margin = 0.0f, biggest = 0.0f;
        if (!BoxMargin(F, rb, margin, biggest)) {
            return false;
        }
        mag = Falloff(F, margin / biggest);
        break;
    }
    case 2:
    case 3: {
        const float ady = AbsBits(R<float>(F + offsetof(ForceField, centre[1])) - R<float>(rb + offsetof(SceneNode, position[1])));
        if (ady > R<float>(F + (shape == 2 ? offsetof(ForceField, size[1]) : offsetof(ForceField, cone_height)))) {
            return false;
        }
        const float x = R<float>(rb + offsetof(SceneNode, position)) - R<float>(F + offsetof(ForceField, centre));
        const float z = R<float>(rb + offsetof(SceneNode, position[2])) - R<float>(F + offsetof(ForceField, centre[2]));
        const float xx = x * x;
        const float zz = z * z;
        const float s = zz + xx;
        const float len = LenK(s, At::LengthLimitFirst, At::LengthLimitSecond);
        if (shape == 2) {
            if (len >= r) {
                return false;
            }
            mag = Falloff(F, len / r);
            break;
        }
        const float R10 = R<float>(F + offsetof(ForceField, turn));
        if (len >= R10) {
            return false;
        }
        if (!(len > K(At::Number1EMinus05_15)) || !(K(At::Number180) > R<float>(F + offsetof(ForceField, cone_angle)))) {
            mag = R<float>(F + offsetof(ForceField, strength));
            break;
        }
        const float inv = K(At::Number1_18) / len;
        const float t0 = x * r;
        const float t1 = z * R<float>(F + offsetof(ForceField, size[2]));
        float c = t1 + t0;
        c = c * inv;
        const float lim = FSin(R<float>(F + offsetof(ForceField, cone_angle)) * K(At::Number0_0174533_2));
        if (!(c > lim)) {
            mag = 0.0f;
            dir = {0, 0x3f800000u, 0, 0};
            return true; // the engine pushes nothing here (magnitude 0)
        }
        mag = Falloff(F, len / R10);
        break;
    }
    default:
        return false;
    }
    if (!(mag > K(At::Number0_12))) {
        return true; // default direction, this magnitude
    }
    FieldDir d{};
    if (FieldDirection(F, rb, d)) {
        dir = d;
    }
    return true;
}
void BeforeFields(u64 p, float dt) {
    const u64 m = R<u64>(p + offsetof(TricoPhysics, field_set));
    G::SpinLock(m + offsetof(FieldSet, targets.lock));
    CallA(At::SettleFields, m + offsetof(FieldSet, fields));
    CallA(At::FieldPendingClear, m + offsetof(FieldSet, pending));
    const u32 pn = R<u32>(m + offsetof(FieldSet, pending.count));
    const u64 pd = R<u64>(m + offsetof(FieldSet, pending.data));
    for (u32 k = 0; k < pn; ++k) {
        const u64 e = pd + sizeof(PendingChange) * k;
        const u64 o = R<u64>(e + offsetof(PendingChange, object));
        if (R<u32>(e) != 0) {
            G::ArrayPush8(m + offsetof(FieldSet, targets), o);
            G::AddRef(o);
            continue;
        }
        const u32 n = R<u32>(m + offsetof(FieldSet, targets.count));
        for (u32 i = 0; i < n; ++i) {
            const u64 items = R<u64>(m + offsetof(FieldSet, targets.data));
            if (R<u64>(items + 8ull * i) != o) {
                continue;
            }
            if (o != 0) {
                W<u64>(items + 8ull * i, 0);
                G::Release(o);
            }
            const u64 d = R<u64>(m + offsetof(FieldSet, targets.data));
            CallA(At::Memmove, d + 8ull * i, d + 8ull * i + 8, u64{(R<u32>(m + offsetof(FieldSet, targets.count)) - i - 1) * 8u});
            W<u32>(m + offsetof(FieldSet, targets.count), R<u32>(m + offsetof(FieldSet, targets.count)) - 1);
            break;
        }
    }
    Pending16Clear(m + offsetof(FieldSet, pending));
    G::ArrayUnlock(m + offsetof(FieldSet, pending));
    CallA(At::SettleFields, m + offsetof(FieldSet, new_fields));
    const u32 fresh = R<u32>(m + offsetof(FieldSet, new_fields.count));
    for (u32 k = 0; k < fresh; ++k) {
        CallA(At::FieldAdd, m + offsetof(FieldSet, fields), R<u64>(m + offsetof(FieldSet, new_fields.data)) + sizeof(ForceField) * k);
    }
    {
        const u32 room = R<u32>(m + offsetof(FieldSet, new_fields.capacity));
        W<u32>(m + offsetof(FieldSet, new_fields.count), 0);
        if (room != 0) {
            W<u32>(m + offsetof(FieldSet, new_fields.capacity), 0);
            const u64 data = R<u64>(m + offsetof(FieldSet, new_fields.data));
            u64 nb;
            if (data != 0) {
                const u64 owner = G::AllocatorOf(data);
                nb = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, 0, 0x10, 1);
            } else {
                const u64 owner = G::AllocatorAt(R<u32>(m + offsetof(FieldSet, new_fields.allocator)));
                nb = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, 0, 0x10, 1);
            }
            W<u64>(m + offsetof(FieldSet, new_fields.data), nb);
        }
    }
    G::ArrayUnlock(m + offsetof(FieldSet, new_fields));
    const u32 nf = R<u32>(m + offsetof(FieldSet, fields.count));
    if (nf != 0) {
        const u32 ni = R<u32>(m + offsetof(FieldSet, targets.count));
        const float scale = dt * K(At::Number30_2);
        const u64 mgr = R<u64>(R<u64>(Global(App)) + offsetof(GameApp, physics_manager));
        for (u32 f = 0; f < nf; ++f) {
            const u64 F = R<u64>(m + offsetof(FieldSet, fields.data)) + sizeof(ForceField) * static_cast<s32>(f);
            if (R<float>(F + offsetof(ForceField, start_delay)) <= 0.0f && ni != 0) {
                for (u32 j = 0; j < ni; ++j) {
                    const u64 e = R<u64>(R<u64>(m + offsetof(FieldSet, targets.data)) + 8ll * static_cast<s32>(j));
                    if ((R<u8>(e + offsetof(FieldTarget, state_bits)) & 1) != 0) {
                        continue;
                    }
                    const u64 rb = R<u64>(e + offsetof(FieldTarget, node));
                    CallA(At::SwingEntryAttach, e + offsetof(FieldTarget, body), rb);
                    const u64 body = R<u64>(e + offsetof(FieldTarget, body));
                    if (body == 0 || (R<u32>(body + offsetof(RigidBody, motion_kind)) | 2) != 3) {
                        continue;
                    }
                    float mag = 0.0f;
                    FieldDir dir{};
                    if (!FieldPush(F, rb, mag, dir)) {
                        mag = 0.0f;
                        dir = {0, 0x3f800000u, 0, 0};
                    }
                    float m2 = mag * R<float>(e + offsetof(FieldTarget, push_factor));
                    if (!(m2 > K(At::Number1EMinus05_15))) {
                        continue;
                    }
                    alignas(16) u8 msg[sizeof(PushCommand)] = {};
                    const u64 mp = reinterpret_cast<u64>(msg);
                    W<u64>(mp, Global(At::FieldCommandFunctions));
                    W<u32>(mp + offsetof(PushCommand, kind), 3);
                    W<u32>(mp + offsetof(PushCommand, byte_count), sizeof(PushCommand));
                    const u32 name = NameHold(body);
                    W<u32>(mp + offsetof(PushCommand, name), name);
                    m2 = m2 * scale;
                    W<float>(mp + offsetof(PushCommand, force[1]), m2 * std::bit_cast<float>(dir.y));
                    W<float>(mp + offsetof(PushCommand, force), m2 * std::bit_cast<float>(dir.x));
                    W<float>(mp + offsetof(PushCommand, force[2]), m2 * std::bit_cast<float>(dir.z));
                    W<u32>(mp + offsetof(PushCommand, force[3]), dir.w);
                    const float e44 = R<float>(e + offsetof(FieldTarget, local_point[1])), e40 = R<float>(e + offsetof(FieldTarget, local_point)), e48 = R<float>(e + offsetof(FieldTarget, local_point[2]));
                    for (u32 c = 0; c < 3; ++c) {
                        float v = e44 * R<float>(rb + offsetof(SceneNode, local_to_world[4]) + 4 * c) + e40 * R<float>(rb + offsetof(SceneNode, local_to_world) + 4 * c);
                        v = v + e48 * R<float>(rb + offsetof(SceneNode, local_to_world[8]) + 4 * c);
                        v = v + R<float>(rb + offsetof(SceneNode, local_to_world[0xc]) + 4 * c);
                        W<float>(mp + offsetof(PushCommand, point) + 4 * c, v);
                    }
                    W<u32>(mp + offsetof(PushCommand, point[3]), 0x3f800000u);
                    CallA(At::FieldManagerAdd, mgr, mp, u64{1});
                    W<u64>(mp, Global(At::PhysicsCommandFunctions));
                    if (name != 0) {
                        G::NameUnref(name);
                        W<u32>(mp + offsetof(PushCommand, name), 0);
                    }
                    const u32 name2 = NameHold(body);
                    Record7(mgr, name2);
                    G::NameUnref(name2);
                }
            }
            const float t = R<float>(F + offsetof(ForceField, start_delay));
            W<float>(F + offsetof(ForceField, time_left), R<float>(F + offsetof(ForceField, time_left)) - dt);
            W<float>(F + offsetof(ForceField, start_delay), t - dt);
        }
        for (s32 i = static_cast<s32>(nf) - 1; i >= 0; --i) {
            const u64 d = R<u64>(m + offsetof(FieldSet, fields.data));
            const u64 F = d + sizeof(ForceField) * static_cast<u32>(i);
            if (K(At::Number1EMinus05_15) >= R<float>(F + offsetof(ForceField, time_left))) {
                CallA(At::Memmove, F, F + sizeof(ForceField), u64{(R<u32>(m + offsetof(FieldSet, fields.count)) - static_cast<u32>(i) - 1) * static_cast<u32>(sizeof(ForceField))});
                W<u32>(m + offsetof(FieldSet, fields.count), R<u32>(m + offsetof(FieldSet, fields.count)) - 1);
            }
        }
    }
    G::ArrayUnlock(m + offsetof(FieldSet, fields));
    G::SpinUnlock(m + offsetof(FieldSet, targets.lock));
}

// ---- H / I: the + 0x38 set: entries whose chain length (+ 0x28, next + 0x38) changed leave the list and are re-added (SetHAdd); pending adds
// (SetHAdd) / removes; then each entry's step (virtual + 0x50) and, for live ones of class SyncedEntryClass (SetHObjectReady), its object + 0x28 synced to the
// world (Refresh, under the world read lock) ----
u64 LocalAlloc(u32 bytes, u32 alloc) {
    const u64 owner = G::AllocatorAt(alloc);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, bytes, 8, 1);
}
/// A pointer appended to a local list (data, count, cap): growth (count / 2 + 1 up to 0x80000), header owner or the thread allocator.
void LocalPush(u64& data, u32& count, u32& cap, u64 v, u32 alloc) {
    const u32 at = count;
    ++count;
    if (count > cap) {
        u32 step = (count >> 1) + 1;
        step = step < 0x80000 ? step : 0x80000;
        cap = step + count;
        cap = cap < 0x1fffffffu ? cap : 0x1fffffffu;
        if (data != 0) {
            const u64 owner = G::AllocatorOf(data);
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, u64{cap} * 8, 8, 1);
        } else {
            data = LocalAlloc(cap * 8, alloc);
        }
    }
    W<u64>(data + 8ull * at, v);
}
/// Item i of an object array (data + 0x10 of m) cleared, released and closed up (memmove), the count down.
void ItemRemove(u64 m, u32 i) {
    const u64 slot = R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ull * i;
    if (const u64 x = R<u64>(slot); x != 0) {
        W<u64>(slot, 0);
        G::Release(x);
    }
    const u64 d = R<u64>(m + offsetof(ObjectSet, entries.data));
    CallA(At::Memmove, d + 8ull * i, d + 8ull * i + 8, u64{(R<u32>(m + offsetof(ObjectSet, entries.count)) - i - 1) * 8u});
    W<u32>(m + offsetof(ObjectSet, entries.count), R<u32>(m + offsetof(ObjectSet, entries.count)) - 1);
}
/// The engine's class test by its parent chain (+ 0x18, then each parent's first word).
bool ClassChain(u64 o, u64 class_global) {
    const u64 target = R<u64>(Global(class_global));
    u64 c = R<u64>(o + offsetof(CountedObject, class_record));
    if (c == target) {
        return true;
    }
    do {
        c = R<u64>(c);
        if (c == target) {
            return true;
        }
    } while (c != 0);
    return false;
}
void BeforeSetH(u64 p) {
    const u64 m = R<u64>(p + offsetof(TricoPhysics, step_set));
    CallA(At::SettleStepSet, m + offsetof(ObjectSet, entries));
    const u32 alloc = G::ThreadAllocatorIndex();
    const u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
    u64 local = n != 0 ? LocalAlloc(n * 8, alloc) : 0;
    u32 count = 0, cap = n;
    for (s32 i = static_cast<s32>(n) - 1; i >= 0; --i) {
        const u32 iu = static_cast<u32>(i);
        const u64 o = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ull * iu);
        u32 c = 0;
        for (u64 x = R<u64>(o + offsetof(StepEntry, node)); x != 0; x = R<u64>(x + offsetof(SceneNode, parent))) {
            ++c;
        }
        if (c == R<u32>(o + offsetof(StepEntry, parent_count))) {
            continue;
        }
        LocalPush(local, count, cap, o, alloc);
        W<u32>(R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ull * iu) + offsetof(StepEntry, parent_count), c);
        ItemRemove(m, iu);
    }
    for (u32 j = 0; j < count; ++j) {
        CallA(At::SetHAdd, m, R<u64>(local + 8ull * j));
    }
    G::FreeBlock(local);
    CallA(At::SetHPendingClear, m + offsetof(ObjectSet, pending));
    const u32 pn = R<u32>(m + offsetof(ObjectSet, pending.count));
    const u64 pd = R<u64>(m + offsetof(ObjectSet, pending.data));
    for (u32 k = 0; k < pn; ++k) {
        const u64 o = R<u64>(pd + sizeof(PendingChange) * k + offsetof(PendingChange, object));
        if (R<u32>(pd + sizeof(PendingChange) * k) != 0) {
            CallA(At::SetHAdd, m, o);
            continue;
        }
        G::AddRef(o);
        s32 at = -1;
        const u32 cnt = R<u32>(m + offsetof(ObjectSet, entries.count));
        const u64 items = R<u64>(m + offsetof(ObjectSet, entries.data));
        for (u32 i = 0; i < cnt; ++i) {
            if (R<u64>(items + 8ull * i) == o) {
                at = static_cast<s32>(i);
                break;
            }
        }
        G::Release(o);
        if (at >= 0) {
            ItemRemove(m, static_cast<u32>(at));
        }
    }
    Pending16Clear(m + offsetof(ObjectSet, pending));
    G::ArrayUnlock(m + offsetof(ObjectSet, pending));
    const u32 n2 = R<u32>(m + offsetof(ObjectSet, entries.count));
    if (n2 != 0) {
        u64 list = LocalAlloc(n2 * 8, alloc);
        u32 cnt = 0, room = n2;
        for (u32 i = 0; i < n2; ++i) {
            G::VcallVoid(R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ll * static_cast<s32>(i)), offsetof(StepEntryFunctions, sync));
            const u64 o = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ll * static_cast<s32>(i));
            if (!ClassChain(o, At::SyncedEntryClass) || static_cast<u32>(CallA(At::SetHObjectReady, o)) == 0) {
                continue;
            }
            LocalPush(list, cnt, room, R<u64>(R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ll * static_cast<s32>(i)) + offsetof(StepEntry, node)), alloc);
        }
        for (u32 j = 0; j < cnt; ++j) {
            WorldCall(At::Refresh, R<u64>(list + 8ll * static_cast<s32>(j)));
        }
        G::FreeBlock(list);
    }
    G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
}

// ---- J: the + 0x48 set, kept sorted by chain depth (+ 0x38: links through + 0x50 objects whose component of class ChainLinkClassRecord leads on): entries
// whose depth changed are re-added (SetJAdd); pending adds go in at their depth, removes leave; then each entry's tick (SetJEntryStep, step time) ----
u32 ChainDepth(u64 o) {
    u32 c = 0;
    u64 node = R<u64>(o + offsetof(DepthEntry, parent_node));
    while (node != 0) {
        const u64 target = R<u64>(Global(At::ChainLinkClassRecord));
        CallA(At::ReaderLock, node + offsetof(SceneNode, component_lock));
        u64 sel = 0;
        const u32 cnt = R<u32>(node + offsetof(SceneNode, components.count));
        if (cnt != 0) {
            const u64 data = R<u64>(node + offsetof(SceneNode, components.data));
            for (u32 k = 0; k < cnt; ++k) {
                const u64 x = R<u64>(data + 8ll * static_cast<s32>(k));
                if (x == 0) {
                    continue;
                }
                u64 cls = R<u64>(x + offsetof(CountedObject, class_record));
                bool hit = cls == target;
                if (!hit) {
                    do {
                        cls = R<u64>(cls);
                        hit = cls == target;
                    } while (!hit && cls != 0);
                }
                if (hit) {
                    sel = x;
                    break;
                }
            }
        }
        ++c;
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(node + offsetof(SceneNode, component_lock))).fetch_sub(1);
        if (sel == 0) {
            break;
        }
        node = R<u64>(sel + offsetof(DepthEntry, parent_node));
    }
    return c;
}
void BeforeSetJ(u64 p) {
    const u64 m = R<u64>(p + offsetof(TricoPhysics, depth_set));
    G::SpinLock(m + offsetof(ObjectSet, entries.lock));
    const u32 alloc = G::ThreadAllocatorIndex();
    const u32 n = R<u32>(m + offsetof(ObjectSet, entries.count));
    u64 local = n != 0 ? LocalAlloc(n * 8, alloc) : 0;
    u32 count = 0, cap = n;
    for (s32 i = static_cast<s32>(n) - 1; i >= 0; --i) {
        const u32 iu = static_cast<u32>(i);
        const u64 o = R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ull * iu);
        const u32 old = R<u32>(o + offsetof(DepthEntry, depth));
        const u32 c = ChainDepth(o);
        W<u32>(o + offsetof(DepthEntry, depth), c);
        if (old == c) {
            continue;
        }
        LocalPush(local, count, cap, R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ull * iu), alloc);
        ItemRemove(m, iu);
    }
    for (u32 j = 0; j < count; ++j) {
        CallA(At::SetJAdd, m, R<u64>(local + 8ll * static_cast<s32>(j)));
    }
    G::FreeBlock(local);
    CallA(At::SetJPendingClear, m + offsetof(ObjectSet, pending));
    const u32 pn = R<u32>(m + offsetof(ObjectSet, pending.count));
    const u64 pd = R<u64>(m + offsetof(ObjectSet, pending.data));
    for (u32 k = 0; k < pn; ++k) {
        const u64 o = R<u64>(pd + sizeof(PendingChange) * k + offsetof(PendingChange, object));
        if (R<u32>(pd + sizeof(PendingChange) * k) == 0) {
            const u32 cnt = R<u32>(m + offsetof(ObjectSet, entries.count));
            const u64 items = R<u64>(m + offsetof(ObjectSet, entries.data));
            for (u32 i = 0; i < cnt; ++i) {
                if (R<u64>(items + 8ll * static_cast<s32>(i)) == o) {
                    ItemRemove(m, i);
                    break;
                }
            }
            continue;
        }
        const u32 c = ChainDepth(o);
        W<u32>(o + offsetof(DepthEntry, depth), c);
        const u32 cnt = R<u32>(m + offsetof(ObjectSet, entries.count));
        u32 at = 0;
        if (cnt != 0) {
            const u64 items = R<u64>(m + offsetof(ObjectSet, entries.data));
            for (at = 0; at < cnt; ++at) {
                if (R<u32>(R<u64>(items + 8ll * static_cast<s32>(at)) + offsetof(DepthEntry, depth)) > c) {
                    break;
                }
            }
        }
        alignas(16) u64 hold[2] = {o, 0};
        G::AddRef(o);
        if (at == cnt) {
            CallA(At::SetJInsert, m + offsetof(ObjectSet, entries), reinterpret_cast<u64>(&hold[0]));
        } else {
            const u32 tail = cnt - at;
            const u32 total = R<u32>(m + offsetof(ObjectSet, entries.count));
            W<u32>(m + offsetof(ObjectSet, entries.count), total + 1);
            if (total + 1 > R<u32>(m + offsetof(ObjectSet, entries.capacity))) {
                GrowArray(m + offsetof(ObjectSet, entries), total + 1, 0x80000, 8, 8, 0);
            }
            const u64 d = R<u64>(m + offsetof(ObjectSet, entries.data));
            CallA(At::Memmove, d + 8ull * at + 8, d + 8ull * at, u64{tail * 8u});
            W<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ull * at, o);
            G::AddRef(o);
        }
        hold[0] = 0;
        G::Release(o);
    }
    Pending16Clear(m + offsetof(ObjectSet, pending));
    G::ArrayUnlock(m + offsetof(ObjectSet, pending));
    const u32 n3 = R<u32>(m + offsetof(ObjectSet, entries.count));
    if (n3 != 0) {
        const float dt = R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step));
        for (u32 i = 0; i < n3; ++i) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::SetJEntryStep))(R<u64>(R<u64>(m + offsetof(ObjectSet, entries.data)) + 8ll * static_cast<s32>(i)), dt);
        }
    }
    G::SpinUnlock(m + offsetof(ObjectSet, entries.lock));
}

bool Skip(const char* part) { // debug only: TLG_TRICO_BEFORE_SKIP=a,b,c,d,f,g,h,j leaves that section undone
    return EnvHas("TLG_TRICO_BEFORE_SKIP", part);
}
void BeforeBody(u64 p) {
    using C = std::chrono::steady_clock;
    C::time_point t[9];
    t[0] = C::now();
    if (!Skip("a")) BeforeMessages(p);
    t[1] = C::now();
    if (!Skip("b")) BeforeListB(p);
    t[2] = C::now();
    if (!Skip("c")) BeforePairs(p);
    t[3] = C::now();
    const float dt = R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step));
    if (!Skip("d")) BeforeSwings(p, dt);
    t[4] = C::now();
    if (!Skip("f")) BeforePushes(p);
    t[5] = C::now();
    const float dt2 = R<float>(R<u64>(Global(App)) + offsetof(GameApp, scaled_step));
    if (!(K(At::Number1EMinus05_15) >= dt2) && !Skip("g")) {
        BeforeFields(p, dt2);
    }
    t[6] = C::now();
    if (!Skip("h")) BeforeSetH(p);
    t[7] = C::now();
    if (!Skip("j")) BeforeSetJ(p);
    t[8] = C::now();
    const auto us = [&](int i) { return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(t[i + 1] - t[i]).count()); };
    const long long total = static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(t[8] - t[0]).count());
    if (total > 300) { // debug: slow frames of the just-before body, per section
        std::fprintf(stdout, "Trico before slow: %lld us (a %lld b %lld c %lld d %lld f %lld g %lld h %lld j %lld)\n", total, us(0), us(1), us(2), us(3),
                     us(4), us(5), us(6), us(7));
        std::fflush(stdout);
    }
}

// debug (race hunt 2026-12-01, TLG_VKB_DEAD_VIEW_CHECK=1): the end of a view (call hook, the engine still runs it): a view destroyed within
// three submissions of its last draw binding is logged with its slot, the shader and the caller.
std::atomic<u64> views_dead_soon{0};
u64 PS4_SYSV_ABI DbgViewDestruct(u64 view, u64, u64, u64, u64, u64, u64 ret, u64) {
    static const bool on = EnvOne("TLG_VKB_DEAD_VIEW_CHECK");
    if (!on) {
        return 0;
    }
    u64 submit = 0;
    u32 ss = 0, pgm = 0;
    if (Core::Vkb::BoundInfo(view, submit, ss, pgm)) {
        const u64 now = Core::Vkb::GraphicsSubmits();
        if (now <= submit + 3 && views_dead_soon.fetch_add(1) < 60) {
            std::fprintf(stdout, "View destroyed after binding: view %llx stage %u slot %u vs %08x bound at submit %llu now %llu refs %x caller %llx\n",
                         static_cast<unsigned long long>(view), ss >> 8, ss & 0xff, pgm, static_cast<unsigned long long>(submit),
                         static_cast<unsigned long long>(now), R<u32>(view + offsetof(GpuView, references)), static_cast<unsigned long long>(Binding::GameAddressOf(ret)));
            std::fflush(stdout);
        }
    }
    return 0;
}

// debug (race hunt 2026-12-01, TLG_VKB_DEAD_VIEW_CHECK=1): the G-buffer stage 0 slots 83+ are an instance group's view table (group + 0xd8, count + 0xe0,
// each a view holder 0x48 bytes vt ParticleIndexHolderFunctions, cached by its source buffer at + 0x38, NOT owned by the group). The groups the plan read are kept here;
// the holder's deleting destructor (call hook, the engine still runs it) logs a holder that a live group still lists: the group, its inner,
// the inner's sources (+ 0x88, 16 bytes each, count + 0x90) and the guest return addresses on the stack.
std::mutex dbg_groups_lock;
std::unordered_map<u64, u64> dbg_groups; // group -> inner
std::atomic<u64> holders_listed_freed{0}, stale_tables{0};
std::unordered_map<u64, u64> dbg_freed; // holder freed while listed -> submit count at the free
std::unordered_map<u64, u64> dbg_watch; // group that listed a freed holder -> that holder (first draw after the free is logged)
bool Plausible(u64 p) {
    return p >= 0x10000 && p < (1ull << 40) && (p & 7) == 0;
}

// ---- the instance group refresh (race hunt 2026-12-01, owner-approved patch) ----
// The writer (game side) marks an inner for a refresh with a plain `or byte [inner + 0x43], 0x40` (bit 30 of + 0x40) and only
// later publishes the changed sources (+ 0x88 entries: new pointer, flag 0x10000000); it ends with `and byte [inner + 0x43], 0xe3`.
// InstanceBufferCompute (render side) tests bit 30, rebuilds the group's sources, then clears bit 30 with a plain
// read-modify-write: a mark that lands during the rebuild is wiped, and a mark taken before the writer published its sources rebuilds nothing new.
// TLG_INST_CLAIM=1: the render side claims the mark atomically BEFORE the rebuild (lock and), counts any source still flagged 0x10000000 as a mark (a change
// published after an earlier claim), and drops the late clear, so a mark or a change that arrives during the rebuild stays pending for the next frame.
bool InstClaimOn() {
    static const bool on = EnvNotZero("TLG_INST_CLAIM"); // default on since 2026-12-01 (owner); =0 the engine's plain clear
    return on;
}
u32 PendingSources(u64 inner) {
    u32 mask = 0;
    const u64 src = R<u64>(inner + offsetof(InstanceBuffer, sources));
    const u32 n = R<u32>(inner + offsetof(InstanceBuffer, source_count));
    for (u32 k = 0; k < n && k < 32 && Plausible(src); ++k) {
        if ((R<u32>(src + sizeof(MeshInstance) * k + offsetof(MeshInstance, flags)) & 0x10000000u) != 0) {
            mask |= 1u << k;
        }
    }
    return mask;
}
std::atomic<u64> claims{0}, claims_pending_only{0}, late_clears_skipped{0}, lost_marks{0}, overlaps{0}, ev_marks{0}, ev_ends{0}, ev_tests{0}, ev_clears{0};
// trace (TLG_VKB_DEAD_VIEW_CHECK=1): per inner the last events; printed when something goes wrong on that inner, and live for a while after
struct InstEvent {
    u64 seq;
    u32 tid;
    const char* what;
    u32 flags, pending;
    u64 extra;
};
struct InstTrace {
    InstEvent ring[24]{};
    u32 at{0}, live{0};
    u64 pub_gen{0}, inst_gen{0}, claim_seq{0}, mark_seq{0};
    u32 claim_tid{0};
};
std::atomic<u64> inst_seq{0};
std::unordered_map<u64, InstTrace> inst_traces; // under dbg_groups_lock
u32 Tid() {
#ifdef _WIN32
    return static_cast<u32>(GetCurrentThreadId());
#else
    return 0;
#endif
}
void PrintEvent(u64 inner, const InstEvent& e) {
    std::fprintf(stdout, "  inst %llx #%llu tid %u %s flags %x pending %x extra %llx\n", static_cast<unsigned long long>(inner),
                 static_cast<unsigned long long>(e.seq), e.tid, e.what, e.flags, e.pending, static_cast<unsigned long long>(e.extra));
}
void DumpTrace(u64 inner, InstTrace& t, const char* why) {
    std::fprintf(stdout, "Inst trace %llx (%s): pub_gen %llu inst_gen %llu\n", static_cast<unsigned long long>(inner), why,
                 static_cast<unsigned long long>(t.pub_gen), static_cast<unsigned long long>(t.inst_gen));
    for (u32 k = 0; k < 24; ++k) {
        const InstEvent& e = t.ring[(t.at + k) % 24];
        if (e.what != nullptr) {
            PrintEvent(inner, e);
        }
    }
    std::fflush(stdout);
    t.live = 24;
    if (inner != 1) { // the instance loop's calls, to interleave by number
        InstTrace& calls = inst_traces[1];
        for (u32 k = 0; k < 24; ++k) {
            const InstEvent& e = calls.ring[(calls.at + k) % 24];
            if (e.what != nullptr) {
                PrintEvent(1, e);
            }
        }
        calls.live = 24;
    }
}
std::atomic<u32> dumps{0};
InstTrace& Note(u64 inner, const char* what, u64 extra) {
    InstTrace& t = inst_traces[inner];
    InstEvent& e = t.ring[t.at++ % 24];
    const bool real = Plausible(inner); // inner 1: the per-frame pseudo entry (the instance loop's calls)
    e = {inst_seq.fetch_add(1) + 1, Tid(), what, real ? R<u32>(inner + offsetof(InstanceBuffer, marks)) : 0u, real ? PendingSources(inner) : 0u, extra};
    if (t.live != 0) {
        --t.live;
        PrintEvent(inner, e);
        std::fflush(stdout);
    }
    return t;
}
void Dump(u64 inner, InstTrace& t, const char* why) {
    if (dumps.fetch_add(1) < 30) {
        DumpTrace(inner, t, why);
    }
}
// writer: the mark (r15 = inner)
u64 PS4_SYSV_ABI InstMark(GuestHooks::MidContext* c) {
    ev_marks.fetch_add(1, std::memory_order_relaxed);
    if (DbgViewCheckOn()) {
        std::lock_guard lock(dbg_groups_lock);
        InstTrace& t = Note(c->r15, "writer mark (before or 0x40)", 0);
        t.mark_seq = inst_seq.load();
        if (t.claim_seq != 0 && t.claim_tid != 0) { // a refresh is between its claim and its clear: the mark lands during the rebuild
            overlaps.fetch_add(1);
            Dump(c->r15, t, "OVERLAP: mark during a rebuild");
        }
    }
    return 0;
}
// writer: the end (sources published; r15 = inner)
u64 PS4_SYSV_ABI InstWriterEnd(GuestHooks::MidContext* c) {
    ev_ends.fetch_add(1, std::memory_order_relaxed);
    if (DbgViewCheckOn()) {
        std::lock_guard lock(dbg_groups_lock);
        InstTrace& t = Note(c->r15, "writer end (sources published)", 0);
        if (PendingSources(c->r15) != 0) {
            ++t.pub_gen;
        }
        if (t.claim_seq != 0 && t.claim_tid != 0) {
            overlaps.fetch_add(1);
            Dump(c->r15, t, "OVERLAP: publish during a rebuild");
        }
    }
    return 0;
}
// render: the refresh test (test eax, 0x40000000; r14 = inner, eax = the flags the code read)
u64 PS4_SYSV_ABI InstClaim(GuestHooks::MidContext* c) {
    ev_tests.fetch_add(1, std::memory_order_relaxed);
    const u64 inner = c->r14;
    if (InstClaimOn()) {
        const u32 old = std::atomic_ref<u32>(*reinterpret_cast<u32*>(inner + offsetof(InstanceBuffer, marks))).fetch_and(~0x40000000u);
        const u32 pending = PendingSources(inner);
        const bool marked = (old & 0x40000000u) != 0 || pending != 0;
        if (marked) {
            claims.fetch_add(1, std::memory_order_relaxed);
            if ((old & 0x40000000u) == 0) {
                claims_pending_only.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (DbgViewCheckOn()) {
            std::lock_guard lock(dbg_groups_lock);
            InstTrace& t = Note(inner, marked ? "render claim (patched, rebuild)" : "render claim (patched, nothing)", old);
            if (marked) {
                t.claim_seq = inst_seq.load(), t.claim_tid = Tid(), t.inst_gen = t.pub_gen;
            }
        }
        c->rax = (c->rax & ~0xffffffffull) | (old & ~0x40000000u);
        return marked ? Global(At::InstanceClaimMarked) : Global(At::InstanceClaimUnmarked);
    }
    if (DbgViewCheckOn()) {
        std::lock_guard lock(dbg_groups_lock);
        const bool marked = (static_cast<u32>(c->rax) & 0x40000000u) != 0;
        InstTrace& t = Note(inner, marked ? "render test (original, rebuild)" : "render test (original, nothing)", c->rax & 0xffffffffull);
        if (marked) {
            t.claim_seq = inst_seq.load(), t.claim_tid = Tid(), t.inst_gen = t.pub_gen;
        }
    }
    return 0;
}
// render: the late clear (and eax, 0xbfffffff; then mov [r14 + 0x40], eax)
u64 PS4_SYSV_ABI InstLateClear(GuestHooks::MidContext* c) {
    ev_clears.fetch_add(1, std::memory_order_relaxed);
    const u64 inner = c->r14;
    if (InstClaimOn()) {
        late_clears_skipped.fetch_add(1, std::memory_order_relaxed);
        if (DbgViewCheckOn()) {
            std::lock_guard lock(dbg_groups_lock);
            InstTrace& t = Note(inner, "render rebuild done (patched, no clear)", 0);
            t.claim_seq = 0, t.claim_tid = 0;
        }
        c->rax = (c->rax & ~0xffffffffull) | R<u32>(inner + offsetof(InstanceBuffer, marks));
        return Global(At::InstanceClaimUnmarked);
    }
    if (DbgViewCheckOn()) {
        std::lock_guard lock(dbg_groups_lock);
        InstTrace& t = Note(inner, "render clear (original)", c->rax & 0xffffffffull);
        if (t.mark_seq > t.claim_seq && t.claim_seq != 0) { // the writer marked after the rebuild started: this clear wipes that mark
            lost_marks.fetch_add(1);
            Dump(inner, t, "LOST MARK: the clear wipes a mark made during the rebuild");
        }
        t.claim_seq = 0, t.claim_tid = 0;
    }
    return 0;
}
u64 PS4_SYSV_ABI DbgHolderDelete(u64 holder, u64, u64, u64, u64, u64, u64 ret, u64 rsp) {
    if (!DbgViewCheckOn()) {
        return 0;
    }
    const u64 group_vt = Global(At::DebugGroupFunctions);
    std::lock_guard lock(dbg_groups_lock);
    for (auto it = dbg_groups.begin(); it != dbg_groups.end();) {
        const u64 group = it->first, inner = it->second;
        if (R<u64>(group) != group_vt || R<u64>(inner + offsetof(InstanceBuffer, group)) != group) {
            it = dbg_groups.erase(it); // the group is gone or replaced
            continue;
        }
        const u32 n = R<u32>(group + offsetof(InstanceGroup, draw_view_count));
        const u64 arr = R<u64>(group + offsetof(InstanceGroup, draw_views));
        for (u32 i = 0; i < n && i < 64 && Plausible(arr); ++i) {
            if (R<u64>(arr + 8ull * i) != holder) {
                continue;
            }
            if (dbg_freed.size() > 4096) {
                dbg_freed.clear();
            }
            dbg_freed[holder] = Core::Vkb::GraphicsSubmits();
            dbg_watch[group] = holder;
            {
                InstTrace& t = Note(inner, "holder freed while listed (render frame start)", holder);
                static std::atomic<u32> samples{0};
                if (samples.fetch_add(1) < 2) {
                    Dump(inner, t, "sample: first frees (trace continues live)");
                }
            }
            if (holders_listed_freed.fetch_add(1) >= 40) {
                return 0;
            }
            const auto g = [](u64 a) { return static_cast<unsigned long long>(Binding::GameAddressOf(a)); };
            std::string s = fmt::format("Listed holder freed: holder {:x} (view {:x} gpu buffer {:x}) group {:x} index {}/{} inner {:x} inner+40 {:x} caller {:x} stack",
                                        holder, R<u64>(holder + offsetof(ViewHolder, view)), R<u64>(holder + offsetof(ViewHolder, gpu_buffer)), group, i, n, inner, R<u32>(inner + offsetof(InstanceBuffer, marks)), g(ret));
            u32 found = 0;
            for (u64 a = rsp; a < rsp + 0x600 && found < 14; a += 8) {
                const u64 v = R<u64>(a);
                if (Binding::IsGameCode(v)) {
                    s += fmt::format(" {:x}", g(v));
                    ++found;
                }
            }
            s += " | sources";
            const u64 src = R<u64>(inner + offsetof(InstanceBuffer, sources));
            const u32 sn = R<u32>(inner + offsetof(InstanceBuffer, source_count));
            for (u32 k = 0; k < sn && k < 16 && Plausible(src); ++k) {
                const u64 e = src + sizeof(MeshInstance) * k;
                const u64 p = R<u64>(e);
                const u32 fl = R<u32>(e + offsetof(MeshInstance, flags));
                u64 x = 0, buf = 0;
                if ((fl & 0xf00000) == 0x200000 && Plausible(p)) {
                    const u64 at = R<u64>(p + offsetof(DrawItem, preferred_model)) != 0 ? p + offsetof(DrawItem, preferred_model) : p + offsetof(DrawItem, model);
                    x = R<u64>(at);
                    buf = Plausible(x) ? R<u64>(x + offsetof(MeshBuffer, vertex_buffer)) : 0;
                } else if ((fl & 0xf00000) == 0x100000 && Plausible(p)) {
                    x = R<u64>(p);
                    buf = Plausible(x) ? R<u64>(x + offsetof(MeshBuffer, vertex_buffer)) : 0;
                } else {
                    buf = p;
                }
                s += fmt::format(" [{} {:x} fl {:x} x {:x} buf {:x} cached {:x}]", k, p, fl, x, buf, Plausible(buf) ? R<u64>(buf + offsetof(VertexBuffer, owner)) : 0);
            }
#ifdef _WIN32
            {
                void* frames[24];
                const USHORT nf = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
                const u64 mod = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
                s += fmt::format(" | caller host exe+{:x}", ret - mod);
                s += " | host";
                for (USHORT f = 0; f < nf; ++f) {
                    const u64 a = reinterpret_cast<u64>(frames[f]);
                    s += a >= mod && a < mod + 0x10000000 ? fmt::format(" exe+{:x}", a - mod) : fmt::format(" {:x}", a);
                }
            }
#endif
            std::fprintf(stdout, "%s\n", s.c_str());
            std::fflush(stdout);
        }
        ++it;
    }
    return 0;
}
} // namespace

bool DbgViewCheckOn() {
    static const bool on = EnvOne("TLG_VKB_DEAD_VIEW_CHECK");
    return on;
}
bool InstPendingClaimed(u64 inner) {
    return InstClaimOn() && PendingSources(inner) != 0;
}
void DbgInstNote(u64 inner, const char* what) {
    std::lock_guard lock(dbg_groups_lock);
    Note(inner, what, 0);
}
void DbgNoteGroup(u64 inner, u64 group) {
    std::lock_guard lock(dbg_groups_lock);
    dbg_groups[group] = inner;
    // the plan is about to bind this table: a holder freed while listed means the group missed its refresh (InstanceBufferCompute, inner + 0x40 bit 30)
    const u32 n = R<u32>(group + offsetof(InstanceGroup, draw_view_count));
    const u64 arr = R<u64>(group + offsetof(InstanceGroup, draw_views));
    {
        InstTrace& t = Note(inner, "draw (G-buffer plan reads the table)", Plausible(arr) && n != 0 ? R<u64>(arr) : 0);
        const u32 fl = R<u32>(inner + offsetof(InstanceBuffer, marks));
        static std::atomic<u32> behind{0};
        if (t.pub_gen > t.inst_gen && (fl & 0x40000000u) == 0 && PendingSources(inner) == 0 && behind.fetch_add(1) < 20) {
            Dump(inner, t, "GENERATION BEHIND: a published change that no refresh installed and none is pending");
        }
    }
    if (const auto w = dbg_watch.find(group); w != dbg_watch.end()) {
        std::fprintf(stdout, "Watched group drawn: group %llx freed holder %llx table[0] now %llx inner %llx inner+40 %x src0 fl %x\n",
                     static_cast<unsigned long long>(group), static_cast<unsigned long long>(w->second), static_cast<unsigned long long>(Plausible(arr) ? R<u64>(arr) : 0),
                     static_cast<unsigned long long>(inner), R<u32>(inner + offsetof(InstanceBuffer, marks)), R<u32>(R<u64>(inner + offsetof(InstanceBuffer, sources)) + offsetof(MeshInstance, flags)));
        std::fflush(stdout);
        dbg_watch.erase(w);
    }
    for (u32 i = 0; i < n && i < 64 && Plausible(arr); ++i) {
        const auto f = dbg_freed.find(R<u64>(arr + 8ull * i));
        if (f == dbg_freed.end() || stale_tables.fetch_add(1) >= 60) {
            continue;
        }
        std::string s = fmt::format("Stale group table: group {:x} index {}/{} holder {:x} freed at submit {} now {} inner {:x} inner+40 {:x} | sources", group, i, n,
                                    f->first, f->second, Core::Vkb::GraphicsSubmits(), inner, R<u32>(inner + offsetof(InstanceBuffer, marks)));
        const u64 src = R<u64>(inner + offsetof(InstanceBuffer, sources));
        const u32 sn = R<u32>(inner + offsetof(InstanceBuffer, source_count));
        for (u32 k = 0; k < sn && k < 16 && Plausible(src); ++k) {
            s += fmt::format(" [{} {:x} fl {:x}]", k, R<u64>(src + sizeof(MeshInstance) * k), R<u32>(src + sizeof(MeshInstance) * k + offsetof(MeshInstance, flags)));
        }
        std::fprintf(stdout, "%s\n", s.c_str());
        std::fflush(stdout);
        Dump(inner, inst_traces[inner], "STALE TABLE at draw");
    }
}

u64 PS4_SYSV_ABI JustAfter(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Verify("after")) {
        after_engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    JustAfterBody();
    after_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled | 1;
}

u64 PS4_SYSV_ABI Gather(u64 m, u64, u64, u64, u64, u64, u64, u64) {
    if (Verify("gather")) {
        gather_engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    GatherBody(m);
    gather_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled | 1;
}

std::atomic<u64> before_ns{0};
u64 PS4_SYSV_ABI Before(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    // The engine's own body crashes the heaviest save in the G-buffer draws when it runs 1.5 ms late (TLG_TRICO_BEFORE_DELAY_US=1500 while verifying).
    if (Verify("before")) {
        before_engine.fetch_add(1, std::memory_order_relaxed);
        if (const char* d = Core::Diag::Raw("TLG_TRICO_BEFORE_DELAY_US"); d != nullptr) { // debug: engine body after a busy wait
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(std::atoi(d));
            while (std::chrono::steady_clock::now() < until) {
                _mm_pause();
            }
        }
        return 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    BeforeBody(p);
    before_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
                        std::memory_order_relaxed);
    before_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled | 1;
}

u64 PS4_SYSV_ABI AnimPost(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Verify("anim")) {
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
        {"trico_before", reinterpret_cast<u64>(&Before)},
        {"dbg_view_destruct", reinterpret_cast<u64>(&DbgViewDestruct)},
        {"dbg_holder_delete", reinterpret_cast<u64>(&DbgHolderDelete)},
        {"inst_mark", reinterpret_cast<u64>(&InstMark)},
        {"inst_writer_end", reinterpret_cast<u64>(&InstWriterEnd)},
        {"inst_claim", reinterpret_cast<u64>(&InstClaim)},
        {"inst_late_clear", reinterpret_cast<u64>(&InstLateClear)},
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
    out["before"] = {{"ours", before_runs.load()}, {"engine", before_engine.load()}, {"ns", before_ns.load()}};
    out["anim"] = {{"ours", anim_runs.load()}, {"engine", anim_engine.load()}};
    out["gather"] = {{"ours", gather_runs.load()},          {"engine", gather_engine.load()},  {"spear_steps", spear_steps.load()},
                     {"sticks", spear_sticks.load()},       {"rays", spear_rays.load()},       {"mesh_hits", spear_mesh_hits.load()},
                     {"direct_hits", spear_direct_hits.load()}};
    out["verify"] = {{"checks", checks.load()}, {"diffs", diffs.load()}};
    out["inst_refresh"] = {{"claim_on", InstClaimOn()},           {"claims", claims.load()},     {"claims_pending_only", claims_pending_only.load()},
                           {"late_clears_skipped", late_clears_skipped.load()}, {"lost_marks", lost_marks.load()}, {"overlaps", overlaps.load()},
                           {"marks", ev_marks.load()}, {"writer_ends", ev_ends.load()}, {"tests", ev_tests.load()}, {"clears", ev_clears.load()}};
    out["paths"] = {{"springs", springs.load()},  {"springs_active", springs_active.load()}, {"impacts", impacts.load()}, {"clamps", clamps.load()},
                    {"links", links.load()},      {"chains", chains.load()},                 {"snaps", snaps.load()}};
    std::lock_guard lock{diff_mutex};
    out["first_diff"] = first_diff;
    out["check_counts"] = check_counts;
    return out;
}

} // namespace Core::NativePhysicsTrico
