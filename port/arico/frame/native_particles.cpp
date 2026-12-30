// SPDX-License-Identifier: GPL-2.0-or-later
// Particle tasks done by our code. Written from the engine's code as it stands in the game program (asm and decompile side by
// side; no decompiler output copied).

#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <utility>
#include <immintrin.h>
#include <bit>
#include <chrono>
#include <string_view>
#include <nlohmann/json.hpp>

#include "arico/binding/camera.h"
#include "arico/binding/ai.h"
#include "arico/binding/allocator.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/draw_item.h"
#include "arico/binding/events.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_object.h"
#include "arico/binding/game_state.h"
#include "arico/binding/particles.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/ray_probe.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/world.h"
#include "arico/diag/native_c_path.h"
#include "arico/diag/switch_reader.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/object_functions.h"
#include "arico/frame/native_particles.h"

namespace Core::NativeParticles {
using namespace Core::Binding;
using namespace Core::NativeGuest;
namespace {

float FrameTime() {
    return R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
}

std::atomic<u64> sim_runs[2]{}, sim_listed[2]{}, sim_emitters[2]{}, sim_finished[2]{};

/// A name's reference count (name table + 0x10).
void NameRef(u32 id) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_add(1);
}

/// An emitter that finished: the "finished" event (vtable EmitterFinishedEventFunctions; + 0xc the event name EmitterFinishedEvent, + 0x10 the emitter's name, + 0x14
/// name 0) posted to the event queue (App + 0xd0), made with the default allocator as the engine does (the thread's allocator slot is left
/// at the default when it was empty); then the emitter is stopped.
void PostFinished(u64 e) {
    const u32 event_name = R<u32>(Global(At::EmitterFinishedEvent));
    NameRef(event_name);
    const u32 emitter_name = R<u32>(e + offsetof(SceneNode, name));
    NameRef(emitter_name);
    NameRef(0);
    const u64 queue = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, event_manager));
    const u64 tcb = GuestTcb();
    const u64 fallback = R<u64>(Global(At::Allocators));
    u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
    if (saved == 0) {
        W<u64>(ThreadAllocatorPlace(tcb), fallback);
        saved = fallback;
    }
    W<u64>(ThreadAllocatorPlace(tcb), fallback);
    const u64 ev = CallA(At::OperatorNew, u64{sizeof(GameMessage)}); // operator new
    W<u32>(ev + offsetof(GameMessage, references), 0);
    NameRef(event_name);
    W<u32>(ev + offsetof(GameMessage, name), event_name);
    NameRef(emitter_name);
    W<u32>(ev + offsetof(GameMessage, object_name), emitter_name);
    NameRef(0);
    W<u32>(ev + offsetof(GameMessage, argument_name), 0);
    W<u64>(ev, Global(At::EmitterFinishedEventFunctions));
    CallA(At::SendEvent, queue, ev);
    if (const u32 refs = R<u32>(ev + offsetof(GameMessage, references)); refs == 0 || refs == 0xdeadc0deu) {
        VcallVoid(ev, offsetof(ObjectFunctions, destroy_and_free)); // nobody kept it
    }
    W<u64>(ThreadAllocatorPlace(tcb), saved);
    CallA(At::SetEmitterState, e, u64{1});
    NameUnref(emitter_name);
    NameUnref(event_name);
}

