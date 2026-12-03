// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17g: particle tasks done by our code. Written from the engine's code read in Ghidra (asm and decompile side by
// side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_PARTICLES=1, per part with TLG_PARTICLES_OFF=sim,colsim,effectnode.

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <utility>
#include <immintrin.h>
#include <bit>
#include <chrono>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_c_path.h"
#include "native/native_guest.h"
#include "native/native_particles.h"

namespace Core::NativeParticles {
using namespace Core::NativeGuest;
namespace {

bool Off(const char* part) {
    static const char* legacy = std::getenv("TLG_LEGACY_ENGINE_PARTICLES");
    static const char* parts = std::getenv("TLG_PARTICLES_OFF");
    return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, part) != nullptr);
}

/// TLG_LEGACY_ENGINE_CALL_ARGS=1: the node hook's matrix call without its scale arguments (the state before 2026-12-03, issue 188).
bool OldCallArgs() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_CALL_ARGS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

float FrameTime() {
    return R<float>(R<u64>(Global(App)) + 0x19c);
}

std::atomic<u64> sim_runs[2]{}, sim_listed[2]{}, sim_emitters[2]{}, sim_finished[2]{};

/// A name's reference count (name table + 0x10).
void NameRef(u32 id) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTableAt) + 0x20ull * id + 0x10)).fetch_add(1);
}

/// An emitter that finished: the "finished" event (vtable 0x026ea9a0; + 0xc the event name 0x069a25ec, + 0x10 the emitter's name, + 0x14
/// name 0) posted to the event queue (App + 0xd0), made with the default allocator as the engine does (the thread's allocator slot is left
/// at the default when it was empty); then the emitter is stopped.
void PostFinished(u64 e) {
    const u32 event_name = R<u32>(Global(0x069a25ec));
    NameRef(event_name);
    const u32 emitter_name = R<u32>(e + 0xc);
    NameRef(emitter_name);
    NameRef(0);
    const u64 queue = R<u64>(R<u64>(Global(App)) + 0xd0);
    const u64 tcb = GuestTcb();
    const u64 fallback = R<u64>(Global(0x069ac2c0));
    u64 saved = R<u64>(tcb - 0x40);
    if (saved == 0) {
        W<u64>(tcb - 0x40, fallback);
        saved = fallback;
    }
    W<u64>(tcb - 0x40, fallback);
    const u64 ev = CallA(0x024bd918, u64{0x18}); // operator new
    W<u32>(ev + 8, 0);
    NameRef(event_name);
    W<u32>(ev + 0xc, event_name);
    NameRef(emitter_name);
    W<u32>(ev + 0x10, emitter_name);
    NameRef(0);
    W<u32>(ev + 0x14, 0);
    W<u64>(ev, Global(0x026ea9a0));
    CallA(0x01d2c2b0, queue, ev);
    if (const u32 refs = R<u32>(ev + 8); refs == 0 || refs == 0xdeadc0deu) {
        VcallVoid(ev, 8); // nobody kept it
    }
    W<u64>(tcb - 0x40, saved);
    CallA(0x01f708c0, e, u64{1});
    NameUnref(emitter_name);
    NameUnref(event_name);
}

