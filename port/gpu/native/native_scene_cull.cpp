// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A3: the frame's scene culling (task SceneCull) done by our code. Written from the engine's code read in Ghidra
// (asm and decompile side by side, float order traced from the asm; no decompiler output copied). Off with TLG_LEGACY_SCENE_CULL=1, per
// part with TLG_SCENE_CULL_OFF=task,body.

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_scene_cull.h"

namespace Core::NativeSceneCull {
using namespace Core::NativeGuest;
namespace {
bool Off(const char* part) {
    static const char* legacy = std::getenv("TLG_LEGACY_SCENE_CULL");
    static const char* parts = std::getenv("TLG_SCENE_CULL_OFF");
    return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, part) != nullptr);
}
std::atomic<u64> task_runs{0}, body_runs{0}, camera_views{0}, extra_views{0}, light_views{0}, cached_views{0}, cascade_views{0},
    cascades_culled{0}, sorts{0};

constexpr u64 ViewBase = 0x320, ViewStride = 0x6e0;
/// Engine functions the culling still calls (level 1): view reset, frustum planes from a matrix, cull job split, inline cull, cascade
/// setup, the C library sort, operator new.
constexpr u64 ViewInit = 0x01e09740, FrustumPlanes = 0x01de13e0, SpawnCullJobs = 0x01e0d720, CullInline = 0x01e0ea90,
              SetupCascades = 0x01ce4430, Qsort = 0x024bd948, OperatorNew = 0x024bd918;

void Copy(u64 dst, u64 src, u64 bytes) {
    std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), bytes);
}
void Zero(u64 dst, u64 bytes) {
    std::memset(reinterpret_cast<void*>(dst), 0, bytes);
}

/// The environment's scrolling offsets (env + 0x70 .. + 0x9c): each advanced by its speed (+ 0xd4 .. + 0x100) times the env's rate
/// (+ 0x134) / 30 and kept to its fraction; all zero while the env's flags (+ 0xd0) have bit 1.
void EnvScroll(u64 e) {
    if ((R<u64>(e + 0xd0) & 2) != 0) {
        Zero(e + 0x70, 0x20);
        return;
    }
    const float rate = R<float>(e + 0x134) * R<float>(Global(0x024f1b4c));
    for (u32 i = 0; i < 8; ++i) {
        const float x = R<float>(e + 0xd4 + 4 * i) * rate + R<float>(e + 0x70 + 4 * i);
        W<float>(e + 0x70 + 4 * i, x - std::floor(x));
    }
    for (u32 i = 0; i < 4; ++i) {
        const float x = rate * R<float>(e + 0xf4 + 4 * i) + R<float>(e + 0x90 + 4 * i);
        W<float>(e + 0x90 + 4 * i, x - std::floor(x));
    }
}

/// A camera snapshot the views hold (0x210 bytes, vtable 0x026ec320, reference count + 8 from 0): the camera's matrices and parameters;
/// with `extra` its four vectors + 0x4c0 / + 0x4d0 / + 0x4e0 / + 0x460 (the camera view), else zeros (light and cascade views).
u64 Snapshot(u64 cam, bool extra) {
    const u64 o = CallA(OperatorNew, u64{0x210});
    W<u32>(o + 8, 0);
    W<u64>(o, Global(0x026ec320));
    Copy(o + 0x10, cam + 0x190, 0x40);
    Copy(o + 0x50, cam + 0x280, 0x40);
    Copy(o + 0x90, cam + 0x2c0, 0x40);
    Copy(o + 0xd0, cam + 0x240, 0x40);
    Copy(o + 0x110, cam + 0x340, 0x40);
    Copy(o + 0x150, cam + 0x1d0, 0x40);
    Copy(o + 0x190, o + 0x40, 0x10);
    W<u32>(o + 0x1e0, R<u32>(cam + 0x418));
    W<u32>(o + 0x1e4, R<u32>(cam + 0x41c));
    W<u32>(o + 0x1e8, R<u32>(cam + 0x404));
    W<u32>(o + 0x1ec, R<u32>(cam + 0x414));
    W<u32>(o + 0x1f0, R<u32>(cam + 0x3f0));
    W<u32>(o + 0x1f4, R<u32>(cam + 0x3f4));
    W<u32>(o + 0x1f8, R<u32>(cam + 0x418));
    W<u32>(o + 0x1fc, R<u32>(cam + 0x41c));
    W<u32>(o + 0x200, R<u32>(cam + 0x400));
    if (extra) {
        Copy(o + 0x1a0, cam + 0x4c0, 0x10);
        Copy(o + 0x1b0, cam + 0x4d0, 0x10);
        Copy(o + 0x1c0, cam + 0x4e0, 0x10);
        Copy(o + 0x1d0, cam + 0x460, 0x10);
    } else {
        Zero(o + 0x1a0, 0x40);
    }
    return o;
}