// ===== The emitter update (A17 rest): ours, from the engine's asm (its own function); no FMA in the engine, so none here =====
#pragma clang fp contract(off)
std::atomic<u64> en_runs{0}, en_spawned{0};
float Gf(u64 address) {
    return R<float>(Global(address));
}
struct EnParticleView {
    static u64 At(u64 n, s32 i) {
        return R<u64>(n + offsetof(ParticleSystem, particles)) + sizeof(Particle) * static_cast<u64>(static_cast<s64>(i));
    }
};
/// Segment 1: ages. Flags 3 (looping): every live particle ages (none dies here); stopped (+ 0x32c bit 2): all go to the free list.
/// Otherwise each ages, runs the node hook, and leaves the live list when its age is not in (floor, lifetime).
void EnAge(u64 n, u64 e, float dt) {
    const u32 f = R<u32>(e + offsetof(Emitter, flags));
    const u32 stop = (R<u32>(e + offsetof(Emitter, state)) >> 2) & 1;
    if ((f & 3) == 3) {
        s32 i = R<s32>(n + offsetof(ParticleSystem, first_live));
        if (stop == 0) {
            for (; i >= 0; i = R<s32>(EnParticleView::At(n, i) + offsetof(Particle, next))) {
                const u64 p = EnParticleView::At(n, i);
                W<float>(p + offsetof(Particle, age), dt + R<float>(p + offsetof(Particle, age)));
            }
            return;
        }
        W<s32>(n + offsetof(ParticleSystem, first_live), -1);
        if (i >= 0) {
            // the list is pushed onto the free list one by one (the head first)
            s32 next = R<s32>(EnParticleView::At(n, i) + offsetof(Particle, next));
            W<s32>(EnParticleView::At(n, i) + offsetof(Particle, next), R<s32>(n + offsetof(ParticleSystem, first_free)));
            W<s32>(n + offsetof(ParticleSystem, first_free), i);
            s32 prev = i;
            while (next >= 0) {
                const s32 cur = next;
                next = R<s32>(EnParticleView::At(n, cur) + offsetof(Particle, next));
                W<s32>(EnParticleView::At(n, cur) + offsetof(Particle, next), prev);
                prev = cur;
                W<s32>(n + offsetof(ParticleSystem, first_free), cur);
            }
        }
        W<u32>(n + offsetof(ParticleSystem, alive_count), 0);
        return;
    }
    u64 prev = 0;
    for (s32 i = R<s32>(n + offsetof(ParticleSystem, first_live)); i >= 0;) {
        const u64 p = EnParticleView::At(n, i);
        const float age = dt + R<float>(p + offsetof(Particle, age));
        const s32 next = R<s32>(p + offsetof(Particle, next));
        W<float>(p + offsetof(Particle, age), age);
        if (const u64 hook = R<u64>(n + offsetof(ParticleSystem, batch_holder)); hook != 0) {
            CallA(At::CallEmitterHook, hook, e); // (two arguments: the hook object and the emitter)
        }
        if (age > Gf(At::Number0_18) && age < R<float>(p + offsetof(Particle, lifetime))) {
            prev = p;
        } else {
            if (prev != 0) {
                W<s32>(prev + offsetof(Particle, next), next);
            } else {
                W<s32>(n + offsetof(ParticleSystem, first_live), next);
            }
            W<s32>(p + offsetof(Particle, next), R<s32>(n + offsetof(ParticleSystem, first_free)));
            W<s32>(n + offsetof(ParticleSystem, first_free), i);
            W<u32>(n + offsetof(ParticleSystem, alive_count), R<u32>(n + offsetof(ParticleSystem, alive_count)) - 1);
        }
        i = next;
    }
}
/// Segment 2: how many particles to spawn this step (0 = none).
u32 EnSpawnCount(u64 n, u64 e, float dt) {
    const u32 f = R<u32>(e + offsetof(Emitter, flags));
    const u32 g = R<u32>(e + offsetof(Emitter, state));
    const u32 stop = (g >> 2) & 1;
    if ((f & 2) == 0) {
        if (stop != 0) {
            return 0;
        }
        const float t = dt + R<float>(n + offsetof(ParticleSystem, time));
        if ((f & 1) == 0 && (!(t > 0.f) || t >= R<float>(n + offsetof(ParticleSystem, duration)))) { // (flag bit 0: no time window)
            return 0;
        }
        const float rate = R<float>(e + offsetof(Emitter, rate));
        const float x = rate * std::fabs(dt) + R<float>(n + offsetof(ParticleSystem, spawn_rest));
        const float y = (f & 0x100) != 0 ? rate + Gf(At::Number0_5_14) : x;
        const u32 room = R<u32>(n + offsetof(ParticleSystem, capacity)) - R<u32>(n + offsetof(ParticleSystem, alive_count));
        u32 cnt = static_cast<u32>(static_cast<s32>(y));
        cnt = cnt < room ? cnt : room;
        W<float>(n + offsetof(ParticleSystem, spawn_rest), x - static_cast<float>(static_cast<u64>(cnt)));
        W<float>(n + offsetof(ParticleSystem, time), t);
        return cnt;
    }
    const float b8 = R<float>(n + offsetof(ParticleSystem, time));
    if (b8 != 0.f && !std::isnan(b8)) { // ucomiss + jne: unordered falls through
        return 0;
    }
    W<u32>(n + offsetof(ParticleSystem, spawn_rest), 0);
    W<u32>(n + offsetof(ParticleSystem, time), 0x3f800000u);
    return static_cast<u32>(static_cast<s64>(R<float>(e + offsetof(Emitter, rate)) + Gf(At::Number0_5_14)));
}
float EnRand() { // (float)(s32)rand()
    return static_cast<float>(static_cast<s32>(CallA(At::LibRandom)));
}
float EnFsin(float x, u32 quarter) { // the C library's _FSin: quarter 0 = sin, 1 = cos
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(At::LibQuarterSine))(x, quarter, 0);
}
/// rsqrtss + one Newton step as the engine writes it: r = (y y len - 3) (y * -0.5), y = rsqrt(len).
float EnRsqrt(float len) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len)));
    return (y * y * len + Gf(At::NumberMinus3_23)) * (y * Gf(At::NumberMinus0_5_24));
}
struct EnV4 {
    float x, y, z, w;
};
/// A new particle's local position by the shape's kind (shape + 0x24; centre + 0x28..0x30, size + 0x7c..0x88):
/// 0 the centre, 1 a ball (radius + 0x7c, random direction by two angles), 2 a square patch (half side + 0x88) across the normal
/// (+ 0x7c..0x84), 3 a point on the segment centre .. centre + (+ 0x7c..0x84), 4 a box (half extents + 0x7c..0x84).
void EnShapePoint(u64 sh, u32 kind, float& lx, float& ly, float& lz) {
    const float cx = R<float>(sh + offsetof(SpawnShape, centre[0])), cy = R<float>(sh + offsetof(SpawnShape, centre[1])), cz = R<float>(sh + offsetof(SpawnShape, centre[2]));
    const float c30 = Gf(At::Number9_31323EMinus10_4), c29 = Gf(At::Number1_86265EMinus09), minus1 = Gf(At::NumberMinus1_12);
    switch (kind) {
    case 1: {
        const float rad = EnRand() * (c30 * R<float>(sh + offsetof(SpawnShape, extents[0])));
        const float theta = EnRand() * Gf(At::Number5_85167EMinus09);
        const float phi = EnRand() * Gf(At::Number2_92584EMinus09) + Gf(At::NumberMinus1_5708);
        const float st = EnFsin(theta, 0), ct = EnFsin(theta, 1), sp = EnFsin(phi, 0), cp = EnFsin(phi, 1);
        lx = (rad * ct) * cp + cx;
        ly = (rad * st) * cp + cy;
        lz = rad * sp + cz;
        return;
    }
    case 2: {
        const float nx = R<float>(sh + offsetof(SpawnShape, extents[0])), ny = R<float>(sh + offsetof(SpawnShape, extents[1])), nz = R<float>(sh + offsetof(SpawnShape, extents[2]));
        const float ax = std::fabs(nx), ay = 0.f < ny ? ny : -ny, az = 0.f < nz ? nz : -nz;
        float ux, uy, uz; // a unit vector across the normal, picked by its largest component
        if (ay > ax && ay > az) {
            const float r = EnRsqrt(ny * ny + nx * nx);
            ux = r * ny, uy = -(nx * r), uz = 0.f;
        } else if (az > ax && az > ay) {
            const float r = EnRsqrt(nz * nz + ny * ny);
            ux = 0.f, uy = r * nz, uz = -(ny * r);
        } else {
            const float l2 = nz * nz + nx * nx;
            const float r = l2 + Gf(At::NumberMinus1EMinus10_7) > 0.f ? EnRsqrt(l2) : 0.f;
            ux = -(nz * r), uy = 0.f, uz = r * nx;
        }
        const float vx = uy * nz - uz * ny, vy = uz * nx - ux * nz, vz = ux * ny - uy * nx;
        const float half = R<float>(sh + offsetof(SpawnShape, extents[3]));
        const float a = (EnRand() * c29 + minus1) * half;
        const float b = (EnRand() * c29 + minus1) * half;
        lx = (a * ux + cx) + b * vx;
        ly = (a * uy + cy) + b * vy;
        lz = (a * uz + cz) + b * vz;
        return;
    }
    case 3: {
        const float t = EnRand() * c30;
        lx = t * R<float>(sh + offsetof(SpawnShape, extents[0])) + cx;
        ly = t * R<float>(sh + offsetof(SpawnShape, extents[1])) + cy;
        lz = t * R<float>(sh + offsetof(SpawnShape, extents[2])) + cz;
        return;
    }
    case 4: {
        const float ex = R<float>(sh + offsetof(SpawnShape, extents[0])), ey = R<float>(sh + offsetof(SpawnShape, extents[1])), ez = R<float>(sh + offsetof(SpawnShape, extents[2]));
        const float r1 = EnRand(), r2 = EnRand(), r3 = EnRand();
        lx = (r1 * c29 + minus1) * ex + cx;
        ly = (r2 * c29 + minus1) * ey + cy;
        lz = (r3 * c29 + minus1) * ez + cz;
        return;
    }
    default:
        lx = cx, ly = cy, lz = cz;
        return;
    }
}
/// One particle: taken from the free list, placed by its shape through the emitter matrix, given a life, rotation, velocity (the shape's
/// direction in a cone, spun around itself), spin, size, colour and its previous position one 1/60 s step back. Returns false when no
/// particle was made (its start age is out of [floor, life]).
bool EnSpawnPoint(u64 n, u64 e, u64 shape0, u32 kind, float t0, u32 posmask_dt) {
    const float c = Gf(At::Number9_31323EMinus10_4); // 2^-30
    const float life = (R<float>(e + offsetof(Emitter, life_range)) * c) * EnRand() + R<float>(e + offsetof(Emitter, life));
    const float age = (posmask_dt != 0 ? 0.f : life) + t0;
    if (!(age >= Gf(At::Number0_18)) || age > life) {
        return false;
    }
    const s32 idx = R<s32>(n + offsetof(ParticleSystem, first_free));
    const u64 base = R<u64>(n + offsetof(ParticleSystem, particles));
    const u64 p = base + sizeof(Particle) * static_cast<u64>(static_cast<s64>(idx));
    W<s32>(n + offsetof(ParticleSystem, first_free), R<s32>(p + offsetof(Particle, next)));
    W<s32>(p + offsetof(Particle, next), R<s32>(n + offsetof(ParticleSystem, first_live)));
    W<s32>(n + offsetof(ParticleSystem, first_live), idx);
    W<u32>(n + offsetof(ParticleSystem, alive_count), R<u32>(n + offsetof(ParticleSystem, alive_count)) + 1);
    float lx, ly, lz;
    EnShapePoint(shape0, kind, lx, ly, lz);
    W<float>(p + offsetof(Particle, age), age);
    W<float>(p + offsetof(Particle, lifetime), life);
    const auto M = [e](u32 o) { return R<float>(e + o); };
    const float wx = kind == 2 ? (lx * M(offsetof(SceneNode, local_to_world)) + M(offsetof(SceneNode, local_to_world[0xc]))) + (ly * M(offsetof(SceneNode, local_to_world[4])) + lz * M(offsetof(SceneNode, local_to_world[8]))) // (kind 2 adds in its own order)
                               : ((ly * M(offsetof(SceneNode, local_to_world[4])) + lx * M(offsetof(SceneNode, local_to_world))) + lz * M(offsetof(SceneNode, local_to_world[8]))) + M(offsetof(SceneNode, local_to_world[0xc]));
    const float wy = ((ly * M(offsetof(SceneNode, local_to_world[5])) + lx * M(offsetof(SceneNode, local_to_world[1]))) + lz * M(offsetof(SceneNode, local_to_world[9]))) + M(offsetof(SceneNode, local_to_world[0xd]));
    const float wz = ((ly * M(offsetof(SceneNode, local_to_world[6])) + lx * M(offsetof(SceneNode, local_to_world[2]))) + lz * M(offsetof(SceneNode, local_to_world[0xa]))) + M(offsetof(SceneNode, local_to_world[0xe]));
    const u64 sh = R<u64>(e + offsetof(Emitter, shape));
    float rot = ((c * R<float>(sh + offsetof(SpawnShape, rotation_range))) * EnRand() + R<float>(sh + offsetof(SpawnShape, rotation))) * Gf(At::Number0_0174533_4);
    const bool odd = (idx & 1) != 0;
    const bool mirror = (R<u32>(e + offsetof(Emitter, flags)) & 0x10) != 0;
    if (odd && mirror) {
        rot = -rot;
    }
    W<float>(p + offsetof(Particle, position[0]), wx);
    W<float>(p + offsetof(Particle, position[1]), wy);
    W<float>(p + offsetof(Particle, position[2]), wz);
    W<float>(p + offsetof(Particle, position[3]), rot);
    const u64 s3 = R<u64>(e + offsetof(Emitter, shape));
    const float dx = R<float>(s3 + offsetof(SpawnShape, direction[0])), dy = R<float>(s3 + offsetof(SpawnShape, direction[1])), dz = R<float>(s3 + offsetof(SpawnShape, direction[2]));
    alignas(16) EnV4 v{dx, dy, dz, 0.f};
    float vx = dx, vy = dy, vz = dz;
    const float len2 = (dy * dy + dx * dx) + dz * dz;
    const float cone = R<float>(s3 + offsetof(SpawnShape, cone_range));
    if (len2 > Gf(At::Number1EMinus10_6) && !(Gf(At::Number1EMinus05_27) >= cone)) {
        const float base_angle = R<float>(s3 + offsetof(SpawnShape, cone_angle));
        const bool big_y = std::fabs(dy) > Gf(At::Number1EMinus05_27);
        const float a0 = big_y ? -dy : dx;
        const float a2 = big_y ? dz : 0.f;
        const float a1 = big_y ? 0.f : -dz;
        const float r = EnRsqrt((a2 * a2 + a0 * a0) + a1 * a1);
        const float ax = r * a1, ay = r * a2, az = r * a0; // xmm0 / xmm1 / xmm2 of QuaternionFromAxisAngle (as the engine passes them)
        const float angle = (cone * c) * EnRand() + base_angle;
        alignas(16) float q[4];
        alignas(16) EnV4 out{};
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float)>(Global(At::QuaternionFromAxisAngle))(reinterpret_cast<u64>(q), ax, ay, az, angle);
        CallA(At::RotateVector, reinterpret_cast<u64>(&out), reinterpret_cast<u64>(&v), reinterpret_cast<u64>(q));
        v = out;
        const float spin_angle = EnRand() * Gf(At::Number3_35276EMinus07);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float)>(Global(At::QuaternionFromAxisAngle))(reinterpret_cast<u64>(q), dx, dy, dz, spin_angle);
        alignas(16) EnV4 out2{};
        CallA(At::RotateVector, reinterpret_cast<u64>(&out2), reinterpret_cast<u64>(&v), reinterpret_cast<u64>(q));
        v = out2;
        const float rn = EnRsqrt((v.y * v.y + v.x * v.x) + v.z * v.z);
        v.x = rn * v.x;
        v.y = rn * v.y;
        v.z = rn * v.z;
        vx = v.x, vy = v.y, vz = v.z;
    }
    const float speed = (c * R<float>(s3 + offsetof(SpawnShape, speed_range))) * EnRand() + R<float>(s3 + offsetof(SpawnShape, speed));
    v.x = speed * vx;
    v.y = speed * vy;
    v.z = speed * vz;
    if ((R<u8>(e + offsetof(Emitter, flags)) & 0x80) != 0) {
        const float x = v.x, y = v.y, z = v.z;
        v.x = (y * M(offsetof(SceneNode, local_to_world[4])) + x * M(offsetof(SceneNode, local_to_world))) + z * M(offsetof(SceneNode, local_to_world[8]));
        v.y = (y * M(offsetof(SceneNode, local_to_world[5])) + x * M(offsetof(SceneNode, local_to_world[1]))) + z * M(offsetof(SceneNode, local_to_world[9]));
        v.z = (y * M(offsetof(SceneNode, local_to_world[6])) + x * M(offsetof(SceneNode, local_to_world[2]))) + z * M(offsetof(SceneNode, local_to_world[0xa]));
        v.w = 1.f;
    }
    float spin = ((c * R<float>(s3 + offsetof(SpawnShape, spin_range))) * EnRand() + R<float>(s3 + offsetof(SpawnShape, spin))) * Gf(At::Number0_0174533_4);
    if (odd && mirror) {
        spin = -spin;
    }
    v.w = spin;
    std::memcpy(reinterpret_cast<void*>(p + offsetof(Particle, velocity)), &v, 16);
    const u64 s4 = R<u64>(e + offsetof(Emitter, shape));
    const float size_rng = c * R<float>(s4 + offsetof(SpawnShape, size_range));
    const float size = (EnRand() * size_rng + R<float>(s4 + offsetof(SpawnShape, size))) * Gf(At::Number0_5_14);
    W<float>(p + offsetof(Particle, size), size);
    const u64 s5 = R<u64>(e + offsetof(Emitter, shape));
    const float k = EnRand() * c;
    const u32 rgba = R<u32>(s5 + offsetof(SpawnShape, colour));
    const auto ch = [k](u32 b) { return static_cast<u64>(static_cast<u8>(static_cast<s32>(static_cast<float>(static_cast<s32>(b)) * k))); };
    const u64 colour = ch(rgba & 0xff) | (ch((rgba >> 8) & 0xff) << 8) | (ch((rgba >> 16) & 0xff) << 16) | (ch(rgba >> 24) << 24) |
                       0x3f80000000000000ull;
    W<u64>(p + offsetof(Particle, colour), colour);
    const float g = Gf(At::Number0_0166667_2); // 1/60
    W<float>(p + offsetof(Particle, previous_position[0]), R<float>(p + offsetof(Particle, position[0])) - g * R<float>(p + offsetof(Particle, velocity[0])));
    W<float>(p + offsetof(Particle, previous_position[1]), R<float>(p + offsetof(Particle, position[1])) - g * R<float>(p + offsetof(Particle, velocity[1])));
    W<float>(p + offsetof(Particle, previous_position[2]), R<float>(p + offsetof(Particle, position[2])) - g * R<float>(p + offsetof(Particle, velocity[2])));
    W<u32>(p + offsetof(Particle, previous_position[3]), R<u32>(p + offsetof(Particle, position[3])));
    CallA(At::ApplyTurbulence, R<u64>(n + offsetof(ParticleSystem, turbulence)), static_cast<u64>(static_cast<s64>(idx)), e);
    if (const u64 frames = R<u64>(n + offsetof(ParticleSystem, frame_picks)); frames != 0) {
        const u64 s6 = R<u64>(e + offsetof(Emitter, frame_sheet));
        W<u16>(frames + sizeof(FramePick) * static_cast<u64>(idx), static_cast<u16>(static_cast<u32>(CallA(At::LibRandom)) % R<u32>(s6 + offsetof(FrameSheet, first_count))));
        W<u16>(frames + sizeof(FramePick) * static_cast<u64>(idx) + offsetof(FramePick, second), static_cast<u16>(static_cast<u32>(CallA(At::LibRandom)) % R<u32>(s6 + offsetof(FrameSheet, second_count))));
    }
    return true;
}
/// The spawn step: the emitter's chance (e + 0x250, clamped to [0, 1]; 0.99998 or more = all) thins the count; then each particle comes
/// from the shape (kinds 0-4; no shape or another kind: the engine's SpawnParticles), spread over this step's time.
void EnSpawn(u64 n, u64 e, float dt, u32 cnt) {
    const float p = R<float>(e + offsetof(Emitter, spawn_chance));
    float chance = 0.f;
    if (!(0.f > p)) {
        chance = p < Gf(At::Number1_30) ? p : Gf(At::Number1_30);
    }
    if (!(Gf(At::Number0_99999_3) <= chance)) {
        u32 k = 0;
        for (u32 i = 0; i < cnt; ++i) {
            if (!(EnRand() * Gf(At::Number9_31323EMinus10_4) > chance)) {
                ++k;
            }
        }
        cnt = k;
        if (cnt == 0) {
            return;
        }
    }
    const u64 shape = R<u64>(e + offsetof(Emitter, shape));
    const u32 kind = shape != 0 ? R<u32>(shape + offsetof(SpawnShape, kind)) : 5;
    if (shape == 0 || kind > 4) {
        CallA(At::SpawnParticles, dt, n, e, u64{cnt});
        return;
    }
    float spread = 0.f, t0 = 0.f;
    if ((R<u32>(e + offsetof(Emitter, flags)) & 2) == 0) {
        t0 = dt;
        spread = dt / static_cast<float>(static_cast<u64>(cnt));
    }
    const u32 mask = 0.f < dt ? 1u : 0u;
    do {
        if (R<s32>(n + offsetof(ParticleSystem, first_free)) < 0) {
            break;
        }
        --cnt;
        if (EnSpawnPoint(n, e, shape, kind, t0, mask)) {
            en_spawned.fetch_add(1, std::memory_order_relaxed);
        }
        t0 = t0 - spread;
    } while (cnt != 0);
}
float EnDist(float d2) { // d2 * rsqrt(d2) with one Newton step in the engine's order; 0 for d2 == 0
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(d2)));
    const float t = (y * y) * d2 + Gf(At::NumberMinus3_23);
    const float r = t * ((y * Gf(At::NumberMinus0_5_24)) * d2);
    return d2 == 0.f ? 0.f : r;
}
/// The force fields' push at the emitter (app + 0x108 field list, + 0x2b0 / count + 0x2b8): each active field (+ 0x28 object, + 0x24 bit 0)
/// pushes with its strength (+ 0x40..+ 0x48, in its frame) faded over its edge (+ 0x60 inner radius, + 0x64 width) by the emitter's distance.
void EnFields(u64 e, float& gx, float& gy, float& gz) {
    const u64 list = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    const u32 count = R<u32>(list + offsetof(World, force_fields.count));
    if (count == 0) {
        gx = 0.f + gx, gy = 0.f + gy, gz = 0.f + gz; // (the engine adds its zero lanes)
        return;
    }
    float ax = 0.f, ay = 0.f, az = 0.f;
    for (u32 i = 0; i < count; ++i) {
        const u64 a = R<u64>(R<u64>(list + offsetof(World, force_fields.data)) + 8ull * i);
        const u64 f = R<u64>(a + offsetof(ForceFieldComponent, object));
        float fx = R<float>(Global(At::DefaultForceX)), fy = R<float>(Global(At::DefaultForceY)), fz = R<float>(Global(At::DefaultForceZ));
        if (f != 0 && (R<u8>(f + offsetof(SceneNode, state_flags)) & 1) != 0) {
            const float ex = R<float>(e + offsetof(SceneNode, position[0])), ey = R<float>(e + offsetof(SceneNode, position[1])), ez = R<float>(e + offsetof(SceneNode, position[2]));
            const auto F = [f](u32 o) { return R<float>(f + o); };
            const float px = ((ey * F(offsetof(SceneNode, world_to_local[4])) + ex * F(offsetof(SceneNode, world_to_local[0]))) + ez * F(offsetof(SceneNode, world_to_local[8]))) + F(offsetof(SceneNode, world_to_local[12]));
            const float py = ((ey * F(offsetof(SceneNode, world_to_local[5])) + ex * F(offsetof(SceneNode, world_to_local[1]))) + ez * F(offsetof(SceneNode, world_to_local[9]))) + F(offsetof(SceneNode, world_to_local[13]));
            const float pz = ((ey * F(offsetof(SceneNode, world_to_local[6])) + ex * F(offsetof(SceneNode, world_to_local[2]))) + ez * F(offsetof(SceneNode, world_to_local[10]))) + F(offsetof(SceneNode, world_to_local[14]));
            const float dx = px - R<float>(a + offsetof(ForceFieldComponent, centre[0])), dz = pz - R<float>(a + offsetof(ForceFieldComponent, centre[2])), dy = py - R<float>(a + offsetof(ForceFieldComponent, centre[1]));
            const float dist = EnDist((dx * dx + dz * dz) + dy * dy);
            const float inner = R<float>(a + offsetof(ForceFieldComponent, inner_radius)), width = R<float>(a + offsetof(ForceFieldComponent, edge_width));
            if (!(dist >= width + inner)) {
                const float w = width > Gf(At::Number1EMinus05_27) ? width : Gf(At::Number1EMinus05_27);
                const float k = (dist - inner) / w;
                const float m = k < Gf(At::Number1_30) ? k : Gf(At::Number1_30);
                const float s = k < 0.f ? Gf(At::Number1_30) : Gf(At::Number1_30) - m;
                const float lx = s * R<float>(a + offsetof(ForceFieldComponent, strength[0])), ly = s * R<float>(a + offsetof(ForceFieldComponent, strength[1])), lz = s * R<float>(a + offsetof(ForceFieldComponent, strength[2]));
                fx = (ly * F(offsetof(SceneNode, local_to_world[4])) + lx * F(offsetof(SceneNode, local_to_world))) + lz * F(offsetof(SceneNode, local_to_world[8]));
                fy = (ly * F(offsetof(SceneNode, local_to_world[5])) + lx * F(offsetof(SceneNode, local_to_world[1]))) + lz * F(offsetof(SceneNode, local_to_world[9]));
                fz = (ly * F(offsetof(SceneNode, local_to_world[6])) + lx * F(offsetof(SceneNode, local_to_world[2]))) + lz * F(offsetof(SceneNode, local_to_world[0xa]));
            }
        }
        ax = fx + ax, ay = fy + ay, az = fz + az;
    }
    gx = ax + gx, gy = ay + gy, gz = az + gz;
}
/// The live particles move: half-step velocity into the position (and the spin into the rotation), velocity += gravity dt, speed capped
/// (e + 0x258) and damped (e + 0x25c); the previous position (+ 0x10) keeps the old one.
void EnMove(u64 n, u64 e, float dt) {
    float gx = 0.f, gy = 0.f, gz = 0.f;
    if (const u64 sh = R<u64>(e + offsetof(Emitter, shape)); sh != 0) {
        gx = R<float>(sh + offsetof(SpawnShape, gravity[0])), gy = R<float>(sh + offsetof(SpawnShape, gravity[1])), gz = R<float>(sh + offsetof(SpawnShape, gravity[2]));
    }
    if ((R<u32>(e + offsetof(Emitter, flags)) & 0x200) != 0) {
        EnFields(e, gx, gy, gz);
    }
    const float ax = gx * dt, ay = gy * dt, az = gz * dt;
    const float half = Gf(At::Number0_5_14);
    const float hx = ax * half, hy = ay * half, hz = az * half;
    for (s32 i = R<s32>(n + offsetof(ParticleSystem, first_live)); i >= 0;) {
        const u64 p = R<u64>(n + offsetof(ParticleSystem, particles)) + sizeof(Particle) * static_cast<u64>(static_cast<s64>(i));
        const float vx = R<float>(p + offsetof(Particle, velocity[0])), vy = R<float>(p + offsetof(Particle, velocity[1])), vz = R<float>(p + offsetof(Particle, velocity[2])), spin = R<float>(p + offsetof(Particle, velocity[3]));
        const float mid[4] = {vx + hx, vy + hy, vz + hz, spin};
        float cur[4];
        std::memcpy(cur, reinterpret_cast<const void*>(p), 16);
        std::memcpy(reinterpret_cast<void*>(p + offsetof(Particle, previous_position)), cur, 16);
        for (u32 k = 0; k < 4; ++k) {
            cur[k] = dt * mid[k] + cur[k];
        }
        std::memcpy(reinterpret_cast<void*>(p), cur, 16);
        float nx = vx + ax, ny = vy + ay, nz = vz + az;
        W<float>(p + offsetof(Particle, velocity[0]), nx);
        W<float>(p + offsetof(Particle, velocity[1]), ny);
        W<float>(p + offsetof(Particle, velocity[2]), nz);
        const float spd = EnDist((ny * ny + nx * nx) + nz * nz);
        const float cap = R<float>(e + offsetof(Emitter, max_speed));
        if (spd > cap) {
            const float k = cap / spd;
            nx = k * nx, ny = k * ny, nz = k * nz;
            W<float>(p + offsetof(Particle, velocity[0]), nx);
            W<float>(p + offsetof(Particle, velocity[1]), ny);
            W<float>(p + offsetof(Particle, velocity[2]), nz);
        }
        const float damp = R<float>(e + offsetof(Emitter, damping));
        W<float>(p + offsetof(Particle, velocity[0]), nx * damp);
        W<float>(p + offsetof(Particle, velocity[1]), ny * damp);
        W<float>(p + offsetof(Particle, velocity[2]), nz * damp);
        i = R<s32>(p + offsetof(Particle, next));
    }
}
float EnSin(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(At::LibQuarterSine))(x, 0, 0);
}
/// Turbulence ([n + 0x48], 0x70 bytes per particle): two sine sets of the age move each particle by the change of their sum.
void EnTurbulence(u64 n, u64 e) {
    const u64 t = R<u64>(n + offsetof(ParticleSystem, turbulence));
    if (t == 0) {
        return;
    }
    const u64 nn = R<u64>(e + offsetof(Emitter, system));
    for (s32 i = R<s32>(nn + offsetof(ParticleSystem, first_live)); i >= 0;) {
        const u64 p = R<u64>(nn + offsetof(ParticleSystem, particles)) + sizeof(Particle) * static_cast<u64>(static_cast<s64>(i));
        const u64 r = R<u64>(n + offsetof(ParticleSystem, turbulence)) + sizeof(TurbulenceState) * static_cast<u64>(static_cast<s64>(i));
        const auto F = [r](u32 o) { return R<float>(r + o); };
        const float age = R<float>(p + offsetof(Particle, age));
        const float s0 = EnSin((age + F(offsetof(TurbulenceState, first_phase[0]))) * F(offsetof(TurbulenceState, first_rate[0]))), s1 = EnSin((age + F(offsetof(TurbulenceState, first_phase[1]))) * F(offsetof(TurbulenceState, first_rate[1]))), s2 = EnSin((age + F(offsetof(TurbulenceState, first_phase[2]))) * F(offsetof(TurbulenceState, first_rate[2])));
        EnSin(F(offsetof(TurbulenceState, first_rate[3])));
        const float x1 = s0 * F(offsetof(TurbulenceState, first_amount[0])), y1 = s1 * F(offsetof(TurbulenceState, first_amount[1])), z1 = s2 * F(offsetof(TurbulenceState, first_amount[2]));
        const float t0 = EnSin((age + F(offsetof(TurbulenceState, second_phase[0]))) * F(offsetof(TurbulenceState, second_rate[0]))), t1 = EnSin((age + F(offsetof(TurbulenceState, second_phase[1]))) * F(offsetof(TurbulenceState, second_rate[1]))), t2 = EnSin((age + F(offsetof(TurbulenceState, second_phase[2]))) * F(offsetof(TurbulenceState, second_rate[2])));
        EnSin(F(offsetof(TurbulenceState, second_rate[3])));
        const float nx = t0 * F(offsetof(TurbulenceState, second_amount[0])) + x1, ny = t1 * F(offsetof(TurbulenceState, second_amount[1])) + y1, nz = t2 * F(offsetof(TurbulenceState, second_amount[2])) + z1;
        W<float>(p + offsetof(Particle, position[0]), (nx - F(offsetof(TurbulenceState, offset[0]))) + R<float>(p + offsetof(Particle, position[0])));
        W<float>(p + offsetof(Particle, position[1]), (ny - F(offsetof(TurbulenceState, offset[1]))) + R<float>(p + offsetof(Particle, position[1])));
        W<float>(p + offsetof(Particle, position[2]), (nz - F(offsetof(TurbulenceState, offset[2]))) + R<float>(p + offsetof(Particle, position[2])));
        W<float>(r + offsetof(TurbulenceState, offset[0]), nx);
        W<float>(r + offsetof(TurbulenceState, offset[1]), ny);
        W<float>(r + offsetof(TurbulenceState, offset[2]), nz);
        W<u32>(r + offsetof(TurbulenceState, offset[3]), 0);
        i = R<s32>(p + offsetof(Particle, next));
    }
}
/// Sub-emitter births: live particles picked by the child's chance (e + 0x308, + 0x2c) are copied (position twice, + 0xa0 the particle) into
/// [n + 0x60] (0xb0 each, up to n + 0x80); a non-empty batch is queued for the effect system ([app + 0xb0] + 0x388, under its lock).
void EnSubEmitters(u64 n, u64 e) {
    const u64 child = R<u64>(e + offsetof(Emitter, collision_part));
    if (R<u32>(n + offsetof(ParticleSystem, collision_probe_capacity)) == 0 || R<u64>(n + offsetof(ParticleSystem, collision_probes)) == 0 || (R<u8>(child + offsetof(CollisionPart, active_bits)) & 1) == 0) {
        return;
    }
    const u64 nn = R<u64>(e + offsetof(Emitter, system));
    const float v = R<float>(child + offsetof(CollisionPart, chance));
    float chance = 0.f;
    if (!(0.f > v)) {
        chance = v < Gf(At::Number1_30) ? v : 1.f;
    }
    s32 i = R<s32>(nn + offsetof(ParticleSystem, first_live));
    if (i < 0) {
        W<u32>(n + offsetof(ParticleSystem, collision_probe_count), 0);
        return;
    }
    u32 k = 0;
    for (; i >= 0;) {
        const u64 p = R<u64>(nn + offsetof(ParticleSystem, particles)) + sizeof(Particle) * static_cast<u64>(static_cast<s64>(i));
        const float r = EnRand() * Gf(At::Number9_31323EMinus10_4);
        if (r < chance) {
            const u64 rec = R<u64>(n + offsetof(ParticleSystem, collision_probes)) + sizeof(RayProbe) * k;
            ++k;
            std::memcpy(reinterpret_cast<void*>(rec), reinterpret_cast<const void*>(p), 16);
            std::memcpy(reinterpret_cast<void*>(R<u64>(n + offsetof(ParticleSystem, collision_probes)) + sizeof(RayProbe) * (k - 1) + offsetof(RayProbe, end)), reinterpret_cast<const void*>(p), 16);
            W<u64>(R<u64>(n + offsetof(ParticleSystem, collision_probes)) + sizeof(RayProbe) * (k - 1) + offsetof(RayProbe, asker), p);
            if (k == R<u32>(n + offsetof(ParticleSystem, collision_probe_capacity))) {
                break;
            }
        }
        i = R<s32>(p + offsetof(Particle, next));
    }
    W<u32>(n + offsetof(ParticleSystem, collision_probe_count), k);
    if (k == 0) {
        return;
    }
    const u64 sys = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, physics_manager));
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(sys + offsetof(PhysicsManager, command_lock.holder)) != self) {
        CallA(At::MutexLock, sys + offsetof(PhysicsManager, command_lock));
        W<u64>(sys + offsetof(PhysicsManager, command_lock.holder), self);
    }
    W<u32>(sys + offsetof(PhysicsManager, command_lock.depth), R<u32>(sys + offsetof(PhysicsManager, command_lock.depth)) + 1);
    const u32 used = R<u32>(sys + offsetof(PhysicsManager, command_bytes)), cap = R<u32>(sys + offsetof(PhysicsManager, command_capacity));
    if (used + u32{sizeof(RayProbeCommand)} < cap) {
        const u64 entry = R<u64>(sys + offsetof(PhysicsManager, command_data)) + used;
        W<u64>(entry, Global(At::RayProbeCommandFunctions));
        W<u64>(entry + offsetof(RayProbeCommand, kind), R<u64>(n + offsetof(ParticleSystem, probe_command_kind)));
        W<u64>(entry, Global(At::DebugRecordFunctions));
        u8 tmp[offsetof(RayProbeCommand, settings) + sizeof(RayProbeCommand::settings) - offsetof(RayProbeCommand, probes)];
        std::memcpy(tmp, reinterpret_cast<const void*>(n + offsetof(ParticleSystem, collision_probes)), sizeof(tmp));
        std::memcpy(reinterpret_cast<void*>(entry + offsetof(RayProbeCommand, probes)), tmp, sizeof(tmp));
        W<u32>(sys + offsetof(PhysicsManager, command_bytes), used + u32{sizeof(RayProbeCommand)});
    }
    W<u32>(sys + offsetof(PhysicsManager, command_lock.depth), R<u32>(sys + offsetof(PhysicsManager, command_lock.depth)) - 1);
    if (R<u32>(sys + offsetof(PhysicsManager, command_lock.depth)) == 0) {
        W<u64>(sys + offsetof(PhysicsManager, command_lock.holder), 0);
        CallA(At::MutexUnlock, sys + offsetof(PhysicsManager, command_lock));
    }
}
/// The engine's inlined 4x4 inverse by cofactors (the same operation order as InvertShadowMatrix, native_post_effects.cpp): false when
/// |det| <= eps.
bool EnInverse(const float* m4, float* out, float eps) {
    const auto e = [m4](u32 r, u32 c) { return m4[4 * r + c]; };
    const float m00 = e(0, 0), m01 = e(0, 1), m02 = e(0, 2), m03 = e(0, 3);
    const float m10 = e(1, 0), m11 = e(1, 1), m12 = e(1, 2), m13 = e(1, 3);
    const float m20 = e(2, 0), m21 = e(2, 1), m22 = e(2, 2), m23 = e(2, 3);
    const float m30 = e(3, 0), m31 = e(3, 1), m32 = e(3, 2), m33 = e(3, 3);
    const float r01 = m13 * m02 - m12 * m03, r02 = m23 * m02 - m22 * m03, r03 = m33 * m02 - m32 * m03;
    const float r12 = m23 * m12 - m22 * m13, r13 = m33 * m12 - m32 * m13, r23 = m33 * m22 - m32 * m23;
    const float l01 = m11 * m00 - m01 * m10, l02 = m21 * m00 - m20 * m01, l03 = m31 * m00 - m30 * m01;
    const float l12 = m10 * m21 - m20 * m11, l13 = m10 * m31 - m30 * m11, l23 = m20 * m31 - m30 * m21;
    const float p0 = (m11 * r23 - m21 * r13) + m31 * r12, p1 = (m31 * r02 - m21 * r03) + m01 * r23;
    const float p2 = (m31 * r01 - m11 * r03) + m01 * r13, p3 = (m21 * r01 - m11 * r02) + m01 * r12;
    const float even = p2 * m20 + p0 * m00, odd = p3 * m30 + p1 * m10;
    const float det = even - odd;
    const float abs_det = 0.0f < det ? det : odd - even;
    if (!(abs_det > eps)) {
        return false;
    }
    const float q0 = (m10 * r23 - m20 * r13) + m30 * r12, q1 = (m00 * r23 - m20 * r03) + m30 * r02;
    const float q2 = (m00 * r13 - m10 * r03) + m30 * r01, q3 = (m00 * r12 - m10 * r02) + m20 * r01;
    const float c0 = (l23 * m13 + l12 * m33) - l13 * m23, c1 = (l23 * m03 + l02 * m33) - l03 * m23;
    const float c2 = (l13 * m03 + l01 * m33) - l03 * m13, c3 = (l12 * m03 + l01 * m23) - l02 * m13;
    const float d0 = (l23 * m12 + l12 * m32) - l13 * m22, d1 = (l23 * m02 + l02 * m32) - l03 * m22;
    const float d2 = (l13 * m02 + l01 * m32) - l03 * m12, d3 = (l12 * m02 + l01 * m22) - l02 * m12;
    const float inv = 1.0f / det, neg = -inv;
    const float values[16] = {inv * p0, neg * p1, inv * p2, neg * p3, neg * q0, inv * q1, neg * q2, inv * q3,
                              inv * c0, c1 * neg, inv * c2, c3 * neg, d0 * neg, inv * d1, d2 * neg, inv * d3};
    std::memcpy(out, values, sizeof(values));
    return true;
}
float EnAbsDiff(float a, float b) {
    const float d = a - b;
    return 0.f < d ? d : b - a;
}
/// The node hook ([n + 0x98]): its world matrix W = the attachment's matrix (MatrixFromRotationPositionScale from the transform e + 0x310: rotation + 0x40,
/// position + 0x30, scale + 0x50..0x58) times the emitter rows (e + 0x70..0xac) at + 0, the inverse at + 0x40 (identity rows ForceInverseHead / ForceInverseTail when
/// singular); the linked node ([[hook + 0x80] + 0x68]) takes the half extent (+ 0x50..0x58) with + 0x5c, the position and the rotation
/// when any part moved by 1e-4 or more (+ 0x20 bit 0 marks it).
void EnHook(u64 n, u64 e) {
    const u64 h = R<u64>(n + offsetof(ParticleSystem, batch_holder));
    if (h == 0) {
        return;
    }
    const u64 o = R<u64>(e + offsetof(Emitter, transform));
    W<u32>(o + offsetof(EmitterTransform, dirty_bits), R<u32>(o + offsetof(EmitterTransform, dirty_bits)) & ~0x40u);
    const float sx = R<float>(o + offsetof(EmitterTransform, scale[0])), sy = R<float>(o + offsetof(EmitterTransform, scale[1])), sz = R<float>(o + offsetof(EmitterTransform, scale[2]));
    const u32 sw = R<u32>(o + offsetof(EmitterTransform, scale[3]));
    alignas(16) float pos[4], rot[4], m[16];
    std::memcpy(pos, reinterpret_cast<const void*>(o + offsetof(EmitterTransform, position)), 16);
    std::memcpy(rot, reinterpret_cast<const void*>(o + offsetof(EmitterTransform, rotation)), 16);
    // The matrix call takes the transform's scale (+ 0x50..0x58) in the three float registers, as the engine's own call site does.
    CallA(At::MatrixFromRotationPositionScale, reinterpret_cast<u64>(m), reinterpret_cast<u64>(rot), reinterpret_cast<u64>(pos), sx, sy, sz);
    alignas(16) float w[16];
    for (u32 i = 0; i < 4; ++i) {
        for (u32 c = 0; c < 4; ++c) {
            const float e0 = R<float>(e + offsetof(SceneNode, local_to_world[0]) + 4 * c), e1 = R<float>(e + offsetof(SceneNode, local_to_world[4]) + 4 * c), e2 = R<float>(e + offsetof(SceneNode, local_to_world[8]) + 4 * c), e3 = R<float>(e + offsetof(SceneNode, local_to_world[0xc]) + 4 * c);
            w[4 * i + c] = (e1 * m[4 * i + 1] + e0 * m[4 * i + 0]) + (e2 * m[4 * i + 2] + e3 * m[4 * i + 3]);
        }
    }
    std::memcpy(reinterpret_cast<void*>(h), w, 64);
    alignas(16) float inv[16];
    if (!EnInverse(w, inv, Gf(At::Number1EMinus05_27))) {
        std::memcpy(inv, reinterpret_cast<const void*>(Global(At::ForceInverseHead)), sizeof(Float4) * 2);
        std::memcpy(inv + 8, reinterpret_cast<const void*>(Global(At::ForceInverseTail)), sizeof(Float4) * 2);
    }
    std::memcpy(reinterpret_cast<void*>(h + offsetof(ParticleBatchHolder, inverse_matrix)), inv, 64);
    const u64 link = R<u64>(h + offsetof(ParticleBatchHolder, box_holder));
    if (link == 0) {
        return;
    }
    const u64 node = R<u64>(link + offsetof(BoxHolder, box));
    const float half = Gf(At::Number0_5_14);
    const float hx = half * sx, hy = half * sy, hz = half * sz;
    const float tol = Gf(At::Number0_0001_4);
    if (EnAbsDiff(R<float>(node + offsetof(BoxNode, half_extents[0])), hx) >= tol || EnAbsDiff(R<float>(node + offsetof(BoxNode, half_extents[1])), hy) >= tol || EnAbsDiff(R<float>(node + offsetof(BoxNode, half_extents[2])), hz) >= tol) {
        W<float>(node + offsetof(BoxNode, half_extents[0]), hx);
        W<float>(node + offsetof(BoxNode, half_extents[1]), hy);
        W<float>(node + offsetof(BoxNode, half_extents[2]), hz);
        W<u32>(node + offsetof(BoxNode, half_extents[3]), sw);
        W<u8>(node + offsetof(BoxNode, dirty_bits), R<u8>(node + offsetof(BoxNode, dirty_bits)) | 1);
    }
    if (EnAbsDiff(R<float>(node + offsetof(BoxNode, position[0])), pos[0]) >= tol || EnAbsDiff(R<float>(node + offsetof(BoxNode, position[1])), pos[1]) >= tol ||
        EnAbsDiff(R<float>(node + offsetof(BoxNode, position[2])), pos[2]) >= tol) {
        std::memcpy(reinterpret_cast<void*>(node + offsetof(BoxNode, position)), pos, 16);
        W<u8>(node + offsetof(BoxNode, dirty_bits), R<u8>(node + offsetof(BoxNode, dirty_bits)) | 1);
    }
    if (EnAbsDiff(R<float>(node + offsetof(BoxNode, rotation[0])), rot[0]) >= tol || EnAbsDiff(R<float>(node + offsetof(BoxNode, rotation[1])), rot[1]) >= tol ||
        EnAbsDiff(R<float>(node + offsetof(BoxNode, rotation[2])), rot[2]) >= tol || EnAbsDiff(R<float>(node + offsetof(BoxNode, rotation[3])), rot[3]) >= tol) {
        std::memcpy(reinterpret_cast<void*>(node + offsetof(BoxNode, rotation)), rot, 16);
        W<u8>(node + offsetof(BoxNode, dirty_bits), R<u8>(node + offsetof(BoxNode, dirty_bits)) | 1);
    }
}
/// The emitter update: one emitter's particles for a step: age (and drop the dead), spawn, move (gravity, force fields, speed
/// cap, damping), turbulence, sub-emitter births, the node hook's matrices. Alive while particles live or the emitter loops (+ 0x248 bit 0
/// with + 0x32c bit 3).
bool EffectNodeUpdate(u64 n, u64 e, float dt) {
    EnAge(n, e, dt);
    if (const u32 cnt = EnSpawnCount(n, e, dt); cnt != 0) {
        EnSpawn(n, e, dt, cnt);
    }
    if (R<u32>(n + offsetof(ParticleSystem, alive_count)) != 0) {
        EnMove(n, e, dt);
        EnTurbulence(n, e);
        EnSubEmitters(n, e);
        EnHook(n, e);
    }
    return (((R<u32>(e + offsetof(Emitter, state)) & 8) >> 3) & (R<u32>(e + offsetof(Emitter, flags)) & 1)) != 0 || R<u32>(n + offsetof(ParticleSystem, alive_count)) != 0;
}
#pragma clang fp contract(on)

