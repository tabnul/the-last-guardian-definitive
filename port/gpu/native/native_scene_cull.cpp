// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A3: the frame's scene culling (task SceneCull) done by our code. Written from the engine's code read in Ghidra
// (asm and decompile side by side, float order traced from the asm; no decompiler output copied). Off with TLG_LEGACY_SCENE_CULL=1, per
// part with TLG_SCENE_CULL_OFF=task,body.

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>
#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "native/native_c_path.h"
#include "native/native_game_time.h"
#include "native/native_guest.h"
#include "native/native_scene_cull.h"
#include "native/native_vkb.h"
#include "native/new_engine/engine.h"
#include "native/new_engine/workers.h"
#include "tlg_settings.h"
#include "tlg_toggles.h"
#include "common/logging/log.h"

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
// Census (A3 level 2 order): per pass, the volume sources (scene + 0x2d8), volumes kept (view + 0x190), sub-volumes (+ 0x194), lights
// gathered (+ 0x1a0), category objects (scene + 0x90 + cat * 0x18).
std::atomic<u64> c_spawn[3], c_sources[3], c_volumes[3], c_subvolumes[3], c_lights[3], c_objects[3];

constexpr u64 ViewBase = 0x320, ViewStride = 0x6e0;
/// Engine functions the culling still calls (level 1): view reset, frustum planes from a matrix, cull job split, inline cull, cascade
/// setup, the C library sort, operator new.
constexpr u64 ViewInit = 0x01e09740, FrustumPlanes = 0x01de13e0, SpawnCullJobs = 0x01e0d720, CullInline = 0x01e0ea90,
              SetupCascades = 0x01ce4430, Qsort = 0x024bd948, OperatorNew = 0x024bd918;

void SpawnCall(u64 p, u64 v, u32 pass, u64 cats, u32 n);
void ViewInitCall(u64 v);
void PlanesCall(u64 out, u64 m);
void InlineCull(u64 p, u64 w, u64 stat);
void Copy(u64 dst, u64 src, u64 bytes) {
    std::memcpy(reinterpret_cast<void*>(dst), reinterpret_cast<const void*>(src), bytes);
}
void Zero(u64 dst, u64 bytes) {
    std::memset(reinterpret_cast<void*>(dst), 0, bytes);
}

/// The environment's scrolling offsets (env + 0x70 .. + 0x9c): each advanced by its speed (+ 0xd4 .. + 0x100) times the env's rate
/// (+ 0x134) / 30, scaled by the frame time (the game means 30 FPS frames; its own code gets this from the hook env_phase_dt), and kept to its fraction; all zero while the env's flags (+ 0xd0) have bit 1.
void EnvScroll(u64 e) {
    if ((R<u64>(e + 0xd0) & 2) != 0) {
        Zero(e + 0x70, 0x20);
        return;
    }
    const float rate = R<float>(e + 0x134) * R<float>(Global(0x024f1b4c)) * NativeGameTime::FrameFactor();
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
    ViewInitCall(v);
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
        PlanesCall(v + 0xd0, v + 0x10);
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

// ===== level 2: the cull helpers =====
bool Verify(const char* part) {
    static const char* v = std::getenv("TLG_SCENE_CULL_VERIFY");
    return v != nullptr && std::strstr(v, part) != nullptr;
}
std::atomic<u64> init_verify_runs{0}, init_verify_diffs{0}, planes_verify_runs{0}, planes_verify_diffs{0}, spawn_verify_runs{0},
    spawn_verify_diffs{0}, spawn_runs{0}, jobs_queued{0}, ranges_run{0}, objects_added{0}, volumes_built{0}, subvolumes_built{0};
std::atomic<u64> spawn_diff_kind[8];

/// x86 MINSS / MAXSS: the second operand when the first is not strictly smaller (larger), so NaN and equal values give the second.
float MinSS(float a, float b) {
    return a < b ? a : b;
}
float MaxSS(float a, float b) {
    return a > b ? a : b;
}
float Abs(float x) {
    return std::bit_cast<float>(std::bit_cast<u32>(x) & 0x7fffffffu);
}
bool Sign(float x) {
    return (std::bit_cast<u32>(x) >> 31) != 0;
}
/// RSQRTSS: the CPU's approximation, the same instruction the engine runs.
float Rsqrt(float x) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
}
/// An engine allocator: a block grown (its owner from the block header's kind-10 word) or made fresh from allocator `index`.
u64 Grow(u64 old, u32 index, u64 bytes, u64 align) {
    if (old != 0) {
        const u32 header = R<u32>(old - 0x10);
        const u64 a = (header & 0xff) == 10 ? AllocatorAt(header >> 16) : 0;
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, old, bytes, align, 1);
    }
    const u64 a = AllocatorAt(index);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, align, 1);
}
/// The same for blocks whose owner is read from the header's high word directly (no kind check), as the engine does for plane arrays.
u64 GrowRaw(u64 old, u32 index, u64 bytes, u64 align) {
    if (old != 0) {
        const u64 a = AllocatorAt(R<u16>(old - 0xe));
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, old, bytes, align, 1);
    }
    const u64 a = AllocatorAt(index);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, align, 1);
}
/// The capacity the engine's arrays grow to: count + min(count / 2 + 1, limit), at most 0x1fffffff.
u32 GrowTo(u32 count, u32 limit) {
    u32 step = (count >> 1) + 1;
    step = step < limit ? step : limit;
    const u32 capacity = step + count;
    return capacity < 0x1fffffff ? capacity : 0x1fffffff;
}