/// The next view slot of the scene (scene + 0x320 + i * 0x6e0, count + 0x1bb20), reset by the engine's view init.
u64 NewView(u64 p) {
    const u32 n = R<u32>(p + 0x1bb20);
    W<u32>(p + 0x1bb20, n + 1);
    const u64 v = p + ViewBase + ViewStride * n;
    CallA(ViewInit, v);
    return v;
}
/// A view appended to an intrusive list (head, tail; link + 0).
void Link(u64 head_at, u64 tail_at, u64 v) {
    if (R<u64>(head_at) == 0) {
        W<u64>(head_at, v);
    }
    if (const u64 tail = R<u64>(tail_at); tail != 0) {
        W<u64>(tail, v);
    }
    W<u64>(v, 0);
    W<u64>(tail_at, v);
}
/// The view's six frustum planes (+ 0xd0): the camera's own (+ 0x380) when there is a camera, else made from the view matrix (+ 0x10).
void Planes(u64 v, u64 cam) {
    if (cam != 0) {
        Copy(v + 0xd0, cam + 0x380, 0x60);
    } else {
        CallA(FrustumPlanes, v + 0xd0, v + 0x10);
    }
}
/// A frustum the scene shares with the frame (bit `slot` of scene + 0x1bbb0, planes at + 0x1bbc0 + slot * 0x60).
void ShareFrustum(u64 p, u32 slot, u64 planes) {
    W<u32>(p + 0x1bbb0, R<u32>(p + 0x1bbb0) | (1u << (slot & 31)));
    Copy(p + 0x1bbc0 + 0x60ull * slot, planes, 0x60);
}
/// A zeroed 8-byte record appended to the scene's light statistics array (scene + 0x1bb70: data, count + 8, capacity + 0xc, allocator
/// + 0x10; 4-byte alignment; growth as the engine's arrays); returns the record.
u64 PushStat(u64 a) {
    const u32 index = R<u32>(a + 8);
    const u32 count = index + 1;
    W<u32>(a + 8, count);
    if (count > R<u32>(a + 0xc)) {
        u32 step = (count >> 1) + 1;
        step = step < 0x80000 ? step : 0x80000;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(a + 0xc, capacity);
        const u64 old = R<u64>(a);
        u64 fresh;
        if (old != 0) {
            const u64 alloc = AllocatorAt(R<u16>(old - 0xe));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(alloc, 0x28))(alloc, old, u64{capacity} * 8, 4, 1);
        } else {
            const u64 alloc = AllocatorAt(R<u32>(a + 0x10));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(alloc, 0x20))(alloc, u64{capacity} * 8, 4, 1);
        }
        W<u64>(a, fresh);
    }
    const u64 e = R<u64>(a) + 8ull * index;
    W<u32>(e + 4, 0);
    W<u32>(e, 0);
    return e;
}