/// The engine's own: manager + 0x58 = |dt| >= [Number1EMinus05_24]; with time running, the emitter list (+ 0x238) walked.
u64 Sim(u32 collision) {
    sim_runs[collision].fetch_add(1, std::memory_order_relaxed);
    const float dt = FrameTime();
    const u64 particles = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, particle_manager));
    const u64 manager = R<u64>(particles);
    const bool running = std::fabs(dt) >= R<float>(Global(At::Number1EMinus05_24));
    W<u32>(manager + offsetof(ParticleStore, running), running ? 1u : 0u);
    if (!running) {
        return 1ull << 63;
    }
    for (u64 e = R<u64>(particles + offsetof(ParticleManager, live)); e != 0; e = R<u64>(e + offsetof(Emitter, next))) {
        sim_listed[collision].fetch_add(1, std::memory_order_relaxed);
        if ((R<u8>(e + offsetof(Emitter, state)) & 2) == 0 || (R<u8>(e + offsetof(SceneNode, state_flags)) & 1) == 0 || (R<u64>(e + offsetof(Emitter, collision_part)) != 0 ? 1u : 0u) != collision) {
            continue;
        }
        sim_emitters[collision].fetch_add(1, std::memory_order_relaxed);
        u32 alive;
        en_runs.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a17_effect_node", "emitter {:#x} (shape kind {})", e, R<u64>(e + offsetof(Emitter, shape)) != 0 ? R<u32>(R<u64>(e + offsetof(Emitter, shape)) + offsetof(SpawnShape, kind)) : 99u);
        alive = EffectNodeUpdate(R<u64>(e + offsetof(Emitter, system)), e, dt) ? 1u : 0u;
        if (alive == 0) {
            sim_finished[collision].fetch_add(1, std::memory_order_relaxed);
            PostFinished(e);
        }
    }
    return 1ull << 63;
}

std::atomic<u64> gen_runs{0}, gen_commands{0}, gen_jobs{0};

/// The Trico particle manager ([Game] + 0xa8).
u64 TricoParticles() {
    return R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, trico_particles));
}

/// The engine's own (rdi manager, esi mode): the command ring (+ 0x21c0, 2048 entries { counted object, op }, read + 0xa1c0,
/// write + 0xa1c4, spin lock + 0xa1c8) drained: for each Trico particle object (class TricoParticleClass) op 0 ends it (vtable + 0xc0 with 1, its
/// + 0x290 reference dropped), other ops refresh it (vtable + 0x98) when + 0x27c bit 3 and + 0x277 bit 5. Then, when no generation is in
/// flight (+ 0x2158 == 0), this frame's step (dt * [ParticleStepScale]) is handed to jobs (ParticleRangeJobEntry) of 32 emitters each over the array + 0x58
/// under its lock; + 0x2154 says whether a step runs, + 0x2158 = 2 while the jobs are out.
void Gen(u64 m, u32 mode) {
    u64 held = 0;
    for (;;) {
        SpinLock(m + offsetof(TricoParticleManager, command_lock));
        const u32 read = R<u32>(m + offsetof(TricoParticleManager, command_read));
        if (read == R<u32>(m + offsetof(TricoParticleManager, command_write))) {
            SpinUnlock(m + offsetof(TricoParticleManager, command_lock));
            break;
        }
        const u64 slot = m + offsetof(TricoParticleManager, commands) + sizeof(ParticleCommand) * (read & 0x7ff);
        const u64 o = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).load();
        if (o != held) {
            AddRef(o);
            Release(held);
        }
        held = o;
        const s32 op = R<s32>(slot + offsetof(ParticleCommand, kind));
        W<u32>(m + offsetof(TricoParticleManager, command_read), read + 1);
        if (const u64 s = R<u64>(slot); s != 0) {
            W<u64>(slot, 0);
            Release(s);
        }
        SpinUnlock(m + offsetof(TricoParticleManager, command_lock));
        if (held == 0 || !IsClass(held, At::TricoParticleClass)) {
            continue;
        }
        gen_commands.fetch_add(1, std::memory_order_relaxed);
        if (op == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(held, offsetof(ParticleObjectFunctions, end)))(held, 1); // esi = 1 (asm; the decompile hides it)
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(held + offsetof(TricoParticle, owner))).exchange(0));
        } else if ((R<u8>(held + offsetof(TricoParticle, behaviour_bits)) & 8) != 0 && (R<u8>(held + offsetof(TricoParticle, flag_bytes[3])) & 0x20) != 0) {
            VcallVoid(held, offsetof(ParticleObjectFunctions, slot_98));
        }
    }
    if (held != 0) {
        Release(held);
    }
    if (R<u32>(m + offsetof(TricoParticleManager, step_state)) != 0) {
        return;
    }
    W<u32>(m + offsetof(TricoParticleManager, step_state), 1);
    const float step = R<float>(Global(At::ParticleStepScale)) * FrameTime();
    const bool still = std::fabs(step) < R<float>(Global(At::Number1EMinus05_13));
    W<u32>(m + offsetof(TricoParticleManager, step_runs), still ? 0u : 1u);
    if (still) {
        W<u32>(m + offsetof(TricoParticleManager, step_state), 0);
        return;
    }
    const u64 emitters = m + offsetof(TricoParticleManager, step_list);
    ArrayLock(emitters);
    u32 left = R<u32>(m + offsetof(TricoParticleManager, step_list.count)), first = 0;
    while (left != 0) {
        const u32 n = left < 0x20 ? left : 0x20;
        Job(Global(At::ParticleRangeJobEntry), 0x20, At::ParticleRangeJobFunctions, [&](u64 job) {
            W<u64>(job + offsetof(ParticleRangeJob, range.list), emitters);
            W<u32>(job + offsetof(ParticleRangeJob, range.first), first);
            W<u32>(job + offsetof(ParticleRangeJob, range.end), first + n);
            W<float>(job + offsetof(ParticleRangeJob, range.step), step);
            W<u32>(job + offsetof(ParticleRangeJob, range.mode), mode);
        });
        gen_jobs.fetch_add(1, std::memory_order_relaxed);
        left -= n;
        first += n;
    }
    ArrayUnlock(emitters);
    W<u32>(m + offsetof(TricoParticleManager, step_state), 2);
}