/// 0x01e09740: a view slot reset for the frame: links and counts zero, the default matrix (0x02538540), its camera snapshot dropped, the
/// light and draw list counts zero, no shadowed lights (indices -1), flags and job counters zero.
void ViewInitOurs(u64 v) {
    W<u64>(v, 0);
    Zero(v + 0x328, 0x10);
    W<u32>(v + 0x190, 0);
    Zero(v + 0x340, 0x278);
    Copy(v + 0x10, Global(0x02538540), 0x40);
    W<u64>(v + 0x138, 0);
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(v + 0x140)).exchange(0));
    for (u32 i = 0; i < 14; ++i) {
        W<u32>(v + 0x1a0 + 0x18 * i, 0);
    }
    W<u32>(v + 0x320, 0);
    Zero(v + 0x2e8, 0x10);
    W<u32>(v + 0x310, ~0u);
    W<u32>(v + 0x314, ~0u);
    Zero(v + 0x2f8, 0x10);
    W<u32>(v + 0x318, ~0u);
    W<u64>(v + 0x308, 0);
    W<u32>(v + 0x31c, ~0u);
    W<u32>(v + 0x5b8, 0);
    W<u32>(v + 0x5bc, ~0u);
    W<u8>(v + 0x5c0, 0xff);
    W<u32>(v + 0x5c4, 0);
    W<u32>(v + 0x5c8, 0);
    W<u32>(v + 0x5cc, 0);
    Zero(v + 0x5d0, 0x100);
    W<u32>(v + 0x6d0, 0);
}
/// The view reset: ours, or the engine's with TLG_SCENE_CULL_OFF=init; TLG_SCENE_CULL_VERIFY=init runs the engine's on a copy (no
/// snapshot to drop) and compares the 0x6e0 bytes.
void ViewInitCall(u64 v) {
    if (Off("init")) {
        CallA(ViewInit, v);
        return;
    }
    if (Verify("init")) {
        alignas(64) static thread_local u8 copy[0x6e0];
        std::memcpy(copy, reinterpret_cast<const void*>(v), 0x6e0);
        W<u64>(reinterpret_cast<u64>(copy) + 0x140, 0);
        CallA(ViewInit, reinterpret_cast<u64>(copy));
        ViewInitOurs(v);
        init_verify_runs.fetch_add(1, std::memory_order_relaxed);
        if (std::memcmp(copy, reinterpret_cast<const void*>(v), 0x6e0) != 0) {
            init_verify_diffs.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    ViewInitOurs(v);
}

/// 0x01de13e0: the six frustum planes of view-projection matrix `m` into `out` (0x60 bytes), each normalized with the RSQRTSS estimate
/// and one Newton step (generated from our asm trace).
void PlanesOurs(u64 out, u64 m) {
    const auto rsqrt = Rsqrt;
    const float t1 = -R<float>(m + 0x8);
    const float t2 = -R<float>(m + 0x18);
    const float t3 = -R<float>(m + 0x28);
    const float t4 = -R<float>(m + 0x38);
    const float t5 = R<float>(m + 0x8) - R<float>(m + 0xc);
    const float t6 = R<float>(m + 0x18) - R<float>(m + 0x1c);
    const float t7 = R<float>(m + 0x28) - R<float>(m + 0x2c);
    const float t8 = R<float>(m + 0x38) - R<float>(m + 0x3c);
    const float t13 = (-R<float>(m + 0xc)) - R<float>(m + 0);
    const float t14 = (-R<float>(m + 0x1c)) - R<float>(m + 0x10);
    const float t15 = (-R<float>(m + 0x2c)) - R<float>(m + 0x20);
    const float t16 = (-R<float>(m + 0x3c)) - R<float>(m + 0x30);
    const float t17 = R<float>(m + 0) - R<float>(m + 0xc);
    const float t18 = R<float>(m + 0x10) - R<float>(m + 0x1c);
    const float t19 = R<float>(m + 0x20) - R<float>(m + 0x2c);
    const float t20 = R<float>(m + 0x30) - R<float>(m + 0x3c);
    const float t21 = R<float>(m + 0x4) - R<float>(m + 0xc);
    const float t22 = R<float>(m + 0x14) - R<float>(m + 0x1c);
    const float t23 = R<float>(m + 0x24) - R<float>(m + 0x2c);
    const float t24 = R<float>(m + 0x34) - R<float>(m + 0x3c);
    const float t30 = (-R<float>(m + 0xc)) - R<float>(m + 0x4);
    const float t31 = (-R<float>(m + 0x1c)) - R<float>(m + 0x14);
    const float t32 = (-R<float>(m + 0x2c)) - R<float>(m + 0x24);
    const float t37 = ((t2 * t2) + (t1 * t1)) + (t3 * t3);
    const float t38 = rsqrt(t37);
    const float t43 = (((t38 * t38) * t37) + -3.0f) * (t38 * -0.5f);
    const float t52 = ((t6 * t6) + (t5 * t5)) + (t7 * t7);
    const float t53 = rsqrt(t52);
    const float t58 = (((t53 * t53) * t52) + -3.0f) * (t53 * -0.5f);
    const float t67 = ((t14 * t14) + (t13 * t13)) + (t15 * t15);
    const float t68 = rsqrt(t67);
    const float t73 = (((t68 * t68) * t67) + -3.0f) * (t68 * -0.5f);
    const float t82 = ((t18 * t18) + (t17 * t17)) + (t19 * t19);
    const float t83 = rsqrt(t82);
    const float t88 = (((t83 * t83) * t82) + -3.0f) * (t83 * -0.5f);
    const float t97 = ((t22 * t22) + (t21 * t21)) + (t23 * t23);
    const float t98 = rsqrt(t97);
    const float t103 = (((t98 * t98) * t97) + -3.0f) * (t98 * -0.5f);
    const float t112 = ((t31 * t31) + (t30 * t30)) + (t32 * t32);
    const float t113 = rsqrt(t112);
    const float t118 = (((t113 * t113) * t112) + -3.0f) * (t113 * -0.5f);
    W<float>(out + 0, (t43 * t1));
    W<float>(out + 0x4, (t43 * t2));
    W<float>(out + 0x8, (t43 * t3));
    W<float>(out + 0xc, (t43 * t4));
    W<float>(out + 0x10, (t58 * t5));
    W<float>(out + 0x14, (t58 * t6));
    W<float>(out + 0x18, (t58 * t7));
    W<float>(out + 0x1c, (t58 * t8));
    W<float>(out + 0x20, (t73 * t13));
    W<float>(out + 0x24, (t73 * t14));
    W<float>(out + 0x28, (t73 * t15));
    W<float>(out + 0x2c, (t73 * t16));
    W<float>(out + 0x30, (t88 * t17));
    W<float>(out + 0x34, (t88 * t18));
    W<float>(out + 0x38, (t88 * t19));
    W<float>(out + 0x3c, (t88 * t20));
    W<float>(out + 0x40, (t103 * t21));
    W<float>(out + 0x44, (t103 * t22));
    W<float>(out + 0x48, (t103 * t23));
    W<float>(out + 0x4c, (t103 * t24));
    W<float>(out + 0x50, (t118 * t30));
    W<float>(out + 0x54, (t118 * t31));
    W<float>(out + 0x58, (t118 * t32));
    W<float>(out + 0x5c, (t118 * ((-R<float>(m + 0x3c)) - R<float>(m + 0x34))));
}
void PlanesCall(u64 out, u64 m) {
    if (Off("planes")) {
        CallA(FrustumPlanes, out, m);
        return;
    }
    if (Verify("planes")) {
        alignas(16) u8 copy[0x60];
        CallA(FrustumPlanes, reinterpret_cast<u64>(copy), m);
        PlanesOurs(out, m);
        planes_verify_runs.fetch_add(1, std::memory_order_relaxed);
        if (std::memcmp(copy, reinterpret_cast<const void*>(out), 0x60) != 0) {
            planes_verify_diffs.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    PlanesOurs(out, m);
}

/// A box (lo, hi: x, y, z) against six planes (normal, distance; 16 bytes each): outside one of them. The engine picks per axis the
/// corner by the normal's sign bit and sums (y + x) + z.
bool OutsideAny(u64 planes, const float lo[3], const float hi[3]) {
    for (u32 k = 0; k < 6; ++k) {
        const u64 q = planes + 16 * k;
        const float nx = R<float>(q), ny = R<float>(q + 4), nz = R<float>(q + 8);
        const float x = Sign(nx) ? hi[0] : lo[0], y = Sign(ny) ? hi[1] : lo[1], z = Sign(nz) ? hi[2] : lo[2];
        const float s = (ny * y + nx * x) + nz * z;
        if (s > -R<float>(q + 12)) {
            return true;
        }
    }
    return false;
}

/// The draw-list sort orders (0x01e0d0a0, 0x01e0d0c0, 0x01e0d0f0, 0x01e0d110) for the C library qsort: never 0, as the engine's.
int PS4_SYSV_ABI ByPriority(u64 a, u64 b) {
    return R<u32>(R<u64>(a) + 0x38) < R<u32>(R<u64>(b) + 0x38) ? 1 : -1;
}
int PS4_SYSV_ABI ByMaterialName(u64 a, u64 b) {
    const u64 names = Global(0x02716238);
    return R<u32>(names + 0x20ull * R<u32>(R<u64>(a) + 0xc)) < R<u32>(names + 0x20ull * R<u32>(R<u64>(b) + 0xc)) ? 1 : -1;
}
int PS4_SYSV_ABI NearFirst(u64 a, u64 b) {
    return R<float>(a + 8) > R<float>(b + 8) ? 1 : -1;
}
int PS4_SYSV_ABI FarFirst(u64 a, u64 b) {
    return !(R<float>(a + 8) >= R<float>(b + 8)) ? 1 : -1;
}

// ===== level 2: skinned bounds (0x01e2b500) =====
std::atomic<u64> skin_runs{0}, skin_done{0}, skin_verify_runs{0}, skin_verify_diffs{0};

/// The skeleton component of `o` among its components (o + 0x28, next + 0x38): the engine's inlined class search (the first one of
/// class 0x069b1a20 whose class chain holds 0x069ae2e0, else the next component when it holds it).
u64 SkinComponent(u64 o) {
    u64 c = R<u64>(o + 0x28);
    if (c == 0) {
        return 0;
    }
    const u64 a = R<u64>(Global(0x069b1a20)), b = R<u64>(Global(0x069ae2e0));
    const auto chain_has = [](u64 cls, u64 want) {
        for (u64 s = R<u64>(cls); s != 0; s = R<u64>(s)) {
            if (s == want) {
                return true;
            }
        }
        return false;
    };
    u64 k;
    for (;;) {
        const u64 cls = R<u64>(c + 0x18);
        if (cls == a) {
            k = a;
            break;
        }
        if (chain_has(cls, a)) {
            k = cls;
            break;
        }
        c = R<u64>(c + 0x38);
        if (c == 0) {
            return 0;
        }
    }
    if (k != b) {
        if (!chain_has(k, b)) {
            c = R<u64>(c + 0x38);
        }
        if (c == 0) {
            return 0;
        }
        k = R<u64>(c + 0x18);
    }
    if (k == b || chain_has(k, b)) {
        return c;
    }
    return 0;
}
/// The drawable's inverse matrix (d + 0x190) into `out` (generated from our asm trace; identity when |det| <= 1e-5).
void SkinInverse(u64 out, u64 d) {
    const float t3 = (R<float>(d + 0x1ac) * R<float>(d + 0x198)) - (R<float>(d + 0x1a8) * R<float>(d + 0x19c));
    const float t6 = (R<float>(d + 0x1bc) * R<float>(d + 0x198)) - (R<float>(d + 0x1b8) * R<float>(d + 0x19c));
    const float t10 = (R<float>(d + 0x1cc) * R<float>(d + 0x198)) - (R<float>(d + 0x1c8) * R<float>(d + 0x19c));
    const float t12 = (R<float>(d + 0x1bc) * R<float>(d + 0x1a8)) - (R<float>(d + 0x1b8) * R<float>(d + 0x1ac));
    const float t15 = (R<float>(d + 0x1cc) * R<float>(d + 0x1a8)) - (R<float>(d + 0x1c8) * R<float>(d + 0x1ac));
    const float t18 = (R<float>(d + 0x1cc) * R<float>(d + 0x1b8)) - (R<float>(d + 0x1c8) * R<float>(d + 0x1bc));
    const float t35 = ((R<float>(d + 0x1a4) * t18) - (R<float>(d + 0x1b4) * t15)) + (R<float>(d + 0x1c4) * t12);
    const float t36 = ((R<float>(d + 0x1c4) * t6) - (R<float>(d + 0x1b4) * t10)) + (R<float>(d + 0x194) * t18);
    const float t37 = ((R<float>(d + 0x1c4) * t3) - (R<float>(d + 0x1a4) * t10)) + (R<float>(d + 0x194) * t15);
    const float t38 = ((R<float>(d + 0x1b4) * t3) - (R<float>(d + 0x1a4) * t6)) + (R<float>(d + 0x194) * t12);
    const float t47 = (t37 * R<float>(d + 0x1b0)) + (t35 * R<float>(d + 0x190));
    const float t48 = (t36 * R<float>(d + 0x1a0)) + (t38 * R<float>(d + 0x1c0));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t55 = (R<float>(d + 0x1a4) * R<float>(d + 0x190)) - (R<float>(d + 0x194) * R<float>(d + 0x1a0));
    const float t58 = (R<float>(d + 0x1b4) * R<float>(d + 0x190)) - (R<float>(d + 0x1b0) * R<float>(d + 0x194));
    const float t61 = (R<float>(d + 0x1c4) * R<float>(d + 0x190)) - (R<float>(d + 0x1c0) * R<float>(d + 0x194));
    const float t65 = (R<float>(d + 0x1a0) * R<float>(d + 0x1b4)) - (R<float>(d + 0x1b0) * R<float>(d + 0x1a4));
    const float t68 = (R<float>(d + 0x1a0) * R<float>(d + 0x1c4)) - (R<float>(d + 0x1c0) * R<float>(d + 0x1a4));
    const float t70 = (R<float>(d + 0x1b0) * R<float>(d + 0x1c4)) - (R<float>(d + 0x1c0) * R<float>(d + 0x1b4));
    const float t71 = 1.0f / t51;
    const float t88 = -t71;
    const float t96 = t71 * t35;
    const float t97 = t88 * t36;
    const float t98 = t71 * t37;
    const float t99 = t88 * t38;
    const float t100 = t88 * (((R<float>(d + 0x1a0) * t18) - (R<float>(d + 0x1b0) * t15)) + (R<float>(d + 0x1c0) * t12));
    const float t101 = t71 * (((R<float>(d + 0x190) * t18) - (R<float>(d + 0x1b0) * t10)) + (R<float>(d + 0x1c0) * t6));
    const float t102 = t88 * (((R<float>(d + 0x190) * t15) - (R<float>(d + 0x1a0) * t10)) + (R<float>(d + 0x1c0) * t3));
    const float t103 = t71 * (((R<float>(d + 0x190) * t12) - (R<float>(d + 0x1a0) * t6)) + (R<float>(d + 0x1b0) * t3));
    const float t108 = ((t70 * R<float>(d + 0x1ac)) + (t65 * R<float>(d + 0x1cc))) - (t68 * R<float>(d + 0x1bc));
    const float t113 = ((t70 * R<float>(d + 0x19c)) + (t58 * R<float>(d + 0x1cc))) - (t61 * R<float>(d + 0x1bc));
    const float t119 = ((t68 * R<float>(d + 0x19c)) + (t55 * R<float>(d + 0x1cc))) - (t61 * R<float>(d + 0x1ac));
    const float t123 = ((t65 * R<float>(d + 0x19c)) + (t55 * R<float>(d + 0x1bc))) - (t58 * R<float>(d + 0x1ac));
    const float t129 = ((t70 * R<float>(d + 0x1a8)) + (t65 * R<float>(d + 0x1c8))) - (t68 * R<float>(d + 0x1b8));
    const float t135 = ((t58 * R<float>(d + 0x1c8)) - (t61 * R<float>(d + 0x1b8))) + (R<float>(d + 0x198) * t70);
    const float t141 = ((t55 * R<float>(d + 0x1c8)) - (t61 * R<float>(d + 0x1a8))) + (R<float>(d + 0x198) * t68);
    const float t143 = ((t55 * R<float>(d + 0x1b8)) - (t58 * R<float>(d + 0x1a8))) + (R<float>(d + 0x198) * t65);
    const float t144 = t71 * t108;
    const float t145 = t113 * t88;
    const float t146 = t71 * t119;
    const float t147 = t123 * t88;
    const float t148 = t129 * t88;
    const float t149 = t135 * t71;
    const float t150 = t141 * t88;
    const float t151 = t143 * t71;
    W<float>(out + 0, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t96 : 1.0f)));
    W<float>(out + 0x4, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t97 : 0.0f)));
    W<float>(out + 0x8, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t98 : 0.0f)));
    W<float>(out + 0xc, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t99 : 0.0f)));
    W<float>(out + 0x10, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t100 : 0.0f)));
    W<float>(out + 0x14, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t101 : 1.0f)));
    W<float>(out + 0x18, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t102 : 0.0f)));
    W<float>(out + 0x1c, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t103 : 0.0f)));
    W<float>(out + 0x20, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t144 : 0.0f)));
    W<float>(out + 0x24, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t145 : 0.0f)));
    W<float>(out + 0x28, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t146 : 1.0f)));
    W<float>(out + 0x2c, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t147 : 0.0f)));
    W<float>(out + 0x30, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t148 : 0.0f)));
    W<float>(out + 0x34, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t149 : 0.0f)));
    W<float>(out + 0x38, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t150 : 0.0f)));
    W<float>(out + 0x3c, ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t151 : 1.0f)));
}
/// 0x01e2b500: a skinned object's bounds for this frame (once: o + 0x184 = the frame number): each bone sphere (o + 0x200, count
/// + 0x208; its bone from the skeleton component's map for this mesh, o + 0xf8) moved by its bone's matrix and merged into a world box,
/// written to the drawable (+ 0x170); the box in the object's own space (the engine's 0x018bb060 with the drawable's inverse) to o + 0xc0.
void SkinBoundsOurs(u64 o) {
    skin_runs.fetch_add(1, std::memory_order_relaxed);
    const u32 stamp = R<u32>(o + 0x184);
    if (stamp != ~0u && stamp == R<u32>(R<u64>(Global(App)) + 0x1a8)) {
        return;
    }
    WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
    WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
    const u64 c = SkinComponent(o);
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
    if (c != 0 && CallA(0x01d73040, c) != 0 && R<u8>(c + 0x2b0) != 0) {
        skin_done.fetch_add(1, std::memory_order_relaxed);
        const u64 skel = CallA(0x01d73040, c);
        const u64 key = R<u64>(o + 0xf8);
        CallA(0x01d72ca0, c + 0x288);
        u64 map = 0;
        const u32 maps = R<u32>(c + 0x290);
        for (u32 i = 0; i < maps; ++i) {
            const u64 e = R<u64>(c + 0x288) + 0x20 * static_cast<s64>(static_cast<s32>(i));
            if (R<u64>(R<u64>(e) + 0xf8) == key) {
                map = e + 8;
                break;
            }
        }
        if (map == 0) {
            // The engine's empty default map (a function static).
            if (R<u8>(Global(0x069ae2f8)) == 0 && static_cast<u32>(CallA(0x024bd958, Global(0x069ae2f8))) != 0) {
                Zero(Global(0x069ae300), 0x10);
                W<u32>(Global(0x069ae310), ThreadAllocatorIndex());
                W<u32>(Global(0x069ae314), 0);
                CallA(0x024bd8c8, Global(0x01d73400), Global(0x069ae300), Global(0x027040d0));
                CallA(0x024bd8e8, Global(0x069ae2f8));
            }
            map = Global(0x069ae300);
        }
        alignas(32) float box[8];
        std::memcpy(box, reinterpret_cast<const void*>(Global(0x02500420)), 32);
        u32 pending = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(c + 0x29c)).compare_exchange_strong(pending, 0);
        const u32 count = R<u32>(o + 0x208);
        if (count != 0) {
            const float big = R<float>(Global(0x024f1c3c)), small = R<float>(Global(0x024f1c40));
            float xlo = big, ylo = big, zlo = big, xhi = small, yhi = small, zhi = small;
            const u64 bones = R<u64>(map);
            const u32 nbones = R<u32>(skel + 0x240);
            for (u32 i = 0; i != count; ++i) {
                const s32 bone = R<s32>(bones + 4 * static_cast<s64>(static_cast<s32>(i)));
                if (static_cast<u32>(bone) >= nbones) {
                    continue;
                }
                const u64 m = R<u64>(R<u64>(skel + 0x238) + 8 * static_cast<s64>(bone));
                const u64 s = R<u64>(o + 0x200) + 16 * static_cast<s64>(static_cast<s32>(i));
                const float sx = R<float>(s), sy = R<float>(s + 4), sz = R<float>(s + 8), r = R<float>(s + 12);
                const float cx = ((sy * R<float>(m + 0x1a0) + sx * R<float>(m + 0x190)) + sz * R<float>(m + 0x1b0)) + R<float>(m + 0x1c0);
                const float cy = ((sy * R<float>(m + 0x1a4) + sx * R<float>(m + 0x194)) + sz * R<float>(m + 0x1b4)) + R<float>(m + 0x1c4);
                const float cz = ((sy * R<float>(m + 0x1a8) + sx * R<float>(m + 0x198)) + sz * R<float>(m + 0x1b8)) + R<float>(m + 0x1c8);
                const float x0 = MinSS(xlo, cx - r), y0 = MinSS(ylo, cy - r), z0 = MinSS(zlo, cz - r);
                const float x1 = MaxSS(xhi, cx - r), y1 = MaxSS(yhi, cy - r), z1 = MaxSS(zhi, cz - r);
                xlo = MinSS(x0, r + cx);
                ylo = MinSS(y0, r + cy);
                xhi = MaxSS(x1, r + cx);
                yhi = MaxSS(y1, r + cy);
                zlo = MinSS(z0, r + cz);
                zhi = MaxSS(z1, r + cz);
                box[0] = xlo;
                box[1] = ylo;
                box[2] = zlo;
                box[4] = xhi;
                box[5] = yhi;
                box[6] = zhi;
            }
        }
        alignas(32) float local[8];
        std::memcpy(local, reinterpret_cast<const void*>(Global(0x02500420)), 32);
        alignas(32) float inverse[16];
        SkinInverse(reinterpret_cast<u64>(inverse), R<u64>(o + 0x28));
        CallA(0x018bb060, reinterpret_cast<u64>(local), reinterpret_cast<u64>(box), reinterpret_cast<u64>(inverse));
        std::memcpy(reinterpret_cast<void*>(o + 0xc0), local, 32);
        std::memcpy(reinterpret_cast<void*>(R<u64>(o + 0x28) + 0x170), box, 32);
        W<u32>(o + 0x184, R<u32>(R<u64>(Global(App)) + 0x1a8));
    }
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
}
/// The skinned bounds: ours, or the engine's with TLG_SCENE_CULL_OFF=skin; TLG_SCENE_CULL_VERIFY=skin runs the engine's first (when this
/// frame's bounds are not made yet), keeps its result, puts the object back and runs ours, comparing the local box, the world box and
/// the frame stamp.
void SkinBounds(u64 o) {
    if (Off("skin")) {
        CallA(0x01e2b500, o);
        return;
    }
    const u32 stamp = R<u32>(o + 0x184);
    if (!Verify("skin") || (stamp != ~0u && stamp == R<u32>(R<u64>(Global(App)) + 0x1a8))) {
        SkinBoundsOurs(o);
        return;
    }
    skin_verify_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 d = R<u64>(o + 0x28);
    u8 local[32], world[32], engine_local[32], engine_world[32];
    std::memcpy(local, reinterpret_cast<const void*>(o + 0xc0), 32);
    std::memcpy(world, reinterpret_cast<const void*>(d + 0x170), 32);
    CallA(0x01e2b500, o);
    const u32 engine_stamp = R<u32>(o + 0x184);
    std::memcpy(engine_local, reinterpret_cast<const void*>(o + 0xc0), 32);
    std::memcpy(engine_world, reinterpret_cast<const void*>(d + 0x170), 32);
    std::memcpy(reinterpret_cast<void*>(o + 0xc0), local, 32);
    std::memcpy(reinterpret_cast<void*>(d + 0x170), world, 32);
    W<u32>(o + 0x184, stamp);
    SkinBoundsOurs(o);
    if (engine_stamp != R<u32>(o + 0x184) || std::memcmp(engine_local, reinterpret_cast<const void*>(o + 0xc0), 32) != 0 ||
        std::memcmp(engine_world, reinterpret_cast<const void*>(d + 0x170), 32) != 0) {
        skin_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
}

// ===== level 2: the sun's cascade setup (0x01ce4430) =====
std::atomic<u64> cascade_setup_runs{0}, cascade_verify_runs{0}, cascade_verify_diffs{0}, cascade_fixed2{0}, cascade_fixed3{0}, cascade_drops{0};
std::atomic<u32> shadow_base{0}, shadow_written{0}, shadow_size{0};
std::atomic<u64> shadow_size_writes{0};
/// Shadow resolution (tlg.ini shadow_scale 1 / 2) on the new engine: the engine's own setting RenderSettings.shadowMapSize (engine core 0x069a1b40
/// -> + 0x48 -> + 0x130 -> + 0x44, 2048 in the game's data) set to the game's value times the scale. Every reader follows that number: the frame's
/// target check (native_render_frame.cpp, the engine's 0x01c55ca3: release 0x01c7e940 and make the shadow targets again at the new size, 0x01c7df30),
/// the cascades' texel snapping below (e + 0x114; a change drops the cached cascades), the shadow pass viewport and the 1 / size constants (render device
/// + 0x4118). The value the game left is the base: one that differs from our last write is the game's (a reload). The Classic renderer keeps the game's
/// value: it enlarges the 2048 depth images itself (vk_scene_resolution.cpp SetShadowScale). Live: the in-game menu's change applies on the next setup.
/// shadow_scale 0 (issue 373, "1024"): half the game's value, for weak graphics chips. The shadow passes cost the same at every render size (2048 maps:
/// 7 to 17 ms a frame on the test box), so at a low render size they are about half of the drawing; at 1024 their fill work drops to a quarter.
u32 ShadowMapSize() {
    const u64 field = R<u64>(R<u64>(R<u64>(Global(App)) + 0x48) + 0x130) + 0x44;
    const u32 now = R<u32>(field);
    if (!Core::Vkb::On()) {
        return now;
    }
    if (now != shadow_written.load(std::memory_order_relaxed) || shadow_base.load(std::memory_order_relaxed) == 0) {
        shadow_base.store(now, std::memory_order_relaxed);
    }
    const u32 scale = static_cast<u32>(std::clamp(TlgSettings::Get().shadow_scale.load(), 0, 2));
    const u32 base = shadow_base.load(std::memory_order_relaxed);
    const u32 want = base >= 64 && base <= 4096 ? (scale == 0 ? (base >= 128 ? base / 2 : base) : base * scale) : base;
    if (want != now) {
        W<u32>(field, want);
        shadow_size_writes.fetch_add(1, std::memory_order_relaxed);
    }
    shadow_written.store(want, std::memory_order_relaxed);
    shadow_size.store(want, std::memory_order_relaxed);
    return want;
}

/// Stored far shadows dropped by the cascade setup because their size is not the current shadow size (issue 373); those not 2048.
std::atomic<u64> stored_shadow_redraws{0}, stored_shadow_odd{0};

/// CVTTSS2SI: truncation, 0x80000000 when out of range (as the engine's conversion).
s32 Trunc(float x) {
    return _mm_cvtt_ss2si(_mm_set_ss(x));
}
/// sqrt(d2) the engine's way: RSQRT with one Newton step times d2, 0 for 0.
float Length(float d2) {
    const float r = Rsqrt(d2);
    return d2 == 0.0f ? 0.0f : ((r * r) * d2 + -3.0f) * ((r * -0.5f) * d2);
}
/// 0x01ce4430: the cascades of environment `e` ("_default_env_cs") for camera `cam` and sun `sun` into description `o` (0x270 bytes):
/// 2 to 4 cascades (e + 0x60); each takes the camera frustum slice between its split distances (e + 0x64 / e + 0x30 + i * 4, camera
/// near / far / fov at cam + 0x1f8..0x200, corners through the camera's inverse e + 0x80 = cam + 0x90), a bounding sphere around the slice
/// centre (radius snapped: whole units above 5, 1/32 above 0.1), a light rotation from the sun direction (sun + 0xb8, + 0xc8, + 0xd8)
/// with the centre snapped to the shadow texels (e + 0x114 = texture size) into o + i * 0x40, and an orthographic projection into
/// o + 0x100 + i * 0x40; cascades 2 and 3 may be fixed by the environment (e + 0xc0 / e + 0xec: centre, radius, depth, their cached
/// shadow in o + 0x258 / 0x260). The tail: splits and settings, the sun's shadow fields, the fixed cascades' redraw flags.
void CascadeSetupOurs(u64 e, u64 cam, u64 sun, u64 o) {
    cascade_setup_runs.fetch_add(1, std::memory_order_relaxed);
    W<u8>(e + 0x20, R<u8>(e + 0x20) & 0xf8);
    Copy(e + 0x80, cam + 0x90, 0x40);
    const float lx = R<float>(sun + 0xb8), ly = R<float>(sun + 0xc8), lz = R<float>(sun + 0xd8);
    const u32 want = R<u32>(e + 0x60);
    const u32 n = want < 2 ? 2 : (want < 4 ? want : 4);
    const float nearz = R<float>(cam + 0x1f8), farz = R<float>(cam + 0x1fc), fov = R<float>(cam + 0x200);
    float k = 1.0f;
    if (!(20.0f >= fov)) {
        k = 1.0f / reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(0x024bda08))(fov * R<float>(Global(0x024f1778)), 1, 0);
    }
    Zero(o + 0x258, 0x10);
    W<u32>(o + 0x254, R<u32>(e + 0x10c));
    const u32 old_size = R<u32>(e + 0x114);
    const u32 size = ShadowMapSize(); // RenderSettings.shadowMapSize, times the shadow resolution setting on the new engine
    W<u32>(e + 0x114, size);
    const u32 changed = old_size != size ? 1 : 0;
    // Stored far shadows (e + 0x70 / 0x78, the level's fixed cascades 2/3) come at 2048 whatever the shadow size setting says: on the test box they
    // appear at 2048 after this function has written the new size and the frame's shadow targets were made at it (issue 373), so they cannot be made
    // at our size by setting it earlier. Copied into a target of another size they are read as if they were that size: the far shadow goes missing
    // (s14_CondorClash 87 % of pixels off at 1024, too bright at 4096). Drop such a one; the game draws it again at the current size, once per level
    // load (no extra cost per frame: same shadow passes and time as keeping it). A 2048 one is an expected state at every shadow size other than
    // Game: an info line plus the count stored_shadow_redraws. Any other stored size was never seen and stays a warning (stored_shadow_not_2048).
    // TLG_VKB_STORED_SHADOW_RESIZE=0 turns it off.
    static const bool stored_resize = [] { const char* v = std::getenv("TLG_VKB_STORED_SHADOW_RESIZE"); return v == nullptr || v[0] != '0'; }();
    if (stored_resize) {
        for (const u32 at : {0x70u, 0x78u}) {
            const u64 obj = R<u64>(e + at);
            if (obj != 0 && R<u32>(obj + 0x84) != size) {
                stored_shadow_redraws.fetch_add(1, std::memory_order_relaxed);
                if (R<u32>(obj + 0x84) == 2048) {
                    LOG_INFO(Render_Vulkan, "shadow: stored far shadow +{:#x} is 2048 at shadow size {}, drawn again", at, size);
                } else { // not seen: only 2048 is proven to be the level's own size
                    stored_shadow_odd.fetch_add(1, std::memory_order_relaxed);
                    LOG_WARNING(Render_Vulkan, "shadow: stored far shadow +{:#x} is {} at shadow size {}, drawn again", at, R<u32>(obj + 0x84), size);
                }
                Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(e + at)).exchange(0));
                W<u32>(e + (at == 0x70 ? 0xe4u : 0x104u), 1);
            }
        }
    }
    alignas(16) float A[4][16], B[4][16];
    // The light frame: d = -sun normalised; b, a = (dx, dz) normalised; rows (-a, -b*dy, -dx), (0, c, -dy), (b, e, -dz).
    const float nlx = -lx, nly = -ly, nlz = -lz;
    const float len2 = (ly * ly + lx * lx) + lz * lz;
    const float r0 = Rsqrt(len2);
    const float s0 = ((r0 * r0) * len2 + -3.0f) * (r0 * -0.5f);
    const float dx = s0 * nlx, dz = s0 * nlz, dy = s0 * nly;
    const float len2b = dz * dz + dx * dx;
    const float r1 = Rsqrt(len2b);
    const float s1 = ((r1 * r1) * len2b + -3.0f) * (r1 * -0.5f);
    const float a = s1 * dz, b = s1 * dx;
    const float f = b * dy;
    const float c = b * dx + dz * a;
    const float ev = dy * -a;
    const float inv_range = 1.0f / (k * (farz - nearz));
    const auto M = [e](u32 i) { return R<float>(e + 0x80 + 4 * i); };
    for (u32 i = 0; i < n; ++i) {
        const float split_prev = R<float>(i == 0 ? e + 0x64 : e + 0x30 + 4 * (i - 1));
        const float split = R<float>(e + 0x30 + 4 * i);
        float p[8][3];
        for (u32 j = 0; j < 8; ++j) {
            const u64 t = Global(0x025dd910) + 16 * j;
            const float x = R<float>(t), y = R<float>(t + 4), z = R<float>(t + 8);
            const float inv = 1.0f / (((y * M(7) + x * M(3)) + z * M(11)) + M(15));
            p[j][0] = (((y * M(4) + x * M(0)) + z * M(8)) + M(12)) * inv;
            p[j][1] = (((y * M(5) + x * M(1)) + z * M(9)) + M(13)) * inv;
            p[j][2] = (((M(6) * y + M(2) * x) + M(10) * z) + M(14)) * inv;
        }
        const float f1 = inv_range * (split_prev - nearz), f2 = (split - nearz) * inv_range;
        for (u32 j = 0; j < 4; ++j) {
            for (u32 q = 0; q < 3; ++q) {
                const float lo = p[j][q], d = p[j + 4][q] - lo;
                p[j][q] = d * f1 + lo;
                p[j + 4][q] = d * f2 + lo;
            }
        }
        float cxy[2];
        for (u32 q = 0; q < 2; ++q) {
            cxy[q] = (((((p[1][q] + p[0][q]) + (p[2][q] + p[3][q])) + (p[4][q] + p[5][q])) + p[6][q]) + p[7][q]) * 0.125f;
        }
        float cx = cxy[0], cy = cxy[1];
        float cz = (p[7][2] + (((p[1][2] + p[0][2]) + (p[2][2] + p[3][2])) + ((p[4][2] + p[5][2]) + p[6][2]))) * 0.125f;
        float len[8];
        for (u32 j = 0; j < 8; ++j) {
            const float ddx = p[j][0] - cx, ddy = p[j][1] - cy, ddz = p[j][2] - cz;
            const float d2 = j < 2 ? (ddy * ddy + ddx * ddx) + ddz * ddz : ddy * ddy + (ddx * ddx + ddz * ddz);
            len[j] = Length(d2);
        }
        const float m0 = MaxSS(MaxSS(MaxSS(len[0], len[2]), len[4]), len[6]);
        const float m1 = MaxSS(MaxSS(MaxSS(len[1], len[3]), len[5]), len[7]);
        float radius = MaxSS(m0, m1);
        if (radius > 5.0f) {
            radius = static_cast<float>(Trunc(radius + 0.5f));
        } else if (radius > 0.1f) {
            radius = static_cast<float>(Trunc(radius * 32.0f + 0.5f)) * 0.03125f;
        }
        float depth = (R<float>(e + 0x68) / f2) * radius;
        if (i == 2 && R<u32>(e + 0xc0) != 0) {
            cx = R<float>(e + 0xd0);
            cy = R<float>(e + 0xd4);
            cz = R<float>(e + 0xd8);
            radius = R<float>(e + 0xe0);
            depth = R<float>(e + 0xe8);
            W<u32>(e + 0xe4, R<u32>(e + 0xe4) | changed);
            cascade_fixed2.fetch_add(1, std::memory_order_relaxed);
            W<u64>(o + 0x258, R<u64>(e + 0x70));
        }
        if (i == 3 && R<u32>(e + 0xec) != 0) {
            depth = R<float>(e + 0x108);
            cz = R<float>(e + 0xf8);
            radius = R<float>(e + 0x100);
            W<u32>(e + 0x104, R<u32>(e + 0x104) | changed);
            cascade_fixed3.fetch_add(1, std::memory_order_relaxed);
            cx = R<float>(e + 0xf0);
            cy = R<float>(e + 0xf4);
            W<u64>(o + 0x260, R<u64>(e + 0x78));
        }
        const float texel = (radius + radius) / static_cast<float>(static_cast<s64>(R<u32>(e + 0x114)));
        const float u = cx * -a + cz * b;
        const float v = (cx * -f + cz * ev) + cy * c;
        const float wv = (cx * -dx + cz * -dz) + cy * -dy;
        const float rt = 1.0f / texel;
        const float su = static_cast<float>(Trunc(u * rt)) * texel;
        const float sv = static_cast<float>(Trunc(v * rt)) * texel;
        const float P = ((wv * -dx - depth * nlx) + su * -a) + sv * -f;
        const float Q = (wv * -dy - depth * nly) + sv * c;
        const float Rr = ((wv * -dz - depth * nlz) + su * b) + sv * ev;
        float* m = A[i];
        m[0] = -a;
        m[1] = -f;
        m[2] = -dx;
        m[3] = 0.0f;
        m[4] = 0.0f;
        m[5] = c;
        m[6] = -dy;
        m[7] = 0.0f;
        m[8] = b;
        m[9] = ev;
        m[10] = -dz;
        m[11] = 0.0f;
        m[12] = P * a - b * Rr;
        m[13] = (P * f - Q * c) - ev * Rr;
        m[14] = (P * dx + Q * dy) + Rr * dz;
        m[15] = 1.0f;
        float* pr = B[i];
        std::memset(pr, 0, 64);
        pr[0] = 1.0f / radius;
        pr[5] = 1.0f / radius;
        pr[10] = -1.0f / (depth + radius);
        pr[14] = -0.0f;
        pr[15] = 1.0f;
    }
    W<u32>(o + 0x240, R<u32>(e + 0x24));
    W<u32>(o + 0x230, n);
    Copy(o + 0x200, e + 0x30, 0x10);
    Copy(o + 0x210, e + 0x40, 0x20);
    for (u32 i = 0; i < n; ++i) {
        std::memcpy(reinterpret_cast<void*>(o + 0x40ull * i), A[i], 0x40);
        std::memcpy(reinterpret_cast<void*>(o + 0x100 + 0x40ull * i), B[i], 0x40);
    }
    W<u32>(o + 0x234, R<u32>(sun + 0x3ac));
    W<u32>(o + 0x238, 1u << (R<u8>(sun + 0x3ac) & 31));
    W<u32>(o + 0x23c, R<u32>(sun + 0x264));
    if (R<u32>(e + 0xc0) != 0) {
        W<u32>(o + 0x244, 1);
        W<u32>(o + 0x24c, R<u32>(e + 0xe4));
        W<u32>(e + 0xe4, 0);
    } else {
        W<u32>(o + 0x244, 0);
        W<u32>(o + 0x24c, 1);
        W<u32>(e + 0xe4, 1);
    }
    if (R<u32>(e + 0xec) != 0) {
        W<u32>(o + 0x248, 1);
        W<u32>(o + 0x250, R<u32>(e + 0x104));
        W<u32>(e + 0x104, 0);
    } else {
        W<u32>(o + 0x248, 0);
        W<u32>(o + 0x250, 1);
        W<u32>(e + 0x104, 1);
    }
    if (R<u32>(e + 0x110) != 0) {
        cascade_drops.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a3_cached_shadow_drop", "cascade setup: cached shadow dropped (env + 0x110)");
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(e + 0x70)).exchange(0));
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(e + 0x78)).exchange(0));
        Zero(o + 0x258, 0x10);
        if (R<u32>(R<u64>(Global(App)) + 0x1a8) % 30 == 0) {
            W<u32>(o + 0x24c, 1);
            W<u32>(o + 0x250, 1);
        }
    }
}
/// The cascade setup: ours, or the engine's with TLG_SCENE_CULL_OFF=cascades; TLG_SCENE_CULL_VERIFY=cascades runs the engine's first on
/// a copy of the environment (its cached-shadow release switched off, that tail applied to its output by hand) and compares the
/// description and the environment fields.
void CascadeSetup(u64 e, u64 cam, u64 sun, u64 o) {
    if (Off("cascades")) {
        CallA(SetupCascades, e, cam, sun, o);
        return;
    }
    if (!Verify("cascades")) {
        CascadeSetupOurs(e, cam, sun, o);
        return;
    }
    cascade_verify_runs.fetch_add(1, std::memory_order_relaxed);
    alignas(16) u8 copy[0x120];
    std::memcpy(copy, reinterpret_cast<const void*>(e), sizeof(copy));
    const u64 ce = reinterpret_cast<u64>(copy);
    const bool drop = R<u32>(e + 0x110) != 0;
    W<u32>(ce + 0x110, 0);
    alignas(32) u8 engine[0x270];
    std::memcpy(engine, reinterpret_cast<const void*>(o), sizeof(engine));
    const u64 eo = reinterpret_cast<u64>(engine);
    CallA(SetupCascades, ce, cam, sun, eo);
    if (drop) {
        Zero(eo + 0x258, 0x10);
        if (R<u32>(R<u64>(Global(App)) + 0x1a8) % 30 == 0) {
            W<u32>(eo + 0x24c, 1);
            W<u32>(eo + 0x250, 1);
        }
        W<u64>(ce + 0x70, 0);
        W<u64>(ce + 0x78, 0);
    }
    W<u32>(ce + 0x110, R<u32>(e + 0x110));
    CascadeSetupOurs(e, cam, sun, o);
    if (std::memcmp(engine, reinterpret_cast<const void*>(o), sizeof(engine)) != 0 ||
        std::memcmp(copy, reinterpret_cast<const void*>(e), sizeof(copy)) != 0) {
        cascade_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
}

/// 0x01e0d160: one cull job, objects [J + 0x38, J + 0x3c] of the category list J + 0x30 for view J + 0x28 and pass J + 0x40: live,
/// shown, drawable objects not excluded for the pass; skinned ones refreshed (0x01e2b500, once a frame; a negative + 0x188 forces them in
/// once); unless forced in, the box against the view frustum and its occluder volumes (inside one and in none of its openings = hidden);
/// the visible ones appended to the view's list for the category (index from J + 0x48) with their sort key (categories 6..11: the
/// object's + 0xfc; else the camera distance, or the box centre height for forced ones). J + 0x50 counts the job done.
void CullRange(u64 p, u64 j) {
    ranges_run.fetch_add(1, std::memory_order_relaxed);
    const s32 start = R<s32>(j + 0x38);
    if (start <= R<s32>(j + 0x3c)) {
        const u32 pass = R<u32>(j + 0x40);
        const s32 cat = R<s32>(j + 0x44);
        const u64 v = R<u64>(j + 0x28);
        const u64 list_at = v + 0x1b0 + 0x18 * static_cast<s64>(cat);
        const bool by_field = static_cast<u32>(cat - 6) <= 5;
        u64 added = 0; // (counted once for the whole job)
        for (s64 i = start;; ++i) {
            const u64 o = R<u64>(R<u64>(R<u64>(j + 0x30)) + 8 * i);
            [&] {
                const u64 state = R<u64>(o + 0x30);
                if (static_cast<u32>(state) == 0) {
                    return;
                }
                const u32 f = R<u32>(o + 0x38);
                if ((f & 0x101) != 0) {
                    return;
                }
                const u64 d = R<u64>(o + 0x28);
                if (d == 0 || R<u32>(d + 0x21c) == 0) {
                    return;
                }
                if ((pass == 2 && (f & 0x109200) != 0) || (pass == 1 && (f & 0x101200) != 0) || (pass == 0 && (f & 0x400) != 0)) {
                    return;
                }
                const u32 forced = f & 0x101000;
                bool test = (R<u8>(d + 0x24) & 0x10) == 0;
                if (test) {
                    const bool attached = R<u64>(o + 0xa0) != 0;
                    bool through = false;
                    if ((state >> 32) == 1) {
                        if (R<u32>(o + 0x18c) == 0) {
                            return;
                        }
                        SkinBounds(o);
                        if (const u32 s = R<u32>(o + 0x188); static_cast<s32>(s) < 0) {
                            W<u32>(o + 0x188, s & 0x7fffffffu);
                            through = true;
                        }
                    }
                    test = !through && forced == 0 && !attached;
                }
                if (test) {
                    const float lo[3] = {R<float>(d + 0x170), R<float>(d + 0x174), R<float>(d + 0x178)};
                    const float hi[3] = {R<float>(d + 0x180), R<float>(d + 0x184), R<float>(d + 0x188)};
                    if (OutsideAny(v + 0xd0, lo, hi)) {
                        return;
                    }
                    const u32 n = R<u32>(v + 0x190);
                    if (n != 0) {
                        const float w = R<float>(d + 0x18c);
                        const float cz = (hi[2] + lo[2]) * 0.5f, ez = (hi[2] - lo[2]) * 0.5f;
                        const float cx = (lo[0] + hi[0]) * 0.5f, ex = (hi[0] - lo[0]) * 0.5f;
                        const float cy = (lo[1] + hi[1]) * 0.5f, ey = (hi[1] - lo[1]) * 0.5f;
                        const u64 recs = R<u64>(v + 0x160);
                        for (u32 r = 0; r < n; ++r) {
                            const u64 rec = recs + 0x38ull * r;
                            const u32 np = R<u32>(rec + 8);
                            bool inside = np != 0;
                            for (u32 k = 0; inside && k < np; ++k) {
                                const u64 q = R<u64>(rec) + 16ull * k;
                                const float nx = R<float>(q), ny = R<float>(q + 4), nz = R<float>(q + 8);
                                const float s = (ny * cy + nx * cx) + (nz * cz + w * R<float>(q + 12));
                                const float rr = (Abs(nx) * ex + Abs(ny) * ey) + Abs(nz) * ez;
                                inside = !(s > -rr);
                            }
                            if (!inside) {
                                continue;
                            }
                            const u32 ns = R<u32>(rec + 0x20);
                            bool open = false;
                            for (u32 si = 0; !open && si < ns; ++si) {
                                const u64 sub = R<u64>(rec + 0x18) + 0x20ull * si;
                                const u32 sp = R<u32>(sub + 8);
                                if (sp == 0) {
                                    continue;
                                }
                                bool all = true;
                                for (u32 k = 0; all && k < sp; ++k) {
                                    const u64 q = R<u64>(sub) + 16ull * k;
                                    const float nx = R<float>(q), ny = R<float>(q + 4), nz = R<float>(q + 8);
                                    const float s = (ny * cy + nx * cx) + (nz * cz + w * R<float>(q + 12));
                                    const float rr = (Abs(ny) * ey + Abs(nx) * ex) + Abs(nz) * ez;
                                    all = !(s > rr);
                                }
                                open = all;
                            }
                            if (!open) {
                                return;
                            }
                        }
                    }
                }
                float key;
                if (by_field) {
                    for (u64 c = R<u64>(o + 0x18); c != R<u64>(Global(0x069ae990)); c = R<u64>(c)) {
                    }
                    key = R<float>(o + 0xfc);
                } else {
                    key = (R<float>(d + 0x188) + R<float>(d + 0x178)) * 0.5f;
                    if (forced == 0) {
                        const float dz = key - R<float>(v + 0x158);
                        const float dx = (R<float>(d + 0x170) + R<float>(d + 0x180)) * 0.5f - R<float>(v + 0x150);
                        const float dy = (R<float>(d + 0x174) + R<float>(d + 0x184)) * 0.5f - R<float>(v + 0x154);
                        const float d2 = (dx * dx + dz * dz) + dy * dy;
                        const float r = Rsqrt(d2);
                        const float k = ((r * r) * d2 + -3.0f) * ((r * -0.5f) * d2);
                        key = d2 == 0.0f ? 0.0f : k;
                    }
                }
                const s32 at = std::atomic_ref<s32>(*reinterpret_cast<s32*>(R<u64>(j + 0x48))).fetch_add(1);
                const u64 data = R<u64>(list_at);
                W<u64>(data + 16 * static_cast<s64>(at), o);
                W<float>(data + 16 * static_cast<s64>(at) + 8, key);
                ++added;
            }();
            if (!(i < R<s32>(j + 0x3c))) {
                break;
            }
        }
        objects_added.fetch_add(added, std::memory_order_relaxed);
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(R<u64>(j + 0x50))).fetch_sub(1);
}
/// The job function of a cull job (the engine's 0x01e0d130 calls payload + 0x10 on payload + 0x20 + payload + 0x18): our range.
void PS4_SYSV_ABI CullJob(u64 payload) {
    CullRange(R<u64>(payload + 0x20) + R<u64>(payload + 0x18), payload);
}

/// The volume builder 0x01d8fdc0 (still the engine's): an occluder (scale 0.707) or opening (1.0) from `o` seen from `eye` into `rec`.
u32 BuildVolume(float scale, u64 o, u64 eye, u64 rec, bool main) {
    return static_cast<u32>(
        reinterpret_cast<u64(PS4_SYSV_ABI*)(float, u64, u64, u64, u64)>(Global(0x01d8fdc0))(scale, o, eye, rec, u64{main ? 1u : 0u}));
}
// ===== level 2: the occluder volume builder (0x01d8fdc0) and the camera settings (0x01e70d00) =====
std::atomic<u64> volume_calls{0}, volume_meshes{0}, volume_verify_runs{0}, volume_verify_diffs{0};
std::atomic<u64> volume_diff_kind[6];

/// One 16-byte record appended to an engine array at `a` (data + 0, count + 8, capacity + 0xc, allocator + `alloc_at`): growth limit
/// 0x40000, the given alignment; `raw` = the owner read from the header's high word (the engine's two spellings). Returns the record.
u64 Push16(u64 a, u64 align, bool raw) {
    const u32 index = R<u32>(a + 8);
    const u32 count = index + 1;
    W<u32>(a + 8, count);
    if (count > R<u32>(a + 0xc)) {
        const u32 capacity = GrowTo(count, 0x40000);
        W<u32>(a + 0xc, capacity);
        W<u64>(a, raw ? GrowRaw(R<u64>(a), R<u32>(a + 0x10), u64{capacity} << 4, align)
                      : Grow(R<u64>(a), R<u32>(a + 0x10), u64{capacity} << 4, align));
    }
    return R<u64>(a) + 16ull * index;
}
/// |a - b| as the engine forms it: (0 < a - b) ? a - b : b - a.
float AbsDiff(float a, float b) {
    const float d = a - b;
    return 0.0f < d ? d : b - a;
}
/// 0x01d8fb30: the occluder vertex (obj + 0x248, count + 0x250) within 1e-5 of `p` on every axis, else `p` appended (w = 1).
u32 VertexIndex(u64 obj, const float p[3]) {
    const float eps = R<float>(Global(0x024f1978));
    const u32 n = R<u32>(obj + 0x250);
    for (u32 i = 0; i < n; ++i) {
        const u64 v = R<u64>(obj + 0x248) + 16 * static_cast<s64>(static_cast<s32>(i));
        if (!(AbsDiff(R<float>(v), p[0]) >= eps) && !(AbsDiff(R<float>(v + 4), p[1]) >= eps) && !(AbsDiff(R<float>(v + 8), p[2]) >= eps)) {
            return i;
        }
    }
    const u64 v = Push16(obj + 0x248, 0x10, true);
    W<float>(v, p[0]);
    W<float>(v + 4, p[1]);
    W<float>(v + 8, p[2]);
    W<u32>(v + 12, 0x3f800000u);
    return n;
}
/// The occluder's mesh turned into its vertices, face planes (obj + 0x260), faces (+ 0x278: three vertices, plane) and edges (+ 0x290:
/// two vertices, the face, the face across it or -1; edges between faces of one plane are left out). The first triangle's normal times
/// obj + 0x2a8 pushes every vertex out. Done once (obj + 0x240).
void OccluderMesh(u64 obj) {
    volume_meshes.fetch_add(1, std::memory_order_relaxed);
    W<u32>(obj + 0x250, 0);
    W<u32>(obj + 0x268, 0);
    W<u32>(obj + 0x280, 0);
    W<u32>(obj + 0x298, 0);
    const u64 mesh = R<u64>(obj + 0x238);
    if (mesh == 0) {
        return;
    }
    const u64 subs = R<u64>(mesh + 0x68);
    const u32 nsub = R<u32>(mesh + 0x70);
    const u32 first = R<u32>(R<u64>(subs) + 0x5c);
    u32 indices = 0;
    for (u32 i = 0; i < nsub; ++i) {
        indices = R<u32>(R<u64>(subs + 8ull * i) + 0x60) * 3 + indices;
    }
    const u64 buffers = R<u64>(R<u64>(mesh + 0x88) != 0 ? mesh + 0x88 : mesh + 0x80);
    const auto stream = [](u64 s) {
        const u64 owner = R<u64>(s + 0x38);
        return R<u64>((owner == 0 || R<u32>(s + 0x40) - 1u < 2) ? s + 0x50 : R<u64>(owner + 0x20) + 0x30);
    };
    const u64 vdata = stream(R<u64>(buffers + 0x48));
    const u64 idata = stream(R<u64>(buffers + 0x50));
    const u32 vbase = R<u32>(mesh + 0x50);
    if (indices >= 3) {
        float off[3] = {0.0f, 0.0f, 0.0f};
        const float eps = R<float>(Global(0x024f1988));
        for (u64 t = 0; t < indices / 3; ++t) {
            const u32 tri = static_cast<u32>(t) * 3;
            const u64 v0 = vdata + (u64{static_cast<u32>(R<u16>(idata + 2ull * (tri + first)) + vbase)} << 5);
            const u64 v1 = vdata + (u64{static_cast<u32>(R<u16>(idata + 2ull * (first + 1 + tri)) + vbase)} << 5);
            const u64 v2 = vdata + (u64{static_cast<u32>(R<u16>(idata + 2ull * (tri + first + 2)) + vbase)} << 5);
            if (t == 0) {
                const float push = R<float>(obj + 0x2a8);
                if (Differs(0.0f, push)) {
                    const float e1x = R<float>(v1) - R<float>(v0), e1y = R<float>(v1 + 4) - R<float>(v0 + 4), e1z = R<float>(v1 + 8) - R<float>(v0 + 8);
                    const float e2x = R<float>(v2) - R<float>(v0), e2y = R<float>(v2 + 4) - R<float>(v0 + 4), e2z = R<float>(v2 + 8) - R<float>(v0 + 8);
                    const float nx = e2z * e1y - e2y * e1z, nz = e2y * e1x - e2x * e1y, ny = e2x * e1z - e2z * e1x;
                    const float len2 = (nx * nx + nz * nz) + ny * ny;
                    float s = 0.0f;
                    if (len2 + R<float>(Global(0x024f197c)) > 0.0f) {
                        const float r = Rsqrt(len2);
                        s = ((r * r) * len2 + -3.0f) * (r * -0.5f);
                    }
                    off[0] = (s * nx) * push;
                    off[1] = (s * ny) * push;
                    off[2] = (s * nz) * push;
                }
            }
            const float p0[3] = {off[0] + R<float>(v0), off[1] + R<float>(v0 + 4), off[2] + R<float>(v0 + 8)};
            const u32 k0 = VertexIndex(obj, p0);
            const float p1[3] = {off[0] + R<float>(v1), off[1] + R<float>(v1 + 4), off[2] + R<float>(v1 + 8)};
            const u32 k1 = VertexIndex(obj, p1);
            const float p2[3] = {off[0] + R<float>(v2), off[1] + R<float>(v2 + 4), off[2] + R<float>(v2 + 8)};
            const u32 k2 = VertexIndex(obj, p2);
            const u64 vs = R<u64>(obj + 0x248);
            const u64 a = vs + 16 * static_cast<s64>(static_cast<s32>(k0)), b = vs + 16 * static_cast<s64>(static_cast<s32>(k1)),
                      c = vs + 16 * static_cast<s64>(static_cast<s32>(k2));
            const float e2y = R<float>(c + 4) - R<float>(a + 4), e1z = R<float>(b + 8) - R<float>(a + 8), e2z = R<float>(c + 8) - R<float>(a + 8);
            const float e1y = R<float>(b + 4) - R<float>(a + 4), e2x = R<float>(c) - R<float>(a), e1x = R<float>(b) - R<float>(a);
            const float nx = e1z * e2y - e1y * e2z, ny = e1x * e2z - e1z * e2x, nz = e1y * e2x - e1x * e2y;
            const float len2 = (nx * nx + nz * nz) + ny * ny;
            const float r = Rsqrt(len2);
            const float s = ((r * r) * len2 + -3.0f) * (r * -0.5f);
            const float px = s * nx, py = s * ny, pz = s * nz;
            const float d = (py * R<float>(a + 4) + px * R<float>(a)) + pz * R<float>(a + 8);
            u32 plane = 0;
            const u32 np = R<u32>(obj + 0x268);
            bool found = false;
            for (; plane < np; ++plane) {
                const u64 q = R<u64>(obj + 0x260) + 16 * static_cast<s64>(static_cast<s32>(plane));
                if (!(AbsDiff(R<float>(q), px) >= eps) && !(AbsDiff(R<float>(q + 4), py) >= eps) && !(AbsDiff(R<float>(q + 8), pz) >= eps) &&
                    !(Abs(d + R<float>(q + 12)) >= eps)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                plane = R<u32>(obj + 0x268);
                const u64 q = Push16(obj + 0x260, 0x10, false);
                W<float>(q, px);
                W<float>(q + 4, py);
                W<float>(q + 8, pz);
                W<float>(q + 12, -d);
            }
            const u64 f = Push16(obj + 0x278, 4, false);
            W<u32>(f, k0);
            W<u32>(f + 4, k1);
            W<u32>(f + 8, k2);
            W<u32>(f + 12, plane);
        }
    }
    // Edges: each face side once (sides matched on another face are marked used); kept unless both faces share a plane.
    const u32 faces = R<u32>(obj + 0x280);
    std::vector<u8> used(3ull * faces, 0);
    for (u32 f = 0; f < R<u32>(obj + 0x280); ++f) {
        for (u32 e = 0; e < 3; ++e) {
            if (used[3ull * f + e] != 0) {
                continue;
            }
            const u64 fa = R<u64>(obj + 0x278) + 16 * static_cast<s64>(static_cast<s32>(f));
            const u32 a = R<u32>(fa + 4ull * e), b = R<u32>(fa + 4ull * (e + 1 == 3 ? 0 : e + 1));
            bool keep = true;
            s32 other = -1;
            const u32 n = R<u32>(obj + 0x280);
            for (u32 g = 0; g < n; ++g) {
                if (g == f) {
                    continue;
                }
                const u64 fg = R<u64>(obj + 0x278) + 16 * static_cast<s64>(static_cast<s32>(g));
                bool match = false;
                u32 k = 0;
                for (; k < 3; ++k) {
                    const u32 x = R<u32>(fg + 4ull * k), y = R<u32>(fg + 4ull * ((k + 1) % 3));
                    if ((x == a && y == b) || (x == b && y == a)) {
                        match = true;
                        break;
                    }
                }
                if (match) {
                    used[3ull * g + k] = 1;
                    keep = R<u32>(fa + 12) != R<u32>(fg + 12) ? keep : false;
                    other = static_cast<s32>(g);
                    break;
                }
            }
            if (!keep) {
                continue;
            }
            const u64 edge = Push16(obj + 0x290, 4, false);
            W<u32>(edge, a);
            W<u32>(edge + 4, b);
            W<u32>(edge + 8, f);
            W<s32>(edge + 12, other);
        }
    }
}
/// 0x01d8fdc0: occluder `obj` seen from `eye` into plane set `rec`: its face planes in world space that face the eye, then a plane through
/// the eye for each silhouette edge (faces on both sides facing opposite ways); the edges' directions from the eye give a spread (1 for
/// the first, times the clamped cosine to the first for each other). Kept (non-zero) when the spread is at most `scale`; with `main` the
/// result is noted in obj + 0x2ac (1, 0, or -1 when nothing faces the eye).
u32 VolumeOurs(float scale, u64 obj, u64 eye, u64 rec, bool main) {
    volume_calls.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(obj + 0x240) == 0) {
        OccluderMesh(obj);
        W<u32>(obj + 0x240, 1);
    }
    if (R<u32>(obj + 0x280) == 0) {
        return 0;
    }
    const auto M = [obj](u32 off) { return R<float>(obj + off); };
    const s32 np = R<s32>(obj + 0x268);
    std::vector<float> facing(np > 0 ? static_cast<u32>(np) : 0);
    for (s32 i = 0; i < np; ++i) {
        const u64 q = R<u64>(obj + 0x260) + 16ull * static_cast<u32>(i);
        const float nx = R<float>(q), ny = R<float>(q + 4), nz = R<float>(q + 8);
        const float w0 = (ny * M(0x1a0) + nx * M(0x190)) + nz * M(0x1b0);
        const float w1 = (ny * M(0x1a4) + nx * M(0x194)) + nz * M(0x1b4);
        const float w2 = (ny * M(0x1a8) + nx * M(0x198)) + nz * M(0x1b8);
        const float d = R<float>(q + 12) - ((w1 * M(0x1c4) + w0 * M(0x1c0)) + w2 * M(0x1c8));
        const float s = ((w1 * R<float>(eye + 4) + w0 * R<float>(eye)) + w2 * R<float>(eye + 8)) + d * R<float>(eye + 12);
        if (s > 0.0f) {
            const u64 p = Push16(rec, 0x10, true);
            W<float>(p, w0);
            W<float>(p + 4, w1);
            W<float>(p + 8, w2);
            W<float>(p + 12, d);
        }
        facing[static_cast<u32>(i)] = s;
    }
    if (R<u32>(rec + 8) == 0) {
        if (main) {
            W<u32>(obj + 0x2ac, 0xbf800000u);
        }
        return 0;
    }
    float spread = R<float>(Global(0x024f198c));
    float first[3] = {0.0f, 0.0f, 0.0f};
    const u32 ne = R<u32>(obj + 0x298);
    for (u32 e = 0; e != ne; ++e) {
        const u64 edge = R<u64>(obj + 0x290) + 16 * static_cast<s64>(static_cast<s32>(e));
        const auto face_facing = [&](s32 face) {
            return face < 0 ? -1.0f : facing[R<u32>(R<u64>(obj + 0x278) + 16 * static_cast<s64>(face) + 12)];
        };
        const float fa = face_facing(R<s32>(edge + 8));
        const float fb = face_facing(R<s32>(edge + 12));
        if (fb * fa > 0.0f) {
            continue;
        }
        const bool flip = !(fb < 0.0f) && !std::isnan(fb);
        const u64 vs = R<u64>(obj + 0x248);
        const u64 A = vs + 16 * static_cast<s64>(R<s32>(flip ? edge + 4 : edge));
        const u64 B = vs + 16 * static_cast<s64>(R<s32>(flip ? edge : edge + 4));
        const float ax = R<float>(A), ay = R<float>(A + 4), az = R<float>(A + 8);
        const float bx = R<float>(B), by = R<float>(B + 4), bz = R<float>(B + 8);
        const float a0 = (M(0x1a0) * ay + M(0x190) * ax) + M(0x1b0) * az;
        const float wa0 = a0 + M(0x1c0);
        const float a1 = (M(0x1a4) * ay + M(0x194) * ax) + M(0x1b4) * az;
        const float a2 = (M(0x1a8) * ay + M(0x198) * ax) + M(0x1b8) * az;
        const float b0 = (by * M(0x1a0) + bx * M(0x190)) + bz * M(0x1b0);
        const float wa1 = a1 + M(0x1c4);
        const float b1 = (by * M(0x1a4) + bx * M(0x194)) + bz * M(0x1b4);
        const float wa2 = a2 + M(0x1c8);
        const float b2 = (by * M(0x1a8) + bx * M(0x198)) + bz * M(0x1b8);
        const float e0 = b0 - a0, e1 = b1 - a1, e2 = b2 - a2;
        const float v1 = R<float>(eye + 4) - wa1, v2 = R<float>(eye + 8) - wa2, v0 = R<float>(eye) - wa0;
        const float n0 = e2 * v1 - v2 * e1;
        const float n1 = e1 * v0 - e0 * v1;
        const float n2 = v2 * e0 - e2 * v0;
        const float len2 = (n0 * n0 + n1 * n1) + n2 * n2;
        const float r = Rsqrt(len2);
        const float s = ((r * r) * len2 + -3.0f) * (r * -0.5f);
        const float px = s * n0, py = s * n2, pz = s * n1;
        const float d = pz * wa2 + (py * wa1 + px * wa0);
        const u64 p = Push16(rec, 0x10, true);
        W<float>(p, px);
        W<float>(p + 4, py);
        W<float>(p + 8, pz);
        W<float>(p + 12, -d);
        const float dx = ((wa0 + M(0x1c0)) + b0) * 0.5f - R<float>(eye);
        const float dz = ((wa2 + M(0x1c8)) + b2) * 0.5f - R<float>(eye + 8);
        const float dy = ((wa1 + M(0x1c4)) + b1) * 0.5f - R<float>(eye + 4);
        const float l2 = (dx * dx + dz * dz) + dy * dy;
        const float rl = Rsqrt(l2);
        const float len = l2 == 0.0f ? 0.0f : ((rl * rl) * l2 + -3.0f) * ((rl * -0.5f) * l2);
        const bool tiny = !(len >= R<float>(Global(0x024f1988)));
        const __m128 x = tiny ? _mm_set1_ps(1.0f) : _mm_set1_ps(len);
        const __m128 rc = _mm_rcp_ps(x);
        const __m128 k = _mm_add_ps(rc, _mm_mul_ps(rc, _mm_sub_ps(_mm_set1_ps(1.0f), _mm_mul_ps(x, rc))));
        alignas(16) float dir[4];
        _mm_store_ps(dir, _mm_mul_ps(_mm_setr_ps(dx, dy, dz, 1.0f), k));
        const float cx = tiny ? 0.0f : dir[0], cy = tiny ? 0.0f : dir[1], cz = tiny ? 0.0f : dir[2];
        if (spread > 1.0f) {
            first[0] = cx;
            first[1] = cy;
            first[2] = cz;
            spread = 1.0f;
        } else {
            const float dot = (cz * first[2] + cx * first[0]) + cy * first[1];
            spread = MaxSS(0.0f, dot) * spread;
        }
    }
    if (main) {
        W<float>(obj + 0x2ac, spread <= scale ? 1.0f : 0.0f);
    }
    return !(spread > scale) ? 1 : 0;
}

/// The volume builder: ours, or the engine's with TLG_SCENE_CULL_OFF=volume; TLG_SCENE_CULL_VERIFY=volume runs the engine's first on a
/// copy of the occluder (its mesh data made again) into a scratch plane set and compares the result, the planes, obj + 0x2ac and the
/// mesh data.
u32 VolumeCall(float scale, u64 obj, u64 eye, u64 rec, bool main) {
    if (Off("volume")) {
        return BuildVolume(scale, obj, eye, rec, main);
    }
    if (!Verify("volume")) {
        return VolumeOurs(scale, obj, eye, rec, main);
    }
    volume_verify_runs.fetch_add(1, std::memory_order_relaxed);
    alignas(16) u8 copy[0x2b0];
    std::memcpy(copy, reinterpret_cast<const void*>(obj), sizeof(copy));
    const u64 c = reinterpret_cast<u64>(copy);
    W<u32>(c + 0x240, 0);
    for (const u32 at : {0x248u, 0x260u, 0x278u, 0x290u}) {
        W<u64>(c + at, 0);
        W<u32>(c + at + 8, 0);
        W<u32>(c + at + 0xc, 0);
    }
    alignas(16) u8 scratch[0x20] = {};
    const u64 sr = reinterpret_cast<u64>(scratch);
    W<u32>(sr + 0x10, R<u32>(rec + 0x10));
    const u32 engine = BuildVolume(scale, c, eye, sr, main);
    const u32 ours = VolumeOurs(scale, obj, eye, rec, main);
    u32 diffs = 0;
    const auto kind = [&](u32 k) {
        volume_diff_kind[k].fetch_add(1, std::memory_order_relaxed);
        ++diffs;
    };
    if (engine != ours) {
        kind(0);
    }
    if (R<u32>(sr + 8) != R<u32>(rec + 8) ||
        std::memcmp(reinterpret_cast<const void*>(R<u64>(sr)), reinterpret_cast<const void*>(R<u64>(rec)), 16ull * R<u32>(rec + 8)) != 0) {
        kind(1);
    }
    if (R<u32>(c + 0x2ac) != R<u32>(obj + 0x2ac)) {
        kind(2);
    }
    for (const u32 at : {0x248u, 0x260u, 0x278u, 0x290u}) {
        if (R<u32>(c + at + 8) != R<u32>(obj + at + 8) ||
            std::memcmp(reinterpret_cast<const void*>(R<u64>(c + at)), reinterpret_cast<const void*>(R<u64>(obj + at)), 16ull * R<u32>(obj + at + 8)) != 0) {
            kind(at == 0x248 ? 3 : at == 0x260 ? 4 : 5);
        }
        FreeBlock(R<u64>(c + at));
    }
    FreeBlock(R<u64>(sr));
    if (diffs != 0) {
        volume_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
    return ours;
}

/// 0x01e70d00: the world's camera settings for the frame: the current instance becomes the previous (world + 0x2f8), a fresh instance
/// of the settings resource (world + 0x2e0; its class + 0x2c bit 1 = none) becomes current (+ 0x2f0); without a previous one both match.
void CameraSettings(u64 world) {
    if (Off("settings")) {
        CallA(0x01e70d00, world);
        return;
    }
    SwapRef(world + 0x2f8, R<u64>(world + 0x2f0));
    u64 fresh = 0;
    if (const u64 d = R<u64>(world + 0x2e0); d != 0) {
        const u64 cls = R<u64>(d + 0x18);
        if ((R<u8>(cls + 0x2c) & 2) == 0) {
            const u32 id = std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(0x069ae924))).fetch_add(1) + 1;
            fresh = CallA(0x01d8a050, cls, u64{1}, d, u64{id});
        }
    }
    SwapRef(world + 0x2f0, fresh);
    if (R<u64>(world + 0x2f8) == 0) {
        SwapRef(world + 0x2f8, R<u64>(world + 0x2f0));
    }
}