/// The camera's inverse view matrix (camera + 0x190) for the frame (scene + 0x1bf20): the engine's inlined 4x4 inverse (generated from
/// our asm trace with both arms; identity when |det| <= 1e-5).
void CameraInverse(u64 p, u64 cam) {
    const float t3 = (R<float>(cam + 0x1ac) * R<float>(cam + 0x198)) - (R<float>(cam + 0x1a8) * R<float>(cam + 0x19c));
    const float t6 = (R<float>(cam + 0x1bc) * R<float>(cam + 0x198)) - (R<float>(cam + 0x1b8) * R<float>(cam + 0x19c));
    const float t10 = (R<float>(cam + 0x1cc) * R<float>(cam + 0x198)) - (R<float>(cam + 0x1c8) * R<float>(cam + 0x19c));
    const float t12 = (R<float>(cam + 0x1bc) * R<float>(cam + 0x1a8)) - (R<float>(cam + 0x1b8) * R<float>(cam + 0x1ac));
    const float t15 = (R<float>(cam + 0x1cc) * R<float>(cam + 0x1a8)) - (R<float>(cam + 0x1c8) * R<float>(cam + 0x1ac));
    const float t18 = (R<float>(cam + 0x1cc) * R<float>(cam + 0x1b8)) - (R<float>(cam + 0x1c8) * R<float>(cam + 0x1bc));
    const float t35 = ((R<float>(cam + 0x1a4) * t18) - (R<float>(cam + 0x1b4) * t15)) + (R<float>(cam + 0x1c4) * t12);
    const float t36 = ((R<float>(cam + 0x1c4) * t6) - (R<float>(cam + 0x1b4) * t10)) + (R<float>(cam + 0x194) * t18);
    const float t37 = ((R<float>(cam + 0x1c4) * t3) - (R<float>(cam + 0x1a4) * t10)) + (R<float>(cam + 0x194) * t15);
    const float t38 = ((R<float>(cam + 0x1b4) * t3) - (R<float>(cam + 0x1a4) * t6)) + (R<float>(cam + 0x194) * t12);
    const float t47 = (t37 * R<float>(cam + 0x1b0)) + (t35 * R<float>(cam + 0x190));
    const float t48 = (t36 * R<float>(cam + 0x1a0)) + (t38 * R<float>(cam + 0x1c0));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t55 = (R<float>(cam + 0x1a4) * R<float>(cam + 0x190)) - (R<float>(cam + 0x194) * R<float>(cam + 0x1a0));
    const float t58 = (R<float>(cam + 0x1b4) * R<float>(cam + 0x190)) - (R<float>(cam + 0x1b0) * R<float>(cam + 0x194));
    const float t61 = (R<float>(cam + 0x1c4) * R<float>(cam + 0x190)) - (R<float>(cam + 0x1c0) * R<float>(cam + 0x194));
    const float t65 = (R<float>(cam + 0x1a0) * R<float>(cam + 0x1b4)) - (R<float>(cam + 0x1b0) * R<float>(cam + 0x1a4));
    const float t68 = (R<float>(cam + 0x1a0) * R<float>(cam + 0x1c4)) - (R<float>(cam + 0x1c0) * R<float>(cam + 0x1a4));
    const float t70 = (R<float>(cam + 0x1b0) * R<float>(cam + 0x1c4)) - (R<float>(cam + 0x1c0) * R<float>(cam + 0x1b4));
    const float t71 = 1.0f / t51;
    const float t88 = -t71;
    const float t108 = ((t70 * R<float>(cam + 0x1ac)) + (t65 * R<float>(cam + 0x1cc))) - (t68 * R<float>(cam + 0x1bc));
    const float t113 = ((t70 * R<float>(cam + 0x19c)) + (t58 * R<float>(cam + 0x1cc))) - (t61 * R<float>(cam + 0x1bc));
    const float t118 = ((t68 * R<float>(cam + 0x19c)) + (t55 * R<float>(cam + 0x1cc))) - (t61 * R<float>(cam + 0x1ac));
    const float t123 = ((t65 * R<float>(cam + 0x19c)) + (t55 * R<float>(cam + 0x1bc))) - (t58 * R<float>(cam + 0x1ac));
    const float t129 = ((t70 * R<float>(cam + 0x1a8)) + (t65 * R<float>(cam + 0x1c8))) - (t68 * R<float>(cam + 0x1b8));
    const float t134 = ((t70 * R<float>(cam + 0x198)) + (t58 * R<float>(cam + 0x1c8))) - (t61 * R<float>(cam + 0x1b8));
    const float t140 = ((t68 * R<float>(cam + 0x198)) + (t55 * R<float>(cam + 0x1c8))) - (t61 * R<float>(cam + 0x1a8));
    const float t143 = ((t65 * R<float>(cam + 0x198)) + (t55 * R<float>(cam + 0x1b8))) - (t58 * R<float>(cam + 0x1a8));
    W<float>(p + 0x1bf20, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t35) : 1.0f)));
    W<float>(p + 0x1bf24, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t88 * t36) : 0.0f)));
    W<float>(p + 0x1bf28, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t37) : 0.0f)));
    W<float>(p + 0x1bf2c, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t88 * t38) : 0.0f)));
    W<float>(p + 0x1bf30, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t88 * (((R<float>(cam + 0x1a0) * t18) - (R<float>(cam + 0x1b0) * t15)) + (R<float>(cam + 0x1c0) * t12))) : 0.0f)));
    W<float>(p + 0x1bf34, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * (((R<float>(cam + 0x190) * t18) - (R<float>(cam + 0x1b0) * t10)) + (R<float>(cam + 0x1c0) * t6))) : 1.0f)));
    W<float>(p + 0x1bf38, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t88 * (((R<float>(cam + 0x190) * t15) - (R<float>(cam + 0x1a0) * t10)) + (R<float>(cam + 0x1c0) * t3))) : 0.0f)));
    W<float>(p + 0x1bf3c, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * (((R<float>(cam + 0x190) * t12) - (R<float>(cam + 0x1a0) * t6)) + (R<float>(cam + 0x1b0) * t3))) : 0.0f)));
    W<float>(p + 0x1bf40, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t108) : 0.0f)));
    W<float>(p + 0x1bf44, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t113 * t88) : 0.0f)));
    W<float>(p + 0x1bf48, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t118) : 1.0f)));
    W<float>(p + 0x1bf4c, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t123 * t88) : 0.0f)));
    W<float>(p + 0x1bf50, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t129 * t88) : 0.0f)));
    W<float>(p + 0x1bf54, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t134) : 0.0f)));
    W<float>(p + 0x1bf58, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t140 * t88) : 0.0f)));
    W<float>(p + 0x1bf5c, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t143) : 1.0f)));
}