// ===== EffectNode_Update (A17 rest): ours, from the engine's asm (f_01f71d50); no FMA in the engine, so none here =====
#pragma clang fp contract(off)
std::atomic<u64> en_runs{0}, en_spawned{0};
float Gf(u64 ghidra) {
    return R<float>(Global(ghidra));
}
struct EnParticleView {
    static u64 At(u64 n, s32 i) {
        return R<u64>(n + 0x38) + 0x50ull * static_cast<u64>(static_cast<s64>(i));
    }
};
/// Segment 1: ages. Flags 3 (looping): every live particle ages (none dies here); stopped (+ 0x32c bit 2): all go to the free list.
/// Otherwise each ages, runs the node hook, and leaves the live list when its age is not in (floor, lifetime).
void EnAge(u64 n, u64 e, float dt) {
    const u32 f = R<u32>(e + 0x248);
    const u32 stop = (R<u32>(e + 0x32c) >> 2) & 1;
    if ((f & 3) == 3) {
        s32 i = R<s32>(n + 0xac);
        if (stop == 0) {
            for (; i >= 0; i = R<s32>(EnParticleView::At(n, i) + 0x44)) {
                const u64 p = EnParticleView::At(n, i);
                W<float>(p + 0x3c, dt + R<float>(p + 0x3c));
            }
            return;
        }
        W<s32>(n + 0xac, -1);
        if (i >= 0) {
            // the list is pushed onto the free list one by one (the head first)
            s32 next = R<s32>(EnParticleView::At(n, i) + 0x44);
            W<s32>(EnParticleView::At(n, i) + 0x44, R<s32>(n + 0xb0));
            W<s32>(n + 0xb0, i);
            s32 prev = i;
            while (next >= 0) {
                const s32 cur = next;
                next = R<s32>(EnParticleView::At(n, cur) + 0x44);
                W<s32>(EnParticleView::At(n, cur) + 0x44, prev);
                prev = cur;
                W<s32>(n + 0xb0, cur);
            }
        }
        W<u32>(n + 0xa8, 0);
        return;
    }
    u64 prev = 0;
    for (s32 i = R<s32>(n + 0xac); i >= 0;) {
        const u64 p = EnParticleView::At(n, i);
        const float age = dt + R<float>(p + 0x3c);
        const s32 next = R<s32>(p + 0x44);
        W<float>(p + 0x3c, age);
        if (const u64 hook = R<u64>(n + 0x98); hook != 0) {
            CallA(0x01f771b0, hook, e); // (two arguments: the hook object and the emitter)
        }
        if (age > Gf(0x024f1efc) && age < R<float>(p + 0x40)) {
            prev = p;
        } else {
            if (prev != 0) {
                W<s32>(prev + 0x44, next);
            } else {
                W<s32>(n + 0xac, next);
            }
            W<s32>(p + 0x44, R<s32>(n + 0xb0));
            W<s32>(n + 0xb0, i);
            W<u32>(n + 0xa8, R<u32>(n + 0xa8) - 1);
        }
        i = next;
    }
}
/// Segment 2: how many particles to spawn this step (0 = none).
u32 EnSpawnCount(u64 n, u64 e, float dt) {
    const u32 f = R<u32>(e + 0x248);
    const u32 g = R<u32>(e + 0x32c);
    const u32 stop = (g >> 2) & 1;
    if ((f & 2) == 0) {
        if (stop != 0) {
            return 0;
        }
        const float t = dt + R<float>(n + 0xb8);
        if ((f & 1) == 0 && (!(t > 0.f) || t >= R<float>(n + 0xbc))) { // (flag bit 0: no time window)
            return 0;
        }
        const float rate = R<float>(e + 0x24c);
        const float x = rate * std::fabs(dt) + R<float>(n + 0xb4);
        const float y = (f & 0x100) != 0 ? rate + Gf(0x024f1eb4) : x;
        const u32 room = R<u32>(n + 0xa4) - R<u32>(n + 0xa8);
        u32 cnt = static_cast<u32>(static_cast<s32>(y));
        cnt = cnt < room ? cnt : room;
        W<float>(n + 0xb4, x - static_cast<float>(static_cast<u64>(cnt)));
        W<float>(n + 0xb8, t);
        return cnt;
    }
    const float b8 = R<float>(n + 0xb8);
    if (b8 != 0.f && !std::isnan(b8)) { // ucomiss + jne: unordered falls through
        return 0;
    }
    W<u32>(n + 0xb4, 0);
    W<u32>(n + 0xb8, 0x3f800000u);
    return static_cast<u32>(static_cast<s64>(R<float>(e + 0x24c) + Gf(0x024f1eb4)));
}
float EnRand() { // (float)(s32)rand()
    return static_cast<float>(static_cast<s32>(CallA(0x024bda48)));
}
float EnFsin(float x, u32 quarter) { // the C library's _FSin: quarter 0 = sin, 1 = cos
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(0x024bda08))(x, quarter, 0);
}
/// rsqrtss + one Newton step as the engine writes it: r = (y y len - 3) (y * -0.5), y = rsqrt(len).
float EnRsqrt(float len) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len)));
    return (y * y * len + Gf(0x024f1ed8)) * (y * Gf(0x024f1edc));
}
struct EnV4 {
    float x, y, z, w;
};
/// A new particle's local position by the shape's kind (shape + 0x24; centre + 0x28..0x30, size + 0x7c..0x88):
/// 0 the centre, 1 a ball (radius + 0x7c, random direction by two angles), 2 a square patch (half side + 0x88) across the normal
/// (+ 0x7c..0x84), 3 a point on the segment centre .. centre + (+ 0x7c..0x84), 4 a box (half extents + 0x7c..0x84).
void EnShapePoint(u64 sh, u32 kind, float& lx, float& ly, float& lz) {
    const float cx = R<float>(sh + 0x28), cy = R<float>(sh + 0x2c), cz = R<float>(sh + 0x30);
    const float c30 = Gf(0x024f1ec0), c29 = Gf(0x024f1ec4), minus1 = Gf(0x024f1ec8);
    switch (kind) {
    case 1: {
        const float rad = EnRand() * (c30 * R<float>(sh + 0x7c));
        const float theta = EnRand() * Gf(0x024f1eec);
        const float phi = EnRand() * Gf(0x024f1ef0) + Gf(0x024f1ef4);
        const float st = EnFsin(theta, 0), ct = EnFsin(theta, 1), sp = EnFsin(phi, 0), cp = EnFsin(phi, 1);
        lx = (rad * ct) * cp + cx;
        ly = (rad * st) * cp + cy;
        lz = rad * sp + cz;
        return;
    }
    case 2: {
        const float nx = R<float>(sh + 0x7c), ny = R<float>(sh + 0x80), nz = R<float>(sh + 0x84);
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
            const float r = l2 + Gf(0x024f1ee8) > 0.f ? EnRsqrt(l2) : 0.f;
            ux = -(nz * r), uy = 0.f, uz = r * nx;
        }
        const float vx = uy * nz - uz * ny, vy = uz * nx - ux * nz, vz = ux * ny - uy * nx;
        const float half = R<float>(sh + 0x88);
        const float a = (EnRand() * c29 + minus1) * half;
        const float b = (EnRand() * c29 + minus1) * half;
        lx = (a * ux + cx) + b * vx;
        ly = (a * uy + cy) + b * vy;
        lz = (a * uz + cz) + b * vz;
        return;
    }
    case 3: {
        const float t = EnRand() * c30;
        lx = t * R<float>(sh + 0x7c) + cx;
        ly = t * R<float>(sh + 0x80) + cy;
        lz = t * R<float>(sh + 0x84) + cz;
        return;
    }
    case 4: {
        const float ex = R<float>(sh + 0x7c), ey = R<float>(sh + 0x80), ez = R<float>(sh + 0x84);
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
    const float c = Gf(0x024f1ec0); // 2^-30
    const float life = (R<float>(e + 0x26c) * c) * EnRand() + R<float>(e + 0x268);
    const float age = (posmask_dt != 0 ? 0.f : life) + t0;
    if (!(age >= Gf(0x024f1efc)) || age > life) {
        return false;
    }
    const s32 idx = R<s32>(n + 0xb0);
    const u64 base = R<u64>(n + 0x38);
    const u64 p = base + 0x50ull * static_cast<u64>(static_cast<s64>(idx));
    W<s32>(n + 0xb0, R<s32>(p + 0x44));
    W<s32>(p + 0x44, R<s32>(n + 0xac));
    W<s32>(n + 0xac, idx);
    W<u32>(n + 0xa8, R<u32>(n + 0xa8) + 1);
    float lx, ly, lz;
    EnShapePoint(shape0, kind, lx, ly, lz);
    W<float>(p + 0x3c, age);
    W<float>(p + 0x40, life);
    const auto M = [e](u32 o) { return R<float>(e + o); };
    const float wx = kind == 2 ? (lx * M(0x70) + M(0xa0)) + (ly * M(0x80) + lz * M(0x90)) // (kind 2 adds in its own order)
                               : ((ly * M(0x80) + lx * M(0x70)) + lz * M(0x90)) + M(0xa0);
    const float wy = ((ly * M(0x84) + lx * M(0x74)) + lz * M(0x94)) + M(0xa4);
    const float wz = ((ly * M(0x88) + lx * M(0x78)) + lz * M(0x98)) + M(0xa8);
    const u64 sh = R<u64>(e + 0x2f0);
    float rot = ((c * R<float>(sh + 0x54)) * EnRand() + R<float>(sh + 0x50)) * Gf(0x024f1ecc);
    const bool odd = (idx & 1) != 0;
    const bool mirror = (R<u32>(e + 0x248) & 0x10) != 0;
    if (odd && mirror) {
        rot = -rot;
    }
    W<float>(p + 0, wx);
    W<float>(p + 4, wy);
    W<float>(p + 8, wz);
    W<float>(p + 0xc, rot);
    const u64 s3 = R<u64>(e + 0x2f0);
    const float dx = R<float>(s3 + 0x34), dy = R<float>(s3 + 0x38), dz = R<float>(s3 + 0x3c);
    alignas(16) EnV4 v{dx, dy, dz, 0.f};
    float vx = dx, vy = dy, vz = dz;
    const float len2 = (dy * dy + dx * dx) + dz * dz;
    const float cone = R<float>(s3 + 0x44);
    if (len2 > Gf(0x024f1ed0) && !(Gf(0x024f1ed4) >= cone)) {
        const float base_angle = R<float>(s3 + 0x40);
        const bool big_y = std::fabs(dy) > Gf(0x024f1ed4);
        const float a0 = big_y ? -dy : dx;
        const float a2 = big_y ? dz : 0.f;
        const float a1 = big_y ? 0.f : -dz;
        const float r = EnRsqrt((a2 * a2 + a0 * a0) + a1 * a1);
        const float ax = r * a1, ay = r * a2, az = r * a0; // xmm0 / xmm1 / xmm2 of 0x0126d960 (as the engine passes them)
        const float angle = (cone * c) * EnRand() + base_angle;
        alignas(16) float q[4];
        alignas(16) EnV4 out{};
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float)>(Global(0x0126d960))(reinterpret_cast<u64>(q), ax, ay, az, angle);
        CallA(0x01272150, reinterpret_cast<u64>(&out), reinterpret_cast<u64>(&v), reinterpret_cast<u64>(q));
        v = out;
        const float spin_angle = EnRand() * Gf(0x024f1ee0);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float)>(Global(0x0126d960))(reinterpret_cast<u64>(q), dx, dy, dz, spin_angle);
        alignas(16) EnV4 out2{};
        CallA(0x01272150, reinterpret_cast<u64>(&out2), reinterpret_cast<u64>(&v), reinterpret_cast<u64>(q));
        v = out2;
        const float rn = EnRsqrt((v.y * v.y + v.x * v.x) + v.z * v.z);
        v.x = rn * v.x;
        v.y = rn * v.y;
        v.z = rn * v.z;
        vx = v.x, vy = v.y, vz = v.z;
    }
    const float speed = (c * R<float>(s3 + 0x4c)) * EnRand() + R<float>(s3 + 0x48);
    v.x = speed * vx;
    v.y = speed * vy;
    v.z = speed * vz;
    if ((R<u8>(e + 0x248) & 0x80) != 0) {
        const float x = v.x, y = v.y, z = v.z;
        v.x = (y * M(0x80) + x * M(0x70)) + z * M(0x90);
        v.y = (y * M(0x84) + x * M(0x74)) + z * M(0x94);
        v.z = (y * M(0x88) + x * M(0x78)) + z * M(0x98);
        v.w = 1.f;
    }
    float spin = ((c * R<float>(s3 + 0x5c)) * EnRand() + R<float>(s3 + 0x58)) * Gf(0x024f1ecc);
    if (odd && mirror) {
        spin = -spin;
    }
    v.w = spin;
    std::memcpy(reinterpret_cast<void*>(p + 0x20), &v, 16);
    const u64 s4 = R<u64>(e + 0x2f0);
    const float size_rng = c * R<float>(s4 + 0x64);
    const float size = (EnRand() * size_rng + R<float>(s4 + 0x60)) * Gf(0x024f1eb4);
    W<float>(p + 0x38, size);
    const u64 s5 = R<u64>(e + 0x2f0);
    const float k = EnRand() * c;
    const u32 rgba = R<u32>(s5 + 0x74);
    const auto ch = [k](u32 b) { return static_cast<u64>(static_cast<u8>(static_cast<s32>(static_cast<float>(static_cast<s32>(b)) * k))); };
    const u64 colour = ch(rgba & 0xff) | (ch((rgba >> 8) & 0xff) << 8) | (ch((rgba >> 16) & 0xff) << 16) | (ch(rgba >> 24) << 24) |
                       0x3f80000000000000ull;
    W<u64>(p + 0x30, colour);
    const float g = Gf(0x024f1ee4); // 1/60
    W<float>(p + 0x10, R<float>(p + 0) - g * R<float>(p + 0x20));
    W<float>(p + 0x14, R<float>(p + 4) - g * R<float>(p + 0x24));
    W<float>(p + 0x18, R<float>(p + 8) - g * R<float>(p + 0x28));
    W<u32>(p + 0x1c, R<u32>(p + 0xc));
    CallA(0x01f78890, R<u64>(n + 0x48), static_cast<u64>(static_cast<s64>(idx)), e);
    if (const u64 frames = R<u64>(n + 0x88); frames != 0) {
        const u64 s6 = R<u64>(e + 0x2f8);
        W<u16>(frames + 4ull * static_cast<u64>(idx), static_cast<u16>(static_cast<u32>(CallA(0x024bda48)) % R<u32>(s6 + 0x24)));
        W<u16>(frames + 4ull * static_cast<u64>(idx) + 2, static_cast<u16>(static_cast<u32>(CallA(0x024bda48)) % R<u32>(s6 + 0x28)));
    }
    return true;
}
/// The spawn step: the emitter's chance (e + 0x250, clamped to [0, 1]; 0.99998 or more = all) thins the count; then each particle comes
/// from the shape (kinds 0-4; no shape or another kind: the engine's 0x01f71070), spread over this step's time.
void EnSpawn(u64 n, u64 e, float dt, u32 cnt) {
    const float p = R<float>(e + 0x250);
    float chance = 0.f;
    if (!(0.f > p)) {
        chance = p < Gf(0x024f1eb8) ? p : Gf(0x024f1eb8);
    }
    if (!(Gf(0x024f1ebc) <= chance)) {
        u32 k = 0;
        for (u32 i = 0; i < cnt; ++i) {
            if (!(EnRand() * Gf(0x024f1ec0) > chance)) {
                ++k;
            }
        }
        cnt = k;
        if (cnt == 0) {
            return;
        }
    }
    const u64 shape = R<u64>(e + 0x2f0);
    const u32 kind = shape != 0 ? R<u32>(shape + 0x24) : 5;
    if (shape == 0 || kind > 4) {
        CallA(0x01f71070, dt, n, e, u64{cnt});
        return;
    }
    float spread = 0.f, t0 = 0.f;
    if ((R<u32>(e + 0x248) & 2) == 0) {
        t0 = dt;
        spread = dt / static_cast<float>(static_cast<u64>(cnt));
    }
    const u32 mask = 0.f < dt ? 1u : 0u;
    do {
        if (R<s32>(n + 0xb0) < 0) {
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
    const float t = (y * y) * d2 + Gf(0x024f1ed8);
    const float r = t * ((y * Gf(0x024f1edc)) * d2);
    return d2 == 0.f ? 0.f : r;
}
/// The force fields' push at the emitter (app + 0x108 field list, + 0x2b0 / count + 0x2b8): each active field (+ 0x28 object, + 0x24 bit 0)
/// pushes with its strength (+ 0x40..+ 0x48, in its frame) faded over its edge (+ 0x60 inner radius, + 0x64 width) by the emitter's distance.
void EnFields(u64 e, float& gx, float& gy, float& gz) {
    const u64 list = R<u64>(R<u64>(Global(App)) + 0x108);
    const u32 count = R<u32>(list + 0x2b8);
    if (count == 0) {
        gx = 0.f + gx, gy = 0.f + gy, gz = 0.f + gz; // (the engine adds its zero lanes)
        return;
    }
    float ax = 0.f, ay = 0.f, az = 0.f;
    for (u32 i = 0; i < count; ++i) {
        const u64 a = R<u64>(R<u64>(list + 0x2b0) + 8ull * i);
        const u64 f = R<u64>(a + 0x28);
        float fx = R<float>(Global(0x06af5c80)), fy = R<float>(Global(0x06af5c84)), fz = R<float>(Global(0x06af5c88));
        if (f != 0 && (R<u8>(f + 0x24) & 1) != 0) {
            const float ex = R<float>(e + 0x120), ey = R<float>(e + 0x124), ez = R<float>(e + 0x128);
            const auto F = [f](u32 o) { return R<float>(f + o); };
            const float px = ((ey * F(0xc0) + ex * F(0xb0)) + ez * F(0xd0)) + F(0xe0);
            const float py = ((ey * F(0xc4) + ex * F(0xb4)) + ez * F(0xd4)) + F(0xe4);
            const float pz = ((ey * F(0xc8) + ex * F(0xb8)) + ez * F(0xd8)) + F(0xe8);
            const float dx = px - R<float>(a + 0x50), dz = pz - R<float>(a + 0x58), dy = py - R<float>(a + 0x54);
            const float dist = EnDist((dx * dx + dz * dz) + dy * dy);
            const float inner = R<float>(a + 0x60), width = R<float>(a + 0x64);
            if (!(dist >= width + inner)) {
                const float w = width > Gf(0x024f1ed4) ? width : Gf(0x024f1ed4);
                const float k = (dist - inner) / w;
                const float m = k < Gf(0x024f1eb8) ? k : Gf(0x024f1eb8);
                const float s = k < 0.f ? Gf(0x024f1eb8) : Gf(0x024f1eb8) - m;
                const float lx = s * R<float>(a + 0x40), ly = s * R<float>(a + 0x44), lz = s * R<float>(a + 0x48);
                fx = (ly * F(0x80) + lx * F(0x70)) + lz * F(0x90);
                fy = (ly * F(0x84) + lx * F(0x74)) + lz * F(0x94);
                fz = (ly * F(0x88) + lx * F(0x78)) + lz * F(0x98);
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
    if (const u64 sh = R<u64>(e + 0x2f0); sh != 0) {
        gx = R<float>(sh + 0x68), gy = R<float>(sh + 0x6c), gz = R<float>(sh + 0x70);
    }
    if ((R<u32>(e + 0x248) & 0x200) != 0) {
        EnFields(e, gx, gy, gz);
    }
    const float ax = gx * dt, ay = gy * dt, az = gz * dt;
    const float half = Gf(0x024f1eb4);
    const float hx = ax * half, hy = ay * half, hz = az * half;
    for (s32 i = R<s32>(n + 0xac); i >= 0;) {
        const u64 p = R<u64>(n + 0x38) + 0x50ull * static_cast<u64>(static_cast<s64>(i));
        const float vx = R<float>(p + 0x20), vy = R<float>(p + 0x24), vz = R<float>(p + 0x28), spin = R<float>(p + 0x2c);
        const float mid[4] = {vx + hx, vy + hy, vz + hz, spin};
        float cur[4];
        std::memcpy(cur, reinterpret_cast<const void*>(p), 16);
        std::memcpy(reinterpret_cast<void*>(p + 0x10), cur, 16);
        for (u32 k = 0; k < 4; ++k) {
            cur[k] = dt * mid[k] + cur[k];
        }
        std::memcpy(reinterpret_cast<void*>(p), cur, 16);
        float nx = vx + ax, ny = vy + ay, nz = vz + az;
        W<float>(p + 0x20, nx);
        W<float>(p + 0x24, ny);
        W<float>(p + 0x28, nz);
        const float spd = EnDist((ny * ny + nx * nx) + nz * nz);
        const float cap = R<float>(e + 0x258);
        if (spd > cap) {
            const float k = cap / spd;
            nx = k * nx, ny = k * ny, nz = k * nz;
            W<float>(p + 0x20, nx);
            W<float>(p + 0x24, ny);
            W<float>(p + 0x28, nz);
        }
        const float damp = R<float>(e + 0x25c);
        W<float>(p + 0x20, nx * damp);
        W<float>(p + 0x24, ny * damp);
        W<float>(p + 0x28, nz * damp);
        i = R<s32>(p + 0x44);
    }
}
float EnSin(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(0x024bda08))(x, 0, 0);
}
/// Turbulence ([n + 0x48], 0x70 bytes per particle): two sine sets of the age move each particle by the change of their sum.
void EnTurbulence(u64 n, u64 e) {
    const u64 t = R<u64>(n + 0x48);
    if (t == 0) {
        return;
    }
    const u64 nn = R<u64>(e + 0x318);
    for (s32 i = R<s32>(nn + 0xac); i >= 0;) {
        const u64 p = R<u64>(nn + 0x38) + 0x50ull * static_cast<u64>(static_cast<s64>(i));
        const u64 r = R<u64>(n + 0x48) + 0x70ull * static_cast<u64>(static_cast<s64>(i));
        const auto F = [r](u32 o) { return R<float>(r + o); };
        const float age = R<float>(p + 0x3c);
        const float s0 = EnSin((age + F(0x50)) * F(0x30)), s1 = EnSin((age + F(0x54)) * F(0x34)), s2 = EnSin((age + F(0x58)) * F(0x38));
        EnSin(F(0x3c));
        const float x1 = s0 * F(0x10), y1 = s1 * F(0x14), z1 = s2 * F(0x18);
        const float t0 = EnSin((age + F(0x60)) * F(0x40)), t1 = EnSin((age + F(0x64)) * F(0x44)), t2 = EnSin((age + F(0x68)) * F(0x48));
        EnSin(F(0x4c));
        const float nx = t0 * F(0x20) + x1, ny = t1 * F(0x24) + y1, nz = t2 * F(0x28) + z1;
        W<float>(p + 0, (nx - F(0)) + R<float>(p + 0));
        W<float>(p + 4, (ny - F(4)) + R<float>(p + 4));
        W<float>(p + 8, (nz - F(8)) + R<float>(p + 8));
        W<float>(r + 0, nx);
        W<float>(r + 4, ny);
        W<float>(r + 8, nz);
        W<u32>(r + 0xc, 0);
        i = R<s32>(p + 0x44);
    }
}
/// Sub-emitter births: live particles picked by the child's chance (e + 0x308, + 0x2c) are copied (position twice, + 0xa0 the particle) into
/// [n + 0x60] (0xb0 each, up to n + 0x80); a non-empty batch is queued for the effect system ([app + 0xb0] + 0x388, under its lock).
void EnSubEmitters(u64 n, u64 e) {
    const u64 child = R<u64>(e + 0x308);
    if (R<u32>(n + 0x80) == 0 || R<u64>(n + 0x60) == 0 || (R<u8>(child + 0x24) & 1) == 0) {
        return;
    }
    const u64 nn = R<u64>(e + 0x318);
    const float v = R<float>(child + 0x2c);
    float chance = 0.f;
    if (!(0.f > v)) {
        chance = v < Gf(0x024f1eb8) ? v : 1.f;
    }
    s32 i = R<s32>(nn + 0xac);
    if (i < 0) {
        W<u32>(n + 0x68, 0);
        return;
    }
    u32 k = 0;
    for (; i >= 0;) {
        const u64 p = R<u64>(nn + 0x38) + 0x50ull * static_cast<u64>(static_cast<s64>(i));
        const float r = EnRand() * Gf(0x024f1ec0);
        if (r < chance) {
            const u64 rec = R<u64>(n + 0x60) + 0xb0ull * k;
            ++k;
            std::memcpy(reinterpret_cast<void*>(rec), reinterpret_cast<const void*>(p), 16);
            std::memcpy(reinterpret_cast<void*>(R<u64>(n + 0x60) + 0xb0ull * (k - 1) + 0x10), reinterpret_cast<const void*>(p), 16);
            W<u64>(R<u64>(n + 0x60) + 0xb0ull * (k - 1) + 0xa0, p);
            if (k == R<u32>(n + 0x80)) {
                break;
            }
        }
        i = R<s32>(p + 0x44);
    }
    W<u32>(n + 0x68, k);
    if (k == 0) {
        return;
    }
    const u64 sys = R<u64>(R<u64>(Global(App)) + 0xb0);
    const u64 self = CallA(0x024bdbd8);
    if (R<u64>(sys + 0x350) != self) {
        CallA(0x024bdbf8, sys + 0x348);
        W<u64>(sys + 0x350, self);
    }
    W<u32>(sys + 0x358, R<u32>(sys + 0x358) + 1);
    const u32 used = R<u32>(sys + 0x390), cap = R<u32>(sys + 0x394);
    if (used + 0x30 < cap) {
        const u64 entry = R<u64>(sys + 0x388) + used;
        W<u64>(entry, Global(0x026d0eb0));
        W<u64>(entry + 8, R<u64>(n + 0x58));
        W<u64>(entry, Global(0x026d0f88));
        u8 tmp[0x1c];
        std::memcpy(tmp, reinterpret_cast<const void*>(n + 0x60), 0x1c);
        std::memcpy(reinterpret_cast<void*>(entry + 0x10), tmp, 0x1c);
        W<u32>(sys + 0x390, used + 0x30);
    }
    W<u32>(sys + 0x358, R<u32>(sys + 0x358) - 1);
    if (R<u32>(sys + 0x358) == 0) {
        W<u64>(sys + 0x350, 0);
        CallA(0x024bdbb8, sys + 0x348);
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
/// The node hook ([n + 0x98]): its world matrix W = the attachment's matrix (0x012703c0 from the transform e + 0x310: rotation + 0x40,
/// position + 0x30, scale + 0x50..0x58) times the emitter rows (e + 0x70..0xac) at + 0, the inverse at + 0x40 (identity rows 0x02500900 / 0x025008e0 when
/// singular); the linked node ([[hook + 0x80] + 0x68]) takes the half extent (+ 0x50..0x58) with + 0x5c, the position and the rotation
/// when any part moved by 1e-4 or more (+ 0x20 bit 0 marks it).
void EnHook(u64 n, u64 e) {
    const u64 h = R<u64>(n + 0x98);
    if (h == 0) {
        return;
    }
    const u64 o = R<u64>(e + 0x310);
    W<u32>(o + 0x20, R<u32>(o + 0x20) & ~0x40u);
    const float sx = R<float>(o + 0x50), sy = R<float>(o + 0x54), sz = R<float>(o + 0x58);
    const u32 sw = R<u32>(o + 0x5c);
    alignas(16) float pos[4], rot[4], m[16];
    std::memcpy(pos, reinterpret_cast<const void*>(o + 0x30), 16);
    std::memcpy(rot, reinterpret_cast<const void*>(o + 0x40), 16);
    // The matrix call takes the transform's scale (+ 0x50..0x58) in the three float registers, as the engine's own call site does.
    // LEGACY(TLG_LEGACY_ENGINE_CALL_ARGS): =1 calls it without them (the callee then reads whatever the float registers hold).
    if (OldCallArgs()) {
        CallA(0x012703c0, reinterpret_cast<u64>(m), reinterpret_cast<u64>(rot), reinterpret_cast<u64>(pos));
    } else {
        CallA(0x012703c0, reinterpret_cast<u64>(m), reinterpret_cast<u64>(rot), reinterpret_cast<u64>(pos), sx, sy, sz);
    }
    alignas(16) float w[16];
    for (u32 i = 0; i < 4; ++i) {
        for (u32 c = 0; c < 4; ++c) {
            const float e0 = R<float>(e + 0x70 + 4 * c), e1 = R<float>(e + 0x80 + 4 * c), e2 = R<float>(e + 0x90 + 4 * c), e3 = R<float>(e + 0xa0 + 4 * c);
            w[4 * i + c] = (e1 * m[4 * i + 1] + e0 * m[4 * i + 0]) + (e2 * m[4 * i + 2] + e3 * m[4 * i + 3]);
        }
    }
    std::memcpy(reinterpret_cast<void*>(h), w, 64);
    alignas(16) float inv[16];
    if (!EnInverse(w, inv, Gf(0x024f1ed4))) {
        std::memcpy(inv, reinterpret_cast<const void*>(Global(0x02500900)), 32);
        std::memcpy(inv + 8, reinterpret_cast<const void*>(Global(0x025008e0)), 32);
    }
    std::memcpy(reinterpret_cast<void*>(h + 0x40), inv, 64);
    const u64 link = R<u64>(h + 0x80);
    if (link == 0) {
        return;
    }
    const u64 node = R<u64>(link + 0x68);
    const float half = Gf(0x024f1eb4);
    const float hx = half * sx, hy = half * sy, hz = half * sz;
    const float tol = Gf(0x024f1ef8);
    if (EnAbsDiff(R<float>(node + 0xd0), hx) >= tol || EnAbsDiff(R<float>(node + 0xd4), hy) >= tol || EnAbsDiff(R<float>(node + 0xd8), hz) >= tol) {
        W<float>(node + 0xd0, hx);
        W<float>(node + 0xd4, hy);
        W<float>(node + 0xd8, hz);
        W<u32>(node + 0xdc, sw);
        W<u8>(node + 0x20, R<u8>(node + 0x20) | 1);
    }
    if (EnAbsDiff(R<float>(node + 0x40), pos[0]) >= tol || EnAbsDiff(R<float>(node + 0x44), pos[1]) >= tol ||
        EnAbsDiff(R<float>(node + 0x48), pos[2]) >= tol) {
        std::memcpy(reinterpret_cast<void*>(node + 0x40), pos, 16);
        W<u8>(node + 0x20, R<u8>(node + 0x20) | 1);
    }
    if (EnAbsDiff(R<float>(node + 0x50), rot[0]) >= tol || EnAbsDiff(R<float>(node + 0x54), rot[1]) >= tol ||
        EnAbsDiff(R<float>(node + 0x58), rot[2]) >= tol || EnAbsDiff(R<float>(node + 0x5c), rot[3]) >= tol) {
        std::memcpy(reinterpret_cast<void*>(node + 0x50), rot, 16);
        W<u8>(node + 0x20, R<u8>(node + 0x20) | 1);
    }
}
/// EffectNode_Update (0x01f71d50): one emitter's particles for a step: age (and drop the dead), spawn, move (gravity, force fields, speed
/// cap, damping), turbulence, sub-emitter births, the node hook's matrices. Alive while particles live or the emitter loops (+ 0x248 bit 0
/// with + 0x32c bit 3).
bool EffectNodeUpdate(u64 n, u64 e, float dt) {
    EnAge(n, e, dt);
    if (const u32 cnt = EnSpawnCount(n, e, dt); cnt != 0) {
        EnSpawn(n, e, dt, cnt);
    }
    if (R<u32>(n + 0xa8) != 0) {
        EnMove(n, e, dt);
        EnTurbulence(n, e);
        EnSubEmitters(n, e);
        EnHook(n, e);
    }
    return (((R<u32>(e + 0x32c) & 8) >> 3) & (R<u32>(e + 0x248) & 1)) != 0 || R<u32>(n + 0xa8) != 0;
}
#pragma clang fp contract(on)

/// The engine's 0x01d9c1e0: manager + 0x58 = |dt| >= [0x024f19a4]; with time running, the emitter list (+ 0x238) walked.
u64 Sim(u32 collision) {
    if (Off(collision != 0 ? "colsim" : "sim")) {
        return 0;
    }
    sim_runs[collision].fetch_add(1, std::memory_order_relaxed);
    const float dt = FrameTime();
    const u64 particles = R<u64>(R<u64>(Global(App)) + 0xf0);
    const u64 manager = R<u64>(particles);
    const bool running = std::fabs(dt) >= R<float>(Global(0x024f19a4));
    W<u32>(manager + 0x58, running ? 1u : 0u);
    if (!running) {
        return 1ull << 63;
    }
    for (u64 e = R<u64>(particles + 0x28); e != 0; e = R<u64>(e + 0x238)) {
        sim_listed[collision].fetch_add(1, std::memory_order_relaxed);
        if ((R<u8>(e + 0x32c) & 2) == 0 || (R<u8>(e + 0x24) & 1) == 0 || (R<u64>(e + 0x308) != 0 ? 1u : 0u) != collision) {
            continue;
        }
        sim_emitters[collision].fetch_add(1, std::memory_order_relaxed);
        u32 alive;
        if (Off("effectnode")) {
            alive = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, float)>(Global(0x01f71d50))(R<u64>(e + 0x318), e, dt));
        } else {
            en_runs.fetch_add(1, std::memory_order_relaxed);
            TLG_C_PATH("a17_effect_node", "emitter {:#x} (shape kind {})", e, R<u64>(e + 0x2f0) != 0 ? R<u32>(R<u64>(e + 0x2f0) + 0x24) : 99u);
            alive = EffectNodeUpdate(R<u64>(e + 0x318), e, dt) ? 1u : 0u;
        }
        if (alive == 0) {
            sim_finished[collision].fetch_add(1, std::memory_order_relaxed);
            PostFinished(e);
        }
    }
    return 1ull << 63;
}

std::atomic<u64> gen_runs{0}, gen_commands{0}, gen_jobs{0};

/// The Trico particle manager ([0x06832568] + 0xa8).
u64 TricoParticles() {
    return R<u64>(R<u64>(Global(0x06832568)) + 0xa8);
}

/// The engine's 0x019ebb80 (rdi manager, esi mode): the command ring (+ 0x21c0, 2048 entries { counted object, op }, read + 0xa1c0,
/// write + 0xa1c4, spin lock + 0xa1c8) drained: for each Trico particle object (class 0x06889730) op 0 ends it (vtable + 0xc0 with 1, its
/// + 0x290 reference dropped), other ops refresh it (vtable + 0x98) when + 0x27c bit 3 and + 0x277 bit 5. Then, when no generation is in
/// flight (+ 0x2158 == 0), this frame's step (dt * [0x02714170]) is handed to jobs (0x019ec1b0) of 32 emitters each over the array + 0x58
/// under its lock; + 0x2154 says whether a step runs, + 0x2158 = 2 while the jobs are out.
void Gen(u64 m, u32 mode) {
    u64 held = 0;
    for (;;) {
        SpinLock(m + 0xa1c8);
        const u32 read = R<u32>(m + 0xa1c0);
        if (read == R<u32>(m + 0xa1c4)) {
            SpinUnlock(m + 0xa1c8);
            break;
        }
        const u64 slot = m + 0x21c0 + 0x10ull * (read & 0x7ff);
        const u64 o = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).load();
        if (o != held) {
            AddRef(o);
            Release(held);
        }
        held = o;
        const s32 op = R<s32>(slot + 8);
        W<u32>(m + 0xa1c0, read + 1);
        if (const u64 s = R<u64>(slot); s != 0) {
            W<u64>(slot, 0);
            Release(s);
        }
        SpinUnlock(m + 0xa1c8);
        if (held == 0 || !IsClass(held, 0x06889730)) {
            continue;
        }
        gen_commands.fetch_add(1, std::memory_order_relaxed);
        if (op == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(held, 0xc0))(held, 1); // esi = 1 (asm; the decompile hides it)
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(held + 0x290)).exchange(0));
        } else if ((R<u8>(held + 0x27c) & 8) != 0 && (R<u8>(held + 0x277) & 0x20) != 0) {
            VcallVoid(held, 0x98);
        }
    }
    if (held != 0) {
        Release(held);
    }
    if (R<u32>(m + 0x2158) != 0) {
        return;
    }
    W<u32>(m + 0x2158, 1);
    const float step = R<float>(Global(0x02714170)) * FrameTime();
    const bool still = std::fabs(step) < R<float>(Global(0x024eff6c));
    W<u32>(m + 0x2154, still ? 0u : 1u);
    if (still) {
        W<u32>(m + 0x2158, 0);
        return;
    }
    const u64 emitters = m + 0x58;
    ArrayLock(emitters);
    u32 left = R<u32>(m + 0x60), first = 0;
    while (left != 0) {
        const u32 n = left < 0x20 ? left : 0x20;
        Job(Global(0x019ec1b0), 0x20, 0x026dd2b8, [&](u64 job) {
            W<u64>(job + 0x40, emitters);
            W<u32>(job + 0x48, first);
            W<u32>(job + 0x4c, first + n);
            W<float>(job + 0x50, step);
            W<u32>(job + 0x54, mode);
        });
        gen_jobs.fetch_add(1, std::memory_order_relaxed);
        left -= n;
        first += n;
    }
    ArrayUnlock(emitters);
    W<u32>(m + 0x2158, 2);
}