/// A plane set record (data + 0, count + 8, capacity + 0xc = 6 planes of 16 bytes, allocator + 0x10) emptied and sized for six planes.
void SixPlanes(u64 set) {
    W<u32>(set + 8, 0);
    if (R<u32>(set + 0xc) != 6) {
        W<u32>(set + 0xc, 6);
        W<u64>(set, GrowRaw(R<u64>(set), R<u32>(set + 0x10), 0x60, 0x10));
    }
}
/// Occluder `o` (a scene volume, class 0x069ae950) for view `v`: when its box is in the frustum, a volume record (view + 0x160, used
/// + 0x190; records kept across frames) built by the engine's volume builder; its children of class 0x069afce8 add openings (+ 0x18,
/// counted in view + 0x194).
void Occluder(u64 v, u32 pass, u64 o) {
    const float lo[3] = {R<float>(o + 0x170), R<float>(o + 0x174), R<float>(o + 0x178)};
    const float hi[3] = {R<float>(o + 0x180), R<float>(o + 0x184), R<float>(o + 0x188)};
    if (OutsideAny(v + 0xd0, lo, hi)) {
        return;
    }
    const s32 index = R<s32>(v + 0x190);
    W<u32>(v + 0x190, static_cast<u32>(index) + 1);
    u64 rec;
    if (static_cast<u32>(index) < R<u32>(v + 0x168)) {
        rec = R<u64>(v + 0x160) + 0x38 * static_cast<s64>(index);
    } else {
        const u32 at = R<u32>(v + 0x168);
        const u32 count = at + 1;
        W<u32>(v + 0x168, count);
        if (count > R<u32>(v + 0x16c)) {
            const u32 capacity = GrowTo(count, 0x12492);
            W<u32>(v + 0x16c, capacity);
            W<u64>(v + 0x160, Grow(R<u64>(v + 0x160), R<u32>(v + 0x170), u64{capacity} * 0x38, 8));
        }
        rec = R<u64>(v + 0x160) + 0x38ull * at;
        Zero(rec, 0x10);
        W<u32>(rec + 0x10, ThreadAllocatorIndex());
        W<u32>(rec + 0x14, 0);
        Zero(rec + 0x18, 0x10);
        W<u32>(rec + 0x28, ThreadAllocatorIndex());
        W<u32>(rec + 0x2c, 0);
    }
    SixPlanes(rec);
    for (u32 k = 0; k < R<u32>(rec + 0x20); ++k) {
        FreeBlock(R<u64>(R<u64>(rec + 0x18) + 0x20ull * k));
    }
    W<u32>(rec + 0x20, 0);
    W<u64>(rec + 0x30, o);
    if (VolumeCall(R<float>(Global(0x024f1b30)), o, v + 0x150, rec, pass == 0) == 0) {
        W<u32>(v + 0x190, R<u32>(v + 0x190) - 1);
        return;
    }
    volumes_built.fetch_add(1, std::memory_order_relaxed);
    // Its children, held while the world read lock is taken, then each opening built.
    std::vector<u64> kids;
    WorldReadLock(R<u64>(R<u64>(Global(App)) + 0x108));
    {
        const u32 n = R<u32>(o + 0x48);
        const u64 data = R<u64>(o + 0x40);
        kids.reserve(n);
        for (u32 i = 0; i < n; ++i) {
            const u64 c = R<u64>(data + 8ull * i);
            kids.push_back(c);
            AddRef(c);
        }
    }
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
    for (const u64 c : kids) {
        if (c == 0) {
            continue;
        }
        AddRef(c);
        if (IsClass(c, 0x069afce8)) {
            const u32 at = R<u32>(rec + 0x20);
            const u32 count = at + 1;
            W<u32>(rec + 0x20, count);
            if (count > R<u32>(rec + 0x24)) {
                const u32 capacity = GrowTo(count, 0x20000);
                W<u32>(rec + 0x24, capacity);
                W<u64>(rec + 0x18, Grow(R<u64>(rec + 0x18), R<u32>(rec + 0x28), u64{capacity} << 5, 8));
            }
            const u64 sub = R<u64>(rec + 0x18) + 0x20ull * at;
            Zero(sub, 0x10);
            W<u32>(sub + 0x10, ThreadAllocatorIndex());
            W<u32>(sub + 0x14, 0);
            SixPlanes(sub);
            W<u64>(sub + 0x18, c);
            if (VolumeCall(R<float>(Global(0x024f1b34)), c, v + 0x150, sub, pass == 0) != 0) {
                W<u32>(v + 0x194, R<u32>(v + 0x194) + 1);
                subvolumes_built.fetch_add(1, std::memory_order_relaxed);
            } else if (const u32 now = R<u32>(rec + 0x20); now != 0) {
                for (u32 k = now - 1; k < R<u32>(rec + 0x20); ++k) {
                    FreeBlock(R<u64>(R<u64>(rec + 0x18) + 0x20ull * k));
                }
                W<u32>(rec + 0x20, now - 1);
            }
        }
        Release(c);
    }
    for (u64& c : kids) {
        if (const u64 x = c; x != 0) {
            c = 0;
            Release(x);
        }
    }
}
/// The camera view's lights (scene + 0x70, count + 0x78): live (+ 0x24 bit 0), on (+ 0x240 bit 0 clear, bit 13 set), with a drawable
/// (+ 0x21c); within range (+ 0x370 > 0) of the eye; point (+ 0x23c == 0, radius + 0x258) and spot (1, its camera's + 0x41c) lights by
/// their box against the frustum (unless + 0x24 bit 4); appended to view + 0x198; shadowed ones (+ 0x238 bit 1) noted: spots (up to
/// four, + 0x2f0, count + 0x320), the sun (kind 3, + 0x2e8).
void Lights(u64 p, u64 v) {
    const float big = R<float>(Global(0x024f1b38)), small = R<float>(Global(0x024f1b3c));
    for (u32 i = 0; i < R<u32>(p + 0x78); ++i) {
        const u64 l = R<u64>(R<u64>(p + 0x70) + 8 * static_cast<s64>(static_cast<s32>(i)));
        const u32 f24 = R<u32>(l + 0x24), f240 = R<u32>(l + 0x240);
        if ((f24 & 1) == 0 || (f240 & 1) != 0 || R<u32>(l + 0x21c) == 0 || (f240 & 0x2000) == 0) {
            continue;
        }
        const float range = R<float>(l + 0x370);
        const float px = R<float>(l + 0x120), py = R<float>(l + 0x124), pz = R<float>(l + 0x128);
        if (!(0.0f >= range)) {
            const float dx = px - R<float>(v + 0x150), dy = py - R<float>(v + 0x154), dz = pz - R<float>(v + 0x158);
            if ((dy * dy + dx * dx) + dz * dz >= range * range) {
                continue;
            }
        }
        const u32 kind = R<u32>(l + 0x23c);
        if (kind == 0 || kind == 1) {
            const float r = Abs(kind == 1 ? R<float>(R<u64>(l + 0x398) + 0x41c) : R<float>(l + 0x258));
            const float xl = MinSS(big, px), yl = MinSS(big, py), zl = MinSS(big, pz);
            const float xh = MaxSS(small, px), yh = MaxSS(small, py), zh = MaxSS(small, pz);
            const float xl1 = MinSS(xl, r + xh), yl1 = MinSS(yl, r + yh), zl1 = MinSS(zl, r + zh);
            const float xh1 = MaxSS(xh, r + xh), yh1 = MaxSS(yh, r + yh), zh1 = MaxSS(zh, r + zh);
            const float lo[3] = {MinSS(xl1, xl1 - r), MinSS(yl1, yl1 - r), MinSS(zl1, zl1 - r)};
            const float hi[3] = {MaxSS(xh1, xl1 - r), MaxSS(yh1, yl1 - r), MaxSS(zh1, zl1 - r)};
            if ((f24 & 0x10) == 0 && OutsideAny(v + 0xd0, lo, hi)) {
                continue;
            }
        }
        ArrayPush8(v + 0x198, l);
        if (const u64 shadow = R<u64>(l + 0x238); (shadow & 2) != 0) {
            if ((shadow >> 32) == 1) {
                if (const u32 n = R<u32>(v + 0x320); n <= 3) {
                    W<u32>(v + 0x320, n + 1);
                    W<u64>(v + 0x2f0 + 8ull * n, l);
                }
            } else if ((shadow >> 32) == 3) {
                W<u64>(v + 0x2e8, l);
            }
        }
    }
}
/// 0x01e0d720: the cull of view `v` for pass `pass` (0 camera, 1 light, 2 cascade) over the `n` categories at `cats`: occluders first,
/// the lights for the camera pass, then per category the view's list sized for all its objects and the work split in two to four
/// ranges (by objects x (occluders + 1)): all but the last as jobs on the pool, the last here. The jobs count down + 0x5d0 + 4 * j;
/// + 0x624 + 4 * j counts the objects kept.
void SpawnOurs(u64 p, u64 v, u32 pass, u64 cats, u32 n) {
    spawn_runs.fetch_add(1, std::memory_order_relaxed);
    W<u64>(v + 0x190, 0);
    // Part 4194304: no reference pair around a source that is no occluder (the two cancel out; the scene's list holds the object).
    const bool few_refs = Core::NewEngine::Has(Core::NewEngine::Part::Sorts);
    for (u32 i = 0; i < R<u32>(p + 0x2d8); ++i) {
        const u64 o = R<u64>(R<u64>(p + 0x2d0) + 8 * static_cast<s64>(static_cast<s32>(i)));
        if (few_refs && R<u64>(o + 0x18) != R<u64>(Global(0x069ae950))) {
            continue;
        }
        AddRef(o);
        if (R<u64>(o + 0x18) == R<u64>(Global(0x069ae950))) {
            Occluder(v, pass, o);
        }
        Release(o);
    }
    if (pass == 0 && R<u32>(p + 0x78) != 0) {
        Lights(p, v);
    }
    W<u32>(v + 0x6cc, n);
    std::memcpy(reinterpret_cast<void*>(v + 0x678), reinterpret_cast<const void*>(cats), 4ull * n);
    for (u32 j = 0; j < n; ++j) {
        const s32 cat = R<s32>(cats + 4ull * j);
        const u32 count = R<u32>(p + 0x90 + 0x18 * static_cast<s64>(cat));
        if (count == 0) {
            W<u32>(v + 0x5d0 + 4ull * j, 0);
            W<u32>(v + 0x624 + 4ull * j, 0);
            continue;
        }
        const u64 list = v + 0x1b0 + 0x18 * static_cast<s64>(cat);
        W<u32>(list + 8, 0);
        if (R<u32>(list + 0xc) != count) {
            W<u32>(list + 0xc, count);
            W<u64>(list, Grow(R<u64>(list), R<u32>(list + 0x10), u64{count} << 4, 8));
        }
        W<u32>(list + 8, count);
        alignas(16) u8 job[0x58] = {};
        const u64 J = reinterpret_cast<u64>(job);
        W<u64>(J, Global(0x026ec300));
        W<u64>(J + 0x10, Global(0x01e0d160)); // the engine's member function slot (its trampoline calls it); ours ignores it
        W<u64>(J + 0x20, p);
        W<u64>(J + 0x28, v);
        W<u64>(J + 0x30, p + 0x88 + 0x18 * static_cast<s64>(cat));
        W<u32>(J + 0x40, pass);
        W<s32>(J + 0x44, cat);
        W<u64>(J + 0x48, v + 0x624 + 4ull * j);
        W<u64>(J + 0x50, v + 0x5d0 + 4ull * j);
        const u32 total = (R<u32>(v + 0x190) + 1) * count;
        u32 ranges = total >> 7;
        ranges = ranges >= 4 ? 4 : ranges;
        ranges = total < 0x100 ? 2 : ranges;
        const u32 per = count / ranges;
        W<u32>(v + 0x5d0 + 4ull * j, ranges);
        W<u32>(v + 0x624 + 4ull * j, 0);
        s32 start = 0;
        W<s32>(J + 0x38, start);
        for (u32 k = ranges - 1; ranges >= 2 && k != 0; --k) {
            W<s32>(J + 0x3c, start + static_cast<s32>(per) - 1);
            Job(reinterpret_cast<u64>(&CullJob), 0x10, 0x026ec300, [J](u64 jb) { Copy(jb + 0x40, J + 0x10, 0x48); });
            jobs_queued.fetch_add(1, std::memory_order_relaxed);
            start += static_cast<s32>(per);
            W<s32>(J + 0x38, start);
        }
        W<s32>(J + 0x3c, static_cast<s32>(count) - 1);
        CullRange(p, J);
    }
}