/// A cull view of light `light` (its shadow camera + 0x398) appended to the light view list (scene + 0x1bb38); `index` is its place in
/// that list. Its frustum and matrix go to the shared slot index + 1; a statistics record is added; then the view is culled inline, or,
/// for a cached shadow (light + 0x238 bit 3), culled once into the light's cache view (first time only: light + 0x241 bit 3) and a
/// second view for the moving objects is made and culled by jobs.
void LightView(u64 p, u64 light, u32 index) {
    light_views.fetch_add(1, std::memory_order_relaxed);
    const u64 w = NewView(p);
    Link(p + 0x1bb38, p + 0x1bb40, w);
    W<u64>(w + 0x130, R<u64>(light + 0x3a0));
    Copy(w + 0x10, R<u64>(light + 0x398) + 0x280, 0x40);
    SwapRef(w + 0x140, Snapshot(R<u64>(light + 0x398), false));
    W<u64>(w + 0x138, R<u64>(p + 0x10));
    Copy(w + 0x150, R<u64>(w + 0x140) + 0x190, 0x10);
    Planes(w, R<u64>(light + 0x398));
    const u32 slot = index + 1;
    ShareFrustum(p, slot, w + 0xd0);
    Copy(p + 0x1bf20 + 0x40ull * slot, R<u64>(light + 0x398) + 0xb0, 0x40);
    ArrayPush8(w + 0x198, light);
    const u64 stat = PushStat(p + 0x1bb70);
    if ((R<u8>(light + 0x238) & 8) == 0) {
        CallA(CullInline, p, w, u64{0}, stat);
        return;
    }
    // Cached shadow: which of the two cache slots (scene + 0x1bb48 / + 0x1bb50) holds the light, else the next one by turns.
    u8 cache = 0;
    if (R<u64>(p + 0x1bb48) != light) {
        cache = 1;
        if (R<u64>(p + 0x1bb50) != light) {
            const u32 turn = R<u32>(p + 0x1bb58);
            cache = turn & 1;
            W<u32>(p + 0x1bb58, turn + 1);
            W<u64>(p + 0x1bb48 + 8ull * (turn & 1), light);
        }
    }
    const u32 flags = R<u32>(w + 0x5b8);
    W<u32>(w + 0x5b8, flags | 0x100);
    W<u8>(w + 0x5c0, cache);
    if ((R<u8>(light + 0x241) & 8) == 0) {
        W<u32>(w + 0x5b8, flags | 0x300);
        CallA(CullInline, p, w, u64{0}, stat);
        W<u8>(light + 0x241, R<u8>(light + 0x241) | 8);
    }
    cached_views.fetch_add(1, std::memory_order_relaxed);
    const u64 m = NewView(p);
    W<u64>(m + 0x130, R<u64>(light + 0x3a0));
    Copy(m + 0x10, R<u64>(light + 0x398) + 0x280, 0x40);
    SwapRef(m + 0x140, Snapshot(R<u64>(light + 0x398), false));
    W<u64>(m + 0x138, R<u64>(p + 0x10));
    Copy(m + 0x150, R<u64>(m + 0x140) + 0x190, 0x10);
    Planes(m, R<u64>(light + 0x398));
    ArrayPush8(m + 0x198, light);
    W<u64>(w + 0x5b0, m);
    W<u8>(m + 0x5b9, R<u8>(m + 0x5b9) | 5);
    W<u8>(m + 0x5c0, cache);
    CallA(SpawnCullJobs, p, m, u64{1}, Global(0x025de0bc), u64{1});
    W<u32>(m + 0x6d0, 1);
}