std::atomic<u64> prep_runs{0}, prep_particles{0};

/// A render slot reset for the coming frame when it is in use (+ 0x40 is 1 or 2): + 0x48 = 0, + 0x80 bit 1 set.
void ResetSlot(u64 slot) {
    if (R<u32>(slot + 0x40) - 1 <= 1) {
        W<u32>(slot + 0x48, 0);
        W<u8>(slot + 0x80, R<u8>(slot + 0x80) | 2);
    }
}
/// Entry `k` of a buffer's slot list (+ 0x60, count + 0x68), the engine's "none" object (App + 0x38 -> + 0x20) as 0; 0 past the end.
u64 SlotOf(u64 buffer, u32 k) {
    if (k >= R<u32>(buffer + 0x68)) {
        return 0;
    }
    const u64 s = R<u64>(R<u64>(buffer + 0x60) + 8ull * k);
    return s == R<u64>(R<u64>(R<u64>(Global(App)) + 0x38) + 0x20) ? 0 : s;
}

/// The engine's 0x019ef060 (rdi = the Trico particle manager): the generic particle buffers flip (+ 0x54) and the new front's render
/// slots are reset; the global particle lists (0x069aeb00, index 0x069aeaf8) flip and the new one is emptied; the generic manager's
/// pending lists are cleared under its lock; then, when a step runs (+ 0x2154), every visible Trico particle prepares itself
/// (0x019ffc90) against the buffers and up to five slots; three per-frame lists are emptied.
void Prepare(u64 t) {
    const u64 m = R<u64>(R<u64>(R<u64>(Global(App)) + 0xf0));
    if (m == 0) {
        return;
    }
    if (R<u32>(m + 0x58) != 0) {
        const s32 front = R<s32>(m + 0x54) ^ 1;
        W<s32>(m + 0x54, front);
        for (const u64 b : {R<u64>(m + 8ull * front), R<u64>(m + 0x10 + 8ull * R<s32>(m + 0x54))}) {
            ResetSlot(R<u64>(b + 0x48));
            if (const u64 s = R<u64>(b + 0x50); s != 0) {
                ResetSlot(s);
            }
            if (const u64 s = R<u64>(b + 0x58); s != 0) {
                ResetSlot(s);
            }
        }
        for (u32 k = 0; k < 5; ++k) {
            ResetSlot(SlotOf(R<u64>(m + 8ull * R<s32>(m + 0x54)), k)); // the engine reads + 0x40 of a missing slot too (never seen)
        }
    }
    const u32 which = R<u32>(Global(0x069aeaf8)) ^ 1;
    W<u32>(Global(0x069aeaf8), which);
    ArrayLock(R<u64>(Global(0x069aeb00) + 8ull * which)); // 0x019efc40
    const u64 list = R<u64>(Global(0x069aeb00) + 8ull * R<u32>(Global(0x069aeaf8)));
    for (u32 i = 0; i < R<u32>(list + 8); ++i) {
        const u64 slot = R<u64>(list) + 0x18ull * i; // 24-byte entries, a counted object first
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    W<u32>(list + 8, 0);
    W<u32>(Global(0x069aeaf0) + 4ull * R<u32>(Global(0x069aeaf8)), 0);
    ArrayUnlock(R<u64>(Global(0x069aeb00) + 8ull * R<u32>(Global(0x069aeaf8))));
    SpinLock(m + 0x50);
    for (u32 i = 0; i < R<u32>(m + 0x28); ++i) {
        CallA(0x019efd70, R<u64>(m + 0x20) + 0x50ull * i); // each pending entry (0x50 bytes) finished
    }
    ShrinkToNothing(m + 0x20);
    ReleaseAllAndShrink(m + 0x38);
    SpinUnlock(m + 0x50);
    W<u32>(t + 0xa1d0, 0);
    if (R<u32>(t + 0x2154) != 0) {
        const u64 particles = t + 0x40;
        ArrayLock(particles); // 0x019f0190
        const u32 n = R<u32>(t + 0x48);
        if (n != 0) {
            // the two buffers held for a moment (the engine takes and drops a reference on each)
            const u64 back = R<u64>(m + 8ull * R<s32>(m + 0x54));
            AddRef(back);
            Release(back);
            const u64 front = R<u64>(m + 0x10 + 8ull * R<s32>(m + 0x54));
            AddRef(front);
            Release(front);
            struct alignas(16) {
                u32 one;
                u32 pad[3];
                u64 slots[10]; // five 16-byte slots, the pointer first
            } view{};
            view.one = 1;
            const u32 count = R<u32>(back + 0x68);
            for (u32 k = 0; k < count && k < 5; ++k) {
                view.slots[2 * k] = SlotOf(back, k);
            }
            const u64 global = R<u64>(Global(0x069aeb00) + 8ull * R<u32>(Global(0x069aeaf8)));
            ArrayLock(global);
            for (u32 i = 0; i != n; ++i) {
                const u64 p = R<u64>(R<u64>(particles) + 8ull * i);
                const u64 body = R<u64>(p + 0x28);
                if (body == 0 || (R<u8>(body + 0x274) & 2) == 0 || (R<u8>(body + 0x24) & 1) == 0) {
                    continue;
                }
                CallA(0x019ffc90, p, R<u32>(p + 0x1f0) != 0 ? front : back, reinterpret_cast<u64>(&view), global,
                      reinterpret_cast<u64>(&view.slots[0]));
                prep_particles.fetch_add(1, std::memory_order_relaxed);
            }
            ArrayUnlock(global);
        }
        ArrayUnlock(particles);
    }
    for (const u32 at : {0x2160u, 0x2178u, 0x2190u}) {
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
    u64 a = R<u64>(tcb - 0x40);
    if (a == 0) {
        a = AllocatorAt(0);
        W<u64>(tcb - 0x40, a);
    }
    if (a != 0) {
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, size, 0x20, 1);
    }
    const u64 p = CallA(0x024bdc18, u64{size} + 0x10);
    if (p == 0) {
        return 0;
    }
    W<u8>(p, 0xc);
    W<u8>(p + 1, 0);
    W<u16>(p + 2, 0);
    W<u32>(p + 4, size);
    W<u32>(p + 8, size + 0x10);
    return p + 0x10;
}
/// vtable + 0x28 of the emitter (attach a part) under the world write lock.
void EmitterAttach(u64 e, u64 part) {
    CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(e, 0x28))(e, part);
    WorldWriteUnlock();
}
/// The free-slot chain of the particle array (0x50 bytes each, next index at + 0x44, -1 ends it).
void ParticleChain(u64 a, u32 count) {
    u32 i = 0;
    for (; i + 1 < count; ++i) {
        W<s32>(a + 0x50ull * i + 0x44, static_cast<s32>(i + 1));
    }
    W<s32>(a + 0x50ull * i + 0x44, -1);
}
/// The batch holder (0x90 bytes, + 0x88 the default of class [069a14c8]) made for an emitter whose flags ask for one (+ 0x248 bit 0x40).
void BatchHolder(u64 e, u64 sys) {
    const u64 o = CallA(0x024bd918, u64{0x90});
    W<u64>(o + 0x80, 0);
    W<u64>(o + 0x88, 0);
    W<u64>(sys + 0x98, o);
    const u64 part = ClassDefault(0x069a14c8);
    W<u64>(o + 0x88, part);
    EmitterAttach(e, part);
    const u64 shape = R<u64>(e + 0x310);
    W<u32>(shape + 0x20, R<u32>(shape + 0x20) | 0x40);
}
/// The emitter's draw part: batch "<name>_btch" (class [069b1080]) given material "<name>_mtrl" (class [069a3998]) and handed to the
/// draw manager (+ 0x320, 0x01dfb730); false when either is missing or the manager already has one.
bool EmitterDraw(u64 e) {
    const u64 mgr = R<u64>(e + 0x320);
    if (R<u64>(mgr + 0x28) != 0) {
        return false;
    }
    const char* name = NameTextOf(R<u32>(e + 0xc));
    const auto find = [&](const char* suffix, u64 class_global) {
        char text[0x1000];
        std::snprintf(text, sizeof(text), "%s%s", name, suffix);
        u32 id = 0;
        if (text[0] != 0) {
            id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
        }
        u32 key = id;
        const u64 o = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(class_global)), reinterpret_cast<u64>(&key), u64{0});
        return std::pair{o, id};
    };
    const auto [batch, batch_id] = find("_btch", 0x069b1080);
    AddRef(batch);
    NameUnref(batch_id);
    if (batch == 0) {
        return false;
    }
    const auto [material, material_id] = find("_mtrl", 0x069a3998);
    NameUnref(material_id);
    bool ok = false;
    if (material != 0) {
        SwapRef(batch + 0x50, material);
        W<u64>(batch + 0x58, 3);
        W<u32>(batch + 0x60, 0);
        u64 list = batch;
        CallA(0x01dfb730, mgr, u64{0}, reinterpret_cast<u64>(&list), u64{1}, u64{0}, u64{0}, u64{0}, u64{0});
        W<u8>(mgr + 0x38, R<u8>(mgr + 0x38) | 1);
        CallA(0x01f70450, mgr, e);
        EmitterAttach(e, mgr);
        ok = true;
    }
    Release(batch);
    return ok;
}
/// Command 1: the particle system's arrays sized from the emission rate (particles, 0x50 each; 0x30 each; colours when the emitter has
/// a colour curve (+ 0x300), 0x70 each; sizes when it has a size curve (+ 0x2f8), 4 + 8 each), its counters reset, then the draw part.
void EmitterAllocate(u64 e) {
    const u64 sys = R<u64>(e + 0x318);
    if (R<u64>(sys + 0x28) != 0 || R<u64>(sys + 0x38) != 0) {
        return;
    }
    const u32 flags = R<u32>(e + 0x248);
    const float rate = R<float>(e + 0x24c), cap = R<float>(e + 0x254);
    float life = R<float>(Global(0x024f199c));
    if ((flags & 2) == 0) {
        life = R<float>(Global(0x024f19a0));
        if ((flags & 0x100) == 0) {
            life = R<float>(e + 0x26c) + R<float>(e + 0x268);
            if ((flags & 1) == 0) {
                life = life < cap ? life : cap;
            }
        }
    }
    const float want = life * rate;
    if (!(want >= R<float>(Global(0x024f199c)))) {
        return;
    }
    u32 n = static_cast<u32>(_mm_cvttss_si64(_mm_set_ss(std::ceil(want))));
    n = n >= 10000 ? 10000 : n;
    const u64 a = ThreadBlock(n * 0x50);
    W<u64>(sys + 0x38, a);
    if (a == 0) {
        return;
    }
    const u64 b = ThreadBlock(n * 0x30);
    W<u64>(sys + 0x40, b);
    if (b == 0) {
        FreeBlock(a);
        W<u64>(sys + 0x38, 0);
        return;
    }
    W<u64>(sys + 0xac, 0xffffffffull);
    ParticleChain(a, n);
    if (R<u64>(sys + 0x48) == 0 && R<u64>(e + 0x300) != 0) {
        W<u64>(sys + 0x48, ThreadBlock(n * 0x70));
    }
    if (R<u64>(sys + 0x88) == 0 && R<u64>(e + 0x2f8) != 0) {
        const u64 d = ThreadBlock(n * 4);
        W<u64>(sys + 0x88, d);
        if (d != 0) {
            const u64 f = ThreadBlock(n * 8);
            W<u64>(sys + 0x90, f);
            if (f == 0) {
                FreeBlock(d);
                W<u64>(sys + 0x88, 0);
            }
        }
    }
    if ((flags & 0x40) != 0 && R<u64>(sys + 0x98) == 0) {
        BatchHolder(e, sys);
    }
    W<u32>(sys + 0xa0, 0);
    W<u32>(sys + 0xa4, n);
    W<u32>(sys + 0xa8, 0);
    W<float>(sys + 0xb4, 1.f);
    W<u32>(sys + 0xb8, 0);
    W<float>(sys + 0xbc, cap);
    AddRef(sys);
    EmitterAttach(e, sys);
    pp_alloc.fetch_add(1, std::memory_order_relaxed);
    if (EmitterDraw(e)) {
        W<u32>(e + 0x32c, 3);
    } else {
        pp_fail.fetch_add(1, std::memory_order_relaxed);
        CallA(0x01f70cf0, R<u64>(e + 0x318));
    }
}
/// Command 5: a running system restarted (free chain rebuilt, counters reset) and its draw part's batch rewound.
void EmitterRestart(u64 e) {
    pp_restart.fetch_add(1, std::memory_order_relaxed);
    const u64 sys = R<u64>(e + 0x318);
    if (const u64 a = R<u64>(sys + 0x38); a != 0) {
        W<u64>(sys + 0xac, 0xffffffffull);
        ParticleChain(a, R<u32>(sys + 0xa4));
        W<u32>(sys + 0x68, 0);
        if (R<u64>(sys + 0x98) == 0 && (R<u32>(e + 0x248) & 0x40) != 0) {
            BatchHolder(e, sys);
        }
        W<u32>(sys + 0xa0, 0);
        W<u32>(sys + 0xa8, 0);
        W<u64>(sys + 0xb4, 0);
        W<u32>(sys + 0xbc, R<u32>(e + 0x254));
    }
    const u64 mgr = R<u64>(e + 0x320);
    const u64 batch = R<u64>(R<u64>(mgr + 0x68));
    AddRef(batch);
    W<u64>(batch + 0x5c, 0);
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + 0x80)).exchange(0));
    W<u8>(mgr + 0x38, R<u8>(mgr + 0x38) | 1);
    CallA(0x01f70450, mgr, e);
    Release(batch);
}
/// The emitter's shape part (default of class [06af64e0]) set when its flags ask for one and none is set.
void EmitterShape(u64 e) {
    if (R<u64>(e + 0x310) == 0 && (R<u8>(e + 0x248) & 0x40) != 0) {
        SwapRef(e + 0x310, ClassDefault(0x06af64e0));
    }
}
} // namespace