std::atomic<u64> prep_runs{0}, prep_particles{0};

/// A render slot reset for the coming frame when it is in use (+ 0x40 is 1 or 2): + 0x48 = 0, + 0x80 bit 1 set.
void ResetSlot(u64 slot) {
    if (R<u32>(slot + offsetof(RenderSlot, state)) - 1 <= 1) {
        W<u32>(slot + offsetof(RenderSlot, used_count), 0);
        W<u8>(slot + offsetof(RenderSlot, state_bits), R<u8>(slot + offsetof(RenderSlot, state_bits)) | 2);
    }
}
/// Entry `k` of a buffer's slot list (+ 0x60, count + 0x68), the engine's "none" object (App + 0x38 -> + 0x20) as 0; 0 past the end.
u64 SlotOf(u64 buffer, u32 k) {
    if (k >= R<u32>(buffer + offsetof(ParticleBuffer, slots.count))) {
        return 0;
    }
    const u64 s = R<u64>(R<u64>(buffer + offsetof(ParticleBuffer, slots.data)) + 8ull * k);
    return s == R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object)) ? 0 : s;
}

/// The engine's own (rdi = the Trico particle manager): the generic particle buffers flip (+ 0x54) and the new front's render
/// slots are reset; the global particle lists (GlobalParticleLists, index GlobalParticleListIndex) flip and the new one is emptied; the generic manager's
/// pending lists are cleared under its lock; then, when a step runs (+ 0x2154), every visible Trico particle prepares itself
/// (TestTricoParticles) against the buffers and up to five slots; three per-frame lists are emptied.
void Prepare(u64 t) {
    const u64 m = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, particle_manager)));
    if (m == 0) {
        return;
    }
    if (R<u32>(m + offsetof(ParticleStore, running)) != 0) {
        const s32 front = R<s32>(m + offsetof(ParticleStore, front_index)) ^ 1;
        W<s32>(m + offsetof(ParticleStore, front_index), front);
        for (const u64 b : {R<u64>(m + 8ull * front), R<u64>(m + offsetof(ParticleStore, second_buffers[0]) + 8ull * R<s32>(m + offsetof(ParticleStore, front_index)))}) {
            ResetSlot(R<u64>(b + offsetof(ParticleBuffer, fixed_slots[0])));
            if (const u64 s = R<u64>(b + offsetof(ParticleBuffer, fixed_slots[1])); s != 0) {
                ResetSlot(s);
            }
            if (const u64 s = R<u64>(b + offsetof(ParticleBuffer, fixed_slots[2])); s != 0) {
                ResetSlot(s);
            }
        }
        for (u32 k = 0; k < 5; ++k) {
            ResetSlot(SlotOf(R<u64>(m + 8ull * R<s32>(m + offsetof(ParticleStore, front_index))), k)); // the engine reads + 0x40 of a missing slot too (never seen)
        }
    }
    const u32 which = R<u32>(Global(At::GlobalParticleListIndex)) ^ 1;
    W<u32>(Global(At::GlobalParticleListIndex), which);
    ArrayLock(R<u64>(Global(At::GlobalParticleLists) + 8ull * which)); // PublishParticleGroups
    const u64 list = R<u64>(Global(At::GlobalParticleLists) + 8ull * R<u32>(Global(At::GlobalParticleListIndex)));
    for (u32 i = 0; i < R<u32>(list + offsetof(GameArray, count)); ++i) {
        const u64 slot = R<u64>(list) + sizeof(GlobalParticleEntry) * i;
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    W<u32>(list + offsetof(GameArray, count), 0);
    W<u32>(Global(At::GlobalParticleCounts) + 4ull * R<u32>(Global(At::GlobalParticleListIndex)), 0);
    ArrayUnlock(R<u64>(Global(At::GlobalParticleLists) + 8ull * R<u32>(Global(At::GlobalParticleListIndex))));
    SpinLock(m + offsetof(ParticleStore, lock));
    for (u32 i = 0; i < R<u32>(m + offsetof(ParticleStore, pending.count)); ++i) {
        CallA(At::FinishPendingParticles, R<u64>(m + offsetof(ParticleStore, pending.data)) + sizeof(PendingParticles) * i); // each pending entry finished
    }
    ShrinkToNothing(m + offsetof(ParticleStore, pending));
    ReleaseAllAndShrink(m + offsetof(ParticleStore, second_pending));
    SpinUnlock(m + offsetof(ParticleStore, lock));
    W<u32>(t + offsetof(TricoParticleManager, cleared_word), 0);
    if (R<u32>(t + offsetof(TricoParticleManager, step_runs)) != 0) {
        const u64 particles = t + offsetof(TricoParticleManager, components);
        ArrayLock(particles);
        const u32 n = R<u32>(t + offsetof(TricoParticleManager, components.count));
        if (n != 0) {
            // the two buffers held for a moment (the engine takes and drops a reference on each)
            const u64 back = R<u64>(m + 8ull * R<s32>(m + offsetof(ParticleStore, front_index)));
            AddRef(back);
            Release(back);
            const u64 front = R<u64>(m + offsetof(ParticleStore, second_buffers[0]) + 8ull * R<s32>(m + offsetof(ParticleStore, front_index)));
            AddRef(front);
            Release(front);
            struct alignas(16) {
                u32 one;
                u32 pad[3];
                u64 slots[10]; // five 16-byte slots, the pointer first
            } view{};
            view.one = 1;
            const u32 count = R<u32>(back + offsetof(ParticleBuffer, slots.count));
            for (u32 k = 0; k < count && k < 5; ++k) {
                view.slots[2 * k] = SlotOf(back, k);
            }
            const u64 global = R<u64>(Global(At::GlobalParticleLists) + 8ull * R<u32>(Global(At::GlobalParticleListIndex)));
            ArrayLock(global);
            for (u32 i = 0; i != n; ++i) {
                const u64 p = R<u64>(R<u64>(particles) + 8ull * i);
                const u64 body = R<u64>(p + offsetof(ObjectComponent, object));
                if (body == 0 || (R<u8>(body + offsetof(TricoParticle, flag_bytes[0])) & 2) == 0 || (R<u8>(body + offsetof(SceneNode, state_flags)) & 1) == 0) {
                    continue;
                }
                CallA(At::TestTricoParticles, p, R<u32>(p + offsetof(TricoParticleComponent, uses_second_buffers)) != 0 ? front : back, reinterpret_cast<u64>(&view), global,
                      reinterpret_cast<u64>(&view.slots[0]));
                prep_particles.fetch_add(1, std::memory_order_relaxed);
            }
            ArrayUnlock(global);
        }
        ArrayUnlock(particles);
    }
    for (const u32 at : {u32{offsetof(TricoParticleManager, gathered_users[0])}, u32{offsetof(TricoParticleManager, gathered_users[1])}, u32{offsetof(TricoParticleManager, gathered_users[2])}}) {
        ArrayReleaseAll(t + at);
    }
}

} // namespace

namespace {
std::atomic<u64> pp_runs{0}, pp_emitters{0}, pp_started{0}, pp_commands{0}, pp_alloc{0}, pp_restart{0}, pp_fail{0};

/// A block from the thread's allocator (made the default one when empty; vtable + 0x20, 32-byte aligned), or the C library with the
/// engine's block header when there is no allocator at all; 0 for size 0 or on failure.
u64 ThreadBlock(u32 size) {
    if (size == 0) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    u64 a = R<u64>(ThreadAllocatorPlace(tcb));
    if (a == 0) {
        a = AllocatorAt(0);
        W<u64>(ThreadAllocatorPlace(tcb), a);
    }
    if (a != 0) {
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, size, 0x20, 1);
    }
    const u64 p = CallA(At::Malloc, u64{size} + sizeof(HeapBlockHeader));
    if (p == 0) {
        return 0;
    }
    W<u8>(p, 0xc);
    W<u8>(p + offsetof(HeapBlockHeader, freed), 0);
    W<u16>(p + offsetof(HeapBlockHeader, allocator_index), 0);
    W<u32>(p + offsetof(HeapBlockHeader, wanted_bytes), size);
    W<u32>(p + offsetof(HeapBlockHeader, block_bytes), size + u32{sizeof(HeapBlockHeader)});
    return p + sizeof(HeapBlockHeader);
}
/// vtable + 0x28 of the emitter (attach a part) under the world write lock.
void EmitterAttach(u64 e, u64 part) {
    CallA(At::WorldWriteLock, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(e, offsetof(ParticleObjectFunctions, attach)))(e, part);
    WorldWriteUnlock();
}
/// The free-slot chain of the particle array (0x50 bytes each, next index at + 0x44, -1 ends it).
void ParticleChain(u64 a, u32 count) {
    u32 i = 0;
    for (; i + 1 < count; ++i) {
        W<s32>(a + sizeof(Particle) * i + offsetof(Particle, next), static_cast<s32>(i + 1));
    }
    W<s32>(a + sizeof(Particle) * i + offsetof(Particle, next), -1);
}
/// The batch holder (0x90 bytes, + 0x88 the default of class [BatchPartClass]) made for an emitter whose flags ask for one (+ 0x248 bit 0x40).
void BatchHolder(u64 e, u64 sys) {
    const u64 o = CallA(At::OperatorNew, u64{sizeof(ParticleBatchHolder)});
    W<u64>(o + offsetof(ParticleBatchHolder, box_holder), 0);
    W<u64>(o + offsetof(ParticleBatchHolder, part), 0);
    W<u64>(sys + offsetof(ParticleSystem, batch_holder), o);
    const u64 part = ClassDefault(At::BatchPartClass);
    W<u64>(o + offsetof(ParticleBatchHolder, part), part);
    EmitterAttach(e, part);
    const u64 shape = R<u64>(e + offsetof(Emitter, transform));
    W<u32>(shape + offsetof(EmitterTransform, dirty_bits), R<u32>(shape + offsetof(EmitterTransform, dirty_bits)) | 0x40);
}
/// The emitter's draw part: batch "<name>_btch" (class [BatchObjectClass]) given material "<name>_mtrl" (class [MaterialObjectClass]) and handed to the
/// draw manager (+ 0x320, GiveEmitterDrawList); false when either is missing or the manager already has one.
bool EmitterDraw(u64 e) {
    const u64 mgr = R<u64>(e + offsetof(Emitter, drawer));
    if (R<u64>(mgr + offsetof(ParticleDrawer, object)) != 0) {
        return false;
    }
    const char* name = NameTextOf(R<u32>(e + offsetof(SceneNode, name)));
    const auto find = [&](const char* suffix, u64 class_global) {
        char text[0x1000];
        std::snprintf(text, sizeof(text), "%s%s", name, suffix);
        u32 id = 0;
        if (text[0] != 0) {
            id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
        }
        u32 key = id;
        const u64 o = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(class_global)), reinterpret_cast<u64>(&key), u64{0});
        return std::pair{o, id};
    };
    const auto [batch, batch_id] = find("_btch", At::BatchObjectClass);
    AddRef(batch);
    NameUnref(batch_id);
    if (batch == 0) {
        return false;
    }
    const auto [material, material_id] = find("_mtrl", At::MaterialObjectClass);
    NameUnref(material_id);
    bool ok = false;
    if (material != 0) {
        SwapRef(batch + offsetof(MeshPart, material_source), material);
        W<u64>(batch + offsetof(MeshPart, primitive_kind), 3);
        W<u32>(batch + offsetof(MeshPart, triangle_count), 0);
        u64 list = batch;
        CallA(At::GiveEmitterDrawList, mgr, u64{0}, reinterpret_cast<u64>(&list), u64{1}, u64{0}, u64{0}, u64{0}, u64{0});
        W<u8>(mgr + offsetof(ParticleDrawer, changed_bits), R<u8>(mgr + offsetof(ParticleDrawer, changed_bits)) | 1);
        CallA(At::EmitterManagerAdd, mgr, e);
        EmitterAttach(e, mgr);
        ok = true;
    }
    Release(batch);
    return ok;
}
/// Command 1: the particle system's arrays sized from the emission rate (particles, 0x50 each; 0x30 each; colours when the emitter has
/// a colour curve (+ 0x300), 0x70 each; sizes when it has a size curve (+ 0x2f8), 4 + 8 each), its counters reset, then the draw part.
void EmitterAllocate(u64 e) {
    const u64 sys = R<u64>(e + offsetof(Emitter, system));
    if (R<u64>(sys + offsetof(ParticleSystem, object)) != 0 || R<u64>(sys + offsetof(ParticleSystem, particles)) != 0) {
        return;
    }
    const u32 flags = R<u32>(e + offsetof(Emitter, flags));
    const float rate = R<float>(e + offsetof(Emitter, rate)), cap = R<float>(e + offsetof(Emitter, duration));
    float life = R<float>(Global(At::Number1_26));
    if ((flags & 2) == 0) {
        life = R<float>(Global(At::Number10_3));
        if ((flags & 0x100) == 0) {
            life = R<float>(e + offsetof(Emitter, life_range)) + R<float>(e + offsetof(Emitter, life));
            if ((flags & 1) == 0) {
                life = life < cap ? life : cap;
            }
        }
    }
    const float want = life * rate;
    if (!(want >= R<float>(Global(At::Number1_26)))) {
        return;
    }
    u32 n = static_cast<u32>(_mm_cvttss_si64(_mm_set_ss(std::ceil(want))));
    n = n >= 10000 ? 10000 : n;
    const u64 a = ThreadBlock(n * u32{sizeof(Particle)});
    W<u64>(sys + offsetof(ParticleSystem, particles), a);
    if (a == 0) {
        return;
    }
    const u64 b = ThreadBlock(n * u32{sizeof(ParticleMotion)});
    W<u64>(sys + offsetof(ParticleSystem, motion_rows), b);
    if (b == 0) {
        FreeBlock(a);
        W<u64>(sys + offsetof(ParticleSystem, particles), 0);
        return;
    }
    W<u64>(sys + offsetof(ParticleSystem, first_live), 0xffffffffull);
    ParticleChain(a, n);
    if (R<u64>(sys + offsetof(ParticleSystem, turbulence)) == 0 && R<u64>(e + offsetof(Emitter, turbulence_part)) != 0) {
        W<u64>(sys + offsetof(ParticleSystem, turbulence), ThreadBlock(n * u32{sizeof(TurbulenceState)}));
    }
    if (R<u64>(sys + offsetof(ParticleSystem, frame_picks)) == 0 && R<u64>(e + offsetof(Emitter, frame_sheet)) != 0) {
        const u64 d = ThreadBlock(n * u32{sizeof(FramePick)});
        W<u64>(sys + offsetof(ParticleSystem, frame_picks), d);
        if (d != 0) {
            const u64 f = ThreadBlock(n * 8);
            W<u64>(sys + offsetof(ParticleSystem, frame_pairs), f);
            if (f == 0) {
                FreeBlock(d);
                W<u64>(sys + offsetof(ParticleSystem, frame_picks), 0);
            }
        }
    }
    if ((flags & 0x40) != 0 && R<u64>(sys + offsetof(ParticleSystem, batch_holder)) == 0) {
        BatchHolder(e, sys);
    }
    W<u32>(sys + offsetof(ParticleSystem, cleared_count), 0);
    W<u32>(sys + offsetof(ParticleSystem, capacity), n);
    W<u32>(sys + offsetof(ParticleSystem, alive_count), 0);
    W<float>(sys + offsetof(ParticleSystem, spawn_rest), 1.f);
    W<u32>(sys + offsetof(ParticleSystem, time), 0);
    W<float>(sys + offsetof(ParticleSystem, duration), cap);
    AddRef(sys);
    EmitterAttach(e, sys);
    pp_alloc.fetch_add(1, std::memory_order_relaxed);
    if (EmitterDraw(e)) {
        W<u32>(e + offsetof(Emitter, state), 3);
    } else {
        pp_fail.fetch_add(1, std::memory_order_relaxed);
        CallA(At::AllocateParticleSystem, R<u64>(e + offsetof(Emitter, system)));
    }
}
/// Command 5: a running system restarted (free chain rebuilt, counters reset) and its draw part's batch rewound.
void EmitterRestart(u64 e) {
    pp_restart.fetch_add(1, std::memory_order_relaxed);
    const u64 sys = R<u64>(e + offsetof(Emitter, system));
    if (const u64 a = R<u64>(sys + offsetof(ParticleSystem, particles)); a != 0) {
        W<u64>(sys + offsetof(ParticleSystem, first_live), 0xffffffffull);
        ParticleChain(a, R<u32>(sys + offsetof(ParticleSystem, capacity)));
        W<u32>(sys + offsetof(ParticleSystem, collision_probe_count), 0);
        if (R<u64>(sys + offsetof(ParticleSystem, batch_holder)) == 0 && (R<u32>(e + offsetof(Emitter, flags)) & 0x40) != 0) {
            BatchHolder(e, sys);
        }
        W<u32>(sys + offsetof(ParticleSystem, cleared_count), 0);
        W<u32>(sys + offsetof(ParticleSystem, alive_count), 0);
        W<u64>(sys + offsetof(ParticleSystem, spawn_rest), 0);
        W<u32>(sys + offsetof(ParticleSystem, duration), R<u32>(e + offsetof(Emitter, duration)));
    }
    const u64 mgr = R<u64>(e + offsetof(Emitter, drawer));
    const u64 batch = R<u64>(R<u64>(mgr + offsetof(ParticleDrawer, batches)));
    AddRef(batch);
    W<u64>(batch + offsetof(MeshPart, first_index), 0);
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + offsetof(ParticleDrawer, slot_80))).exchange(0));
    W<u8>(mgr + offsetof(ParticleDrawer, changed_bits), R<u8>(mgr + offsetof(ParticleDrawer, changed_bits)) | 1);
    CallA(At::EmitterManagerAdd, mgr, e);
    Release(batch);
}
/// The emitter's shape part (default of class [EmitterTransformClass]) set when its flags ask for one and none is set.
void EmitterShape(u64 e) {
    if (R<u64>(e + offsetof(Emitter, transform)) == 0 && (R<u8>(e + offsetof(Emitter, flags)) & 0x40) != 0) {
        SwapRef(e + offsetof(Emitter, transform), ClassDefault(At::EmitterTransformClass));
    }
}
} // namespace