/// The sun's cascades for view `v0`: the engine's cascade setup (environment "_default_env_cs") fills a description copied to v0 + 0x340;
/// each cascade gets a view (in v0's list + 0x328) with its light matrices (+ 0x50, + 0x90) and their product (+ 0x10), its near plane
/// (+ 0x150) and frustum; the ones the setup marks for drawing this frame share their frustum (slot cascade + 5) and matrix (slot
/// cascade + 1) and are culled by jobs.
void Cascades(u64 p, u64 v0, u64 sun) {
    const u32 name = StaticName(0x069b17c0, 0x069b17c8, 0x02596f31, 0xf);
    const u64 env = NamedOfClass(name, 0x069a12d8);
    alignas(32) u8 out[0x270] = {};
    const u64 o = reinterpret_cast<u64>(out);
    CallA(SetupCascades, env, R<u64>(v0 + 0x140), sun, o);
    Copy(v0 + 0x340, o, 0x268);
    const u32 n = R<u32>(o + 0x230);
    for (u32 c = 0; c < n; ++c) {
        cascade_views.fetch_add(1, std::memory_order_relaxed);
        const u64 w = NewView(p);
        Link(v0 + 0x328, v0 + 0x330, w);
        Copy(w + 0x50, o + 0x40ull * c, 0x40);
        Copy(w + 0x90, o + 0x100 + 0x40ull * c, 0x40);
        float r[16];
        for (u32 i = 0; i < 4; ++i) {
            const u64 a = w + 0x50 + 16 * i, b = w + 0x90;
            for (u32 k = 0; k < 4; ++k) {
                r[4 * i + k] = (R<float>(b + 0x10 + 4 * k) * R<float>(a + 4) + R<float>(b + 4 * k) * R<float>(a)) +
                               (R<float>(b + 0x20 + 4 * k) * R<float>(a + 8) + R<float>(b + 0x30 + 4 * k) * R<float>(a + 12));
            }
        }
        std::memcpy(reinterpret_cast<void*>(w + 0x10), r, 64);
        SwapRef(w + 0x140, Snapshot(R<u64>(sun + 0x398), false));
        W<u64>(w + 0x138, R<u64>(p + 0x10));
        const float x1 = -R<float>(w + 0x84), x0 = R<float>(w + 0x80), x2 = R<float>(w + 0x88);
        W<float>(w + 0x150, ((x1 * R<float>(w + 0x54)) - (x0 * R<float>(w + 0x50))) - (x2 * R<float>(w + 0x58)));
        W<float>(w + 0x154, ((x1 * R<float>(w + 0x64)) - (x0 * R<float>(w + 0x60))) - (x2 * R<float>(w + 0x68)));
        W<float>(w + 0x158, ((x1 * R<float>(w + 0x74)) - (x0 * R<float>(w + 0x70))) - (x2 * R<float>(w + 0x78)));
        W<u32>(w + 0x15c, 0x3f800000u);
        CallA(FrustumPlanes, w + 0xd0, w + 0x10);
        ArrayPush8(w + 0x198, sun);
        const bool draw = (c > 1 || R<u32>(o + 0x240) != 0) && (c != 2 || R<u32>(o + 0x24c) != 0) && (c != 3 || R<u32>(o + 0x250) != 0) &&
                          (c != 2 || R<u64>(o + 0x258) == 0) && (c != 3 || R<u64>(o + 0x260) == 0) &&
                          (c != 0 || R<float>(o + 0x200) > R<float>(Global(0x024f1b58)));
        if (draw) {
            cascades_culled.fetch_add(1, std::memory_order_relaxed);
            ShareFrustum(p, c + 5, w + 0xd0);
            Copy(p + 0x1bf20 + 0x40ull * (c + 1), w + 0x50, 0x40);
            CallA(SpawnCullJobs, p, w, u64{2}, Global(0x025de0c0), u64{1});
            W<u32>(w + 0x6d0, 3);
        }
    }
}