u64 PS4_SYSV_ABI ProcTick(u64 proc, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("genproc")) {
        return 0;
    }
    pp_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. the emitter lists settled under the owner's mutex and the live array's lock
    CallA(MutexLock, proc + 8);
    W<u32>(proc + 0x10, 1);
    ArrayLock(proc + 0x30);
    Settle(proc, ListSet{0x18, 0x20, 0x28, 0x30, 0x4c, 0x238}, [](u64 node) { Release(node); }, [](u64) {});
    W<u32>(proc + 0x48, R<u32>(proc + 0x38));
    ArrayUnlock(proc + 0x30);
    W<u32>(proc + 0x10, 0);
    CallA(MutexUnlock, proc + 8);
    // 2. every live emitter: started once (system + draw manager), curve changes, then its command (+ 0x328)
    for (u64 e = R<u64>(proc + 0x28); e != 0; e = R<u64>(e + 0x238)) {
        pp_emitters.fetch_add(1, std::memory_order_relaxed);
        if ((R<u8>(e + 0x32c) & 1) == 0) {
            W<u8>(e + 0x24, R<u8>(e + 0x24) & 0xef);
            const u64 sys = ClassDefault(0x06af64d8);
            AddRef(sys);
            const u64 mgr = ClassDefault(0x06af6120);
            bool ok = false;
            if (mgr != 0) {
                AddRef(mgr);
                if (sys != 0) {
                    SwapRef(e + 0x318, sys);
                    SwapRef(e + 0x320, mgr);
                    if ((R<u8>(e + 0x248) & 8) != 0) {
                        W<u32>(e + 0x328, 1);
                    }
                    ok = true;
                    W<u32>(e + 0x32c, 1);
                }
                Release(mgr);
            }
            Release(sys);
            if (!ok) {
                continue;
            }
            pp_started.fetch_add(1, std::memory_order_relaxed);
        }
        if ((R<u8>(e + 0x24) & 1) == 0) {
            continue;
        }
        u32 changed = R<u32>(e + 0x20);
        W<u32>(e + 0x20, changed & ~0x30u);
        for (const u32 at : {0x2f8u, 0x300u, 0x308u}) {
            if (const u64 c = R<u64>(e + at); c != 0) {
                const u32 v = R<u32>(c + 0x20);
                changed |= v;
                W<u32>(c + 0x20, v & ~0x30u);
            }
        }
        if ((changed & 0x30) != 0 && (R<u32>(e + 0x32c) & 2) != 0) {
            if ((changed & 0x20) != 0 && R<u64>(e + 0x320) != 0) {
                CallA(0x01f70450, R<u64>(e + 0x320), e);
            }
            if ((changed & 0x10) != 0) {
                CallA(0x01f708c0, e, u64{1});
                W<u32>(e + 0x328, 1);
            }
        }
        if ((R<u8>(e + 0x24) & 1) == 0) {
            continue;
        }
        const u64 cmd = R<u64>(e + 0x328);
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
                W<u32>(e + 0x32c, state | 0xc);
            }
            break;
        case 3:
            if ((state & 2) != 0) {
                W<u32>(e + 0x32c, state & ~0xcu);
            }
            break;
        case 5:
            if ((state & 2) != 0) {
                W<u32>(e + 0x32c, state & ~0xcu);
                EmitterShape(e);
                EmitterRestart(e);
            }
            break;
        case 6:
            if ((state & 2) != 0) {
                W<u32>(e + 0x32c, (state & ~0xcu) | 4);
            }
            break;
        case 7:
            CallA(0x01f708c0, e, u64{1});
            break;
        default:
            break;
        }
        W<u32>(e + 0x328, 0);
    }
    // 3. running systems stepped (0x01f71470) when the owner asks for it
    if (R<u32>(R<u64>(proc) + 0x58) != 0) {
        for (u64 e = R<u64>(proc + 0x28); e != 0; e = R<u64>(e + 0x238)) {
            if ((R<u8>(e + 0x32c) & 2) != 0 && (R<u8>(e + 0x24) & 1) != 0) {
                CallA(0x01f71470, R<u64>(e + 0x318), e);
            }
        }
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> tp_ns{0}, tp_runs{0}, tp_events{0}, tp_slots{0}, tp_dropped{0}, tp_setups{0}, tp_running{0}, tp_overflow{0};

float Kf(u64 ghidra) {
    return R<float>(Global(ghidra));
}
/// The engine's length from a squared length: rsqrtss plus one Newton step, 0 for a zero input.
float NewtonLength(float sq) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
    const float a = (y * y) * sq + Kf(0x024eff58);
    const float b = (y * Kf(0x024eff5c)) * sq;
    return sq == Kf(0x024eff64) ? 0.f : a * b;
}
/// A name-keyed group (hash of 0x400 chains at + 0x90: {u32 key, u32 key, value, next}) of the manager: its array, or 0.
u64 GroupOf(u64 table, u32 id) {
    for (u64 n = R<u64>(table + 0x90 + 8ull * (id & 0x3ff)); n != 0; n = R<u64>(n + 0x10)) {
        if (R<u32>(n) == id && R<u32>(n + 4) == id) {
            return R<u64>(n + 8);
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
        for (u32 k = 0, n = R<u32>(a + 8); k != n; ++k) {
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
    const u64 bucket = m + 0x90 + 8ull * (id & 0x3ff);
    for (u64 n = R<u64>(bucket); n != 0; n = R<u64>(n + 0x10)) {
        if (R<u32>(n) == id && R<u32>(n + 4) == id) {
            ArrayPush8(R<u64>(n + 8), p);
            return;
        }
    }
    const u64 a = CallA(0x024bd918, u64{0x18});
    W<u64>(a, 0);
    W<u64>(a + 8, 0);
    W<u32>(a + 0x10, ThreadAllocatorIndex());
    W<u32>(a + 0x14, 0);
    ArrayPush8(a, p);
    for (u64 n = R<u64>(bucket); n != 0; n = R<u64>(n + 0x10)) {
        if (R<u32>(n) == id && R<u32>(n + 4) == id) {
            W<u64>(n + 8, a);
            return;
        }
    }
    u64 node = R<u64>(m + 0x2098), link;
    if (node != 0) {
        link = node + 0x10;
        W<u64>(m + 0x2098, R<u64>(node + 0x10));
    } else {
        const u32 bytes = R<u32>(m + 0x20a0) * R<u32>(m + 0x20a4);
        u64 block = CallA(0x024bdc18, u64{bytes + 0x20u});
        if (block != 0) {
            W<u8>(block, 0xc);
            W<u8>(block + 1, 0);
            W<u16>(block + 2, 0);
            W<u32>(block + 4, bytes + 0x10);
            W<u32>(block + 8, bytes + 0x20);
            block += 0x10;
        }
        W<u64>(block + 8, R<u64>(m + 0x2090));
        W<u64>(m + 0x2090, block);
        node = block + 0x10;
        W<u64>(block, node);
        const u32 per = R<u32>(m + 0x20a0);
        if (per != 0) {
            u32 last = 0;
            if (per != 1) {
                u32 k = 0;
                do {
                    const u32 size = R<u32>(m + 0x20a4);
                    W<u64>(node + u64{k * size} + 0x10, node + u64{(k + 1) * size});
                    ++k;
                } while (k < R<u32>(m + 0x20a0) - 1);
                last = R<u32>(m + 0x20a0) - 1;
            }
            W<u64>(node + 0x18ull * last + 0x10, 0);
        }
        W<u64>(m + 0x2098, node);
        W<u64>(m + 0x2098, R<u64>(node + 0x10));
        link = node + 0x10;
    }
    W<u32>(node, id);
    W<u32>(node + 4, id);
    W<u64>(node + 8, a);
    W<u64>(link, R<u64>(bucket));
    W<u64>(bucket, node);
    W<u32>(m + 0x20a8, R<u32>(m + 0x20a8) + 1);
}
/// First frames of a Trico particle (at most 30 per frame): old owner parts dropped, its owner component found up the parent chain, its
/// group joined, the effect started (vtable + 0x68 of + 0x258), and its rotation mirrored when the owner is flipped.
void TricoSetup(u64 p) {
    W<u8>(p + 0x20, R<u8>(p + 0x20) & 0xcf);
    if (R<u64>(p + 0x268) != 0) {
        for (;;) {
            u32 next = 0;
            const u64 c = NextComponent(p, 0x069f2f38, next);
            if (c == 0) {
                break;
            }
            Expire(c);
        }
        const u64 x = R<u64>(p + 0x268);
        W<u32>(x + 0x34, R<u32>(x + 0x34) & ~0x2000u);
        CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
        VcallArg(p, 0x28, R<u64>(p + 0x268));
        WorldWriteUnlock();
    }
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(p + 0x290)).exchange(0));
    for (u64 n = R<u64>(p + 0x38); n != 0 && R<u64>(n + 0x38) != 0; n = R<u64>(n + 0x38)) {
        if (!IsClass(R<u64>(n + 0x38), 0x069b1a20)) {
            break;
        }
        u32 next = 0;
        if (const u64 c = NextComponent(n, 0x06843fa0, next); c != 0) {
            SwapRef(p + 0x290, R<u64>(c + 0x28));
            break;
        }
    }
    if ((R<u8>(p + 0x27c) & 8) != 0 && R<u32>(p + 0x3a0) == 0) {
        VcallVoid(p, 0x50);
    }
    if (R<u64>(p + 0x258) == 0) {
        return;
    }
    if (const u64 m = R<u64>(R<u64>(Global(0x06832568)) + 0xa8); m != 0) {
        if (const u32 id = R<u32>(p + 0x270); id != 0) {
            GroupAdd(m, id, p);
        }
    }
    VcallVoid(R<u64>(p + 0x258), 0x68);
    W<u8>(p + 0x277, R<u8>(p + 0x277) | 0x20);
    if ((R<u8>(p + 0x280) & 1) != 0) {
        W<u8>(p + 0x25, R<u8>(p + 0x25) | 8);
    }
    const u64 n = R<u64>(p + 0x38);
    if (n == 0) {
        return;
    }
    bool flipped = 0.f > R<float>(n + 0x108);
    if (!flipped) {
        const u64 n2 = R<u64>(n + 0x38);
        flipped = n2 != 0 && 0.f > R<float>(n2 + 0x108);
    }
    if (!flipped) {
        return;
    }
    alignas(16) float euler[4]{}, q[4]{};
    CallA(0x0131dfb0, reinterpret_cast<u64>(euler), p + 0x110);
    euler[1] = std::bit_cast<float>(std::bit_cast<u32>(euler[1]) ^ 0x80000000u);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(0x01275af0))(reinterpret_cast<u64>(q), euler[0], euler[1], euler[2]);
    bool differs = false;
    for (u32 k = 0; k < 4; ++k) {
        differs = differs || Differs(R<float>(p + 0x110 + 4 * k), q[k]);
    }
    if (differs) {
        std::memcpy(reinterpret_cast<void*>(p + 0x110), q, 16);
        W<u8>(p + 0x20, R<u8>(p + 0x20) | 1);
    }
}
/// A Trico particle's frame: vtable + 0xe0, its timed end (+ 0x484 .. + 0x494), 0x01d1c3b0 under the world read lock, its velocity
/// (+ 0x440), the camera-distance fade (+ 0x4b4, state + 0x4bc) and the speed-driven start / stop (mode + 0x478).
void TricoRun(u64 p, float dt) {
    VcallVoid(p, 0xe0);
    if (R<u32>(p + 0x494) != 0 && !(Kf(0x024eff48) > R<float>(p + 0x484)) && R<u32>(p + 0x4bc) != 2) {
        const float end = R<float>(p + 0x484);
        const float t = dt + R<float>(p + 0x48c);
        W<float>(p + 0x48c, t);
        if (R<u32>(p + 0x490) != 0) {
            const float at = R<float>(p + 0x488);
            if (!(0.f > at) && t >= at) {
                CallA(0x019d0390, p);
                W<u32>(p + 0x48c, 0);
            }
        } else if (t >= end) {
            CallA(0x019d0390, p);
            W<u64>(p + 0x48c, 0x100000000ull);
        }
    }
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    WorldReadLock(world);
    CallA(0x01d1c3b0, p);
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
    const float x = R<float>(p + 0x120), y = R<float>(p + 0x124), z = R<float>(p + 0x128);
    const u32 w = R<u32>(p + 0x12c);
    const float vx = x - R<float>(p + 0x450), vz = z - R<float>(p + 0x458), vy = y - R<float>(p + 0x454);
    W<float>(p + 0x440, vx);
    W<float>(p + 0x444, vy);
    W<float>(p + 0x448, vz);
    W<u32>(p + 0x44c, w);
    W<float>(p + 0x450, x);
    W<float>(p + 0x454, y);
    W<float>(p + 0x458, z);
    W<u32>(p + 0x45c, w);
    if ((R<u8>(p + 0x27c) & 8) != 0) {
        float r = R<float>(p + 0x4b8);
        if (0.f >= r) {
            r = R<float>(p + 0x4b0);
        }
        const u64 m = R<u64>(R<u64>(Global(0x06832568)) + 0xa8);
        const u64 cam = m != 0 ? m + 0x20f0 : Global(0x0688a0b0);
        if (const u32 state = R<u32>(p + 0x4bc); state <= 3) {
            const float dx = x - R<float>(cam + 0x30), dz = z - R<float>(cam + 0x38), dy = R<float>(p + 0x124) - R<float>(cam + 0x34);
            const float far_at = r + Kf(0x024eff50);
            const float dist = NewtonLength((dy * dy + dx * dx) + dz * dz);
            const float ratio = (dist - r) * Kf(0x024eff60);
            const auto go_far = [&] {
                if ((R<u8>(p + 0x274) & 2) != 0) {
                    VcallArg(p, 0xc0, 0);
                    VcallVoid(p, 0x90);
                }
                W<u32>(p + 0x4bc, 2);
            };
            const auto fade = [&] {
                const float v = Kf(0x024eff48) - ratio;
                float a = (v < Kf(0x024eff48) || v != v) ? v : 1.f;
                if (v < Kf(0x024eff64) || v != v) {
                    a = 0.f;
                }
                W<float>(p + 0x4b4, a);
                W<u32>(p + 0x4bc, 1);
            };
            const auto show = [&] {
                if ((R<u8>(p + 0x274) & 2) == 0) {
                    VcallVoid(p, 0x50);
                }
            };
            W<float>(p + 0x4b4, state == 0 ? 1.f : 0.f);
            if (!(far_at > dist)) {
                W<float>(p + 0x4b4, 0.f);
                go_far();
            } else if (state == 0) {
                if (!(r > dist)) {
                    fade();
                }
            } else if (state == 1) {
                if (!(r > dist)) {
                    fade();
                } else {
                    W<float>(p + 0x4b4, 1.f);
                    W<u32>(p + 0x4bc, 0);
                    show();
                }
            } else if (state == 2) {
                if (!(dist >= r + Kf(0x024eff54))) {
                    show();
                    W<u32>(p + 0x4bc, 3);
                }
            } else if (!(dist >= r + Kf(0x024eff4c))) {
                fade();
            }
        }
    }
    if (const u32 mode = R<u32>(p + 0x478); mode != 0) {
        const float limit = R<float>(p + 0x47c);
        const float speed = NewtonLength((vx * vx + vz * vz) + vy * vy);
        W<float>(p + 0x480, speed);
        const float t = dt + R<float>(p + 0x4ac);
        W<float>(p + 0x4ac, t);
        const u32 f = R<u32>(p + 0x274);
        const auto start = [&] {
            if ((f & 0xe) != 2) {
                VcallVoid(p, 0x50);
            }
        };
        if (mode == 3) {
            if (speed >= limit) {
                start();
            } else if ((f & 2) != 0) {
                VcallVoid(p, 0x58);
            }
        } else if (mode == 2) {
            if (speed >= limit) {
                if ((f & 2) != 0 && t > R<float>(p + 0x4a8)) {
                    VcallArg(p, 0x70, 0);
                }
            } else if ((f & 2) == 0) {
                VcallVoid(p, 0x50);
            }
        } else if (mode == 1) {
            if (!(speed >= limit)) {
                start();
            } else if ((f & 2) != 0 && t > R<float>(p + 0x4a8)) {
                VcallVoid(p, 0x58);
            }
        }
    }
}
/// The frame's events (queue + 0x88) for the named particle groups.
void TricoEvents(u64 t) {
    u64 ev = 0;
    while (static_cast<u32>(CallA(0x013c8d70, R<u64>(t + 0x88), reinterpret_cast<u64>(&ev))) != 0) {
        tp_events.fetch_add(1, std::memory_order_relaxed);
        const u32 type = R<u32>(ev + 0xc), group = R<u32>(ev + 0x14);
        const bool quiet = 0.f >= R<float>(t + 0xa1d4);
        if (type == R<u32>(Global(0x06889f30))) {
            EachInGroup(t, group, [](u64 o) { VcallVoid(o, 0x50); });
        } else if (type == R<u32>(Global(0x06889f38))) {
            if (quiet) {
                EachInGroup(t, group, [](u64 o) {
                    if (o != 0 && (R<u8>(o + 0x277) & 0x40) == 0) {
                        CallA(0x019d0390, o);
                    }
                });
            }
        } else if (type == R<u32>(Global(0x06889f40))) {
            if (quiet) {
                const u32 name = R<u32>(ev + 0x10);
                EachInGroup(t, group, [name](u64 o) {
                    if (o != 0 && (R<u8>(o + 0x277) & 0x40) == 0 && (R<u64>(o + 0x290) == 0 || name == R<u32>(R<u64>(o + 0x290) + 0xc))) {
                        CallA(0x019d0390, o);
                    }
                });
            }
        } else if (type == R<u32>(Global(0x06889f48))) {
            EachInGroup(t, group, [](u64 o) { VcallArg(o, 0x70, 0); });
        } else if (type == R<u32>(Global(0x06889f50))) {
            const u64 owner = NamedOfClass(R<u32>(ev + 0x10), 0x069a1f80);
            if (owner == 0) {
                continue;
            }
            if (group == 0) {
                CallA(0x019eac50, owner);
            } else if (GroupOf(t, group) != 0 && R<u64>(R<u64>(Global(App)) + 0x108) != 0) {
                EachInGroup(t, group, [owner](u64 o) {
                    for (u64 up = R<u64>(o + 0x38); up != 0; up = R<u64>(up + 0x38)) {
                        if (up == owner) {
                            VcallArg(o, 0x70, 0);
                            break;
                        }
                    }
                });
            }
        } else if (type == R<u32>(Global(0x06889f58))) {
            EachInGroup(t, group, [](u64 o) { VcallVoid(o, 0x90); });
        } else if (type == R<u32>(Global(0x06889f68))) {
            W<s32>(t + 0x21a8, R<s32>(t + 0x21a8) + 1);
        } else if (type == R<u32>(Global(0x06889f6c))) {
            const u64 a = NamedOfClass(R<u32>(ev + 0x10), 0x06885aa0);
            const u64 text = Global(0x025a8330); // "Player"
            const u32 player = static_cast<u32>(CallA(0x01e45240, text, CallA(0x01e45080, text) & 0xffffffffu, u64{6}, u64{1}));
            const u64 b = NamedOfClass(player, 0x06885aa0);
            NameUnref(player);
            if (a != 0 && b != 0 && reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(a, 0x68))(a, b, 0) == 0) {
                continue;
            }
            const s32 v = R<s32>(t + 0x21a8) - 1;
            W<s32>(t + 0x21a8, v < 0 ? 0 : v);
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
    if (Off("tricoproc")) {
        return 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const u64 r = TricoProcBody(t);
    tp_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    return r;
}
u64 TricoProcBody(u64 t) {
    tp_runs.fetch_add(1, std::memory_order_relaxed);
    W<u32>(t + 0x2158, 3);
    const float scale = R<float>(Global(0x02714174));
    W<float>(Global(0x02714170), scale);
    if (R<u32>(t + 0x2154) == 0) {
        W<u32>(t + 0x2158, 0);
        return 1ull << 63;
    }
    const float dt = scale * R<float>(R<u64>(Global(App)) + 0x19c);
    // 1. the camera (world + 0x2c8): its matrices and position step
    if (const u64 cam = R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2c8); cam != 0) {
        std::memcpy(reinterpret_cast<void*>(t + 0x20b0), reinterpret_cast<const void*>(cam + 0xb0), 0x40);
        std::memcpy(reinterpret_cast<void*>(t + 0x20f0), reinterpret_cast<const void*>(cam + 0x70), 0x40);
        W<u32>(t + 0x2150, R<u32>(cam + 0x418));
        const float x = R<float>(cam + 0xb8), y = R<float>(cam + 0xc8), z = R<float>(cam + 0xd8);
        W<float>(t + 0x2140, x - R<float>(t + 0x2130));
        W<float>(t + 0x2144, y - R<float>(t + 0x2134));
        W<float>(t + 0x2148, z - R<float>(t + 0x2138));
        W<float>(t + 0x214c, 1.f);
        W<float>(t + 0x2130, x);
        W<float>(t + 0x2134, y);
        W<float>(t + 0x2138, z);
        W<float>(t + 0x213c, 1.f);
    }
    // 2. events, the quiet timer
    TricoEvents(t);
    if (const float q = R<float>(t + 0xa1d4); !(0.f >= q)) {
        W<float>(t + 0xa1d4, q - dt);
    }
    // 3. new particles (+ 0x10) into the slot table (+ 0x28, 0x800 slots, used count in [06889f70]); the ones that do not fit are marked
    ArrayLock(t + 0x10);
    const u32 base = R<u32>(Global(0x06889f70));
    u32 stored = 0;
    for (u32 j = R<u32>(t + 0x18); j-- > 0;) {
        const u64 fresh = R<u64>(R<u64>(t + 0x10) + 8ull * j);
        if (base + stored > 0x7ff) {
            W<u32>(fresh + 0x24, R<u32>(fresh + 0x24) | 0x80);
            tp_overflow.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        SwapRef(R<u64>(t + 0x28) + 8ull * (base + stored), fresh);
        ++stored;
    }
    W<u32>(Global(0x06889f70), base + stored);
    ArrayReleaseAll(t + 0x10);
    ArrayUnlock(t + 0x10);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(t + 0x21ac)).exchange(0);
    // 4. every slot from the top: empty slots and particles only the table holds leave; the rest set up (first frames) and run
    bool dropped = false;
    s32 setups = 0;
    for (u32 i = R<u32>(Global(0x06889f70)); i-- > 0;) {
        tp_slots.fetch_add(1, std::memory_order_relaxed);
        const u64 at = R<u64>(t + 0x28) + 8ull * i;
        const u64 p = R<u64>(at);
        if (p == 0) {
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(at)).exchange(0));
            dropped = true;
            continue;
        }
        if (R<u32>(p + 8) == 1 && (R<u8>(p + 0x16) & 2) != 0) {
            W<u8>(p + 0x24, R<u8>(p + 0x24) | 0x80);
            VcallArg(R<u64>(R<u64>(t + 0x28) + 8ull * i), 0xc0, 1);
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(R<u64>(t + 0x28) + 8ull * i)).exchange(0));
            dropped = true;
            tp_dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (R<u64>(p + 0x260) == 0 || (R<u8>(p + 0x24) & 1) == 0) {
            continue;
        }
        if ((R<u8>(p + 0x277) & 0x20) == 0) {
            if (setups > 0x1d || R<u64>(p + 0x38) == 0) {
                continue;
            }
            if (VcallU32(p, 0xd8) != 0) {
                tp_setups.fetch_add(1, std::memory_order_relaxed);
                TricoSetup(p);
            }
            ++setups;
        }
        tp_running.fetch_add(1, std::memory_order_relaxed);
        TricoRun(p, dt);
    }
    // 5. the frame's lists of particle users rebuilt when asked (+ 0x21b4: two classes, + 0x21b0: one)
    for (const u32 at : {0x2160u, 0x2178u, 0x2190u}) {
        ArrayReleaseAll(t + at);
    }
    if (R<u32>(t + 0x21b4) != 0) {
        GatherClass(t + 0x2160, 0x069a35c0, 0x019eacd0);
        GatherClass(t + 0x2178, 0x069a3830, 0x019eade0);
    }
    if (R<u32>(t + 0x21b0) != 0) {
        GatherClass(t + 0x2190, 0x069ae320, 0x019eafa0);
    }
    W<u64>(t + 0x21b0, 0);
    // 6. pending starts (+ 0x274 bit 29, once: + 0x4c0) and stops (sign bit)
    for (u32 i = 0; i < R<u32>(Global(0x06889f70)); ++i) {
        const u64 p = R<u64>(R<u64>(t + 0x28) + 8ull * i);
        if (p == 0) {
            continue;
        }
        if ((R<u32>(p + 0x274) & 0x20000000) != 0) {
            const u64 once = R<u64>(p + 0x4c0);
            if (static_cast<u32>(once) == 0) {
                if (const u64 s = R<u64>(p + 0x258); s != 0) {
                    if (VcallU32(s, 0xb8) != 0) {
                        CallA(0x019ce830, p);
                    }
                    if (R<u32>(p + 0x334) != 0 || (R<u8>(p + 0x278) & 1) != 0) {
                        CallA(0x019cf7f0, p);
                    }
                    W<u32>(p + 0x4c0, 1);
                }
            } else if (R<u32>(t + 0x21b8) != 0 && (once >> 32) != 0) {
                if (const u64 s = R<u64>(p + 0x258); s != 0 && VcallU32(s, 0xb8) != 0) {
                    CallA(0x019ce830, p);
                }
            }
        }
        if (const u32 f = R<u32>(p + 0x274); static_cast<s32>(f) < 0) {
            W<u32>(p + 0x274, f & 0x7fffffff);
            W<u8>(p + 0x20, R<u8>(p + 0x20) & 0xcf);
            if (const u64 s = R<u64>(p + 0x258); s != 0) {
                VcallVoid(s, 0xd8);
            }
        }
    }
    W<u32>(t + 0x21b8, 0);
    if (dropped) {
        CallA(0x019eb1f0, t);
    }
    CallA(0x019eb420, t);
    // 7. the draw lists (+ 0x58) built by jobs of 64
    CallA(0x019e8420, t + 0x58);
    if (u32 left = R<u32>(t + 0x60); left != 0 && R<u32>(t + 0x2154) != 0) {
        u32 from = 0;
        while (left != 0) {
            const u32 chunk = left > 0x40 ? 0x40 : left;
            Job(Global(0x019eb880), 0x20, 0x026dd298, [&](u64 job) {
                W<u64>(job + 0x40, t + 0x58);
                W<u32>(job + 0x48, from);
                W<u32>(job + 0x4c, from + chunk);
            });
            from += chunk;
            left -= chunk;
        }
    }
    ArrayUnlock(t + 0x58);
    W<u32>(t + 0x2158, 0);
    return 1ull << 63;
}