u64 PS4_SYSV_ABI ProcTick(u64 proc, u64, u64, u64, u64, u64, u64, u64) {
    pp_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. the emitter lists settled under the owner's mutex and the live array's lock
    CallA(At::MutexLock, proc + offsetof(ParticleManager, mutex));
    W<u32>(proc + offsetof(ParticleManager, mutex_held), 1);
    ArrayLock(proc + offsetof(ParticleManager, live_emitters));
    Settle(proc, ListSet{offsetof(ParticleManager, incoming), offsetof(ParticleManager, released), offsetof(ParticleManager, live), offsetof(ParticleManager, live_emitters), offsetof(ParticleManager, incoming_lock), offsetof(Emitter, next)}, [](u64 node) { Release(node); }, [](u64) {});
    W<u32>(proc + offsetof(ParticleManager, live_count), R<u32>(proc + offsetof(ParticleManager, live_emitters.count)));
    ArrayUnlock(proc + offsetof(ParticleManager, live_emitters));
    W<u32>(proc + offsetof(ParticleManager, mutex_held), 0);
    CallA(At::MutexUnlock, proc + offsetof(ParticleManager, mutex));
    // 2. every live emitter: started once (system + draw manager), curve changes, then its command (+ 0x328)
    for (u64 e = R<u64>(proc + offsetof(ParticleManager, live)); e != 0; e = R<u64>(e + offsetof(Emitter, next))) {
        pp_emitters.fetch_add(1, std::memory_order_relaxed);
        if ((R<u8>(e + offsetof(Emitter, state)) & 1) == 0) {
            W<u8>(e + offsetof(SceneNode, state_flags), R<u8>(e + offsetof(SceneNode, state_flags)) & 0xef);
            const u64 sys = ClassDefault(At::ParticleSystemClass);
            AddRef(sys);
            const u64 mgr = ClassDefault(At::ParticleManagerClass);
            bool ok = false;
            if (mgr != 0) {
                AddRef(mgr);
                if (sys != 0) {
                    SwapRef(e + offsetof(Emitter, system), sys);
                    SwapRef(e + offsetof(Emitter, drawer), mgr);
                    if ((R<u8>(e + offsetof(Emitter, flags)) & 8) != 0) {
                        W<u32>(e + offsetof(Emitter, command), 1);
                    }
                    ok = true;
                    W<u32>(e + offsetof(Emitter, state), 1);
                }
                Release(mgr);
            }
            Release(sys);
            if (!ok) {
                continue;
            }
            pp_started.fetch_add(1, std::memory_order_relaxed);
        }
        if ((R<u8>(e + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        u32 changed = R<u32>(e + offsetof(SceneNode, dirty_bits));
        W<u32>(e + offsetof(SceneNode, dirty_bits), changed & ~0x30u);
        for (const u32 at : {u32{offsetof(Emitter, frame_sheet)}, u32{offsetof(Emitter, turbulence_part)}, u32{offsetof(Emitter, collision_part)}}) {
            if (const u64 c = R<u64>(e + at); c != 0) {
                const u32 v = R<u32>(c + offsetof(EmitterPart, dirty_bits));
                changed |= v;
                W<u32>(c + offsetof(EmitterPart, dirty_bits), v & ~0x30u);
            }
        }
        if ((changed & 0x30) != 0 && (R<u32>(e + offsetof(Emitter, state)) & 2) != 0) {
            if ((changed & 0x20) != 0 && R<u64>(e + offsetof(Emitter, drawer)) != 0) {
                CallA(At::EmitterManagerAdd, R<u64>(e + offsetof(Emitter, drawer)), e);
            }
            if ((changed & 0x10) != 0) {
                CallA(At::SetEmitterState, e, u64{1});
                W<u32>(e + offsetof(Emitter, command), 1);
            }
        }
        if ((R<u8>(e + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        const u64 cmd = R<u64>(e + offsetof(Emitter, command));
        const u32 state = static_cast<u32>(cmd >> 32);
        pp_commands.fetch_add(static_cast<u32>(cmd) != 0 ? 1 : 0, std::memory_order_relaxed);
        switch (static_cast<u32>(cmd)) {
        case 1:
            if ((state & 2) == 0) {
                EmitterShape(e);
                EmitterAllocate(e);
            }
            break;
        case 2:
            if ((state & 2) != 0) {
                W<u32>(e + offsetof(Emitter, state), state | 0xc);
            }
            break;
        case 3:
            if ((state & 2) != 0) {
                W<u32>(e + offsetof(Emitter, state), state & ~0xcu);
            }
            break;
        case 5:
            if ((state & 2) != 0) {
                W<u32>(e + offsetof(Emitter, state), state & ~0xcu);
                EmitterShape(e);
                EmitterRestart(e);
            }
            break;
        case 6:
            if ((state & 2) != 0) {
                W<u32>(e + offsetof(Emitter, state), (state & ~0xcu) | 4);
            }
            break;
        case 7:
            CallA(At::SetEmitterState, e, u64{1});
            break;
        default:
            break;
        }
        W<u32>(e + offsetof(Emitter, command), 0);
    }
    // 3. running systems stepped (StepParticleSystem) when the owner asks for it
    if (R<u32>(R<u64>(proc) + offsetof(ParticleStore, running)) != 0) {
        for (u64 e = R<u64>(proc + offsetof(ParticleManager, live)); e != 0; e = R<u64>(e + offsetof(Emitter, next))) {
            if ((R<u8>(e + offsetof(Emitter, state)) & 2) != 0 && (R<u8>(e + offsetof(SceneNode, state_flags)) & 1) != 0) {
                CallA(At::StepParticleSystem, R<u64>(e + offsetof(Emitter, system)), e);
            }
        }
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> tp_ns{0}, tp_runs{0}, tp_events{0}, tp_slots{0}, tp_dropped{0}, tp_setups{0}, tp_running{0}, tp_overflow{0};

float Kf(u64 address) {
    return R<float>(Global(address));
}
/// The engine's length from a squared length: rsqrtss plus one Newton step, 0 for a zero input.
float NewtonLength(float sq) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
    const float a = (y * y) * sq + Kf(At::NumberMinus3_14);
    const float b = (y * Kf(At::NumberMinus0_5_14)) * sq;
    return sq == Kf(At::Number0_7) ? 0.f : a * b;
}
/// A name-keyed group (hash of 0x400 chains at + 0x90: {u32 key, u32 key, value, next}) of the manager: its array, or 0.
u64 GroupOf(u64 table, u32 id) {
    for (u64 n = R<u64>(table + offsetof(TricoParticleManager, groups[0]) + 8ull * (id & 0x3ff)); n != 0; n = R<u64>(n + offsetof(GroupNode, next))) {
        if (R<u32>(n) == id && R<u32>(n + offsetof(GroupNode, second_name)) == id) {
            return R<u64>(n + offsetof(GroupNode, particles));
        }
    }
    return 0;
}
template <class F>
void EachInGroup(u64 table, u32 id, F f) {
    if (id == 0) {
        return;
    }
    if (const u64 a = GroupOf(table, id); a != 0) {
        for (u32 k = 0, n = R<u32>(a + offsetof(GameArray, count)); k != n; ++k) {
            f(R<u64>(R<u64>(a) + 8ull * k));
        }
    }
}
void VcallArg(u64 o, u32 slot, u64 arg) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, slot))(o, arg);
}
u32 VcallU32(u64 o, u32 slot) {
    return static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(o, slot))(o));
}
/// A particle registered in the effect manager's group of its name (+ 0x270): pushed to the group's array, or a new array and chain node
/// (from the manager's node pool: free list + 0x2098, blocks + 0x2090, per block + 0x20a0, node size + 0x20a4, count + 0x20a8).
void GroupAdd(u64 m, u32 id, u64 p) {
    const u64 bucket = m + offsetof(TricoParticleManager, groups) + 8ull * (id & 0x3ff);
    for (u64 n = R<u64>(bucket); n != 0; n = R<u64>(n + offsetof(GroupNode, next))) {
        if (R<u32>(n) == id && R<u32>(n + offsetof(GroupNode, second_name)) == id) {
            ArrayPush8(R<u64>(n + offsetof(GroupNode, particles)), p);
            return;
        }
    }
    const u64 a = CallA(At::OperatorNew, u64{sizeof(GameArray)});
    W<u64>(a, 0);
    W<u64>(a + offsetof(GameArray, count), 0);
    W<u32>(a + offsetof(GameArray, allocator), ThreadAllocatorIndex());
    W<u32>(a + offsetof(GameArray, lock), 0);
    ArrayPush8(a, p);
    for (u64 n = R<u64>(bucket); n != 0; n = R<u64>(n + offsetof(GroupNode, next))) {
        if (R<u32>(n) == id && R<u32>(n + offsetof(GroupNode, second_name)) == id) {
            W<u64>(n + offsetof(GroupNode, particles), a);
            return;
        }
    }
    u64 node = R<u64>(m + offsetof(TricoParticleManager, free_group_nodes)), link;
    if (node != 0) {
        link = node + offsetof(GroupNode, next);
        W<u64>(m + offsetof(TricoParticleManager, free_group_nodes), R<u64>(node + offsetof(GroupNode, next)));
    } else {
        const u32 bytes = R<u32>(m + offsetof(TricoParticleManager, nodes_per_block)) * R<u32>(m + offsetof(TricoParticleManager, node_bytes));
        u64 block = CallA(At::Malloc, u64{bytes + u32{sizeof(HeapBlockHeader) + sizeof(GroupBlock)}});
        if (block != 0) {
            W<u8>(block, 0xc);
            W<u8>(block + offsetof(HeapBlockHeader, freed), 0);
            W<u16>(block + offsetof(HeapBlockHeader, allocator_index), 0);
            W<u32>(block + offsetof(HeapBlockHeader, wanted_bytes), bytes + u32{sizeof(GroupBlock)});
            W<u32>(block + offsetof(HeapBlockHeader, block_bytes), bytes + u32{sizeof(HeapBlockHeader) + sizeof(GroupBlock)});
            block += sizeof(HeapBlockHeader);
        }
        W<u64>(block + offsetof(GroupBlock, next), R<u64>(m + offsetof(TricoParticleManager, group_blocks)));
        W<u64>(m + offsetof(TricoParticleManager, group_blocks), block);
        node = block + sizeof(GroupBlock);
        W<u64>(block, node);
        const u32 per = R<u32>(m + offsetof(TricoParticleManager, nodes_per_block));
        if (per != 0) {
            u32 last = 0;
            if (per != 1) {
                u32 k = 0;
                do {
                    const u32 size = R<u32>(m + offsetof(TricoParticleManager, node_bytes));
                    W<u64>(node + u64{k * size} + offsetof(GroupNode, next), node + u64{(k + 1) * size});
                    ++k;
                } while (k < R<u32>(m + offsetof(TricoParticleManager, nodes_per_block)) - 1);
                last = R<u32>(m + offsetof(TricoParticleManager, nodes_per_block)) - 1;
            }
            W<u64>(node + sizeof(GroupNode) * last + offsetof(GroupNode, next), 0);
        }
        W<u64>(m + offsetof(TricoParticleManager, free_group_nodes), node);
        W<u64>(m + offsetof(TricoParticleManager, free_group_nodes), R<u64>(node + offsetof(GroupNode, next)));
        link = node + offsetof(GroupNode, next);
    }
    W<u32>(node, id);
    W<u32>(node + offsetof(GroupNode, second_name), id);
    W<u64>(node + offsetof(GroupNode, particles), a);
    W<u64>(link, R<u64>(bucket));
    W<u64>(bucket, node);
    W<u32>(m + offsetof(TricoParticleManager, group_count), R<u32>(m + offsetof(TricoParticleManager, group_count)) + 1);
}
/// First frames of a Trico particle (at most 30 per frame): old owner parts dropped, its owner component found up the parent chain, its
/// group joined, the effect started (vtable + 0x68 of + 0x258), and its rotation mirrored when the owner is flipped.
void TricoSetup(u64 p) {
    W<u8>(p + offsetof(SceneNode, dirty_bits), R<u8>(p + offsetof(SceneNode, dirty_bits)) & 0xcf);
    if (R<u64>(p + offsetof(TricoParticle, wind_source)) != 0) {
        for (;;) {
            u32 next = 0;
            const u64 c = NextComponent(p, At::WindSourceClass, next);
            if (c == 0) {
                break;
            }
            Expire(c);
        }
        const u64 x = R<u64>(p + offsetof(TricoParticle, wind_source));
        W<u32>(x + offsetof(WindSource, wind_flags), R<u32>(x + offsetof(WindSource, wind_flags)) & ~0x2000u);
        CallA(At::WorldWriteLock, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        VcallArg(p, offsetof(ParticleObjectFunctions, attach), R<u64>(p + offsetof(TricoParticle, wind_source)));
        WorldWriteUnlock();
    }
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(p + offsetof(TricoParticle, owner))).exchange(0));
    for (u64 n = R<u64>(p + offsetof(SceneNode, parent)); n != 0 && R<u64>(n + offsetof(SceneNode, parent)) != 0; n = R<u64>(n + offsetof(SceneNode, parent))) {
        if (!IsClass(R<u64>(n + offsetof(SceneNode, parent)), At::RigEntityClass)) {
            break;
        }
        u32 next = 0;
        if (const u64 c = NextComponent(n, At::TricoParticleOwnerClass, next); c != 0) {
            SwapRef(p + offsetof(TricoParticle, owner), R<u64>(c + offsetof(ObjectComponent, object)));
            break;
        }
    }
    if ((R<u8>(p + offsetof(TricoParticle, behaviour_bits)) & 8) != 0 && R<u32>(p + offsetof(TricoParticle, resources_made)) == 0) {
        VcallVoid(p, offsetof(ParticleObjectFunctions, start));
    }
    if (R<u64>(p + offsetof(TricoParticle, effect)) == 0) {
        return;
    }
    if (const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, trico_particles)); m != 0) {
        if (const u32 id = R<u32>(p + offsetof(TricoParticle, group_name)); id != 0) {
            GroupAdd(m, id, p);
        }
    }
    VcallVoid(R<u64>(p + offsetof(TricoParticle, effect)), offsetof(TricoEffectFunctions, set_up));
    W<u8>(p + offsetof(TricoParticle, flag_bytes[3]), R<u8>(p + offsetof(TricoParticle, flag_bytes[3])) | 0x20);
    if ((R<u8>(p + offsetof(TricoParticle, pool_bits)) & 1) != 0) {
        W<u8>(p + offsetof(TricoParticle, node_marks), R<u8>(p + offsetof(TricoParticle, node_marks)) | 8);
    }
    const u64 n = R<u64>(p + offsetof(SceneNode, parent));
    if (n == 0) {
        return;
    }
    bool flipped = 0.f > R<float>(n + offsetof(SceneNode, local_scale[2]));
    if (!flipped) {
        const u64 n2 = R<u64>(n + offsetof(SceneNode, parent));
        flipped = n2 != 0 && 0.f > R<float>(n2 + offsetof(SceneNode, local_scale[2]));
    }
    if (!flipped) {
        return;
    }
    alignas(16) float euler[4]{}, q[4]{};
    CallA(At::EulerFromQuaternion, reinterpret_cast<u64>(euler), p + offsetof(SceneNode, local_rotation));
    euler[1] = std::bit_cast<float>(std::bit_cast<u32>(euler[1]) ^ 0x80000000u);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(At::QuaternionFromEuler))(reinterpret_cast<u64>(q), euler[0], euler[1], euler[2]);
    bool differs = false;
    for (u32 k = 0; k < 4; ++k) {
        differs = differs || Differs(R<float>(p + offsetof(SceneNode, local_rotation[0]) + 4 * k), q[k]);
    }
    if (differs) {
        std::memcpy(reinterpret_cast<void*>(p + offsetof(SceneNode, local_rotation)), q, 16);
        W<u8>(p + offsetof(SceneNode, dirty_bits), R<u8>(p + offsetof(SceneNode, dirty_bits)) | 1);
    }
}
/// A Trico particle's frame: vtable + 0xe0, its timed end (+ 0x484 .. + 0x494), Refresh under the world read lock, its velocity
/// (+ 0x440), the camera-distance fade (+ 0x4b4, state + 0x4bc) and the speed-driven start / stop (mode + 0x478).
void TricoRun(u64 p, float dt) {
    VcallVoid(p, offsetof(ParticleObjectFunctions, step));
    if (R<u32>(p + offsetof(TricoParticle, is_timed)) != 0 && !(Kf(At::Number1_15) > R<float>(p + offsetof(TricoParticle, run_time))) && R<u32>(p + offsetof(TricoParticle, fade_state)) != 2) {
        const float end = R<float>(p + offsetof(TricoParticle, run_time));
        const float t = dt + R<float>(p + offsetof(TricoParticle, run_clock));
        W<float>(p + offsetof(TricoParticle, run_clock), t);
        if (R<u32>(p + offsetof(TricoParticle, run_ended)) != 0) {
            const float at = R<float>(p + offsetof(TricoParticle, restart_time));
            if (!(0.f > at) && t >= at) {
                CallA(At::RunTricoParticles, p);
                W<u32>(p + offsetof(TricoParticle, run_clock), 0);
            }
        } else if (t >= end) {
            CallA(At::RunTricoParticles, p);
            W<u64>(p + offsetof(TricoParticle, run_clock), 0x100000000ull);
        }
    }
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    WorldReadLock(world);
    CallA(At::Refresh, p);
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    const float x = R<float>(p + offsetof(SceneNode, position[0])), y = R<float>(p + offsetof(SceneNode, position[1])), z = R<float>(p + offsetof(SceneNode, position[2]));
    const u32 w = R<u32>(p + offsetof(SceneNode, position[3]));
    const float vx = x - R<float>(p + offsetof(TricoParticle, last_position[0])), vz = z - R<float>(p + offsetof(TricoParticle, last_position[2])), vy = y - R<float>(p + offsetof(TricoParticle, last_position[1]));
    W<float>(p + offsetof(TricoParticle, velocity[0]), vx);
    W<float>(p + offsetof(TricoParticle, velocity[1]), vy);
    W<float>(p + offsetof(TricoParticle, velocity[2]), vz);
    W<u32>(p + offsetof(TricoParticle, velocity[3]), w);
    W<float>(p + offsetof(TricoParticle, last_position[0]), x);
    W<float>(p + offsetof(TricoParticle, last_position[1]), y);
    W<float>(p + offsetof(TricoParticle, last_position[2]), z);
    W<u32>(p + offsetof(TricoParticle, last_position[3]), w);
    if ((R<u8>(p + offsetof(TricoParticle, behaviour_bits)) & 8) != 0) {
        float r = R<float>(p + offsetof(TricoParticle, fade_distance));
        if (0.f >= r) {
            r = R<float>(p + offsetof(TricoParticle, default_fade_distance));
        }
        const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, trico_particles));
        const u64 cam = m != 0 ? m + offsetof(TricoParticleManager, camera_matrix) : Global(At::DefaultCameraMatrix);
        if (const u32 state = R<u32>(p + offsetof(TricoParticle, fade_state)); state <= 3) {
            const float dx = x - R<float>(cam + offsetof(CameraMatrix, position[0])), dz = z - R<float>(cam + offsetof(CameraMatrix, position[2])), dy = R<float>(p + offsetof(SceneNode, position[1])) - R<float>(cam + offsetof(CameraMatrix, position[1]));
            const float far_at = r + Kf(At::Number9_2);
            const float dist = NewtonLength((dy * dy + dx * dx) + dz * dz);
            const float ratio = (dist - r) * Kf(At::Number0_2_2);
            const auto go_far = [&] {
                if ((R<u8>(p + offsetof(TricoParticle, flag_bytes[0])) & 2) != 0) {
                    VcallArg(p, offsetof(ParticleObjectFunctions, end), 0);
                    VcallVoid(p, offsetof(ParticleObjectFunctions, slot_90));
                }
                W<u32>(p + offsetof(TricoParticle, fade_state), 2);
            };
            const auto fade = [&] {
                const float v = Kf(At::Number1_15) - ratio;
                float a = (v < Kf(At::Number1_15) || v != v) ? v : 1.f;
                if (v < Kf(At::Number0_7) || v != v) {
                    a = 0.f;
                }
                W<float>(p + offsetof(TricoParticle, camera_fade), a);
                W<u32>(p + offsetof(TricoParticle, fade_state), 1);
            };
            const auto show = [&] {
                if ((R<u8>(p + offsetof(TricoParticle, flag_bytes[0])) & 2) == 0) {
                    VcallVoid(p, offsetof(ParticleObjectFunctions, start));
                }
            };
            W<float>(p + offsetof(TricoParticle, camera_fade), state == 0 ? 1.f : 0.f);
            if (!(far_at > dist)) {
                W<float>(p + offsetof(TricoParticle, camera_fade), 0.f);
                go_far();
            } else if (state == 0) {
                if (!(r > dist)) {
                    fade();
                }
            } else if (state == 1) {
                if (!(r > dist)) {
                    fade();
                } else {
                    W<float>(p + offsetof(TricoParticle, camera_fade), 1.f);
                    W<u32>(p + offsetof(TricoParticle, fade_state), 0);
                    show();
                }
            } else if (state == 2) {
                if (!(dist >= r + Kf(At::Number7))) {
                    show();
                    W<u32>(p + offsetof(TricoParticle, fade_state), 3);
                }
            } else if (!(dist >= r + Kf(At::Number5_2))) {
                fade();
            }
        }
    }
    if (const u32 mode = R<u32>(p + offsetof(TricoParticle, speed_mode)); mode != 0) {
        const float limit = R<float>(p + offsetof(TricoParticle, speed_limit));
        const float speed = NewtonLength((vx * vx + vz * vz) + vy * vy);
        W<float>(p + offsetof(TricoParticle, speed), speed);
        const float t = dt + R<float>(p + offsetof(TricoParticle, speed_clock));
        W<float>(p + offsetof(TricoParticle, speed_clock), t);
        const u32 f = R<u32>(p + offsetof(TricoParticle, flag_bytes[0]));
        const auto start = [&] {
            if ((f & 0xe) != 2) {
                VcallVoid(p, offsetof(ParticleObjectFunctions, start));
            }
        };
        if (mode == 3) {
            if (speed >= limit) {
                start();
            } else if ((f & 2) != 0) {
                VcallVoid(p, offsetof(ParticleObjectFunctions, stop));
            }
        } else if (mode == 2) {
            if (speed >= limit) {
                if ((f & 2) != 0 && t > R<float>(p + offsetof(TricoParticle, least_run_time))) {
                    VcallArg(p, offsetof(ParticleObjectFunctions, stop_with), 0);
                }
            } else if ((f & 2) == 0) {
                VcallVoid(p, offsetof(ParticleObjectFunctions, start));
            }
        } else if (mode == 1) {
            if (!(speed >= limit)) {
                start();
            } else if ((f & 2) != 0 && t > R<float>(p + offsetof(TricoParticle, least_run_time))) {
                VcallVoid(p, offsetof(ParticleObjectFunctions, stop));
            }
        }
    }
}
/// The frame's events (queue + 0x88) for the named particle groups.
void TricoEvents(u64 t) {
    u64 ev = 0;
    while (static_cast<u32>(CallA(At::PopEvent, R<u64>(t + offsetof(TricoParticleManager, event_queue)), reinterpret_cast<u64>(&ev))) != 0) {
        tp_events.fetch_add(1, std::memory_order_relaxed);
        const u32 type = R<u32>(ev + offsetof(GameMessage, name)), group = R<u32>(ev + offsetof(GameMessage, argument_name));
        const bool quiet = 0.f >= R<float>(t + offsetof(TricoParticleManager, quiet_time));
        if (type == R<u32>(Global(At::StepAllTricoParticlesMessage))) {
            EachInGroup(t, group, [](u64 o) { VcallVoid(o, offsetof(ParticleObjectFunctions, start)); });
        } else if (type == R<u32>(Global(At::RestartQuietTricoParticlesMessage))) {
            if (quiet) {
                EachInGroup(t, group, [](u64 o) {
                    if (o != 0 && (R<u8>(o + offsetof(TricoParticle, flag_bytes[3])) & 0x40) == 0) {
                        CallA(At::RunTricoParticles, o);
                    }
                });
            }
        } else if (type == R<u32>(Global(At::RestartTricoParticlesOfNameMessage))) {
            if (quiet) {
                const u32 name = R<u32>(ev + offsetof(GameMessage, object_name));
                EachInGroup(t, group, [name](u64 o) {
                    if (o != 0 && (R<u8>(o + offsetof(TricoParticle, flag_bytes[3])) & 0x40) == 0 && (R<u64>(o + offsetof(TricoParticle, owner)) == 0 || name == R<u32>(R<u64>(o + offsetof(TricoParticle, owner)) + offsetof(SceneNode, name)))) {
                        CallA(At::RunTricoParticles, o);
                    }
                });
            }
        } else if (type == R<u32>(Global(At::StopTricoParticlesMessage))) {
            EachInGroup(t, group, [](u64 o) { VcallArg(o, offsetof(ParticleObjectFunctions, stop_with), 0); });
        } else if (type == R<u32>(Global(At::TricoParticlesOfOwnerMessage))) {
            const u64 owner = NamedOfClass(R<u32>(ev + offsetof(GameMessage, object_name)), At::NamedClass);
            if (owner == 0) {
                continue;
            }
            if (group == 0) {
                CallA(At::VisitTricoGroupOwner, owner);
            } else if (GroupOf(t, group) != 0 && R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)) != 0) {
                EachInGroup(t, group, [owner](u64 o) {
                    for (u64 up = R<u64>(o + offsetof(SceneNode, parent)); up != 0; up = R<u64>(up + offsetof(SceneNode, parent))) {
                        if (up == owner) {
                            VcallArg(o, offsetof(ParticleObjectFunctions, stop_with), 0);
                            break;
                        }
                    }
                });
            }
        } else if (type == R<u32>(Global(At::TricoParticleGroupMessage))) {
            EachInGroup(t, group, [](u64 o) { VcallVoid(o, offsetof(ParticleObjectFunctions, slot_90)); });
        } else if (type == R<u32>(Global(At::TricoParticleCountMessage))) {
            W<s32>(t + offsetof(TricoParticleManager, counted_events), R<s32>(t + offsetof(TricoParticleManager, counted_events)) + 1);
        } else if (type == R<u32>(Global(At::TricoParticlePlayerMessage))) {
            const u64 a = NamedOfClass(R<u32>(ev + offsetof(GameMessage, object_name)), At::MessageTargetClass);
            const u64 text = Global(At::TextPlayer); // "Player"
            const u32 player = static_cast<u32>(CallA(At::NameId, text, CallA(At::NameHash, text) & 0xffffffffu, u64{6}, u64{1}));
            const u64 b = NamedOfClass(player, At::MessageTargetClass);
            NameUnref(player);
            if (a != 0 && b != 0 && reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(a, offsetof(MessageTargetFunctions, accepts)))(a, b, 0) == 0) {
                continue;
            }
            const s32 v = R<s32>(t + offsetof(TricoParticleManager, counted_events)) - 1;
            W<s32>(t + offsetof(TricoParticleManager, counted_events), v < 0 ? 0 : v);
        }
    }
    if (ev != 0) {
        const u64 last = ev;
        ev = 0;
        Release(last);
    }
}
} // namespace