// The same-frame check (TLG_SCENE_CULL_VERIFY=spawn): the engine's 0x01e0d720 runs first on a copy of the view with its own arrays, its
// jobs are waited for and the objects' + 0x188 words it may change are put back; then ours runs on the view and is waited for; volumes,
// lights, shadowed lights, job fields and each category list (as a set of {object, key}) are compared; the copy's arrays are freed.
u64 CloneArray(u64 src, u64 elem) {
    const u32 n = R<u32>(src + 8);
    if (n == 0) {
        return 0;
    }
    const u64 data = Grow(0, R<u32>(src + 0x10), u64{n} * elem, 8);
    Copy(data, R<u64>(src), u64{n} * elem);
    return data;
}
void WaitJobs(u64 v, u32 n) {
    for (u32 j = 0; j < n; ++j) {
        u32 tries = 0;
        while (std::atomic_ref<u32>(*reinterpret_cast<u32*>(v + 0x5d0 + 4ull * j)).load(std::memory_order_acquire) != 0) {
            Backoff(tries);
        }
    }
}
/// The objects of the categories whose + 0x188 a cull may clear (skinned): refreshed first (0x01e2b500 runs once a frame, so the
/// engine's and our later calls see the same bounds), their words saved.
std::vector<std::pair<u64, u32>> SaveForced(u64 p, u32 pass, u64 cats, u32 n) {
    std::vector<std::pair<u64, u32>> saved;
    for (u32 j = 0; j < n; ++j) {
        const s32 cat = R<s32>(cats + 4ull * j);
        const u64 src = p + 0x88 + 0x18 * static_cast<s64>(cat);
        for (u32 i = 0; i < R<u32>(src + 8); ++i) {
            const u64 o = R<u64>(R<u64>(src) + 8ull * i);
            const u64 state = R<u64>(o + 0x30);
            const u32 f = R<u32>(o + 0x38);
            const u64 d = R<u64>(o + 0x28);
            if (static_cast<u32>(state) == 0 || (f & 0x101) != 0 || d == 0 || R<u32>(d + 0x21c) == 0 || (state >> 32) != 1 ||
                (R<u8>(d + 0x24) & 0x10) != 0 || R<u32>(o + 0x18c) == 0) {
                continue;
            }
            if ((pass == 2 && (f & 0x109200) != 0) || (pass == 1 && (f & 0x101200) != 0) || (pass == 0 && (f & 0x400) != 0)) {
                continue;
            }
            SkinBounds(o);
            saved.emplace_back(o, R<u32>(o + 0x188));
        }
    }
    return saved;
}
void SpawnChecked(u64 p, u64 v, u32 pass, u64 cats, u32 n) {
    if (Off("spawn")) {
        CallA(SpawnCullJobs, p, v, u64{pass}, cats, u64{n});
        return;
    }
    if (!Verify("spawn")) {
        SpawnOurs(p, v, pass, cats, n);
        return;
    }
    spawn_verify_runs.fetch_add(1, std::memory_order_relaxed);
    const auto saved = SaveForced(p, pass, cats, n);
    alignas(64) static thread_local u8 copy[0x6e0];
    const u64 c = reinterpret_cast<u64>(copy);
    std::memcpy(copy, reinterpret_cast<const void*>(v), 0x6e0);
    W<u64>(c + 0x160, 0);
    W<u32>(c + 0x168, 0);
    W<u32>(c + 0x16c, 0);
    W<u64>(c + 0x198, CloneArray(v + 0x198, 8));
    W<u32>(c + 0x1a4, R<u32>(v + 0x1a0));
    for (u32 i = 0; i < 13; ++i) {
        const u64 l = c + 0x1b0 + 0x18 * i;
        W<u64>(l, 0);
        W<u32>(l + 8, 0);
        W<u32>(l + 0xc, 0);
    }
    CallA(SpawnCullJobs, p, c, u64{pass}, cats, u64{n});
    WaitJobs(c, n);
    for (const auto& [o, word] : saved) {
        W<u32>(o + 0x188, word);
    }
    SpawnOurs(p, v, pass, cats, n);
    WaitJobs(v, n);
    // Compare.
    u32 diffs = 0;
    const auto kind = [&](u32 k) {
        spawn_diff_kind[k].fetch_add(1, std::memory_order_relaxed);
        ++diffs;
    };
    if (R<u64>(c + 0x190) != R<u64>(v + 0x190)) {
        kind(0);
    }
    for (u32 r = 0; r < R<u32>(v + 0x190) && r < R<u32>(c + 0x190); ++r) {
        const u64 a = R<u64>(c + 0x160) + 0x38ull * r, b = R<u64>(v + 0x160) + 0x38ull * r;
        if (R<u32>(a + 8) != R<u32>(b + 8) || std::memcmp(reinterpret_cast<const void*>(R<u64>(a)), reinterpret_cast<const void*>(R<u64>(b)), 16ull * R<u32>(a + 8)) != 0 ||
            R<u64>(a + 0x30) != R<u64>(b + 0x30) || R<u32>(a + 0x20) != R<u32>(b + 0x20)) {
            kind(1);
            continue;
        }
        for (u32 s = 0; s < R<u32>(a + 0x20); ++s) {
            const u64 sa = R<u64>(a + 0x18) + 0x20ull * s, sb = R<u64>(b + 0x18) + 0x20ull * s;
            if (R<u32>(sa + 8) != R<u32>(sb + 8) || R<u64>(sa + 0x18) != R<u64>(sb + 0x18) ||
                std::memcmp(reinterpret_cast<const void*>(R<u64>(sa)), reinterpret_cast<const void*>(R<u64>(sb)), 16ull * R<u32>(sa + 8)) != 0) {
                kind(1);
            }
        }
    }
    if (R<u32>(c + 0x1a0) != R<u32>(v + 0x1a0) ||
        std::memcmp(reinterpret_cast<const void*>(R<u64>(c + 0x198)), reinterpret_cast<const void*>(R<u64>(v + 0x198)), 8ull * R<u32>(v + 0x1a0)) != 0) {
        kind(2);
    }
    if (std::memcmp(copy + 0x2e8, reinterpret_cast<const void*>(v + 0x2e8), 0x28) != 0 || R<u32>(c + 0x320) != R<u32>(v + 0x320)) {
        kind(3);
    }
    if (std::memcmp(copy + 0x5d0, reinterpret_cast<const void*>(v + 0x5d0), 0x100) != 0 || R<u32>(c + 0x6cc) != R<u32>(v + 0x6cc)) {
        kind(4);
    }
    for (u32 j = 0; j < n; ++j) {
        const s32 cat = R<s32>(cats + 4ull * j);
        const u64 la = c + 0x1b0 + 0x18 * static_cast<s64>(cat), lb = v + 0x1b0 + 0x18 * static_cast<s64>(cat);
        const u32 seen = R<u32>(v + 0x624 + 4ull * j);
        if (R<u32>(la + 8) != R<u32>(lb + 8) || R<u32>(c + 0x624 + 4ull * j) != seen) {
            kind(5);
            continue;
        }
        std::vector<std::pair<u64, u32>> ea, eb;
        for (u32 i = 0; i < seen; ++i) {
            ea.emplace_back(R<u64>(R<u64>(la) + 16ull * i), R<u32>(R<u64>(la) + 16ull * i + 8));
            eb.emplace_back(R<u64>(R<u64>(lb) + 16ull * i), R<u32>(R<u64>(lb) + 16ull * i + 8));
        }
        std::sort(ea.begin(), ea.end());
        std::sort(eb.begin(), eb.end());
        if (ea != eb) {
            kind(6);
        }
    }
    if (diffs != 0) {
        spawn_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
    // Free the copy's arrays.
    for (u32 r = 0; r < R<u32>(c + 0x168); ++r) {
        const u64 a = R<u64>(c + 0x160) + 0x38ull * r;
        for (u32 s = 0; s < R<u32>(a + 0x20); ++s) {
            FreeBlock(R<u64>(R<u64>(a + 0x18) + 0x20ull * s));
        }
        FreeBlock(R<u64>(a + 0x18));
        FreeBlock(R<u64>(a));
    }
    FreeBlock(R<u64>(c + 0x160));
    FreeBlock(R<u64>(c + 0x198));
    for (u32 i = 0; i < 13; ++i) {
        FreeBlock(R<u64>(c + 0x1b0 + 0x18 * i));
    }
}

/// 0x01e0ea90 with mode 0 (all our calls): the light view culled by jobs (pass 1, category list 0x025de0bc), kind 1; the scene's and
/// the view's 13 list counts added to the statistics record.
void InlineCull(u64 p, u64 w, u64 stat) {
    if (Off("inline")) {
        CallA(CullInline, p, w, u64{0}, stat);
        return;
    }
    SpawnCall(p, w, 1, 0x025de0bc, 1);
    W<u32>(w + 0x6d0, 1);
    if (stat != 0) {
        u32 scene = R<u32>(stat + 4), view = R<u32>(stat);
        for (u32 i = 0; i < 13; ++i) {
            scene += R<u32>(p + 0x90 + 0x18 * i);
            view += R<u32>(w + 0x1b8 + 0x18 * i);
        }
        W<u32>(stat + 4, scene);
        W<u32>(stat, view);
    }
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
        InlineCull(p, w, stat);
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
        InlineCull(p, w, stat);
        W<u8>(light + 0x241, R<u8>(light + 0x241) | 8);
    }
    cached_views.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a3_cached_light_shadow", "cached light shadow view for light {:#x}", light);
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
    SpawnCall(p, m, 1, 0x025de0bc, 1);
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
    CascadeSetup(env, R<u64>(v0 + 0x140), sun, o);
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
        PlanesCall(w + 0xd0, w + 0x10);
        ArrayPush8(w + 0x198, sun);
        const bool draw = (c > 1 || R<u32>(o + 0x240) != 0) && (c != 2 || R<u32>(o + 0x24c) != 0) && (c != 3 || R<u32>(o + 0x250) != 0) &&
                          (c != 2 || R<u64>(o + 0x258) == 0) && (c != 3 || R<u64>(o + 0x260) == 0) &&
                          (c != 0 || R<float>(o + 0x200) > R<float>(Global(0x024f1b58)));
        if (draw) {
            cascades_culled.fetch_add(1, std::memory_order_relaxed);
            ShareFrustum(p, c + 5, w + 0xd0);
            Copy(p + 0x1bf20 + 0x40ull * (c + 1), w + 0x50, 0x40);
            SpawnCall(p, w, 2, 0x025de0c0, 1);
            W<u32>(w + 0x6d0, 3);
        }
    }
}