namespace {
std::atomic<u64> ts_runs{0}, ts_bodies{0}, ts_spheres{0}, ts_pools{0}, ts_splashes{0}, ts_returned{0};

/// An engine array (data, count + 8, capacity + 0xc, allocator + 0x10) grown by one element of `size` bytes (step at most `step_cap`,
/// allocator alignment `align`); the new element's address.
u64 PushSlot(u64 a, u32 size, u32 step_cap, u32 align) {
    const u32 index = R<u32>(a + 8);
    const u32 count = index + 1;
    W<u32>(a + 8, count);
    if (count > R<u32>(a + 0xc)) {
        u32 step = (count >> 1) + 1;
        step = step >= step_cap ? step_cap : step;
        u32 capacity = step + count;
        capacity = capacity >= 0x1fffffff ? 0x1fffffff : capacity;
        W<u32>(a + 0xc, capacity);
        const u64 old = R<u64>(a);
        u64 fresh;
        if (old != 0) {
            const u32 header = R<u32>(old - 0x10);
            const u64 owner = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, 0x28))(owner, old, capacity * size, align, 1);
        } else {
            const u64 owner = AllocatorAt(R<u32>(a + 0x10));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, 0x20))(owner, capacity * size, align, 1);
        }
        W<u64>(a, fresh);
    }
    return R<u64>(a) + u64{index} * size;
}
/// A counted-pointer array emptied and sized to `n` empty slots (capacity exactly `n`), as the engine resets the Trico splash pools.
void ResetSlots(u64 a, u32 n) {
    u64 cc = R<u64>(a + 8);
    for (u32 i = 0; i < static_cast<u32>(cc);) {
        const u64 at = R<u64>(a) + 8ull * i;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
        cc = R<u64>(a + 8);
        ++i;
    }
    W<u32>(a + 8, 0);
    if (static_cast<u32>(cc >> 32) != n) {
        W<u32>(a + 0xc, n);
        const u64 old = R<u64>(a);
        u64 fresh;
        if (old != 0) {
            const u32 header = R<u32>(old - 0x10);
            const u64 owner = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, 0x28))(owner, old, n * 8u, 8, 1);
        } else {
            const u64 owner = AllocatorAt(R<u32>(a + 0x10));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, 0x20))(owner, n * 8u, 8, 1);
        }
        W<u64>(a, fresh);
    }
    if (n != 0) {
        W<u32>(a + 8, n);
        for (u32 i = 0; i < R<u32>(a + 8); ++i) {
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
    return static_cast<u32>(CallA(0x024bd968, reinterpret_cast<u64>(tail + 5), u64{0}, u64{10}));
}
/// A name looked up from text (create = 0) and pushed into a name array (4-byte ids, step at most 0x100000).
void NamePush(u64 a, u64 text, u32 length) {
    const u32 id = InternFixed(Global(text), length);
    const u64 slot = PushSlot(a, 4, 0x100000, 4);
    NameRefRaw(id);
    W<u32>(slot, id);
    NameUnref(id);
}
/// First frames of a Trico body: its effect pool and water class, the bone names, three splash emitters (table 026e5b30), then a sphere
/// per matching bone mesh (bounds of its vertices) with the vertices copied.
bool TricoBodySetup(u64 e) {
    if (R<u32>(e + 0x78) == 0) {
        NamePush(e + 0x70, 0x0258d6fc, 8);  // Rd_Foot_
        NamePush(e + 0x70, 0x0258d705, 8);  // Rd_Hand_
        NamePush(e + 0x70, 0x0258d70e, 10); // Rd_ArmLow_
        NamePush(e + 0x70, 0x0258d719, 10); // Rd_LegLow_
        NamePush(e + 0x70, 0x0258d724, 9);  // Rd_LegUp_
        NamePush(e + 0x70, 0x0258d72e, 12); // Rd_FootBase_
        NamePush(e + 0x70, 0x0258d73b, 10); // Rd_Spine4_
        NamePush(e + 0x70, 0x0258d746, 8);  // Rd_Tail_
    }
    if (R<u32>(e + 0x40) == 0) {
        for (u64 k = 0; k != 3; ++k) {
            const u64 s = ClassDefault(0x0689c368);
            u64 held = s;
            AddRef(s);
            CallA(0x01bf9ed0, e + 0x38, reinterpret_cast<u64>(&held));
            Release(s);
            const u64 row = Global(0x026e5b30) + 0x20 * k;
            W<u32>(s + 0x24, R<u32>(row));
            W<u64>(s + 0x30, R<u64>(row + 0x10));
            W<u64>(s + 0x3c, R<u64>(row + 0x18));
            const char* text = reinterpret_cast<const char*>(R<u64>(row + 8));
            u32 id = 0;
            if (text[0] != 0) {
                id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
            }
            u64 res = 0;
            u32 key = id;
            CallA(0x01e1f190, R<u64>(R<u64>(Global(App)) + 0x38), reinterpret_cast<u64>(&res), reinterpret_cast<u64>(&key), u64{0});
            NameUnref(key);
            SwapRef(s + 0x28, res);
        }
    }
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } parts{0, 0, 0, ThreadAllocatorIndex(), 0};
    u64 body = R<u64>(e + 0x28);
    if ((R<u8>(e + 0x34) & 0x10) != 0) {
        body = R<u64>(body + 0x38);
    }
    if (body == 0) {
        FreeBlock(parts.data);
        return false;
    }
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    WorldReadLock(world);
    CallA(0x01bf9fa0, body, reinterpret_cast<u64>(&parts));
    const u32 n = parts.count;
    for (u32 i = 0; i != n; ++i) {
        const u64 o = R<u64>(parts.data + 8ull * i);
        const char* name = NameTextOf(R<u32>(o + 0xc));
        bool match = false;
        for (u32 k = 0, names = R<u32>(e + 0x78); k < names && !match; ++k) {
            match = std::strstr(name, NameTextOf(R<u32>(R<u64>(e + 0x70) + 4ull * k))) != nullptr;
        }
        if (!match) {
            continue;
        }
        u32 next = 0;
        const u64 mesh = NextComponent(o, 0x069af960, next);
        struct alignas(16) {
            u64 data;
            u32 count, capacity, allocator, lock;
            u64 owner;
        } verts{0, 0, 0, ThreadAllocatorIndex(), 0, mesh};
        AddRef(mesh);
        CallA(0x01bfa1c0, reinterpret_cast<u64>(&verts), R<u64>(mesh + 0x68));
        const u32 nv = verts.count;
        float lo[3]{0.f, 0.f, 0.f}, hi[3]{0.f, 0.f, 0.f};
        for (u32 v = 0; v != nv; ++v) {
            for (u32 a = 0; a < 3; ++a) {
                const float x = R<float>(verts.data + 0x60ull * v + 4 * a);
                lo[a] = lo[a] < x ? lo[a] : x;
                hi[a] = hi[a] > x ? hi[a] : x;
            }
        }
        const float dx = lo[0] - hi[0], dy = lo[1] - hi[1], dz = lo[2] - hi[2];
        const float sq = (dy * dy + dx * dx) + dz * dz;
        const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
        const float len = sq == Kf(0x024eff7c) ? 0.f : ((y * y) * sq + Kf(0x024eff70)) * ((y * Kf(0x024eff74)) * sq);
        const float sphere[4] = {(lo[0] + hi[0]) * Kf(0x0251bbd0), (lo[1] + hi[1]) * Kf(0x0251bbd4), (lo[2] + hi[2]) * Kf(0x0251bbd8),
                                 len * Kf(0x0251bbdc)};
        const u32 tail = TailIndex(NameTextOf(R<u32>(R<u64>(mesh + 0x28) + 0x210)));
        const u64 c = PushSlot(e + 0x50, 0x40, 0x10000, 0x10);
        W<u32>(c, tail);
        std::memcpy(reinterpret_cast<void*>(c + 0x10), sphere, 16);
        W<u64>(c + 0x20, 0);
        W<u32>(c + 0x28, nv);
        W<u32>(c + 0x2c, nv);
        W<u32>(c + 0x30, ThreadAllocatorIndex());
        W<u32>(c + 0x34, 0);
        if (nv != 0) {
            const u64 owner = AllocatorAt(R<u32>(c + 0x30));
            const u64 copy = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, 0x20))(owner, nv * 0x60u, 0x10, 1);
            W<u64>(c + 0x20, copy);
            for (u32 v = 0; v != nv; ++v) {
                std::memcpy(reinterpret_cast<void*>(copy + 0x60ull * v), reinterpret_cast<const void*>(verts.data + 0x60ull * v), 0x5c);
            }
        }
        W<u64>(c + 0x38, verts.owner);
        AddRef(verts.owner);
        if (const u64 held = verts.owner; held != 0) {
            verts.owner = 0;
            Release(held);
        }
        FreeBlock(verts.data);
        ts_spheres.fetch_add(1, std::memory_order_relaxed);
    }
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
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
/// (count + 0x68), particles from the effect's class (0x01d8a050) marked + 0x280 bit 0.
void TricoSplashPool(u64 s) {
    const u32 n = R<u32>(s + 0x30);
    ResetSlots(s + 0x70, n);
    ResetSlots(s + 0x50, n);
    W<u32>(s + 0x88, 0);
    W<u32>(s + 0x68, 0);
    for (u32 i = 0; i != n; ++i) {
        const u64 effect = R<u64>(s + 0x28);
        const u64 cls = R<u64>(effect + 0x18);
        u64 p = 0;
        if ((R<u8>(cls + 0x2c) & 2) == 0) {
            const u32 serial = std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(0x069ae924))).fetch_add(1) + 1;
            p = CallA(0x01d8a050, cls, u64{1}, effect, u64{serial});
        }
        W<u8>(p + 0x280, R<u8>(p + 0x280) | 1);
        const s32 k = R<s32>(s + 0x88);
        W<s32>(s + 0x88, k + 1);
        SwapRef(R<u64>(s + 0x70) + 8ll * k, p);
    }
    ts_pools.fetch_add(1, std::memory_order_relaxed);
}
/// The frame of a Trico body: finished splashes back to their pools, each bone sphere's vertices moved with the body (speeds + 0x50 /
/// + 0x54, facing rotations + 0x30 / + 0x40, cool-down + 0x58), and a splash started where a vertex meets water fast enough.
void TricoBodyFrame(u64 e, float dt, float inv_dt) {
    const u32 name = R<u32>(R<u64>(e + 0x90) + 0x48);
    NameRefRaw(name);
    if (R<u32>(e + 0x98) != name) {
        NameRefRaw(name);
        NameDrop(e + 0x98);
        W<u32>(e + 0x98, name);
        W<u32>(e + 0x9c, TailIndex(NameTextOf(name)));
    }
    for (u32 si = 0; si < R<u32>(e + 0x40); ++si) {
        const u64 s = R<u64>(R<u64>(e + 0x38) + 8ull * si);
        for (s64 k = R<s32>(s + 0x68); k >= 1; --k) {
            if ((R<u8>(R<u64>(R<u64>(s + 0x50) + 8ull * (k - 1)) + 0x274) & 2) != 0) {
                continue;
            }
            const s32 j = R<s32>(s + 0x88);
            W<s32>(s + 0x88, j + 1);
            SwapRef(R<u64>(s + 0x70) + 8ll * j, R<u64>(R<u64>(s + 0x50) + 8ull * (k - 1)));
            const s32 last = R<s32>(s + 0x68) - 1;
            W<s32>(s + 0x68, last);
            SwapRef(R<u64>(s + 0x50) + 8ull * (k - 1), R<u64>(R<u64>(s + 0x50) + 8ll * last));
            ts_returned.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const auto turn = reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float, float, float)>(Global(0x01272270));
    for (u32 ci = 0; ci < R<u32>(e + 0x58); ++ci) {
        const u64 c = R<u64>(e + 0x50) + 0x40ull * ci;
        if (R<s32>(c) > R<s32>(e + 0x9c)) {
            continue;
        }
        const u64 m = R<u64>(R<u64>(c + 0x38) + 0x28);
        for (u32 vi = 0; vi < R<u32>(c + 0x28); ++vi) {
            const u64 v = R<u64>(c + 0x20) + 0x60ull * vi;
            const float m70 = R<float>(m + 0x70), m80 = R<float>(m + 0x80), m90 = R<float>(m + 0x90);
            const float m74 = R<float>(m + 0x74), m84 = R<float>(m + 0x84), m94 = R<float>(m + 0x94);
            const float m78 = R<float>(m + 0x78), m88 = R<float>(m + 0x88), m98 = R<float>(m + 0x98);
            const float px = R<float>(v), py = R<float>(v + 4), pz = R<float>(v + 8);
            const float x = ((m80 * py + m70 * px) + m90 * pz) + R<float>(m + 0xa0);
            const float y = ((m84 * py + m74 * px) + m94 * pz) + R<float>(m + 0xa4);
            const float z = ((m88 * py + m78 * px) + m98 * pz) + R<float>(m + 0xa8);
            const float nx = R<float>(v + 0x10), ny = R<float>(v + 0x14), nz = R<float>(v + 0x18);
            const float wx = (m80 * ny + m70 * nx) + m90 * nz;
            const float wy = (m84 * ny + m74 * nx) + m94 * nz;
            const float wz = (m88 * ny + m78 * nx) + m98 * nz;
            const float ex = x - R<float>(v + 0x20), ey = y - R<float>(v + 0x24), ez = z - R<float>(v + 0x28);
            W<float>(v + 0x50, ((wy * ey + wx * ex) + wz * ez) * inv_dt);
            W<float>(R<u64>(c + 0x20) + 0x60ull * vi + 0x54, ey * inv_dt);
            const u64 v2 = R<u64>(c + 0x20) + 0x60ull * vi;
            W<float>(v2 + 0x20, x);
            W<float>(v2 + 0x24, y);
            W<float>(v2 + 0x28, z);
            W<float>(v2 + 0x2c, 1.f);
            alignas(16) float q[4];
            turn(reinterpret_cast<u64>(q), 0.f, 0.f, Kf(0x024eff78), wx, 0.f, wz);
            std::memcpy(reinterpret_cast<void*>(v2 + 0x30), q, 16);
            const u64 v3 = R<u64>(c + 0x20) + 0x60ull * vi;
            turn(reinterpret_cast<u64>(q), 0.f, 0.f, Kf(0x024eff78), ex, ey, ez);
            std::memcpy(reinterpret_cast<void*>(v3 + 0x40), q, 16);
            const u64 v4 = R<u64>(c + 0x20) + 0x60ull * vi;
            W<float>(v4 + 0x58, R<float>(v4 + 0x58) - dt);
        }
        for (u32 si = 0; si < R<u32>(e + 0x40); ++si) {
            const u64 s = R<u64>(R<u64>(e + 0x38) + 8ull * si);
            if ((R<u8>(s + 0x24) & 1) != 0 || R<u64>(Global(0x069b1a20)) == 0) {
                continue;
            }
            u64 owner = NamedLive(R<u32>(s + 0x48));
            if (owner != 0 && !IsClass(owner, 0x069b1a20)) {
                owner = 0;
            }
            u64 water = 0;
            if (owner != 0) {
                AddRef(owner);
                WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
                CallA(0x018cfe80, owner, Global(0x01bfa9d0), reinterpret_cast<u64>(&water));
                WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
            }
            if (water != 0) {
                AddRef(water);
                const u64 box = R<u64>(R<u64>(water + 0x38) + 0x28);
                const float cx = R<float>(c + 0x10), cy = R<float>(c + 0x14), cz = R<float>(c + 0x18), r = R<float>(c + 0x1c);
                bool inside = box != 0;
                if (inside) {
                    const float sx = ((cy * R<float>(m + 0x80) + cx * R<float>(m + 0x70)) + cz * R<float>(m + 0x90)) + R<float>(m + 0xa0);
                    inside = r + sx >= R<float>(box + 0x170) && !(sx - r > R<float>(box + 0x180));
                    if (inside) {
                        const float sy = ((cy * R<float>(m + 0x84) + cx * R<float>(m + 0x74)) + cz * R<float>(m + 0x94)) + R<float>(m + 0xa4);
                        inside = r + sy >= R<float>(box + 0x174) && !(sy - r > R<float>(box + 0x184));
                        if (inside) {
                            const float sz =
                                ((cy * R<float>(m + 0x88) + cx * R<float>(m + 0x78)) + cz * R<float>(m + 0x98)) + R<float>(m + 0xa8);
                            inside = sz + r >= R<float>(box + 0x178) && !(sz - r > R<float>(box + 0x188));
                        }
                    }
                }
                if (inside) {
                    for (u32 vi = 0; vi < R<u32>(c + 0x28); ++vi) {
                        const u64 v = R<u64>(c + 0x20) + 0x60ull * vi;
                        if (!(0.f >= R<float>(v + 0x58))) {
                            continue;
                        }
                        alignas(16) float surface[4]{};
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(R<u64>(Global(0x027140c8)))(reinterpret_cast<u64>(surface),
                                                                                                        water, v + 0x20);
                        const float d = (surface[3] + R<float>(box + 0x124)) - R<float>(v + 0x24);
                        if (std::fabs(d) > R<float>(s + 0x34)) {
                            continue;
                        }
                        const u32 f = R<u32>(s + 0x24);
                        const u64 pool = R<u64>(e + 0x68);
                        const bool fast = ((f & 4) != 0 && R<float>(v + 0x54) >= R<float>(s + 0x3c)) ||
                                          ((f & 8) != 0 && -R<float>(v + 0x54) >= R<float>(s + 0x40)) ||
                                          ((f & 2) != 0 && R<float>(v + 0x50) >= R<float>(s + 0x38));
                        if (!fast || R<u32>(s + 0x88) == 0) {
                            continue;
                        }
                        W<u32>(v + 0x58, R<u32>(s + 0x44));
                        const s32 k = R<s32>(s + 0x68);
                        const u32 side = R<u32>(s + 0x24) & 2;
                        W<s32>(s + 0x68, k + 1);
                        const u64 slot = R<u64>(s + 0x50) + 8ll * k;
                        const s32 j = R<s32>(s + 0x88) - 1;
                        W<s32>(s + 0x88, j);
                        SwapRef(slot, R<u64>(R<u64>(s + 0x70) + 8ll * j));
                        const u64 p = R<u64>(slot);
                        CallA(0x01d1b720, p, pool, u64{0});
                        alignas(16) float at[4];
                        at[0] = R<float>(v + 0x20);
                        at[1] = d + R<float>(v + 0x24);
                        std::memcpy(&at[2], reinterpret_cast<const void*>(v + 0x28), 8);
                        CallA(0x01d1d830, p, reinterpret_cast<u64>(at));
                        CallA(0x01d1dc90, p, side != 0 ? v + 0x40 : v + 0x30);
                        WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
                        CallA(0x01d1c3b0, p);
                        WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
                        VcallVoid(p, 0x50);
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
    if (Off("tricostep")) {
        return 0;
    }
    ts_runs.fetch_add(1, std::memory_order_relaxed);
    W<u32>(t + 0x2158, 2);
    if (R<u32>(t + 0x2154) == 0) {
        W<u32>(t + 0x2158, 0);
        return 1ull << 63;
    }
    const float dt = R<float>(Global(0x02714170)) * R<float>(R<u64>(Global(App)) + 0x19c);
    // 1. the particle step jobs of 32 over the draw list (+ 0x58), with the frame time and the caller's mode
    CallA(0x019e8420, t + 0x58);
    for (u32 left = R<u32>(t + 0x60), from = 0; left != 0;) {
        const u32 chunk = left > 0x20 ? 0x20 : left;
        Job(Global(0x019eee70), 0x20, 0x026dd2b8, [&](u64 job) {
            W<u64>(job + 0x40, t + 0x58);
            W<u32>(job + 0x48, from);
            W<u32>(job + 0x4c, from + chunk);
            W<float>(job + 0x50, dt);
            W<u32>(job + 0x54, static_cast<u32>(mode));
        });
        from += chunk;
        left -= chunk;
    }
    W<u32>(t + 0x2158, 0);
    // 2. every Trico body (class [0689c370]): set up once, then its splashes
    if (dt > 0.f) {
        struct alignas(8) {
            u64 data;
            u32 count, capacity, allocator, lock;
        } bodies{0, 0, 0, ThreadAllocatorIndex(), 0};
        const u32 n = static_cast<u32>(CallA(0x01d897c0, R<u64>(Global(0x0689c370)), reinterpret_cast<u64>(&bodies)));
        const float inv_dt = Kf(0x024eff78) / dt;
        for (u32 i = 0; i != n; ++i) {
            const u64 e = R<u64>(bodies.data + 8ull * i);
            ts_bodies.fetch_add(1, std::memory_order_relaxed);
            const u32 pool_name = InternFixed(Global(0x0258d6ef), 0xc); // "_effect_pool"
            W<u64>(e + 0x68, NamedLive(pool_name));
            NameUnref(pool_name);
            if (R<u64>(e + 0x68) == 0) {
                const u32 pool_id = InternFixed(Global(0x0258d6ef), 0xc);
                u32 key = pool_id;
                W<u64>(e + 0x68, CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(0x069b1a20)), reinterpret_cast<u64>(&key), u64{0}));
                NameUnref(pool_id);
                CallA(0x01d1b720, R<u64>(e + 0x68), R<u64>(R<u64>(Global(App)) + 0x108), u64{0});
            }
            if (R<u64>(e + 0x28) != 0) {
                if (R<u64>(e + 0x90) == 0) {
                    SwapRef(e + 0x90, R<u64>(R<u64>(R<u64>(Global(0x06832568)) + 0x38) + 0x8f8));
                }
                if (R<u32>(e + 0x5c) != 0 || TricoBodySetup(e)) {
                    for (u32 si = 0; si < R<u32>(e + 0x40); ++si) {
                        const u64 s = R<u64>(R<u64>(e + 0x38) + 8ull * si);
                        if (R<u32>(s + 0x5c) == 0 && R<u64>(s + 0x28) != 0) {
                            TricoSplashPool(s);
                        }
                    }
                }
            }
            if ((R<u8>(e + 0x34) & 1) == 0) {
                TricoBodyFrame(e, dt, inv_dt);
            }
        }
        FreeBlock(bodies.data);
    }
    ArrayUnlock(t + 0x58);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TricoPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("tricoprepare")) {
        return 0;
    }
    prep_runs.fetch_add(1, std::memory_order_relaxed);
    Prepare(TricoParticles());
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TricoGenTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("tricogen")) {
        return 0;
    }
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
    if (Off("steprange")) {
        return 0;
    }
    sr_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 range = R<u64>(job + 0x18);
    const u32 end = static_cast<u32>(range >> 32);
    u32 i = static_cast<u32>(range);
    if (i < end) {
        const float dt = R<float>(job + 0x20);
        do {
            const u64 o = R<u64>(R<u64>(R<u64>(job + 0x10)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if (o == 0) {
                ++i;
                continue;
            }
            sr_items.fetch_add(1, std::memory_order_relaxed);
            AddRef(o);
            const u32 n = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, 0x98))(o, dt));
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