u64 TricoProcBody(u64 t);
u64 PS4_SYSV_ABI TricoProcTick(u64 t, u64, u64, u64, u64, u64, u64, u64) {
    const auto t0 = std::chrono::steady_clock::now();
    const u64 r = TricoProcBody(t);
    tp_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    return r;
}
u64 TricoProcBody(u64 t) {
    tp_runs.fetch_add(1, std::memory_order_relaxed);
    W<u32>(t + offsetof(TricoParticleManager, step_state), 3);
    const float scale = R<float>(Global(At::TricoParticleStepScale));
    W<float>(Global(At::ParticleStepScale), scale);
    if (R<u32>(t + offsetof(TricoParticleManager, step_runs)) == 0) {
        W<u32>(t + offsetof(TricoParticleManager, step_state), 0);
        return 1ull << 63;
    }
    const float dt = scale * R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    // 1. the camera (world + 0x2c8): its matrices and position step
    if (const u64 cam = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)) + offsetof(World, active_camera)); cam != 0) {
        std::memcpy(reinterpret_cast<void*>(t + offsetof(TricoParticleManager, world_to_camera)), reinterpret_cast<const void*>(cam + offsetof(SceneNode, world_to_local)), 0x40);
        std::memcpy(reinterpret_cast<void*>(t + offsetof(TricoParticleManager, camera_matrix)), reinterpret_cast<const void*>(cam + offsetof(SceneNode, local_to_world)), 0x40);
        W<u32>(t + offsetof(TricoParticleManager, near_distance), R<u32>(cam + offsetof(SceneCamera, near_distance)));
        const float x = R<float>(cam + offsetof(SceneNode, world_to_local[2])), y = R<float>(cam + offsetof(SceneNode, world_to_local[6])), z = R<float>(cam + offsetof(SceneNode, world_to_local[10]));
        W<float>(t + offsetof(TricoParticleManager, camera_axis_step[0]), x - R<float>(t + offsetof(TricoParticleManager, camera_axis[0])));
        W<float>(t + offsetof(TricoParticleManager, camera_axis_step[1]), y - R<float>(t + offsetof(TricoParticleManager, camera_axis[1])));
        W<float>(t + offsetof(TricoParticleManager, camera_axis_step[2]), z - R<float>(t + offsetof(TricoParticleManager, camera_axis[2])));
        W<float>(t + offsetof(TricoParticleManager, camera_axis_step[3]), 1.f);
        W<float>(t + offsetof(TricoParticleManager, camera_axis[0]), x);
        W<float>(t + offsetof(TricoParticleManager, camera_axis[1]), y);
        W<float>(t + offsetof(TricoParticleManager, camera_axis[2]), z);
        W<float>(t + offsetof(TricoParticleManager, camera_axis[3]), 1.f);
    }
    // 2. events, the quiet timer
    TricoEvents(t);
    if (const float q = R<float>(t + offsetof(TricoParticleManager, quiet_time)); !(0.f >= q)) {
        W<float>(t + offsetof(TricoParticleManager, quiet_time), q - dt);
    }
    // 3. new particles (+ 0x10) into the slot table (+ 0x28, 0x800 slots, used count in [TricoParticleSlotsUsed]); the ones that do not fit are marked
    ArrayLock(t + offsetof(TricoParticleManager, fresh));
    const u32 base = R<u32>(Global(At::TricoParticleSlotsUsed));
    u32 stored = 0;
    for (u32 j = R<u32>(t + offsetof(TricoParticleManager, fresh.count)); j-- > 0;) {
        const u64 fresh = R<u64>(R<u64>(t + offsetof(TricoParticleManager, fresh.data)) + 8ull * j);
        if (base + stored > 0x7ff) {
            W<u32>(fresh + offsetof(SceneNode, state_flags), R<u32>(fresh + offsetof(SceneNode, state_flags)) | 0x80);
            tp_overflow.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        SwapRef(R<u64>(t + offsetof(TricoParticleManager, slots)) + 8ull * (base + stored), fresh);
        ++stored;
    }
    W<u32>(Global(At::TricoParticleSlotsUsed), base + stored);
    ArrayReleaseAll(t + offsetof(TricoParticleManager, fresh));
    ArrayUnlock(t + offsetof(TricoParticleManager, fresh));
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(t + offsetof(TricoParticleManager, taken_word))).exchange(0);
    // 4. every slot from the top: empty slots and particles only the table holds leave; the rest set up (first frames) and run
    bool dropped = false;
    s32 setups = 0;
    for (u32 i = R<u32>(Global(At::TricoParticleSlotsUsed)); i-- > 0;) {
        tp_slots.fetch_add(1, std::memory_order_relaxed);
        const u64 at = R<u64>(t + offsetof(TricoParticleManager, slots)) + 8ull * i;
        const u64 p = R<u64>(at);
        if (p == 0) {
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(at)).exchange(0));
            dropped = true;
            continue;
        }
        if (R<u32>(p + offsetof(CountedObject, references)) == 1 && (R<u8>(p + offsetof(SceneNode, state_bits)) & 2) != 0) {
            W<u8>(p + offsetof(SceneNode, state_flags), R<u8>(p + offsetof(SceneNode, state_flags)) | 0x80);
            VcallArg(R<u64>(R<u64>(t + offsetof(TricoParticleManager, slots)) + 8ull * i), offsetof(ParticleObjectFunctions, end), 1);
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(R<u64>(t + offsetof(TricoParticleManager, slots)) + 8ull * i)).exchange(0));
            dropped = true;
            tp_dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (R<u64>(p + offsetof(TricoParticle, attached_to)) == 0 || (R<u8>(p + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        if ((R<u8>(p + offsetof(TricoParticle, flag_bytes[3])) & 0x20) == 0) {
            if (setups > 0x1d || R<u64>(p + offsetof(SceneNode, parent)) == 0) {
                continue;
            }
            if (VcallU32(p, offsetof(ParticleObjectFunctions, can_set_up)) != 0) {
                tp_setups.fetch_add(1, std::memory_order_relaxed);
                TricoSetup(p);
            }
            ++setups;
        }
        tp_running.fetch_add(1, std::memory_order_relaxed);
        TricoRun(p, dt);
    }
    // 5. the frame's lists of particle users rebuilt when asked (+ 0x21b4: two classes, + 0x21b0: one)
    for (const u32 at : {u32{offsetof(TricoParticleManager, gathered_users[0])}, u32{offsetof(TricoParticleManager, gathered_users[1])}, u32{offsetof(TricoParticleManager, gathered_users[2])}}) {
        ArrayReleaseAll(t + at);
    }
    if (R<u32>(t + offsetof(TricoParticleManager, gather_first_two)) != 0) {
        GatherClass(t + offsetof(TricoParticleManager, gathered_users), At::LightClass, At::KeepTricoLightFilter);
        GatherClass(t + offsetof(TricoParticleManager, gathered_users[1]), At::SceneThirdGatheredClass, At::KeepTricoSecondFilter);
    }
    if (R<u32>(t + offsetof(TricoParticleManager, gather_third)) != 0) {
        GatherClass(t + offsetof(TricoParticleManager, gathered_users[2]), At::ProjectorClass, At::KeepTricoThirdFilter);
    }
    W<u64>(t + offsetof(TricoParticleManager, gather_third), 0);
    // 6. pending starts (+ 0x274 bit 29, once: + 0x4c0) and stops (sign bit)
    for (u32 i = 0; i < R<u32>(Global(At::TricoParticleSlotsUsed)); ++i) {
        const u64 p = R<u64>(R<u64>(t + offsetof(TricoParticleManager, slots)) + 8ull * i);
        if (p == 0) {
            continue;
        }
        if ((R<u32>(p + offsetof(TricoParticle, flag_bytes[0])) & 0x20000000) != 0) {
            const u64 once = R<u64>(p + offsetof(TricoParticle, start_done));
            if (static_cast<u32>(once) == 0) {
                if (const u64 s = R<u64>(p + offsetof(TricoParticle, effect)); s != 0) {
                    if (VcallU32(s, offsetof(TricoEffectFunctions, wants_first_step)) != 0) {
                        CallA(At::TricoParticleFirstStep, p);
                    }
                    if (R<u32>(p + offsetof(TricoParticle, start_extra)) != 0 || (R<u8>(p + offsetof(TricoParticle, start_bits)) & 1) != 0) {
                        CallA(At::TricoParticleSecondStep, p);
                    }
                    W<u32>(p + offsetof(TricoParticle, start_done), 1);
                }
            } else if (R<u32>(t + offsetof(TricoParticleManager, restart_wanted)) != 0 && (once >> 32) != 0) {
                if (const u64 s = R<u64>(p + offsetof(TricoParticle, effect)); s != 0 && VcallU32(s, offsetof(TricoEffectFunctions, wants_first_step)) != 0) {
                    CallA(At::TricoParticleFirstStep, p);
                }
            }
        }
        if (const u32 f = R<u32>(p + offsetof(TricoParticle, flag_bytes[0])); static_cast<s32>(f) < 0) {
            W<u32>(p + offsetof(TricoParticle, flag_bytes[0]), f & 0x7fffffff);
            W<u8>(p + offsetof(SceneNode, dirty_bits), R<u8>(p + offsetof(SceneNode, dirty_bits)) & 0xcf);
            if (const u64 s = R<u64>(p + offsetof(TricoParticle, effect)); s != 0) {
                VcallVoid(s, offsetof(TricoEffectFunctions, slot_d8));
            }
        }
    }
    W<u32>(t + offsetof(TricoParticleManager, restart_wanted), 0);
    if (dropped) {
        CallA(At::TricoManagerFirstStep, t);
    }
    CallA(At::TricoManagerSecondStep, t);
    // 7. the draw lists (+ 0x58) built by jobs of 64
    CallA(At::BuildTricoDrawLists, t + offsetof(TricoParticleManager, step_list));
    if (u32 left = R<u32>(t + offsetof(TricoParticleManager, step_list.count)); left != 0 && R<u32>(t + offsetof(TricoParticleManager, step_runs)) != 0) {
        u32 from = 0;
        while (left != 0) {
            const u32 chunk = left > 0x40 ? 0x40 : left;
            Job(Global(At::TricoBodySetupJob), 0x20, At::TricoBodySetupJobFunctions, [&](u64 job) {
                W<u64>(job + offsetof(ParticleRangeJob, range.list), t + offsetof(TricoParticleManager, step_list));
                W<u32>(job + offsetof(ParticleRangeJob, range.first), from);
                W<u32>(job + offsetof(ParticleRangeJob, range.end), from + chunk);
            });
            from += chunk;
            left -= chunk;
        }
    }
    ArrayUnlock(t + offsetof(TricoParticleManager, step_list));
    W<u32>(t + offsetof(TricoParticleManager, step_state), 0);
    return 1ull << 63;
}

namespace {
std::atomic<u64> ts_runs{0}, ts_bodies{0}, ts_spheres{0}, ts_pools{0}, ts_splashes{0}, ts_returned{0};

/// An engine array (data, count + 8, capacity + 0xc, allocator + 0x10) grown by one element of `size` bytes (step at most `step_cap`,
/// allocator alignment `align`); the new element's address.
u64 PushSlot(u64 a, u32 size, u32 step_cap, u32 align) {
    const u32 index = R<u32>(a + offsetof(GameArray, count));
    const u32 count = index + 1;
    W<u32>(a + offsetof(GameArray, count), count);
    if (count > R<u32>(a + offsetof(GameArray, capacity))) {
        u32 step = (count >> 1) + 1;
        step = step >= step_cap ? step_cap : step;
        u32 capacity = step + count;
        capacity = capacity >= 0x1fffffff ? 0x1fffffff : capacity;
        W<u32>(a + offsetof(GameArray, capacity), capacity);
        const u64 old = R<u64>(a);
        u64 fresh;
        if (old != 0) {
            const u32 header = BlockWord(old);
            const u64 owner = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, old, capacity * size, align, 1);
        } else {
            const u64 owner = AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, capacity * size, align, 1);
        }
        W<u64>(a, fresh);
    }
    return R<u64>(a) + u64{index} * size;
}
/// A counted-pointer array emptied and sized to `n` empty slots (capacity exactly `n`), as the engine resets the Trico splash pools.
void ResetSlots(u64 a, u32 n) {
    u64 cc = R<u64>(a + offsetof(GameArray, count));
    for (u32 i = 0; i < static_cast<u32>(cc);) {
        const u64 at = R<u64>(a) + 8ull * i;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
        cc = R<u64>(a + offsetof(GameArray, count));
        ++i;
    }
    W<u32>(a + offsetof(GameArray, count), 0);
    if (static_cast<u32>(cc >> 32) != n) {
        W<u32>(a + offsetof(GameArray, capacity), n);
        const u64 old = R<u64>(a);
        u64 fresh;
        if (old != 0) {
            const u32 header = BlockWord(old);
            const u64 owner = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, old, n * 8u, 8, 1);
        } else {
            const u64 owner = AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, n * 8u, 8, 1);
        }
        W<u64>(a, fresh);
    }
    if (n != 0) {
        W<u32>(a + offsetof(GameArray, count), n);
        for (u32 i = 0; i < R<u32>(a + offsetof(GameArray, count)); ++i) {
            W<u64>(R<u64>(a) + 8ull * i, 0);
        }
    }
}
/// The tail segment of a bone name: "Tail_End" is 24, "Tail_<n>" is n, else -1.
u32 TailIndex(const char* name) {
    if (std::strstr(name, "Tail_End") != nullptr) {
        return 0x18;
    }
    const char* tail = std::strstr(name, "Tail");
    if (tail == nullptr) {
        return 0xffffffffu;
    }
    return static_cast<u32>(CallA(At::Strtoul, reinterpret_cast<u64>(tail + 5), u64{0}, u64{10}));
}
/// A name looked up from text (create = 0) and pushed into a name array (4-byte ids, step at most 0x100000).
void NamePush(u64 a, u64 text, u32 length) {
    const u32 id = InternFixed(Global(text), length);
    const u64 slot = PushSlot(a, 4, 0x100000, 4);
    NameRefRaw(id);
    W<u32>(slot, id);
    NameUnref(id);
}
/// First frames of a Trico body: its effect pool and water class, the bone names, three splash emitters (table SplashSetups), then a sphere
/// per matching bone mesh (bounds of its vertices) with the vertices copied.
bool TricoBodySetup(u64 e) {
    if (R<u32>(e + offsetof(TricoBody, bone_names.count)) == 0) {
        NamePush(e + offsetof(TricoBody, bone_names), At::TextRdFoot, 8);  // Rd_Foot_
        NamePush(e + offsetof(TricoBody, bone_names), At::TextRdHand, 8);  // Rd_Hand_
        NamePush(e + offsetof(TricoBody, bone_names), At::TextRdArmLow, 10); // Rd_ArmLow_
        NamePush(e + offsetof(TricoBody, bone_names), At::TextRdLegLow, 10); // Rd_LegLow_
        NamePush(e + offsetof(TricoBody, bone_names), At::TextRdLegUp, 9);  // Rd_LegUp_
        NamePush(e + offsetof(TricoBody, bone_names), At::TextRdFootBase, 12); // Rd_FootBase_
        NamePush(e + offsetof(TricoBody, bone_names), At::TextRdSpine4, 10); // Rd_Spine4_
        NamePush(e + offsetof(TricoBody, bone_names), At::TextRdTail, 8);  // Rd_Tail_
    }
    if (R<u32>(e + offsetof(TricoBody, splash_emitters.count)) == 0) {
        for (u64 k = 0; k != 3; ++k) {
            const u64 s = ClassDefault(At::SplashClass);
            u64 held = s;
            AddRef(s);
            CallA(At::PrepareSplashEmitters, e + offsetof(TricoBody, splash_emitters), reinterpret_cast<u64>(&held));
            Release(s);
            const u64 row = Global(At::SplashSetups) + sizeof(SplashSetup) * k;
            W<u32>(s + offsetof(SplashEmitter, flags), R<u32>(row));
            W<u64>(s + offsetof(SplashEmitter, pool_size), R<u64>(row + offsetof(SplashSetup, pool_size)));
            W<u64>(s + offsetof(SplashEmitter, least_rise_speed), R<u64>(row + offsetof(SplashSetup, least_rise_speed)));
            const char* text = reinterpret_cast<const char*>(R<u64>(row + offsetof(SplashSetup, effect_name)));
            u32 id = 0;
            if (text[0] != 0) {
                id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
            }
            u64 res = 0;
            u32 key = id;
            CallA(At::RequestResource, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)), reinterpret_cast<u64>(&res), reinterpret_cast<u64>(&key), u64{0});
            NameUnref(key);
            SwapRef(s + offsetof(SplashEmitter, effect), res);
        }
    }
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } parts{0, 0, 0, ThreadAllocatorIndex(), 0};
    u64 body = R<u64>(e + offsetof(TricoBody, object));
    if ((R<u8>(e + offsetof(TricoBody, state_bits)) & 0x10) != 0) {
        body = R<u64>(body + offsetof(SceneNode, parent));
    }
    if (body == 0) {
        FreeBlock(parts.data);
        return false;
    }
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    WorldReadLock(world);
    CallA(At::CollectBodyParts, body, reinterpret_cast<u64>(&parts));
    const u32 n = parts.count;
    for (u32 i = 0; i != n; ++i) {
        const u64 o = R<u64>(parts.data + 8ull * i);
        const char* name = NameTextOf(R<u32>(o + offsetof(SceneNode, name)));
        bool match = false;
        for (u32 k = 0, names = R<u32>(e + offsetof(TricoBody, bone_names.count)); k < names && !match; ++k) {
            match = std::strstr(name, NameTextOf(R<u32>(R<u64>(e + offsetof(TricoBody, bone_names.data)) + 4ull * k))) != nullptr;
        }
        if (!match) {
            continue;
        }
        u32 next = 0;
        const u64 mesh = NextComponent(o, At::ChainBodyClass, next);
        struct alignas(16) {
            u64 data;
            u32 count, capacity, allocator, lock;
            u64 owner;
        } verts{0, 0, 0, ThreadAllocatorIndex(), 0, mesh};
        AddRef(mesh);
        CallA(At::CollectSplashVertices, reinterpret_cast<u64>(&verts), R<u64>(mesh + offsetof(BodyMesh, mesh_data)));
        const u32 nv = verts.count;
        float lo[3]{0.f, 0.f, 0.f}, hi[3]{0.f, 0.f, 0.f};
        for (u32 v = 0; v != nv; ++v) {
            for (u32 a = 0; a < 3; ++a) {
                const float x = R<float>(verts.data + sizeof(SplashVertex) * v + 4 * a);
                lo[a] = lo[a] < x ? lo[a] : x;
                hi[a] = hi[a] > x ? hi[a] : x;
            }
        }
        const float dx = lo[0] - hi[0], dy = lo[1] - hi[1], dz = lo[2] - hi[2];
        const float sq = (dy * dy + dx * dx) + dz * dz;
        const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
        const float len = sq == Kf(At::Number0_10) ? 0.f : ((y * y) * sq + Kf(At::NumberMinus3_15)) * ((y * Kf(At::NumberMinus0_5_15)) * sq);
        const float sphere[4] = {(lo[0] + hi[0]) * Kf(At::Number0_5_17), (lo[1] + hi[1]) * Kf(At::Number0_5_18), (lo[2] + hi[2]) * Kf(At::Number0_5_19),
                                 len * Kf(At::Number0_5_20)};
        const u32 tail = TailIndex(NameTextOf(R<u32>(R<u64>(mesh + offsetof(BodyMesh, object)) + offsetof(SceneNode, part_name))));
        const u64 c = PushSlot(e + offsetof(TricoBody, spheres), u32{sizeof(BoneSphere)}, 0x10000, 0x10);
        W<u32>(c, tail);
        std::memcpy(reinterpret_cast<void*>(c + offsetof(BoneSphere, sphere)), sphere, 16);
        W<u64>(c + offsetof(BoneSphere, vertices.data), 0);
        W<u32>(c + offsetof(BoneSphere, vertices.count), nv);
        W<u32>(c + offsetof(BoneSphere, vertices.capacity), nv);
        W<u32>(c + offsetof(BoneSphere, vertices.allocator), ThreadAllocatorIndex());
        W<u32>(c + offsetof(BoneSphere, vertices.lock), 0);
        if (nv != 0) {
            const u64 owner = AllocatorAt(R<u32>(c + offsetof(BoneSphere, vertices.allocator)));
            const u64 copy = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, nv * u32{sizeof(SplashVertex)}, 0x10, 1);
            W<u64>(c + offsetof(BoneSphere, vertices.data), copy);
            for (u32 v = 0; v != nv; ++v) {
                std::memcpy(reinterpret_cast<void*>(copy + sizeof(SplashVertex) * v), reinterpret_cast<const void*>(verts.data + sizeof(SplashVertex) * v), offsetof(SplashVertex, pause) + sizeof(float));
            }
        }
        W<u64>(c + offsetof(BoneSphere, mesh), verts.owner);
        AddRef(verts.owner);
        if (const u64 held = verts.owner; held != 0) {
            verts.owner = 0;
            Release(held);
        }
        FreeBlock(verts.data);
        ts_spheres.fetch_add(1, std::memory_order_relaxed);
    }
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    for (u32 i = 0; i < n; ++i) {
        const u64 at = parts.data + 8ull * i;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    FreeBlock(parts.data);
    return true;
}
/// A splash emitter's particle pool (+ 0x30 of them) made once its effect is known: free list + 0x70 (count + 0x88), live list + 0x50
/// (count + 0x68), particles from the effect's class (CreatePooledObject) marked + 0x280 bit 0.
void TricoSplashPool(u64 s) {
    const u32 n = R<u32>(s + offsetof(SplashEmitter, pool_size));
    ResetSlots(s + offsetof(SplashEmitter, free_splashes), n);
    ResetSlots(s + offsetof(SplashEmitter, busy_splashes), n);
    W<u32>(s + offsetof(SplashEmitter, free_count), 0);
    W<u32>(s + offsetof(SplashEmitter, busy_count), 0);
    for (u32 i = 0; i != n; ++i) {
        const u64 effect = R<u64>(s + offsetof(SplashEmitter, effect));
        const u64 cls = R<u64>(effect + offsetof(SceneNode, class_record));
        u64 p = 0;
        if ((R<u8>(cls + offsetof(ClassRecord, flags)) & 2) == 0) {
            const u32 serial = std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::LastObjectSerial))).fetch_add(1) + 1;
            p = CallA(At::CreatePooledObject, cls, u64{1}, effect, u64{serial});
        }
        W<u8>(p + offsetof(TricoParticle, pool_bits), R<u8>(p + offsetof(TricoParticle, pool_bits)) | 1);
        const s32 k = R<s32>(s + offsetof(SplashEmitter, free_count));
        W<s32>(s + offsetof(SplashEmitter, free_count), k + 1);
        SwapRef(R<u64>(s + offsetof(SplashEmitter, free_splashes.data)) + 8ll * k, p);
    }
    ts_pools.fetch_add(1, std::memory_order_relaxed);
}
/// The frame of a Trico body: finished splashes back to their pools, each bone sphere's vertices moved with the body (speeds + 0x50 /
/// + 0x54, facing rotations + 0x30 / + 0x40, cool-down + 0x58), and a splash started where a vertex meets water fast enough.
void TricoBodyFrame(u64 e, float dt, float inv_dt) {
    const u32 name = R<u32>(R<u64>(e + offsetof(TricoBody, tail)) + offsetof(TailRecord, end_name));
    NameRefRaw(name);
    if (R<u32>(e + offsetof(TricoBody, tail_name)) != name) {
        NameRefRaw(name);
        NameDrop(e + offsetof(TricoBody, tail_name));
        W<u32>(e + offsetof(TricoBody, tail_name), name);
        W<u32>(e + offsetof(TricoBody, tail_index), TailIndex(NameTextOf(name)));
    }
    for (u32 si = 0; si < R<u32>(e + offsetof(TricoBody, splash_emitters.count)); ++si) {
        const u64 s = R<u64>(R<u64>(e + offsetof(TricoBody, splash_emitters.data)) + 8ull * si);
        for (s64 k = R<s32>(s + offsetof(SplashEmitter, busy_count)); k >= 1; --k) {
            if ((R<u8>(R<u64>(R<u64>(s + offsetof(SplashEmitter, busy_splashes.data)) + 8ull * (k - 1)) + offsetof(TricoParticle, flag_bytes[0])) & 2) != 0) {
                continue;
            }
            const s32 j = R<s32>(s + offsetof(SplashEmitter, free_count));
            W<s32>(s + offsetof(SplashEmitter, free_count), j + 1);
            SwapRef(R<u64>(s + offsetof(SplashEmitter, free_splashes.data)) + 8ll * j, R<u64>(R<u64>(s + offsetof(SplashEmitter, busy_splashes.data)) + 8ull * (k - 1)));
            const s32 last = R<s32>(s + offsetof(SplashEmitter, busy_count)) - 1;
            W<s32>(s + offsetof(SplashEmitter, busy_count), last);
            SwapRef(R<u64>(s + offsetof(SplashEmitter, busy_splashes.data)) + 8ull * (k - 1), R<u64>(R<u64>(s + offsetof(SplashEmitter, busy_splashes.data)) + 8ll * last));
            ts_returned.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const auto turn = reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float, float, float)>(Global(At::RotationBetween));
    for (u32 ci = 0; ci < R<u32>(e + offsetof(TricoBody, spheres.count)); ++ci) {
        const u64 c = R<u64>(e + offsetof(TricoBody, spheres.data)) + sizeof(BoneSphere) * ci;
        if (R<s32>(c) > R<s32>(e + offsetof(TricoBody, tail_index))) {
            continue;
        }
        const u64 m = R<u64>(R<u64>(c + offsetof(BoneSphere, mesh)) + offsetof(BodyMesh, object));
        for (u32 vi = 0; vi < R<u32>(c + offsetof(BoneSphere, vertices.count)); ++vi) {
            const u64 v = R<u64>(c + offsetof(BoneSphere, vertices.data)) + sizeof(SplashVertex) * vi;
            const float m70 = R<float>(m + offsetof(SceneNode, local_to_world[0])), m80 = R<float>(m + offsetof(SceneNode, local_to_world[4])), m90 = R<float>(m + offsetof(SceneNode, local_to_world[8]));
            const float m74 = R<float>(m + offsetof(SceneNode, local_to_world[1])), m84 = R<float>(m + offsetof(SceneNode, local_to_world[5])), m94 = R<float>(m + offsetof(SceneNode, local_to_world[9]));
            const float m78 = R<float>(m + offsetof(SceneNode, local_to_world[2])), m88 = R<float>(m + offsetof(SceneNode, local_to_world[6])), m98 = R<float>(m + offsetof(SceneNode, local_to_world[0xa]));
            const float px = R<float>(v), py = R<float>(v + offsetof(SplashVertex, position[1])), pz = R<float>(v + offsetof(SplashVertex, position[2]));
            const float x = ((m80 * py + m70 * px) + m90 * pz) + R<float>(m + offsetof(SceneNode, local_to_world[0xc]));
            const float y = ((m84 * py + m74 * px) + m94 * pz) + R<float>(m + offsetof(SceneNode, local_to_world[0xd]));
            const float z = ((m88 * py + m78 * px) + m98 * pz) + R<float>(m + offsetof(SceneNode, local_to_world[0xe]));
            const float nx = R<float>(v + offsetof(SplashVertex, normal[0])), ny = R<float>(v + offsetof(SplashVertex, normal[1])), nz = R<float>(v + offsetof(SplashVertex, normal[2]));
            const float wx = (m80 * ny + m70 * nx) + m90 * nz;
            const float wy = (m84 * ny + m74 * nx) + m94 * nz;
            const float wz = (m88 * ny + m78 * nx) + m98 * nz;
            const float ex = x - R<float>(v + offsetof(SplashVertex, world_position[0])), ey = y - R<float>(v + offsetof(SplashVertex, world_position[1])), ez = z - R<float>(v + offsetof(SplashVertex, world_position[2]));
            W<float>(v + offsetof(SplashVertex, normal_speed), ((wy * ey + wx * ex) + wz * ez) * inv_dt);
            W<float>(R<u64>(c + offsetof(BoneSphere, vertices.data)) + sizeof(SplashVertex) * vi + offsetof(SplashVertex, rise_speed), ey * inv_dt);
            const u64 v2 = R<u64>(c + offsetof(BoneSphere, vertices.data)) + sizeof(SplashVertex) * vi;
            W<float>(v2 + offsetof(SplashVertex, world_position[0]), x);
            W<float>(v2 + offsetof(SplashVertex, world_position[1]), y);
            W<float>(v2 + offsetof(SplashVertex, world_position[2]), z);
            W<float>(v2 + offsetof(SplashVertex, world_position[3]), 1.f);
            alignas(16) float q[4];
            turn(reinterpret_cast<u64>(q), 0.f, 0.f, Kf(At::Number1_16), wx, 0.f, wz);
            std::memcpy(reinterpret_cast<void*>(v2 + offsetof(SplashVertex, normal_facing)), q, 16);
            const u64 v3 = R<u64>(c + offsetof(BoneSphere, vertices.data)) + sizeof(SplashVertex) * vi;
            turn(reinterpret_cast<u64>(q), 0.f, 0.f, Kf(At::Number1_16), ex, ey, ez);
            std::memcpy(reinterpret_cast<void*>(v3 + offsetof(SplashVertex, move_facing)), q, 16);
            const u64 v4 = R<u64>(c + offsetof(BoneSphere, vertices.data)) + sizeof(SplashVertex) * vi;
            W<float>(v4 + offsetof(SplashVertex, pause), R<float>(v4 + offsetof(SplashVertex, pause)) - dt);
        }
        for (u32 si = 0; si < R<u32>(e + offsetof(TricoBody, splash_emitters.count)); ++si) {
            const u64 s = R<u64>(R<u64>(e + offsetof(TricoBody, splash_emitters.data)) + 8ull * si);
            if ((R<u8>(s + offsetof(SplashEmitter, flags)) & 1) != 0 || R<u64>(Global(At::RigEntityClass)) == 0) {
                continue;
            }
            u64 owner = NamedLive(R<u32>(s + offsetof(SplashEmitter, water_name)));
            if (owner != 0 && !IsClass(owner, At::RigEntityClass)) {
                owner = 0;
            }
            u64 water = 0;
            if (owner != 0) {
                AddRef(owner);
                WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
                CallA(At::AddWaterCallback, owner, Global(At::TricoWaterCallback), reinterpret_cast<u64>(&water));
                WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
            }
            if (water != 0) {
                AddRef(water);
                const u64 box = R<u64>(R<u64>(water + offsetof(WaterSurface, area)) + offsetof(ObjectComponent, object));
                const float cx = R<float>(c + offsetof(BoneSphere, sphere[0])), cy = R<float>(c + offsetof(BoneSphere, sphere[1])), cz = R<float>(c + offsetof(BoneSphere, sphere[2])), r = R<float>(c + offsetof(BoneSphere, sphere[3]));
                bool inside = box != 0;
                if (inside) {
                    const float sx = ((cy * R<float>(m + offsetof(SceneNode, local_to_world[4])) + cx * R<float>(m + offsetof(SceneNode, local_to_world[0]))) + cz * R<float>(m + offsetof(SceneNode, local_to_world[8]))) + R<float>(m + offsetof(SceneNode, local_to_world[0xc]));
                    inside = r + sx >= R<float>(box + offsetof(SceneNode, world_box_low[0])) && !(sx - r > R<float>(box + offsetof(SceneNode, world_box_high[0])));
                    if (inside) {
                        const float sy = ((cy * R<float>(m + offsetof(SceneNode, local_to_world[5])) + cx * R<float>(m + offsetof(SceneNode, local_to_world[1]))) + cz * R<float>(m + offsetof(SceneNode, local_to_world[9]))) + R<float>(m + offsetof(SceneNode, local_to_world[0xd]));
                        inside = r + sy >= R<float>(box + offsetof(SceneNode, world_box_low[1])) && !(sy - r > R<float>(box + offsetof(SceneNode, world_box_high[1])));
                        if (inside) {
                            const float sz =
                                ((cy * R<float>(m + offsetof(SceneNode, local_to_world[6])) + cx * R<float>(m + offsetof(SceneNode, local_to_world[2]))) + cz * R<float>(m + offsetof(SceneNode, local_to_world[0xa]))) + R<float>(m + offsetof(SceneNode, local_to_world[0xe]));
                            inside = sz + r >= R<float>(box + offsetof(SceneNode, world_box_low[2])) && !(sz - r > R<float>(box + offsetof(SceneNode, world_box_high[2])));
                        }
                    }
                }
                if (inside) {
                    for (u32 vi = 0; vi < R<u32>(c + offsetof(BoneSphere, vertices.count)); ++vi) {
                        const u64 v = R<u64>(c + offsetof(BoneSphere, vertices.data)) + sizeof(SplashVertex) * vi;
                        if (!(0.f >= R<float>(v + offsetof(SplashVertex, pause)))) {
                            continue;
                        }
                        alignas(16) float surface[4]{};
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(R<u64>(Global(At::WaterSurfaceFunction)))(reinterpret_cast<u64>(surface),
                                                                                                        water, v + offsetof(SplashVertex, world_position));
                        const float d = (surface[3] + R<float>(box + offsetof(SceneNode, position[1]))) - R<float>(v + offsetof(SplashVertex, world_position[1]));
                        if (std::fabs(d) > R<float>(s + offsetof(SplashEmitter, reach))) {
                            continue;
                        }
                        const u32 f = R<u32>(s + offsetof(SplashEmitter, flags));
                        const u64 pool = R<u64>(e + offsetof(TricoBody, effect_pool));
                        const bool fast = ((f & 4) != 0 && R<float>(v + offsetof(SplashVertex, rise_speed)) >= R<float>(s + offsetof(SplashEmitter, least_rise_speed))) ||
                                          ((f & 8) != 0 && -R<float>(v + offsetof(SplashVertex, rise_speed)) >= R<float>(s + offsetof(SplashEmitter, least_fall_speed))) ||
                                          ((f & 2) != 0 && R<float>(v + offsetof(SplashVertex, normal_speed)) >= R<float>(s + offsetof(SplashEmitter, least_normal_speed)));
                        if (!fast || R<u32>(s + offsetof(SplashEmitter, free_count)) == 0) {
                            continue;
                        }
                        W<u32>(v + offsetof(SplashVertex, pause), R<u32>(s + offsetof(SplashEmitter, pause)));
                        const s32 k = R<s32>(s + offsetof(SplashEmitter, busy_count));
                        const u32 side = R<u32>(s + offsetof(SplashEmitter, flags)) & 2;
                        W<s32>(s + offsetof(SplashEmitter, busy_count), k + 1);
                        const u64 slot = R<u64>(s + offsetof(SplashEmitter, busy_splashes.data)) + 8ll * k;
                        const s32 j = R<s32>(s + offsetof(SplashEmitter, free_count)) - 1;
                        W<s32>(s + offsetof(SplashEmitter, free_count), j);
                        SwapRef(slot, R<u64>(R<u64>(s + offsetof(SplashEmitter, free_splashes.data)) + 8ll * j));
                        const u64 p = R<u64>(slot);
                        CallA(At::CameraSetUp, p, pool, u64{0});
                        alignas(16) float at[4];
                        at[0] = R<float>(v + offsetof(SplashVertex, world_position[0]));
                        at[1] = d + R<float>(v + offsetof(SplashVertex, world_position[1]));
                        std::memcpy(&at[2], reinterpret_cast<const void*>(v + offsetof(SplashVertex, world_position[2])), 8);
                        CallA(At::PlaceNode, p, reinterpret_cast<u64>(at));
                        CallA(At::TurnNode, p, side != 0 ? v + offsetof(SplashVertex, move_facing) : v + offsetof(SplashVertex, normal_facing));
                        WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
                        CallA(At::Refresh, p);
                        WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
                        VcallVoid(p, offsetof(ParticleObjectFunctions, start));
                        ts_splashes.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                Release(water);
            }
            if (owner != 0) {
                Release(owner);
            }
        }
    }
    NameUnref(name);
}
} // namespace

u64 PS4_SYSV_ABI TricoSimTick(u64 t, u64 mode, u64, u64, u64, u64, u64, u64) {
    ts_runs.fetch_add(1, std::memory_order_relaxed);
    W<u32>(t + offsetof(TricoParticleManager, step_state), 2);
    if (R<u32>(t + offsetof(TricoParticleManager, step_runs)) == 0) {
        W<u32>(t + offsetof(TricoParticleManager, step_state), 0);
        return 1ull << 63;
    }
    const float dt = R<float>(Global(At::ParticleStepScale)) * R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    // 1. the particle step jobs of 32 over the draw list (+ 0x58), with the frame time and the caller's mode
    CallA(At::BuildTricoDrawLists, t + offsetof(TricoParticleManager, step_list));
    for (u32 left = R<u32>(t + offsetof(TricoParticleManager, step_list.count)), from = 0; left != 0;) {
        const u32 chunk = left > 0x20 ? 0x20 : left;
        Job(Global(At::TricoParticleRangeJobEntry), 0x20, At::ParticleRangeJobFunctions, [&](u64 job) {
            W<u64>(job + offsetof(ParticleRangeJob, range.list), t + offsetof(TricoParticleManager, step_list));
            W<u32>(job + offsetof(ParticleRangeJob, range.first), from);
            W<u32>(job + offsetof(ParticleRangeJob, range.end), from + chunk);
            W<float>(job + offsetof(ParticleRangeJob, range.step), dt);
            W<u32>(job + offsetof(ParticleRangeJob, range.mode), static_cast<u32>(mode));
        });
        from += chunk;
        left -= chunk;
    }
    W<u32>(t + offsetof(TricoParticleManager, step_state), 0);
    // 2. every Trico body (class [SplashBodyClassRecord]): set up once, then its splashes
    if (dt > 0.f) {
        struct alignas(8) {
            u64 data;
            u32 count, capacity, allocator, lock;
        } bodies{0, 0, 0, ThreadAllocatorIndex(), 0};
        const u32 n = static_cast<u32>(CallA(At::LiveObjectsOfClass, R<u64>(Global(At::SplashBodyClassRecord)), reinterpret_cast<u64>(&bodies)));
        const float inv_dt = Kf(At::Number1_16) / dt;
        for (u32 i = 0; i != n; ++i) {
            const u64 e = R<u64>(bodies.data + 8ull * i);
            ts_bodies.fetch_add(1, std::memory_order_relaxed);
            const u32 pool_name = InternFixed(Global(At::TextEffectPool), 0xc); // "_effect_pool"
            W<u64>(e + offsetof(TricoBody, effect_pool), NamedLive(pool_name));
            NameUnref(pool_name);
            if (R<u64>(e + offsetof(TricoBody, effect_pool)) == 0) {
                const u32 pool_id = InternFixed(Global(At::TextEffectPool), 0xc);
                u32 key = pool_id;
                W<u64>(e + offsetof(TricoBody, effect_pool), CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(At::RigEntityClass)), reinterpret_cast<u64>(&key), u64{0}));
                NameUnref(pool_id);
                CallA(At::CameraSetUp, R<u64>(e + offsetof(TricoBody, effect_pool)), R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)), u64{0});
            }
            if (R<u64>(e + offsetof(TricoBody, object)) != 0) {
                if (R<u64>(e + offsetof(TricoBody, tail)) == 0) {
                    SwapRef(e + offsetof(TricoBody, tail), R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, ai_world)) + offsetof(AiWorld, trico_tail)));
                }
                if (R<u32>(e + offsetof(TricoBody, spheres.capacity)) != 0 || TricoBodySetup(e)) {
                    for (u32 si = 0; si < R<u32>(e + offsetof(TricoBody, splash_emitters.count)); ++si) {
                        const u64 s = R<u64>(R<u64>(e + offsetof(TricoBody, splash_emitters.data)) + 8ull * si);
                        if (R<u32>(s + offsetof(SplashEmitter, busy_splashes.capacity)) == 0 && R<u64>(s + offsetof(SplashEmitter, effect)) != 0) {
                            TricoSplashPool(s);
                        }
                    }
                }
            }
            if ((R<u8>(e + offsetof(TricoBody, state_bits)) & 1) == 0) {
                TricoBodyFrame(e, dt, inv_dt);
            }
        }
        FreeBlock(bodies.data);
    }
    ArrayUnlock(t + offsetof(TricoParticleManager, step_list));
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TricoPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    prep_runs.fetch_add(1, std::memory_order_relaxed);
    Prepare(TricoParticles());
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TricoGenTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    gen_runs.fetch_add(1, std::memory_order_relaxed);
    Gen(TricoParticles(), 0);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SimTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Sim(0);
}