void SpawnCall(u64 p, u64 v, u32 pass, u64 cats, u32 n) {
    SpawnChecked(p, v, pass, Global(cats), n);
    const u32 k = pass < 3 ? pass : 2;
    c_spawn[k].fetch_add(1, std::memory_order_relaxed);
    c_sources[k].fetch_add(R<u32>(p + 0x2d8), std::memory_order_relaxed);
    c_volumes[k].fetch_add(R<u32>(v + 0x190), std::memory_order_relaxed);
    c_subvolumes[k].fetch_add(R<u32>(v + 0x194), std::memory_order_relaxed);
    c_lights[k].fetch_add(R<u32>(v + 0x1a0), std::memory_order_relaxed);
    for (u32 i = 0; i < n; ++i) {
        c_objects[k].fetch_add(R<u32>(p + 0x90 + 0x18ull * R<s32>(Global(cats) + 4ull * i)), std::memory_order_relaxed);
    }
}

/// A draw list sorted by the C library qsort with the engine's order (ours, or its comparator with TLG_SCENE_CULL_OFF=sort).
void Sort(u64 base, u32 n, u64 compare) {
    sorts.fetch_add(1, std::memory_order_relaxed);
    u64 order = Global(compare);
    if (!Off("sort")) {
        order = compare == 0x01e0d0a0   ? reinterpret_cast<u64>(&ByPriority)
                : compare == 0x01e0d0c0 ? reinterpret_cast<u64>(&ByMaterialName)
                : compare == 0x01e0d0f0 ? reinterpret_cast<u64>(&NearFirst)
                                        : reinterpret_cast<u64>(&FarFirst);
    }
    CallA(Qsort, base, u64{n}, u64{16}, order);
}