void Sort(u64 base, u32 n, u64 compare) {
    sorts.fetch_add(1, std::memory_order_relaxed);
    CallA(Qsort, base, u64{n}, u64{16}, Global(compare));
}

void CullViews(u64 p) {
    body_runs.fetch_add(1, std::memory_order_relaxed);
    SpinLock(p);
    W<u32>(p + 0x1bb78, 0);
    Zero(p + 0x1bb60, 0x10);
    Zero(p + 0x1bb88, 0x20);
    W<u32>(p + 0x1bb20, 0);
    W<u32>(p + 0x1bbb0, 0);
    Zero(p + 0x1bb28, 0x20);
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    if (R<u32>(R<u64>(Global(App)) + 0x1bc) == 0) {
        EnvScroll(R<u64>(R<u64>(world + 0x2e0) + 0x2b8));
    }
    CallA(0x01e70d00, world);
    {
        const u32 n = R<u32>(p + 0x78);
        const u64 list = R<u64>(p + 0x70);
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(list + 8ull * i);
            if ((R<u8>(o + 0x241) & 0x40) == 0) {
                CallA(0x01d49560, o);
            }
        }
    }
    const u64 cam = R<u64>(world + 0x2c8);
    WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
    CallA(0x01d1b320, cam);
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
    WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
    CallA(0x01d1c410, cam, u64{0});
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
    CallA(0x01ce1820, cam);
    {
        // The camera cut flag for the frame: a cut was requested (App + 0xf80, cleared here) or the frame step is 0.
        const u64 app = R<u64>(Global(App));
        const bool cut = R<u32>(app + 0xf80) != 0 || !Differs(0.0f, R<float>(app + 0x19c));
        W<u32>(p + 0x318, cut ? 1u : 0u);
        W<u32>(p + 0x31c, R<u32>(app + 0x19c));
        W<u32>(app + 0xf80, 0);
    }

    // The camera view: 10 categories of the scene, culled by jobs.
    camera_views.fetch_add(1, std::memory_order_relaxed);
    const u64 shot = Snapshot(cam, true);
    const u64 stamp = R<u64>(R<u64>(Global(App)) + 0x118);
    const u64 v = NewView(p);
    Link(p + 0x1bb28, p + 0x1bb30, v);
    Copy(v + 0x10, cam + 0x280, 0x40);
    SwapRef(v + 0x140, shot);
    W<u64>(v + 0x138, stamp);
    Copy(v + 0x150, shot + 0x190, 0x10);
    Planes(v, cam);
    ShareFrustum(p, 0, cam + 0x380);
    CameraInverse(p, cam);
    CallA(SpawnCullJobs, p, v, u64{0}, Global(0x025de090), u64{10});
    W<u32>(v + 0x6d0, 2);
    {
        u32 drawn = R<u32>(p + 0x1bb60), total = R<u32>(p + 0x1bb64);
        for (u32 i = 0; i < 13; ++i) {
            drawn += R<u32>(v + 0x1b8 + 0x18 * i);
            total += R<u32>(p + 0x90 + 0x18 * i);
        }
        W<u32>(p + 0x1bb60, drawn);
        W<u32>(p + 0x1bb64, total);
        W<u32>(p + 0x1bb6c, R<u32>(p + 0x78));
        W<u32>(p + 0x1bb68, R<u32>(v + 0x1a0));
    }

    // Extra camera views (scene + 0x28, count + 0x30; the item's flags + 0xa0: bit 1 off, bit 2 = no shadows): one category, culled by
    // jobs; they share the camera snapshot.
    for (u32 i = 0; i < R<u32>(p + 0x30); ++i) {
        const u64 item = R<u64>(R<u64>(p + 0x28) + 8ull * i);
        if ((R<u8>(item + 0xa0) & 2) != 0) {
            continue;
        }
        extra_views.fetch_add(1, std::memory_order_relaxed);
        const u64 item_stamp = R<u64>(item + 0x60), item_cam = R<u64>(item + 0x68);
        const u64 w = NewView(p);
        Link(p + 0x1bb28, p + 0x1bb30, w);
        Copy(w + 0x10, item_cam + 0x280, 0x40);
        SwapRef(w + 0x140, shot);
        W<u64>(w + 0x138, item_stamp);
        Copy(w + 0x150, shot + 0x190, 0x10);
        if ((R<u8>(item + 0xa0) & 4) != 0) {
            W<u32>(w + 0x5b8, 0x80);
        }
        Planes(w, item_cam);
        CallA(SpawnCullJobs, p, w, u64{0}, Global(0x025de0b8), u64{1});
        W<u32>(w + 0x6d0, 1);
    }
    W<u32>(p + 0x30, 0);

    // Per camera view (shadows on: + 0x5b8 bit 7 clear): its shadowed lights (+ 0x2f0, count + 0x320; three when a sun takes the fourth
    // slot) each get one light view, shared between camera views; the views' indices go to + 0x310. Then the sun's cascades.
    for (u64 v0 = R<u64>(p + 0x1bb28); v0 != 0; v0 = R<u64>(v0)) {
        if (static_cast<s8>(R<u8>(v0 + 0x5b8)) < 0) {
            continue;
        }
        s32 found[4] = {-1, -1, -1, -1};
        const u32 count = R<u32>(v0 + 0x320);
        if (R<u64>(v0 + 0x2e8) != 0 && count == 4) {
            W<u32>(v0 + 0x320, 3);
        }
        if (R<u32>(v0 + 0x320) != 0) {
            for (u32 i = 0; i < R<u32>(v0 + 0x320); ++i) {
                const u64 light = R<u64>(v0 + 0x2f0 + 8ull * i);
                u32 index = 0;
                bool have = false;
                for (u64 w = R<u64>(p + 0x1bb38); w != 0; w = R<u64>(w), ++index) {
                    if (R<u64>(R<u64>(w + 0x198)) == light) {
                        have = true;
                        break;
                    }
                }
                if (!have) {
                    LightView(p, light, index);
                }
                if (i < 4) {
                    found[i] = static_cast<s32>(index);
                }
            }
        }
        std::memcpy(reinterpret_cast<void*>(v0 + 0x310), found, 16);
        if (const u64 sun = R<u64>(v0 + 0x2e8); sun != 0) {
            Cascades(p, v0, sun);
        }
    }

    // Wait for every view's cull jobs (pending counters + 0x5d0); a list keeps at most what its job saw (+ 0x624) for the category it
    // filled (+ 0x678). Then the draw lists are sorted by the view's kind (+ 0x6d0): 1 extra camera / light, 2 the camera view (front
    // to back for the first camera view unless the render world asks otherwise, plus its six material lists), 3 cascade.
    for (u32 vi = 0; vi < R<u32>(p + 0x1bb20); ++vi) {
        const u64 w = p + ViewBase + ViewStride * vi;
        for (u32 j = 0; j < R<u32>(w + 0x6cc); ++j) {
            u32 tries = 0;
            while (std::atomic_ref<u32>(*reinterpret_cast<u32*>(w + 0x5d0 + 4ull * j)).load(std::memory_order_acquire) != 0) {
                Backoff(tries);
            }
            const s32 list = R<s32>(w + 0x678 + 4ull * j);
            const u32 seen = R<u32>(w + 0x624 + 4ull * j);
            const u64 at = w + 0x1b8 + 0x18 * static_cast<s64>(list);
            if (R<u32>(at) > seen) {
                W<u32>(at, seen);
            }
        }
        const u32 kind = R<u32>(w + 0x6d0);
        if (kind == 1 || kind == 2) {
            const u64 settings = R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2e0);
            if (R<u32>(settings + 0x308) == 0 && R<u64>(p + 0x1bb28) == w) {
                Sort(R<u64>(w + 0x1b0), R<u32>(w + 0x1b8), 0x01e0d0c0);
            } else if (R<u32>(w + 0x1b8) >= 2) {
                Sort(R<u64>(w + 0x1b0), R<u32>(w + 0x1b8), 0x01e0d0f0);
            }
            if (kind == 2) {
                for (u32 k = 0; k < 6; ++k) {
                    const u64 l = w + 0x240 + 0x18 * k;
                    if (R<u32>(l + 8) >= 2) {
                        Sort(R<u64>(l), R<u32>(l + 8), 0x01e0d110);
                    }
                }
            }
        } else if (kind == 3 && R<u32>(w + 0x1b8) >= 2) {
            Sort(R<u64>(w + 0x1b0), R<u32>(w + 0x1b8), 0x01e0d0a0);
        }
    }
    SpinUnlock(p);
}
} // namespace

u64 PS4_SYSV_ABI SceneCullBody(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("body")) {
        return 0;
    }
    CullViews(p);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SceneCullTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("task")) {
        return 0;
    }
    task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 p = R<u64>(R<u64>(Global(App)) + 0xa8);
    if (Off("body")) {
        CallA(0x01e0eec0, p);
    } else {
        CullViews(p);
    }
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "scene_cull_task") {
        return reinterpret_cast<u64>(&SceneCullTask);
    }
    if (n == "scene_cull_body") {
        return reinterpret_cast<u64>(&SceneCullBody);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"task_runs", task_runs.load()},         {"body_runs", body_runs.load()},         {"camera_views", camera_views.load()},
            {"extra_views", extra_views.load()},     {"light_views", light_views.load()},     {"cached_views", cached_views.load()},
            {"cascade_views", cascade_views.load()}, {"cascades_culled", cascades_culled.load()}, {"sorts", sorts.load()}};
}

} // namespace Core::NativeSceneCull