u64 PS4_SYSV_ABI ColSimTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Sim(1);
}

namespace {
std::atomic<u64> sr_runs{0}, sr_items{0};
} // namespace
u64 PS4_SYSV_ABI StepRangeJob(u64 job, u64, u64, u64, u64, u64, u64, u64) {
    sr_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 range = R<u64>(job + offsetof(ParticleRange, first));
    const u32 end = static_cast<u32>(range >> 32);
    u32 i = static_cast<u32>(range);
    if (i < end) {
        const float dt = R<float>(job + offsetof(ParticleRange, step));
        do {
            const u64 o = R<u64>(R<u64>(R<u64>(job + offsetof(ParticleRange, list))) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if (o == 0) {
                ++i;
                continue;
            }
            sr_items.fetch_add(1, std::memory_order_relaxed);
            AddRef(o);
            const u32 n = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, offsetof(RangeItemFunctions, step)))(o, dt));
            i = n + i;
            Release(o);
        } while (i < end);
    }
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (std::string_view{name} == "particles_step_range") {
        return reinterpret_cast<u64>(&StepRangeJob);
    }
    if (n == "particles_sim") {
        return reinterpret_cast<u64>(&SimTick);
    }
    if (n == "particles_colsim") {
        return reinterpret_cast<u64>(&ColSimTick);
    }
    if (n == "particles_proc") {
        return reinterpret_cast<u64>(&ProcTick);
    }
    if (n == "particles_trico_proc") {
        return reinterpret_cast<u64>(&TricoProcTick);
    }
    if (n == "particles_trico_step") {
        return reinterpret_cast<u64>(&TricoSimTick);
    }
    if (n == "particles_trico_prepare") {
        return reinterpret_cast<u64>(&TricoPrepareTick);
    }
    if (n == "particles_trico_gen") {
        return reinterpret_cast<u64>(&TricoGenTick);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out = nlohmann::json::object();
    const char* names[2] = {"sim", "colsim"};
    for (u32 k = 0; k < 2; ++k) {
        out[names[k]] = {{"runs", sim_runs[k].load()}, {"listed", sim_listed[k].load()}, {"emitters", sim_emitters[k].load()}, {"finished", sim_finished[k].load()}};
    }
    out["trico_prepare"] = {{"runs", prep_runs.load()}, {"particles", prep_particles.load()}};
    out["step_range"] = {{"runs", sr_runs.load()}, {"items", sr_items.load()}};
    out["trico_step"] = {{"runs", ts_runs.load()},     {"bodies", ts_bodies.load()},     {"spheres", ts_spheres.load()},
                         {"pools", ts_pools.load()}, {"splashes", ts_splashes.load()}, {"returned", ts_returned.load()}};
    out["trico_proc"] = {{"runs", tp_runs.load()},       {"events", tp_events.load()},   {"slots", tp_slots.load()},
                         {"dropped", tp_dropped.load()}, {"setups", tp_setups.load()},   {"running", tp_running.load()},
                         {"overflow", tp_overflow.load()}, {"us_per_run", tp_runs.load() ? tp_ns.load() / 1000 / tp_runs.load() : 0}};
    out["proc"] = {{"runs", pp_runs.load()},         {"emitters", pp_emitters.load()}, {"started", pp_started.load()},
                   {"commands", pp_commands.load()}, {"allocated", pp_alloc.load()},   {"restarted", pp_restart.load()},
                   {"draw_missing", pp_fail.load()}};
    out["trico_gen"] = {{"runs", gen_runs.load()}, {"commands", gen_commands.load()}, {"jobs", gen_jobs.load()}};
    out["effect_node"] = {{"runs", en_runs.load()}, {"spawned", en_spawned.load()}};
    return out;
}

} // namespace Core::NativeParticles