// ===== the draw lists sorted side by side (new engine part 4194304) =====
// The frame sorts a handful of lists with the C library's qsort, one after another, about a quarter of this task. The camera view's lists
// are complete long before the light views are built, so a free worker takes them as soon as their cull jobs are done; the others are
// sorted at the same time at the end, the longest first. Same qsort, same comparisons (they never say "equal"), same input: same bytes.
namespace Workers = Core::NewEngine::Workers;
std::atomic<bool> sorts_check{false};
std::atomic<u64> apart_pictures{0}, apart_lists{0}, apart_entries{0}, apart_longest{0}, apart_sort_ns{0}, apart_longest_ns{0},
    camera_by_helper{0}, camera_by_caller{0}, camera_wait_ns{0}, lists_checked{0}, lists_different{0};

struct ListSort {
    u64 base = 0;
    u32 n = 0;
    u64 compare = 0;
    std::vector<u8> input{}; ///< only with the check: the list as it was before
};

/// Waits for the view's cull jobs (pending counters + 0x5d0); a list keeps at most what its job saw (+ 0x624) for the category it filled
/// (+ 0x678).
void FinishView(u64 w) {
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
}

/// The lists of view `w` to sort and their orders, by the view's kind (+ 0x6d0): 1 extra camera / light, 2 the camera view (front to back
/// for the first camera view unless the render world asks otherwise, plus its six material lists), 3 cascade.
template <class F>
void ListsOf(u64 p, u64 w, F&& list) {
    const u32 kind = R<u32>(w + 0x6d0);
    if (kind == 1 || kind == 2) {
        const u64 settings = R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2e0);
        if (R<u32>(settings + 0x308) == 0 && R<u64>(p + 0x1bb28) == w) {
            list(R<u64>(w + 0x1b0), R<u32>(w + 0x1b8), u64{0x01e0d0c0});
        } else if (R<u32>(w + 0x1b8) >= 2) {
            list(R<u64>(w + 0x1b0), R<u32>(w + 0x1b8), u64{0x01e0d0f0});
        }
        if (kind == 2) {
            for (u32 k = 0; k < 6; ++k) {
                const u64 l = w + 0x240 + 0x18 * k;
                if (R<u32>(l + 8) >= 2) {
                    list(R<u64>(l), R<u32>(l + 8), u64{0x01e0d110});
                }
            }
        }
    } else if (kind == 3 && R<u32>(w + 0x1b8) >= 2) {
        list(R<u64>(w + 0x1b0), R<u32>(w + 0x1b8), u64{0x01e0d0a0});
    }
}

void SortOne(ListSort& s) {
    if (s.n >= 2 && sorts_check.load(std::memory_order_relaxed)) {
        const u8* at = reinterpret_cast<const u8*>(s.base);
        s.input.assign(at, at + 16ull * s.n);
    }
    const u64 from = Workers::Clock();
    Sort(s.base, s.n, s.compare);
    const u64 ns = Workers::Clock() - from;
    apart_sort_ns.fetch_add(ns, std::memory_order_relaxed);
    apart_lists.fetch_add(1, std::memory_order_relaxed);
    apart_entries.fetch_add(s.n, std::memory_order_relaxed);
}

/// The check: the saved input sorted again, on this thread and by itself, gives the same bytes as the list has now.
void CheckOne(ListSort& s) {
    if (s.input.empty()) {
        return;
    }
    Sort(reinterpret_cast<u64>(s.input.data()), s.n, s.compare);
    lists_checked.fetch_add(1, std::memory_order_relaxed);
    if (std::memcmp(s.input.data(), reinterpret_cast<const void*>(s.base), s.input.size()) != 0) {
        lists_different.fetch_add(1, std::memory_order_relaxed);
    }
}

/// The camera view's lists as one piece of work. A worker waits for the view's cull jobs without claiming the piece, for a short time
/// only (it must not sit on a job nobody else takes); this thread claims it at the end when no worker did.
struct CameraSort : Workers::Work {
    u64 p = 0, v = 0;
    std::atomic<u32> state{0}; ///< 0 open, 1 taken, 2 sorted
    std::atomic<u32> users{2}; ///< the queue and the frame
    ListSort lists[7];
    u32 count = 0;
    void SortAll() {
        FinishView(v);
        ListsOf(p, v, [this](u64 base, u32 n, u64 compare) {
            lists[count] = {base, n, compare};
            SortOne(lists[count++]);
        });
    }
    void Leave() {
        if (users.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }
    static void Run(Workers::Work* work) {
        auto* s = static_cast<CameraSort*>(work);
        const u64 end = Workers::Clock() + 300'000;
        const u32 jobs = s->state.load(std::memory_order_acquire) == 0 ? R<u32>(s->v + 0x6cc) : 0;
        for (u32 j = 0; j < jobs; ++j) {
            while (std::atomic_ref<u32>(*reinterpret_cast<u32*>(s->v + 0x5d0 + 4ull * j)).load(std::memory_order_acquire) != 0) {
                if (s->state.load(std::memory_order_relaxed) != 0 || Workers::Clock() > end) {
                    s->Leave();
                    return;
                }
                _mm_pause();
            }
        }
        u32 open = 0;
        if (s->state.compare_exchange_strong(open, 1)) {
            s->SortAll();
            s->state.store(2, std::memory_order_release);
        }
        s->Leave();
    }
};

/// All lists of the frame's views, `camera` (may be null) already handed out.
void SortViewsApart(u64 p, CameraSort* camera) {
    static thread_local std::vector<ListSort> lists;
    lists.clear();
    bool camera_elsewhere = false;
    for (u32 vi = 0; vi < R<u32>(p + 0x1bb20); ++vi) {
        const u64 w = p + ViewBase + ViewStride * vi;
        if (camera != nullptr && w == camera->v) {
            u32 open = 0;
            if (!camera->state.compare_exchange_strong(open, 1)) {
                camera_elsewhere = true; // (a worker has it)
                continue;
            }
            camera_by_caller.fetch_add(1, std::memory_order_relaxed);
        }
        FinishView(w);
        ListsOf(p, w, [](u64 base, u32 n, u64 compare) { lists.push_back({base, n, compare}); });
    }
    std::stable_sort(lists.begin(), lists.end(), [](const ListSort& a, const ListSort& b) { return a.n > b.n; });
    const u32 count = static_cast<u32>(lists.size());
    if (count != 0) {
        apart_longest.fetch_add(lists[0].n, std::memory_order_relaxed);
        // (the helpers have no list of their own: the caller's, by its address)
        ListSort* all = lists.data();
        const u64 from = Workers::Clock();
        Workers::Each(count, [all](u32 i) { SortOne(all[i]); }, count - 1);
        apart_longest_ns.fetch_add(Workers::Clock() - from, std::memory_order_relaxed);
    }
    if (camera_elsewhere) {
        const u64 from = Workers::Clock();
        for (u32 tries = 0; camera->state.load(std::memory_order_acquire) != 2;) {
            Backoff(tries);
        }
        camera_wait_ns.fetch_add(Workers::Clock() - from, std::memory_order_relaxed);
        camera_by_helper.fetch_add(1, std::memory_order_relaxed);
    }
    for (ListSort& s : lists) {
        CheckOne(s);
        s.input.clear();
    }
    if (camera != nullptr) {
        for (u32 i = 0; i < camera->count; ++i) {
            CheckOne(camera->lists[i]);
        }
        camera->Leave();
    }
    apart_pictures.fetch_add(1, std::memory_order_relaxed);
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
    CameraSettings(world);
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
    SpawnCall(p, v, 0, 0x025de090, 10);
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
    // Part 4194304: the camera view's lists go to a free worker now (nothing below reads them; the counts above are read before).
    const bool apart = Core::NewEngine::Has(Core::NewEngine::Part::Sorts) && Workers::Open();
    CameraSort* camera_sort = nullptr;
    if (apart) {
        camera_sort = new CameraSort;
        camera_sort->run = &CameraSort::Run, camera_sort->task = Workers::CurrentTask();
        camera_sort->p = p, camera_sort->v = v;
        Workers::Put(camera_sort);
    }

    // Extra camera views (scene + 0x28, count + 0x30; the item's flags + 0xa0: bit 1 off, bit 2 = no shadows): one category, culled by
    // jobs; they share the camera snapshot.
    for (u32 i = 0; i < R<u32>(p + 0x30); ++i) {
        const u64 item = R<u64>(R<u64>(p + 0x28) + 8ull * i);
        if ((R<u8>(item + 0xa0) & 2) != 0) {
            continue;
        }
        extra_views.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a3_extra_camera_view", "extra camera view");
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
        SpawnCall(p, w, 0, 0x025de0b8, 1);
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

    // Wait for every view's cull jobs, then the draw lists are sorted (FinishView, ListsOf).
    if (apart) {
        SortViewsApart(p, camera_sort);
    } else {
        for (u32 vi = 0; vi < R<u32>(p + 0x1bb20); ++vi) {
            const u64 w = p + ViewBase + ViewStride * vi;
            FinishView(w);
            ListsOf(p, w, [](u64 base, u32 n, u64 compare) { Sort(base, n, compare); });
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

u32 ShadowFilterSize(u32 real) {
    const u32 base = shadow_base.load(std::memory_order_relaxed);
    return Core::Vkb::On() && base >= 64 && real > base && !TlgToggle::Disabled2(TlgToggle::ShadowSoftNarrow) ? base : real;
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

void SetSortsCheck(bool on) {
    sorts_check.store(on);
}

nlohmann::json SortsReport() {
    return {{"pictures", apart_pictures.load()},         {"lists", apart_lists.load()},
            {"entries", apart_entries.load()},           {"longest_entries_at_the_end", apart_longest.load()},
            {"sort_ns_all_threads", apart_sort_ns.load()}, {"at_the_end_ns", apart_longest_ns.load()},
            {"camera_by_helper", camera_by_helper.load()}, {"camera_by_caller", camera_by_caller.load()},
            {"camera_wait_ns", camera_wait_ns.load()},   {"checked", lists_checked.load()},
            {"different", lists_different.load()}};
}

nlohmann::json Report() {
    return {{"task_runs", task_runs.load()},         {"body_runs", body_runs.load()},         {"camera_views", camera_views.load()},
            {"extra_views", extra_views.load()},     {"light_views", light_views.load()},     {"cached_views", cached_views.load()},
            {"cascade_views", cascade_views.load()}, {"cascades_culled", cascades_culled.load()}, {"sorts", sorts.load()},
            {"level2", {{"spawn_runs", spawn_runs.load()}, {"jobs_queued", jobs_queued.load()}, {"ranges", ranges_run.load()},
                        {"added", objects_added.load()}, {"volumes", volumes_built.load()}, {"subvolumes", subvolumes_built.load()},
                        {"init_verify", {init_verify_runs.load(), init_verify_diffs.load()}},
                        {"planes_verify", {planes_verify_runs.load(), planes_verify_diffs.load()}},
                        {"spawn_verify", {spawn_verify_runs.load(), spawn_verify_diffs.load()}},
                        {"volume_calls", volume_calls.load()}, {"volume_meshes", volume_meshes.load()},
                        {"skin_runs", skin_runs.load()}, {"skin_done", skin_done.load()},
                        {"cascade_setups", cascade_setup_runs.load()}, {"shadow_map", {{"base", shadow_base.load()}, {"size", shadow_size.load()}, {"writes", shadow_size_writes.load()}, {"stored_shadow_redraws", stored_shadow_redraws.load()}, {"stored_shadow_not_2048", stored_shadow_odd.load()}}}, {"cascade_fixed", {cascade_fixed2.load(), cascade_fixed3.load(), cascade_drops.load()}},
                        {"cascade_verify", {cascade_verify_runs.load(), cascade_verify_diffs.load()}},
                        {"skin_verify", {skin_verify_runs.load(), skin_verify_diffs.load()}},
                        {"volume_verify", {volume_verify_runs.load(), volume_verify_diffs.load()}},
                        {"volume_diff_kinds", {volume_diff_kind[0].load(), volume_diff_kind[1].load(), volume_diff_kind[2].load(),
                                               volume_diff_kind[3].load(), volume_diff_kind[4].load(), volume_diff_kind[5].load()}},
                        {"spawn_diff_kinds", [] {
                             nlohmann::json k = nlohmann::json::array();
                             for (auto& x : spawn_diff_kind) {
                                 k.push_back(x.load());
                             }
                             return k;
                         }()}}},
            {"census", [] {
                 nlohmann::json j = nlohmann::json::array();
                 for (u32 k = 0; k < 3; ++k) {
                     j.push_back({{"spawn", c_spawn[k].load()}, {"sources", c_sources[k].load()}, {"volumes", c_volumes[k].load()},
                                  {"subvolumes", c_subvolumes[k].load()}, {"lights", c_lights[k].load()}, {"objects", c_objects[k].load()}});
                 }
                 return j;
             }()}};
}

} // namespace Core::NativeSceneCull
