// SPDX-License-Identifier: GPL-2.0-or-later
// The frame's scene culling (task SceneCull) done by our code. Written from the engine's code as it stands in the game program
// (asm and decompile side by side, float order traced from the asm; no decompiler output copied).

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>
#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "arico/diag/native_c_path.h"
#include "arico/diag/switch_reader.h"
#include "arico/systems/native_game_time.h"
#include "arico/binding/animation.h"
#include "arico/binding/camera.h"
#include "arico/binding/cascade.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/cull_job.h"
#include "arico/binding/draw_item.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/light.h"
#include "arico/binding/mesh.h"
#include "arico/binding/occluder.h"
#include "arico/binding/render_view.h"
#include "arico/binding/scene.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/scene_views.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/skeleton.h"
#include "arico/binding/view_environment.h"
#include "arico/binding/world.h"
#include "arico/binding/native_guest.h"
#include "arico/frame/native_scene_cull.h"
#include "platform/settings/tlg_settings.h"
#include "base/log.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/workers.h"

namespace Core::NativeSceneCull {
using namespace Core::Binding;
using namespace Core::NativeGuest;
namespace {
std::atomic<u64> task_runs{0}, body_runs{0}, camera_views{0}, extra_views{0}, light_views{0}, cached_views{0}, cascade_views{0},
    cascades_culled{0}, sorts{0};
// Census (A3 level 2 order): per pass, the volume sources (scene + 0x2d8), volumes kept (view + 0x190), sub-volumes (+ 0x194), lights
// gathered (+ 0x1a0), category objects (scene + 0x90 + cat * 0x18).
std::atomic<u64> c_spawn[3], c_sources[3], c_volumes[3], c_subvolumes[3], c_lights[3], c_objects[3];

constexpr u64 ViewBase = offsetof(Scene, views), ViewStride = sizeof(CullView);
/// Engine functions the culling still calls (level 1): view reset, frustum planes from a matrix, cull job split, inline cull, cascade
/// setup, the C library sort, operator new.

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
    if ((R<u64>(e + offsetof(SkySettings, sky_flags)) & 2) != 0) {
        Zero(e + offsetof(SkySettings, offsets), sizeof(SkySettings::offsets));
        return;
    }
    const float rate = R<float>(e + offsetof(SkySettings, rate)) * R<float>(Global(At::Number0_0333333_3)) * NativeGameTime::FrameFactor();
    for (u32 i = 0; i < 8; ++i) {
        const float x = R<float>(e + offsetof(SkySettings, speeds) + 4 * i) * rate + R<float>(e + offsetof(SkySettings, offsets) + 4 * i);
        W<float>(e + offsetof(SkySettings, offsets) + 4 * i, x - std::floor(x));
    }
    for (u32 i = 0; i < 4; ++i) {
        const float x = rate * R<float>(e + offsetof(SkySettings, more_speeds) + 4 * i) + R<float>(e + offsetof(SkySettings, more_offsets) + 4 * i);
        W<float>(e + offsetof(SkySettings, more_offsets) + 4 * i, x - std::floor(x));
    }
}

/// A camera snapshot the views hold (0x210 bytes, vtable CameraSnapshotFunctions, reference count + 8 from 0): the camera's matrices and parameters;
/// with `extra` its four vectors + 0x4c0 / + 0x4d0 / + 0x4e0 / + 0x460 (the camera view), else zeros (light and cascade views).
u64 Snapshot(u64 cam, bool extra) {
    const u64 o = CallA(At::OperatorNew, u64{sizeof(ViewCamera)});
    W<u32>(o + offsetof(ViewCamera, references), 0);
    W<u64>(o, Global(At::CameraSnapshotFunctions));
    Copy(o + offsetof(ViewCamera, world_matrix), cam + offsetof(SceneNode, world_matrix), 0x40);
    Copy(o + offsetof(ViewCamera, view_projection), cam + offsetof(SceneCamera, view_projection), 0x40);
    Copy(o + offsetof(ViewCamera, inverse_view_projection), cam + offsetof(SceneCamera, inverse_view_projection), 0x40);
    Copy(o + offsetof(ViewCamera, projection), cam + offsetof(SceneCamera, projection), 0x40);
    Copy(o + offsetof(ViewCamera, world_to_view[0]), cam + offsetof(SceneCamera, world_to_view[0]), 0x40);
    Copy(o + offsetof(ViewCamera, previous_world_matrix), cam + offsetof(SceneNode, previous_world_matrix), 0x40);
    Copy(o + offsetof(ViewCamera, position), o + offsetof(ViewCamera, world_matrix[12]), 0x10);
    W<u32>(o + offsetof(ViewCamera, near_distance), R<u32>(cam + offsetof(SceneCamera, near_distance)));
    W<u32>(o + offsetof(ViewCamera, far_distance), R<u32>(cam + offsetof(SceneCamera, far_distance)));
    W<u32>(o + offsetof(ViewCamera, lens_words[0]), R<u32>(cam + offsetof(SceneCamera, lens_word)));
    W<u32>(o + offsetof(ViewCamera, lens_words[1]), R<u32>(cam + offsetof(SceneCamera, second_lens_word)));
    W<u32>(o + offsetof(ViewCamera, depth_words), R<u32>(cam + offsetof(SceneCamera, depth_words[0])));
    W<u32>(o + offsetof(ViewCamera, depth_words[1]), R<u32>(cam + offsetof(SceneCamera, depth_words[1])));
    W<u32>(o + offsetof(ViewCamera, near_plane), R<u32>(cam + offsetof(SceneCamera, near_distance)));
    W<u32>(o + offsetof(ViewCamera, far_plane), R<u32>(cam + offsetof(SceneCamera, far_distance)));
    W<u32>(o + offsetof(ViewCamera, field_of_view), R<u32>(cam + offsetof(SceneCamera, field_of_view)));
    if (extra) {
        Copy(o + offsetof(ViewCamera, extra_rows[0]), cam + offsetof(SceneCamera, extra_rows[0]), 0x10);
        Copy(o + offsetof(ViewCamera, extra_rows[4]), cam + offsetof(SceneCamera, extra_rows[4]), 0x10);
        Copy(o + offsetof(ViewCamera, extra_rows[8]), cam + offsetof(SceneCamera, extra_rows[8]), 0x10);
        Copy(o + offsetof(ViewCamera, extra_row[0]), cam + offsetof(SceneCamera, extra_row[0]), 0x10);
    } else {
        Zero(o + offsetof(ViewCamera, extra_rows[0]), 0x40);
    }
    return o;
}

/// The next view slot of the scene (scene + 0x320 + i * 0x6e0, count + 0x1bb20), reset by the engine's view init.
u64 NewView(u64 p) {
    const u32 n = R<u32>(p + offsetof(Scene, view_count));
    W<u32>(p + offsetof(Scene, view_count), n + 1);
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
        Copy(v + offsetof(CullView, frustum_planes), cam + offsetof(SceneCamera, frustum_planes), FrustumPlanesBytes);
    } else {
        PlanesCall(v + offsetof(CullView, frustum_planes), v + offsetof(CullView, view_projection));
    }
}
/// A frustum the scene shares with the frame (bit `slot` of scene + 0x1bbb0, planes at + 0x1bbc0 + slot * 0x60).
void ShareFrustum(u64 p, u32 slot, u64 planes) {
    W<u32>(p + offsetof(Scene, frustums.used_bits), R<u32>(p + offsetof(Scene, frustums.used_bits)) | (1u << (slot & 31)));
    Copy(p + offsetof(Scene, frustums.planes) + FrustumPlanesBytes * slot, planes, FrustumPlanesBytes);
}
/// A zeroed 8-byte record appended to the scene's light statistics array (scene + 0x1bb70: data, count + 8, capacity + 0xc, allocator
/// + 0x10; 4-byte alignment; growth as the engine's arrays); returns the record.
u64 PushStat(u64 a) {
    const u32 index = R<u32>(a + offsetof(GameArray, count));
    const u32 count = index + 1;
    W<u32>(a + offsetof(GameArray, count), count);
    if (count > R<u32>(a + offsetof(GameArray, capacity))) {
        u32 step = (count >> 1) + 1;
        step = step < 0x80000 ? step : 0x80000;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(a + offsetof(GameArray, capacity), capacity);
        const u64 old = R<u64>(a);
        u64 fresh;
        if (old != 0) {
            const u64 alloc = AllocatorAt(AllocatorIndexOf(old));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(alloc, offsetof(AllocatorFunctions, resize)))(alloc, old, u64{capacity} * 8, 4, 1);
        } else {
            const u64 alloc = AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(alloc, offsetof(AllocatorFunctions, allocate)))(alloc, u64{capacity} * 8, 4, 1);
        }
        W<u64>(a, fresh);
    }
    const u64 e = R<u64>(a) + 8ull * index;
    W<u32>(e + offsetof(LightStatistic, scene_count), 0);
    W<u32>(e, 0);
    return e;
}

// ===== level 2: the cull helpers =====
bool Verify(const char* part) {
    static const char* v = Core::Diag::Raw("TLG_SCENE_CULL_VERIFY");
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
        const u64 a = AllocatorOf(old);
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, old, bytes, align, 1);
    }
    const u64 a = AllocatorAt(index);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, align, 1);
}
/// The same for blocks whose owner is read from the header's high word directly (no kind check), as the engine does for plane arrays.
u64 GrowRaw(u64 old, u32 index, u64 bytes, u64 align) {
    if (old != 0) {
        const u64 a = AllocatorAt(AllocatorIndexOf(old));
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, old, bytes, align, 1);
    }
    const u64 a = AllocatorAt(index);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, align, 1);
}
/// The capacity the engine's arrays grow to: count + min(count / 2 + 1, limit), at most 0x1fffffff.
u32 GrowTo(u32 count, u32 limit) {
    u32 step = (count >> 1) + 1;
    step = step < limit ? step : limit;
    const u32 capacity = step + count;
    return capacity < 0x1fffffff ? capacity : 0x1fffffff;
}

/// CullViewInit: a view slot reset for the frame: links and counts zero, the default matrix (CullIdentityMatrix), its camera snapshot dropped, the
/// light and draw list counts zero, no shadowed lights (indices -1), flags and job counters zero.
void ViewInitOurs(u64 v) {
    W<u64>(v, 0);
    Zero(v + offsetof(CullView, first_cascade_view), 0x10);
    W<u32>(v + offsetof(CullView, used_volume_count), 0);
    Zero(v + offsetof(CullView, cascades), offsetof(CullView, view_flags) - offsetof(CullView, cascades));
    Copy(v + offsetof(CullView, view_projection), Global(At::CullIdentityMatrix), 0x40);
    W<u64>(v + offsetof(CullView, render_target), 0);
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(v + offsetof(CullView, camera))).exchange(0));
    for (u32 i = 0; i < 14; ++i) {
        W<u32>(v + offsetof(CullView, lights.count) + sizeof(GameArray) * i, 0);
    }
    W<u32>(v + offsetof(CullView, shadowed_light_count), 0);
    Zero(v + offsetof(CullView, sun), 0x10);
    W<u32>(v + offsetof(CullView, light_view_index[0]), ~0u);
    W<u32>(v + offsetof(CullView, light_view_index[1]), ~0u);
    Zero(v + offsetof(CullView, shadowed_lights[1]), 0x10);
    W<u32>(v + offsetof(CullView, light_view_index[2]), ~0u);
    W<u64>(v + offsetof(CullView, shadowed_lights[3]), 0);
    W<u32>(v + offsetof(CullView, light_view_index[3]), ~0u);
    W<u32>(v + offsetof(CullView, view_flags), 0);
    W<u32>(v + offsetof(CullView, paused_index), ~0u);
    W<u8>(v + offsetof(CullView, kept_shadow_slot), 0xff);
    W<u32>(v + offsetof(CullView, cleared_words[0]), 0);
    W<u32>(v + offsetof(CullView, cleared_words[1]), 0);
    W<u32>(v + offsetof(CullView, cleared_words[2]), 0);
    Zero(v + offsetof(CullView, pending_jobs), offsetof(CullView, view_kind) - offsetof(CullView, pending_jobs));
    W<u32>(v + offsetof(CullView, view_kind), 0);
}
/// The view reset; TLG_SCENE_CULL_VERIFY=init runs the engine's on a copy (no
/// snapshot to drop) and compares the 0x6e0 bytes.
void ViewInitCall(u64 v) {
    if (Verify("init")) {
        alignas(64) static thread_local u8 copy[sizeof(CullView)];
        std::memcpy(copy, reinterpret_cast<const void*>(v), sizeof(CullView));
        W<u64>(reinterpret_cast<u64>(copy) + offsetof(CullView, camera), 0);
        CallA(At::CullViewInit, reinterpret_cast<u64>(copy));
        ViewInitOurs(v);
        init_verify_runs.fetch_add(1, std::memory_order_relaxed);
        if (std::memcmp(copy, reinterpret_cast<const void*>(v), sizeof(CullView)) != 0) {
            init_verify_diffs.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    ViewInitOurs(v);
}

/// FrustumPlanes: the six frustum planes of view-projection matrix `m` into `out` (0x60 bytes), each normalized with the RSQRTSS estimate
/// and one Newton step (generated from our asm trace).
void PlanesOurs(u64 out, u64 m) {
    const auto rsqrt = Rsqrt;
    const float t1 = -R<float>(ItemAt<float>(m, 2));
    const float t2 = -R<float>(ItemAt<float>(m, 6));
    const float t3 = -R<float>(ItemAt<float>(m, 10));
    const float t4 = -R<float>(ItemAt<float>(m, 14));
    const float t5 = R<float>(ItemAt<float>(m, 2)) - R<float>(ItemAt<float>(m, 3));
    const float t6 = R<float>(ItemAt<float>(m, 6)) - R<float>(ItemAt<float>(m, 7));
    const float t7 = R<float>(ItemAt<float>(m, 10)) - R<float>(ItemAt<float>(m, 11));
    const float t8 = R<float>(ItemAt<float>(m, 14)) - R<float>(ItemAt<float>(m, 15));
    const float t13 = (-R<float>(ItemAt<float>(m, 3))) - R<float>(ItemAt<float>(m, 0));
    const float t14 = (-R<float>(ItemAt<float>(m, 7))) - R<float>(ItemAt<float>(m, 4));
    const float t15 = (-R<float>(ItemAt<float>(m, 11))) - R<float>(ItemAt<float>(m, 8));
    const float t16 = (-R<float>(ItemAt<float>(m, 15))) - R<float>(ItemAt<float>(m, 12));
    const float t17 = R<float>(ItemAt<float>(m, 0)) - R<float>(ItemAt<float>(m, 3));
    const float t18 = R<float>(ItemAt<float>(m, 4)) - R<float>(ItemAt<float>(m, 7));
    const float t19 = R<float>(ItemAt<float>(m, 8)) - R<float>(ItemAt<float>(m, 11));
    const float t20 = R<float>(ItemAt<float>(m, 12)) - R<float>(ItemAt<float>(m, 15));
    const float t21 = R<float>(ItemAt<float>(m, 1)) - R<float>(ItemAt<float>(m, 3));
    const float t22 = R<float>(ItemAt<float>(m, 5)) - R<float>(ItemAt<float>(m, 7));
    const float t23 = R<float>(ItemAt<float>(m, 9)) - R<float>(ItemAt<float>(m, 11));
    const float t24 = R<float>(ItemAt<float>(m, 13)) - R<float>(ItemAt<float>(m, 15));
    const float t30 = (-R<float>(ItemAt<float>(m, 3))) - R<float>(ItemAt<float>(m, 1));
    const float t31 = (-R<float>(ItemAt<float>(m, 7))) - R<float>(ItemAt<float>(m, 5));
    const float t32 = (-R<float>(ItemAt<float>(m, 11))) - R<float>(ItemAt<float>(m, 9));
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
    W<float>(ItemAt<float>(out, 0), (t43 * t1));
    W<float>(ItemAt<float>(out, 1), (t43 * t2));
    W<float>(ItemAt<float>(out, 2), (t43 * t3));
    W<float>(ItemAt<float>(out, 3), (t43 * t4));
    W<float>(ItemAt<float>(out, 4), (t58 * t5));
    W<float>(ItemAt<float>(out, 5), (t58 * t6));
    W<float>(ItemAt<float>(out, 6), (t58 * t7));
    W<float>(ItemAt<float>(out, 7), (t58 * t8));
    W<float>(ItemAt<float>(out, 8), (t73 * t13));
    W<float>(ItemAt<float>(out, 9), (t73 * t14));
    W<float>(ItemAt<float>(out, 10), (t73 * t15));
    W<float>(ItemAt<float>(out, 11), (t73 * t16));
    W<float>(ItemAt<float>(out, 12), (t88 * t17));
    W<float>(ItemAt<float>(out, 13), (t88 * t18));
    W<float>(ItemAt<float>(out, 14), (t88 * t19));
    W<float>(ItemAt<float>(out, 15), (t88 * t20));
    W<float>(ItemAt<float>(out + sizeof(Float4) * 4, 0), (t103 * t21));
    W<float>(ItemAt<float>(out + sizeof(Float4) * 4, 1), (t103 * t22));
    W<float>(ItemAt<float>(out + sizeof(Float4) * 4, 2), (t103 * t23));
    W<float>(ItemAt<float>(out + sizeof(Float4) * 4, 3), (t103 * t24));
    W<float>(ItemAt<float>(out + sizeof(Float4) * 5, 0), (t118 * t30));
    W<float>(ItemAt<float>(out + sizeof(Float4) * 5, 1), (t118 * t31));
    W<float>(ItemAt<float>(out + sizeof(Float4) * 5, 2), (t118 * t32));
    W<float>(ItemAt<float>(out + sizeof(Float4) * 5, 3), (t118 * ((-R<float>(ItemAt<float>(m, 15))) - R<float>(ItemAt<float>(m, 13)))));
}
void PlanesCall(u64 out, u64 m) {
    if (Verify("planes")) {
        alignas(16) u8 copy[sizeof(CullView::frustum_planes)];
        CallA(At::FrustumPlanes, reinterpret_cast<u64>(copy), m);
        PlanesOurs(out, m);
        planes_verify_runs.fetch_add(1, std::memory_order_relaxed);
        if (std::memcmp(copy, reinterpret_cast<const void*>(out), sizeof(copy)) != 0) {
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
        const u64 q = planes + sizeof(Float4) * k;
        const float nx = R<float>(q), ny = R<float>(ItemAt<float>(q, 1)), nz = R<float>(ItemAt<float>(q, 2));
        const float x = Sign(nx) ? hi[0] : lo[0], y = Sign(ny) ? hi[1] : lo[1], z = Sign(nz) ? hi[2] : lo[2];
        const float s = (ny * y + nx * x) + nz * z;
        if (s > -R<float>(ItemAt<float>(q, 3))) {
            return true;
        }
    }
    return false;
}

/// The draw-list sort orders (CompareByPriority, CompareByMaterialName, CompareNearFirst, CompareViews) for the C library qsort: never 0, as the engine's.
int PS4_SYSV_ABI ByPriority(u64 a, u64 b) {
    return R<u32>(R<u64>(a) + offsetof(DrawItem, draw_flags)) < R<u32>(R<u64>(b) + offsetof(DrawItem, draw_flags)) ? 1 : -1;
}
int PS4_SYSV_ABI ByMaterialName(u64 a, u64 b) {
    const u64 names = Global(At::CullMaterialNames);
    return R<u32>(names + sizeof(NameEntry) * R<u32>(R<u64>(a) + offsetof(DrawItem, name_id))) < R<u32>(names + sizeof(NameEntry) * R<u32>(R<u64>(b) + offsetof(DrawItem, name_id))) ? 1 : -1;
}
int PS4_SYSV_ABI NearFirst(u64 a, u64 b) {
    return R<float>(a + offsetof(DrawListEntry, distance)) > R<float>(b + offsetof(DrawListEntry, distance)) ? 1 : -1;
}
int PS4_SYSV_ABI FarFirst(u64 a, u64 b) {
    return !(R<float>(a + offsetof(DrawListEntry, distance)) >= R<float>(b + offsetof(DrawListEntry, distance))) ? 1 : -1;
}

// ===== level 2: skinned bounds (UpdateSkinBounds) =====
std::atomic<u64> skin_runs{0}, skin_done{0}, skin_verify_runs{0}, skin_verify_diffs{0};

/// The skeleton component of `o` among its components (o + 0x28, next + 0x38): the engine's inlined class search (the first one of
/// class RigEntityClass whose class chain holds AnimEntityClass, else the next component when it holds it).
u64 SkinComponent(u64 o) {
    u64 c = R<u64>(o + offsetof(DrawItem, node));
    if (c == 0) {
        return 0;
    }
    const u64 a = R<u64>(Global(At::RigEntityClass)), b = R<u64>(Global(At::AnimEntityClass));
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
        const u64 cls = R<u64>(c + offsetof(SkinnedComponent, class_record));
        if (cls == a) {
            k = a;
            break;
        }
        if (chain_has(cls, a)) {
            k = cls;
            break;
        }
        c = R<u64>(c + offsetof(SkinnedComponent, parent));
        if (c == 0) {
            return 0;
        }
    }
    if (k != b) {
        if (!chain_has(k, b)) {
            c = R<u64>(c + offsetof(SkinnedComponent, parent));
        }
        if (c == 0) {
            return 0;
        }
        k = R<u64>(c + offsetof(SkinnedComponent, class_record));
    }
    if (k == b || chain_has(k, b)) {
        return c;
    }
    return 0;
}
/// The drawable's inverse matrix (d + 0x190) into `out` (generated from our asm trace; identity when |det| <= 1e-5).
void SkinInverse(u64 out, u64 d) {
    const float t3 = (R<float>(d + offsetof(SceneNode, world_matrix[7])) * R<float>(d + offsetof(SceneNode, world_matrix[2]))) - (R<float>(d + offsetof(SceneNode, world_matrix[6])) * R<float>(d + offsetof(SceneNode, world_matrix[3])));
    const float t6 = (R<float>(d + offsetof(SceneNode, world_matrix[11])) * R<float>(d + offsetof(SceneNode, world_matrix[2]))) - (R<float>(d + offsetof(SceneNode, world_matrix[10])) * R<float>(d + offsetof(SceneNode, world_matrix[3])));
    const float t10 = (R<float>(d + offsetof(SceneNode, world_matrix[15])) * R<float>(d + offsetof(SceneNode, world_matrix[2]))) - (R<float>(d + offsetof(SceneNode, world_matrix[14])) * R<float>(d + offsetof(SceneNode, world_matrix[3])));
    const float t12 = (R<float>(d + offsetof(SceneNode, world_matrix[11])) * R<float>(d + offsetof(SceneNode, world_matrix[6]))) - (R<float>(d + offsetof(SceneNode, world_matrix[10])) * R<float>(d + offsetof(SceneNode, world_matrix[7])));
    const float t15 = (R<float>(d + offsetof(SceneNode, world_matrix[15])) * R<float>(d + offsetof(SceneNode, world_matrix[6]))) - (R<float>(d + offsetof(SceneNode, world_matrix[14])) * R<float>(d + offsetof(SceneNode, world_matrix[7])));
    const float t18 = (R<float>(d + offsetof(SceneNode, world_matrix[15])) * R<float>(d + offsetof(SceneNode, world_matrix[10]))) - (R<float>(d + offsetof(SceneNode, world_matrix[14])) * R<float>(d + offsetof(SceneNode, world_matrix[11])));
    const float t35 = ((R<float>(d + offsetof(SceneNode, world_matrix[5])) * t18) - (R<float>(d + offsetof(SceneNode, world_matrix[9])) * t15)) + (R<float>(d + offsetof(SceneNode, world_matrix[13])) * t12);
    const float t36 = ((R<float>(d + offsetof(SceneNode, world_matrix[13])) * t6) - (R<float>(d + offsetof(SceneNode, world_matrix[9])) * t10)) + (R<float>(d + offsetof(SceneNode, world_matrix[1])) * t18);
    const float t37 = ((R<float>(d + offsetof(SceneNode, world_matrix[13])) * t3) - (R<float>(d + offsetof(SceneNode, world_matrix[5])) * t10)) + (R<float>(d + offsetof(SceneNode, world_matrix[1])) * t15);
    const float t38 = ((R<float>(d + offsetof(SceneNode, world_matrix[9])) * t3) - (R<float>(d + offsetof(SceneNode, world_matrix[5])) * t6)) + (R<float>(d + offsetof(SceneNode, world_matrix[1])) * t12);
    const float t47 = (t37 * R<float>(d + offsetof(SceneNode, world_matrix[8]))) + (t35 * R<float>(d + offsetof(SceneNode, world_matrix[0])));
    const float t48 = (t36 * R<float>(d + offsetof(SceneNode, world_matrix[4]))) + (t38 * R<float>(d + offsetof(SceneNode, world_matrix[12])));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t55 = (R<float>(d + offsetof(SceneNode, world_matrix[5])) * R<float>(d + offsetof(SceneNode, world_matrix[0]))) - (R<float>(d + offsetof(SceneNode, world_matrix[1])) * R<float>(d + offsetof(SceneNode, world_matrix[4])));
    const float t58 = (R<float>(d + offsetof(SceneNode, world_matrix[9])) * R<float>(d + offsetof(SceneNode, world_matrix[0]))) - (R<float>(d + offsetof(SceneNode, world_matrix[8])) * R<float>(d + offsetof(SceneNode, world_matrix[1])));
    const float t61 = (R<float>(d + offsetof(SceneNode, world_matrix[13])) * R<float>(d + offsetof(SceneNode, world_matrix[0]))) - (R<float>(d + offsetof(SceneNode, world_matrix[12])) * R<float>(d + offsetof(SceneNode, world_matrix[1])));
    const float t65 = (R<float>(d + offsetof(SceneNode, world_matrix[4])) * R<float>(d + offsetof(SceneNode, world_matrix[9]))) - (R<float>(d + offsetof(SceneNode, world_matrix[8])) * R<float>(d + offsetof(SceneNode, world_matrix[5])));
    const float t68 = (R<float>(d + offsetof(SceneNode, world_matrix[4])) * R<float>(d + offsetof(SceneNode, world_matrix[13]))) - (R<float>(d + offsetof(SceneNode, world_matrix[12])) * R<float>(d + offsetof(SceneNode, world_matrix[5])));
    const float t70 = (R<float>(d + offsetof(SceneNode, world_matrix[8])) * R<float>(d + offsetof(SceneNode, world_matrix[13]))) - (R<float>(d + offsetof(SceneNode, world_matrix[12])) * R<float>(d + offsetof(SceneNode, world_matrix[9])));
    const float t71 = 1.0f / t51;
    const float t88 = -t71;
    const float t96 = t71 * t35;
    const float t97 = t88 * t36;
    const float t98 = t71 * t37;
    const float t99 = t88 * t38;
    const float t100 = t88 * (((R<float>(d + offsetof(SceneNode, world_matrix[4])) * t18) - (R<float>(d + offsetof(SceneNode, world_matrix[8])) * t15)) + (R<float>(d + offsetof(SceneNode, world_matrix[12])) * t12));
    const float t101 = t71 * (((R<float>(d + offsetof(SceneNode, world_matrix[0])) * t18) - (R<float>(d + offsetof(SceneNode, world_matrix[8])) * t10)) + (R<float>(d + offsetof(SceneNode, world_matrix[12])) * t6));
    const float t102 = t88 * (((R<float>(d + offsetof(SceneNode, world_matrix[0])) * t15) - (R<float>(d + offsetof(SceneNode, world_matrix[4])) * t10)) + (R<float>(d + offsetof(SceneNode, world_matrix[12])) * t3));
    const float t103 = t71 * (((R<float>(d + offsetof(SceneNode, world_matrix[0])) * t12) - (R<float>(d + offsetof(SceneNode, world_matrix[4])) * t6)) + (R<float>(d + offsetof(SceneNode, world_matrix[8])) * t3));
    const float t108 = ((t70 * R<float>(d + offsetof(SceneNode, world_matrix[7]))) + (t65 * R<float>(d + offsetof(SceneNode, world_matrix[15])))) - (t68 * R<float>(d + offsetof(SceneNode, world_matrix[11])));
    const float t113 = ((t70 * R<float>(d + offsetof(SceneNode, world_matrix[3]))) + (t58 * R<float>(d + offsetof(SceneNode, world_matrix[15])))) - (t61 * R<float>(d + offsetof(SceneNode, world_matrix[11])));
    const float t119 = ((t68 * R<float>(d + offsetof(SceneNode, world_matrix[3]))) + (t55 * R<float>(d + offsetof(SceneNode, world_matrix[15])))) - (t61 * R<float>(d + offsetof(SceneNode, world_matrix[7])));
    const float t123 = ((t65 * R<float>(d + offsetof(SceneNode, world_matrix[3]))) + (t55 * R<float>(d + offsetof(SceneNode, world_matrix[11])))) - (t58 * R<float>(d + offsetof(SceneNode, world_matrix[7])));
    const float t129 = ((t70 * R<float>(d + offsetof(SceneNode, world_matrix[6]))) + (t65 * R<float>(d + offsetof(SceneNode, world_matrix[14])))) - (t68 * R<float>(d + offsetof(SceneNode, world_matrix[10])));
    const float t135 = ((t58 * R<float>(d + offsetof(SceneNode, world_matrix[14]))) - (t61 * R<float>(d + offsetof(SceneNode, world_matrix[10])))) + (R<float>(d + offsetof(SceneNode, world_matrix[2])) * t70);
    const float t141 = ((t55 * R<float>(d + offsetof(SceneNode, world_matrix[14]))) - (t61 * R<float>(d + offsetof(SceneNode, world_matrix[6])))) + (R<float>(d + offsetof(SceneNode, world_matrix[2])) * t68);
    const float t143 = ((t55 * R<float>(d + offsetof(SceneNode, world_matrix[10]))) - (t58 * R<float>(d + offsetof(SceneNode, world_matrix[6])))) + (R<float>(d + offsetof(SceneNode, world_matrix[2])) * t65);
    const float t144 = t71 * t108;
    const float t145 = t113 * t88;
    const float t146 = t71 * t119;
    const float t147 = t123 * t88;
    const float t148 = t129 * t88;
    const float t149 = t135 * t71;
    const float t150 = t141 * t88;
    const float t151 = t143 * t71;
    W<float>(ItemAt<float>(out, 0), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t96 : 1.0f)));
    W<float>(ItemAt<float>(out, 1), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t97 : 0.0f)));
    W<float>(ItemAt<float>(out, 2), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t98 : 0.0f)));
    W<float>(ItemAt<float>(out, 3), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t99 : 0.0f)));
    W<float>(ItemAt<float>(out, 4), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t100 : 0.0f)));
    W<float>(ItemAt<float>(out, 5), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t101 : 1.0f)));
    W<float>(ItemAt<float>(out, 6), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t102 : 0.0f)));
    W<float>(ItemAt<float>(out, 7), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t103 : 0.0f)));
    W<float>(ItemAt<float>(out, 8), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t144 : 0.0f)));
    W<float>(ItemAt<float>(out, 9), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t145 : 0.0f)));
    W<float>(ItemAt<float>(out, 10), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t146 : 1.0f)));
    W<float>(ItemAt<float>(out, 11), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t147 : 0.0f)));
    W<float>(ItemAt<float>(out, 12), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t148 : 0.0f)));
    W<float>(ItemAt<float>(out, 13), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t149 : 0.0f)));
    W<float>(ItemAt<float>(out, 14), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t150 : 0.0f)));
    W<float>(ItemAt<float>(out, 15), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t151 : 1.0f)));
}
/// UpdateSkinBounds: a skinned object's bounds for this frame (once: o + 0x184 = the frame number): each bone sphere (o + 0x200, count
/// + 0x208; its bone from the skeleton component's map for this mesh, o + 0xf8) moved by its bone's matrix and merged into a world box,
/// written to the drawable (+ 0x170); the box in the object's own space (the engine's BoundsOfPoints with the drawable's inverse) to o + 0xc0.
void SkinBoundsOurs(u64 o) {
    skin_runs.fetch_add(1, std::memory_order_relaxed);
    const u32 stamp = R<u32>(o + offsetof(DrawItem, bounds_frame));
    if (stamp != ~0u && stamp == R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number))) {
        return;
    }
    WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    const u64 c = SkinComponent(o);
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    if (c != 0 && CallA(At::AnimOf, c) != 0 && R<u8>(c + offsetof(SkinnedComponent, ready)) != 0) {
        skin_done.fetch_add(1, std::memory_order_relaxed);
        const u64 skel = CallA(At::AnimOf, c);
        const u64 key = R<u64>(o + offsetof(DrawItem, skeleton_key));
        CallA(At::UpdateBoneMaps, c + offsetof(SkinnedComponent, bone_maps));
        u64 map = 0;
        const u32 maps = R<u32>(c + offsetof(SkinnedComponent, bone_maps.count));
        for (u32 i = 0; i < maps; ++i) {
            const u64 e = R<u64>(c + offsetof(SkinnedComponent, bone_maps.data)) + sizeof(BoneMap) * static_cast<s64>(static_cast<s32>(i));
            if (R<u64>(R<u64>(e) + offsetof(DrawItem, skeleton_key)) == key) {
                map = e + offsetof(BoneMap, bone_indices);
                break;
            }
        }
        if (map == 0) {
            // The engine's empty default map (a function static).
            if (R<u8>(Global(At::EmptyMapReady)) == 0 && static_cast<u32>(CallA(At::GuardAcquire, Global(At::EmptyMapReady))) != 0) {
                Zero(Global(At::EmptyMap), 0x10);
                W<u32>(Global(At::EmptyMapAllocator), ThreadAllocatorIndex());
                W<u32>(Global(At::EmptyMapCount), 0);
                CallA(At::RegisterAtExit, Global(At::DestroyEmptyMap), Global(At::EmptyMap), Global(At::ProgramHandle));
                CallA(At::GuardRelease, Global(At::EmptyMapReady));
            }
            map = Global(At::EmptyMap);
        }
        alignas(32) float box[8];
        std::memcpy(box, reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN_5)), sizeof(Float4) * 2);
        u32 pending = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(c + offsetof(SkinnedComponent, bone_maps.lock))).compare_exchange_strong(pending, 0);
        const u32 count = R<u32>(o + offsetof(DrawItem, bone_spheres.count));
        if (count != 0) {
            const float big = R<float>(Global(At::Number1E09_4)), small = R<float>(Global(At::NumberMinus1E09_3));
            float xlo = big, ylo = big, zlo = big, xhi = small, yhi = small, zhi = small;
            const u64 bones = R<u64>(map);
            const u32 nbones = R<u32>(skel + offsetof(Skeleton, bones.count));
            for (u32 i = 0; i != count; ++i) {
                const s32 bone = R<s32>(bones + 4 * static_cast<s64>(static_cast<s32>(i)));
                if (static_cast<u32>(bone) >= nbones) {
                    continue;
                }
                const u64 m = R<u64>(R<u64>(skel + offsetof(Skeleton, bones.data)) + 8 * static_cast<s64>(bone));
                const u64 s = R<u64>(o + offsetof(DrawItem, bone_spheres.data)) + sizeof(Float4) * static_cast<s64>(static_cast<s32>(i));
                const float sx = R<float>(s), sy = R<float>(ItemAt<float>(s, 1)), sz = R<float>(ItemAt<float>(s, 2)), r = R<float>(ItemAt<float>(s, 3));
                const float cx = ((sy * R<float>(m + offsetof(SceneNode, world_matrix[4])) + sx * R<float>(m + offsetof(SceneNode, world_matrix[0]))) + sz * R<float>(m + offsetof(SceneNode, world_matrix[8]))) + R<float>(m + offsetof(SceneNode, world_matrix[12]));
                const float cy = ((sy * R<float>(m + offsetof(SceneNode, world_matrix[5])) + sx * R<float>(m + offsetof(SceneNode, world_matrix[1]))) + sz * R<float>(m + offsetof(SceneNode, world_matrix[9]))) + R<float>(m + offsetof(SceneNode, world_matrix[13]));
                const float cz = ((sy * R<float>(m + offsetof(SceneNode, world_matrix[6])) + sx * R<float>(m + offsetof(SceneNode, world_matrix[2]))) + sz * R<float>(m + offsetof(SceneNode, world_matrix[10]))) + R<float>(m + offsetof(SceneNode, world_matrix[14]));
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
        std::memcpy(local, reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN_5)), sizeof(Float4) * 2);
        alignas(32) float inverse[16];
        SkinInverse(reinterpret_cast<u64>(inverse), R<u64>(o + offsetof(DrawItem, node)));
        CallA(At::BoundsOfPoints, reinterpret_cast<u64>(local), reinterpret_cast<u64>(box), reinterpret_cast<u64>(inverse));
        std::memcpy(reinterpret_cast<void*>(o + offsetof(DrawItem, local_box)), local, sizeof(DrawItem::local_box));
        std::memcpy(reinterpret_cast<void*>(R<u64>(o + offsetof(DrawItem, node)) + offsetof(SceneNode, world_box_low)), box, sizeof(Float4) * 2);
        W<u32>(o + offsetof(DrawItem, bounds_frame), R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number)));
    }
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
}
/// The skinned bounds; TLG_SCENE_CULL_VERIFY=skin runs the engine's first (when this
/// frame's bounds are not made yet), keeps its result, puts the object back and runs ours, comparing the local box, the world box and
/// the frame stamp.
void SkinBounds(u64 o) {
    const u32 stamp = R<u32>(o + offsetof(DrawItem, bounds_frame));
    if (!Verify("skin") || (stamp != ~0u && stamp == R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number)))) {
        SkinBoundsOurs(o);
        return;
    }
    skin_verify_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 d = R<u64>(o + offsetof(DrawItem, node));
    u8 local[32], world[32], engine_local[32], engine_world[32];
    std::memcpy(local, reinterpret_cast<const void*>(o + offsetof(DrawItem, local_box)), sizeof(DrawItem::local_box));
    std::memcpy(world, reinterpret_cast<const void*>(d + offsetof(SceneNode, world_box_low)), sizeof(Float4) * 2);
    CallA(At::UpdateSkinBounds, o);
    const u32 engine_stamp = R<u32>(o + offsetof(DrawItem, bounds_frame));
    std::memcpy(engine_local, reinterpret_cast<const void*>(o + offsetof(DrawItem, local_box)), sizeof(DrawItem::local_box));
    std::memcpy(engine_world, reinterpret_cast<const void*>(d + offsetof(SceneNode, world_box_low)), sizeof(Float4) * 2);
    std::memcpy(reinterpret_cast<void*>(o + offsetof(DrawItem, local_box)), local, sizeof(DrawItem::local_box));
    std::memcpy(reinterpret_cast<void*>(d + offsetof(SceneNode, world_box_low)), world, sizeof(Float4) * 2);
    W<u32>(o + offsetof(DrawItem, bounds_frame), stamp);
    SkinBoundsOurs(o);
    if (engine_stamp != R<u32>(o + offsetof(DrawItem, bounds_frame)) || std::memcmp(engine_local, reinterpret_cast<const void*>(o + offsetof(DrawItem, local_box)), sizeof(DrawItem::local_box)) != 0 ||
        std::memcmp(engine_world, reinterpret_cast<const void*>(d + offsetof(SceneNode, world_box_low)), sizeof(Float4) * 2) != 0) {
        skin_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
}

// ===== level 2: the sun's cascade setup (SetupCascades) =====
std::atomic<u64> cascade_setup_runs{0}, cascade_verify_runs{0}, cascade_verify_diffs{0}, cascade_fixed2{0}, cascade_fixed3{0}, cascade_drops{0};
std::atomic<u32> shadow_base{0}, shadow_written{0}, shadow_size{0};
std::atomic<u64> shadow_size_writes{0};
/// Shadow resolution (tlg.ini shadow_scale 1 / 2) on Arico Engine: the engine's own setting RenderSettings.shadowMapSize (engine core App
/// -> + 0x48 -> + 0x130 -> + 0x44, 2048 in the game's data) set to the game's value times the scale. Every reader follows that number: the frame's
/// target check (native_render_frame.cpp, the engine's own: release ReleaseTargets and make the shadow targets again at the new size, CreateMainTargets),
/// the cascades' texel snapping below (e + 0x114; a change drops the cached cascades), the shadow pass viewport and the 1 / size constants (render device
/// + 0x4118). The value the game left is the base: one that differs from our last write is the game's (a reload).
/// Live: the in-game menu's change applies on the next setup.
/// shadow_scale 0 (issue 373, "1024"): half the game's value, for weak graphics chips. The shadow passes cost the same at every render size (2048 maps:
/// 7 to 17 ms a frame on the test box), so at a low render size they are about half of the drawing; at 1024 their fill work drops to a quarter.
u32 ShadowMapSize() {
    const u64 field = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, graphics)) + offsetof(RenderSystem, shadow_settings)) + offsetof(ShadowMapSettings, size);
    const u32 now = R<u32>(field);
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
/// SetupCascades: the cascades of environment `e` ("_default_env_cs") for camera `cam` and sun `sun` into description `o` (0x270 bytes):
/// 2 to 4 cascades (e + 0x60); each takes the camera frustum slice between its split distances (e + 0x64 / e + 0x30 + i * 4, camera
/// near / far / fov at cam + 0x1f8..0x200, corners through the camera's inverse e + 0x80 = cam + 0x90), a bounding sphere around the slice
/// centre (radius snapped: whole units above 5, 1/32 above 0.1), a light rotation from the sun direction (sun + 0xb8, + 0xc8, + 0xd8)
/// with the centre snapped to the shadow texels (e + 0x114 = texture size) into o + i * 0x40, and an orthographic projection into
/// o + 0x100 + i * 0x40; cascades 2 and 3 may be fixed by the environment (e + 0xc0 / e + 0xec: centre, radius, depth, their cached
/// shadow in o + 0x258 / 0x260). The tail: splits and settings, the sun's shadow fields, the fixed cascades' redraw flags.
void CascadeSetupOurs(u64 e, u64 cam, u64 sun, u64 o) {
    cascade_setup_runs.fetch_add(1, std::memory_order_relaxed);
    W<u8>(e + offsetof(CascadeEnvironment, flags), R<u8>(e + offsetof(CascadeEnvironment, flags)) & 0xf8);
    Copy(e + offsetof(CascadeEnvironment, camera_inverse), cam + offsetof(ViewCamera, inverse_view_projection), 0x40);
    const float lx = R<float>(sun + offsetof(SceneNode, world_to_local[2])), ly = R<float>(sun + offsetof(SceneNode, world_to_local[6])), lz = R<float>(sun + offsetof(SceneNode, world_to_local[10]));
    const u32 want = R<u32>(e + offsetof(CascadeEnvironment, cascade_count));
    const u32 n = want < 2 ? 2 : (want < 4 ? want : 4);
    const float nearz = R<float>(cam + offsetof(ViewCamera, near_plane)), farz = R<float>(cam + offsetof(ViewCamera, far_plane)), fov = R<float>(cam + offsetof(ViewCamera, field_of_view));
    float k = 1.0f;
    if (!(20.0f >= fov)) {
        k = 1.0f / reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(At::LibQuarterSine))(fov * R<float>(Global(At::Number0_00872665_2)), 1, 0);
    }
    Zero(o + offsetof(CascadeDescription, stored_near), 0x10);
    W<u32>(o + offsetof(CascadeDescription, cascade_blend_wanted), R<u32>(e + offsetof(CascadeEnvironment, cascade_blend_wanted)));
    const u32 old_size = R<u32>(e + offsetof(CascadeEnvironment, shadow_size));
    const u32 size = ShadowMapSize(); // RenderSettings.shadowMapSize, times the shadow resolution setting on Arico Engine
    W<u32>(e + offsetof(CascadeEnvironment, shadow_size), size);
    const u32 changed = old_size != size ? 1 : 0;
    // Stored far shadows (e + 0x70 / 0x78, the level's fixed cascades 2/3) come at 2048 whatever the shadow size setting says: on the test box they
    // appear at 2048 after this function has written the new size and the frame's shadow targets were made at it (issue 373), so they cannot be made
    // at our size by setting it earlier. Copied into a target of another size they are read as if they were that size: the far shadow goes missing
    // (s14_CondorClash 87 % of pixels off at 1024, too bright at 4096). Drop such a one; the game draws it again at the current size, once per level
    // load (no extra cost per frame: same shadow passes and time as keeping it). A 2048 one is an expected state at every shadow size other than
    // Game: an info line plus the count stored_shadow_redraws. Any other stored size was never seen and stays a warning (stored_shadow_not_2048).
    {
        for (const u32 at : {u32{offsetof(CascadeEnvironment, stored_near)}, u32{offsetof(CascadeEnvironment, stored_far)}}) {
            const u64 obj = R<u64>(e + at);
            if (obj != 0 && R<u32>(obj + offsetof(StoredShadow, size)) != size) {
                stored_shadow_redraws.fetch_add(1, std::memory_order_relaxed);
                if (R<u32>(obj + offsetof(StoredShadow, size)) == 2048) {
                    LOG_INFO(Render_Vulkan, "shadow: stored far shadow +{:#x} is 2048 at shadow size {}, drawn again", at, size);
                } else { // not seen: only 2048 is proven to be the level's own size
                    stored_shadow_odd.fetch_add(1, std::memory_order_relaxed);
                    LOG_WARNING(Render_Vulkan, "shadow: stored far shadow +{:#x} is {} at shadow size {}, drawn again", at, R<u32>(obj + offsetof(StoredShadow, size)), size);
                }
                Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(e + at)).exchange(0));
                W<u32>(e + (at == offsetof(CascadeEnvironment, stored_near) ? u32{offsetof(CascadeEnvironment, near_redraw)} : u32{offsetof(CascadeEnvironment, far_redraw)}), 1);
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
    const auto M = [e](u32 i) { return R<float>(e + offsetof(CascadeEnvironment, camera_inverse) + 4 * i); };
    for (u32 i = 0; i < n; ++i) {
        const float split_prev = R<float>(i == 0 ? e + offsetof(CascadeEnvironment, first_split) : e + offsetof(CascadeEnvironment, splits) + 4 * (i - 1));
        const float split = R<float>(e + offsetof(CascadeEnvironment, splits) + 4 * i);
        float p[8][3];
        for (u32 j = 0; j < 8; ++j) {
            const u64 t = Global(At::CascadeCorners) + sizeof(Float4) * j;
            const float x = R<float>(t), y = R<float>(ItemAt<float>(t, 1)), z = R<float>(ItemAt<float>(t, 2));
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
        float depth = (R<float>(e + offsetof(CascadeEnvironment, depth_scale)) / f2) * radius;
        if (i == 2 && R<u32>(e + offsetof(CascadeEnvironment, near_fixed)) != 0) {
            cx = R<float>(e + offsetof(CascadeEnvironment, near_centre[0]));
            cy = R<float>(e + offsetof(CascadeEnvironment, near_centre[1]));
            cz = R<float>(e + offsetof(CascadeEnvironment, near_centre[2]));
            radius = R<float>(e + offsetof(CascadeEnvironment, near_radius));
            depth = R<float>(e + offsetof(CascadeEnvironment, near_depth));
            W<u32>(e + offsetof(CascadeEnvironment, near_redraw), R<u32>(e + offsetof(CascadeEnvironment, near_redraw)) | changed);
            cascade_fixed2.fetch_add(1, std::memory_order_relaxed);
            W<u64>(o + offsetof(CascadeDescription, stored_near), R<u64>(e + offsetof(CascadeEnvironment, stored_near)));
        }
        if (i == 3 && R<u32>(e + offsetof(CascadeEnvironment, far_fixed)) != 0) {
            depth = R<float>(e + offsetof(CascadeEnvironment, far_depth));
            cz = R<float>(e + offsetof(CascadeEnvironment, far_centre[2]));
            radius = R<float>(e + offsetof(CascadeEnvironment, far_radius));
            W<u32>(e + offsetof(CascadeEnvironment, far_redraw), R<u32>(e + offsetof(CascadeEnvironment, far_redraw)) | changed);
            cascade_fixed3.fetch_add(1, std::memory_order_relaxed);
            cx = R<float>(e + offsetof(CascadeEnvironment, far_centre[0]));
            cy = R<float>(e + offsetof(CascadeEnvironment, far_centre[1]));
            W<u64>(o + offsetof(CascadeDescription, stored_far), R<u64>(e + offsetof(CascadeEnvironment, stored_far)));
        }
        const float texel = (radius + radius) / static_cast<float>(static_cast<s64>(R<u32>(e + offsetof(CascadeEnvironment, shadow_size))));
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
    W<u32>(o + offsetof(CascadeDescription, drawn_near_count), R<u32>(e + offsetof(CascadeEnvironment, drawn_near_count)));
    W<u32>(o + offsetof(CascadeDescription, cascade_count), n);
    Copy(o + offsetof(CascadeDescription, splits), e + offsetof(CascadeEnvironment, splits), 0x10);
    Copy(o + offsetof(CascadeDescription, look), e + offsetof(CascadeEnvironment, look), sizeof(CascadeDescription::look));
    for (u32 i = 0; i < n; ++i) {
        std::memcpy(reinterpret_cast<void*>(o + sizeof(Matrix) * i), A[i], sizeof(Matrix));
        std::memcpy(reinterpret_cast<void*>(o + offsetof(CascadeDescription, projections) + sizeof(Matrix) * i), B[i], sizeof(Matrix));
    }
    W<u32>(o + offsetof(CascadeDescription, shadow_index), R<u32>(sun + offsetof(Light, shadow_index)));
    W<u32>(o + offsetof(CascadeDescription, shadow_mask), 1u << (R<u8>(sun + offsetof(Light, shadow_index)) & 31));
    W<u32>(o + offsetof(CascadeDescription, lod_value), R<u32>(sun + offsetof(Light, lod_value)));
    if (R<u32>(e + offsetof(CascadeEnvironment, near_fixed)) != 0) {
        W<u32>(o + offsetof(CascadeDescription, near_fixed), 1);
        W<u32>(o + offsetof(CascadeDescription, near_redraw), R<u32>(e + offsetof(CascadeEnvironment, near_redraw)));
        W<u32>(e + offsetof(CascadeEnvironment, near_redraw), 0);
    } else {
        W<u32>(o + offsetof(CascadeDescription, near_fixed), 0);
        W<u32>(o + offsetof(CascadeDescription, near_redraw), 1);
        W<u32>(e + offsetof(CascadeEnvironment, near_redraw), 1);
    }
    if (R<u32>(e + offsetof(CascadeEnvironment, far_fixed)) != 0) {
        W<u32>(o + offsetof(CascadeDescription, far_fixed), 1);
        W<u32>(o + offsetof(CascadeDescription, far_redraw), R<u32>(e + offsetof(CascadeEnvironment, far_redraw)));
        W<u32>(e + offsetof(CascadeEnvironment, far_redraw), 0);
    } else {
        W<u32>(o + offsetof(CascadeDescription, far_fixed), 0);
        W<u32>(o + offsetof(CascadeDescription, far_redraw), 1);
        W<u32>(e + offsetof(CascadeEnvironment, far_redraw), 1);
    }
    if (R<u32>(e + offsetof(CascadeEnvironment, drop_stored)) != 0) {
        cascade_drops.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a3_cached_shadow_drop", "cascade setup: cached shadow dropped (env + 0x110)");
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(e + offsetof(CascadeEnvironment, stored_near))).exchange(0));
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(e + offsetof(CascadeEnvironment, stored_far))).exchange(0));
        Zero(o + offsetof(CascadeDescription, stored_near), 0x10);
        if (R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number)) % 30 == 0) {
            W<u32>(o + offsetof(CascadeDescription, near_redraw), 1);
            W<u32>(o + offsetof(CascadeDescription, far_redraw), 1);
        }
    }
}
/// The cascade setup; TLG_SCENE_CULL_VERIFY=cascades runs the engine's first on
/// a copy of the environment (its cached-shadow release switched off, that tail applied to its output by hand) and compares the
/// description and the environment fields.
void CascadeSetup(u64 e, u64 cam, u64 sun, u64 o) {
    if (!Verify("cascades")) {
        CascadeSetupOurs(e, cam, sun, o);
        return;
    }
    cascade_verify_runs.fetch_add(1, std::memory_order_relaxed);
    alignas(16) u8 copy[sizeof(CascadeEnvironment)];
    std::memcpy(copy, reinterpret_cast<const void*>(e), sizeof(copy));
    const u64 ce = reinterpret_cast<u64>(copy);
    const bool drop = R<u32>(e + offsetof(CascadeEnvironment, drop_stored)) != 0;
    W<u32>(ce + offsetof(CascadeEnvironment, drop_stored), 0);
    alignas(32) u8 engine[sizeof(CascadeDescription)];
    std::memcpy(engine, reinterpret_cast<const void*>(o), sizeof(engine));
    const u64 eo = reinterpret_cast<u64>(engine);
    CallA(At::SetupCascades, ce, cam, sun, eo);
    if (drop) {
        Zero(eo + offsetof(CascadeDescription, stored_near), 0x10);
        if (R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number)) % 30 == 0) {
            W<u32>(eo + offsetof(CascadeDescription, near_redraw), 1);
            W<u32>(eo + offsetof(CascadeDescription, far_redraw), 1);
        }
        W<u64>(ce + offsetof(CascadeEnvironment, stored_near), 0);
        W<u64>(ce + offsetof(CascadeEnvironment, stored_far), 0);
    }
    W<u32>(ce + offsetof(CascadeEnvironment, drop_stored), R<u32>(e + offsetof(CascadeEnvironment, drop_stored)));
    CascadeSetupOurs(e, cam, sun, o);
    if (std::memcmp(engine, reinterpret_cast<const void*>(o), sizeof(engine)) != 0 ||
        std::memcmp(copy, reinterpret_cast<const void*>(e), sizeof(copy)) != 0) {
        cascade_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
}

/// CullJobEntry: one cull job, objects [J + 0x38, J + 0x3c] of the category list J + 0x30 for view J + 0x28 and pass J + 0x40: live,
/// shown, drawable objects not excluded for the pass; skinned ones refreshed (UpdateSkinBounds, once a frame; a negative + 0x188 forces them in
/// once); unless forced in, the box against the view frustum and its occluder volumes (inside one and in none of its openings = hidden);
/// the visible ones appended to the view's list for the category (index from J + 0x48) with their sort key (categories 6..11: the
/// object's + 0xfc; else the camera distance, or the box centre height for forced ones). J + 0x50 counts the job done.
void CullRange(u64 p, u64 j) {
    ranges_run.fetch_add(1, std::memory_order_relaxed);
    const s32 start = R<s32>(j + offsetof(CullJobWork, first));
    if (start <= R<s32>(j + offsetof(CullJobWork, last))) {
        const u32 pass = R<u32>(j + offsetof(CullJobWork, pass));
        const s32 cat = R<s32>(j + offsetof(CullJobWork, category));
        const u64 v = R<u64>(j + offsetof(CullJobWork, view));
        const u64 list_at = v + offsetof(CullView, draw_lists) + sizeof(GameArray) * static_cast<s64>(cat);
        const bool by_field = static_cast<u32>(cat - 6) <= 5;
        u64 added = 0; // (counted once for the whole job)
        for (s64 i = start;; ++i) {
            const u64 o = R<u64>(R<u64>(R<u64>(j + offsetof(CullJobWork, objects))) + 8 * i);
            [&] {
                const u64 state = R<u64>(o + offsetof(DrawItem, live));
                if (static_cast<u32>(state) == 0) {
                    return;
                }
                const u32 f = R<u32>(o + offsetof(DrawItem, draw_flags));
                if ((f & 0x101) != 0) {
                    return;
                }
                const u64 d = R<u64>(o + offsetof(DrawItem, node));
                if (d == 0 || R<u32>(d + offsetof(SceneNode, shown)) == 0) {
                    return;
                }
                if ((pass == 2 && (f & 0x109200) != 0) || (pass == 1 && (f & 0x101200) != 0) || (pass == 0 && (f & 0x400) != 0)) {
                    return;
                }
                const u32 forced = f & 0x101000;
                bool test = (R<u8>(d + offsetof(SceneNode, state_flags)) & 0x10) == 0;
                if (test) {
                    const bool attached = R<u64>(o + offsetof(DrawItem, shared_object)) != 0;
                    bool through = false;
                    if ((state >> 32) == 1) {
                        if (R<u32>(o + offsetof(DrawItem, skinned_this_frame)) == 0) {
                            return;
                        }
                        SkinBounds(o);
                        if (const u32 s = R<u32>(o + offsetof(DrawItem, forced_views)); static_cast<s32>(s) < 0) {
                            W<u32>(o + offsetof(DrawItem, forced_views), s & 0x7fffffffu);
                            through = true;
                        }
                    }
                    test = !through && forced == 0 && !attached;
                }
                if (test) {
                    const float lo[3] = {R<float>(d + offsetof(SceneNode, world_box_low[0])), R<float>(d + offsetof(SceneNode, world_box_low[1])), R<float>(d + offsetof(SceneNode, world_box_low[2]))};
                    const float hi[3] = {R<float>(d + offsetof(SceneNode, world_box_high[0])), R<float>(d + offsetof(SceneNode, world_box_high[1])), R<float>(d + offsetof(SceneNode, world_box_high[2]))};
                    if (OutsideAny(v + offsetof(CullView, frustum_planes), lo, hi)) {
                        return;
                    }
                    const u32 n = R<u32>(v + offsetof(CullView, used_volume_count));
                    if (n != 0) {
                        const float w = R<float>(d + offsetof(SceneNode, world_box_high[3]));
                        const float cz = (hi[2] + lo[2]) * 0.5f, ez = (hi[2] - lo[2]) * 0.5f;
                        const float cx = (lo[0] + hi[0]) * 0.5f, ex = (hi[0] - lo[0]) * 0.5f;
                        const float cy = (lo[1] + hi[1]) * 0.5f, ey = (hi[1] - lo[1]) * 0.5f;
                        const u64 recs = R<u64>(v + offsetof(CullView, volumes.data));
                        for (u32 r = 0; r < n; ++r) {
                            const u64 rec = recs + sizeof(OccluderVolume) * r;
                            const u32 np = R<u32>(rec + offsetof(OccluderVolume, planes.count));
                            bool inside = np != 0;
                            for (u32 k = 0; inside && k < np; ++k) {
                                const u64 q = R<u64>(rec) + sizeof(Float4) * k;
                                const float nx = R<float>(q), ny = R<float>(ItemAt<float>(q, 1)), nz = R<float>(ItemAt<float>(q, 2));
                                const float s = (ny * cy + nx * cx) + (nz * cz + w * R<float>(ItemAt<float>(q, 3)));
                                const float rr = (Abs(nx) * ex + Abs(ny) * ey) + Abs(nz) * ez;
                                inside = !(s > -rr);
                            }
                            if (!inside) {
                                continue;
                            }
                            const u32 ns = R<u32>(rec + offsetof(OccluderVolume, openings.count));
                            bool open = false;
                            for (u32 si = 0; !open && si < ns; ++si) {
                                const u64 sub = R<u64>(rec + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * si;
                                const u32 sp = R<u32>(sub + offsetof(OccluderOpening, planes.count));
                                if (sp == 0) {
                                    continue;
                                }
                                bool all = true;
                                for (u32 k = 0; all && k < sp; ++k) {
                                    const u64 q = R<u64>(sub) + sizeof(Float4) * k;
                                    const float nx = R<float>(q), ny = R<float>(ItemAt<float>(q, 1)), nz = R<float>(ItemAt<float>(q, 2));
                                    const float s = (ny * cy + nx * cx) + (nz * cz + w * R<float>(ItemAt<float>(q, 3)));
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
                    for (u64 c = R<u64>(o + offsetof(DrawItem, class_record)); c != R<u64>(Global(At::DrawItemClass)); c = R<u64>(c)) {
                    }
                    key = R<float>(o + offsetof(SortedDrawItem, sort_order));
                } else {
                    key = (R<float>(d + offsetof(SceneNode, world_box_high[2])) + R<float>(d + offsetof(SceneNode, world_box_low[2]))) * 0.5f;
                    if (forced == 0) {
                        const float dz = key - R<float>(v + offsetof(CullView, eye[2]));
                        const float dx = (R<float>(d + offsetof(SceneNode, world_box_low[0])) + R<float>(d + offsetof(SceneNode, world_box_high[0]))) * 0.5f - R<float>(v + offsetof(CullView, eye[0]));
                        const float dy = (R<float>(d + offsetof(SceneNode, world_box_low[1])) + R<float>(d + offsetof(SceneNode, world_box_high[1]))) * 0.5f - R<float>(v + offsetof(CullView, eye[1]));
                        const float d2 = (dx * dx + dz * dz) + dy * dy;
                        const float r = Rsqrt(d2);
                        const float k = ((r * r) * d2 + -3.0f) * ((r * -0.5f) * d2);
                        key = d2 == 0.0f ? 0.0f : k;
                    }
                }
                const s32 at = std::atomic_ref<s32>(*reinterpret_cast<s32*>(R<u64>(j + offsetof(CullJobWork, kept_counter)))).fetch_add(1);
                const u64 data = R<u64>(list_at);
                W<u64>(data + sizeof(DrawListEntry) * static_cast<s64>(at), o);
                W<float>(data + sizeof(DrawListEntry) * static_cast<s64>(at) + offsetof(DrawListEntry, distance), key);
                ++added;
            }();
            if (!(i < R<s32>(j + offsetof(CullJobWork, last)))) {
                break;
            }
        }
        objects_added.fetch_add(added, std::memory_order_relaxed);
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(R<u64>(j + offsetof(CullJobWork, pending_counter)))).fetch_sub(1);
}
/// The job function of a cull job (the engine's own calls payload + 0x10 on payload + 0x20 + payload + 0x18): our range.
void PS4_SYSV_ABI CullJob(u64 payload) {
    CullRange(R<u64>(payload + offsetof(CullJobWork, scene)) + R<u64>(payload + offsetof(CullJobWork, object_offset)), payload);
}

/// The volume builder ObjectVolume (still the engine's): an occluder (scale 0.707) or opening (1.0) from `o` seen from `eye` into `rec`.
u32 BuildVolume(float scale, u64 o, u64 eye, u64 rec, bool main) {
    return static_cast<u32>(
        reinterpret_cast<u64(PS4_SYSV_ABI*)(float, u64, u64, u64, u64)>(Global(At::ObjectVolume))(scale, o, eye, rec, u64{main ? 1u : 0u}));
}
// ===== level 2: the occluder volume builder (ObjectVolume) and the camera settings =====
std::atomic<u64> volume_calls{0}, volume_meshes{0}, volume_verify_runs{0}, volume_verify_diffs{0};
std::atomic<u64> volume_diff_kind[6];

/// One 16-byte record appended to an engine array at `a` (data + 0, count + 8, capacity + 0xc, allocator + `alloc_at`): growth limit
/// 0x40000, the given alignment; `raw` = the owner read from the header's high word (the engine's two spellings). Returns the record.
u64 Push16(u64 a, u64 align, bool raw) {
    const u32 index = R<u32>(a + offsetof(GameArray, count));
    const u32 count = index + 1;
    W<u32>(a + offsetof(GameArray, count), count);
    if (count > R<u32>(a + offsetof(GameArray, capacity))) {
        const u32 capacity = GrowTo(count, 0x40000);
        W<u32>(a + offsetof(GameArray, capacity), capacity);
        W<u64>(a, raw ? GrowRaw(R<u64>(a), R<u32>(a + offsetof(GameArray, allocator)), u64{capacity} << 4, align)
                      : Grow(R<u64>(a), R<u32>(a + offsetof(GameArray, allocator)), u64{capacity} << 4, align));
    }
    return R<u64>(a) + sizeof(Float4) * index;
}
/// |a - b| as the engine forms it: (0 < a - b) ? a - b : b - a.
float AbsDiff(float a, float b) {
    const float d = a - b;
    return 0.0f < d ? d : b - a;
}
/// the occluder vertex (obj + 0x248, count + 0x250) within 1e-5 of `p` on every axis, else `p` appended (w = 1).
u32 VertexIndex(u64 obj, const float p[3]) {
    const float eps = R<float>(Global(At::Number1EMinus05_22));
    const u32 n = R<u32>(obj + offsetof(SceneOccluder, vertices.count));
    for (u32 i = 0; i < n; ++i) {
        const u64 v = R<u64>(obj + offsetof(SceneOccluder, vertices.data)) + sizeof(Float4) * static_cast<s64>(static_cast<s32>(i));
        if (!(AbsDiff(R<float>(v), p[0]) >= eps) && !(AbsDiff(R<float>(ItemAt<float>(v, 1)), p[1]) >= eps) && !(AbsDiff(R<float>(ItemAt<float>(v, 2)), p[2]) >= eps)) {
            return i;
        }
    }
    const u64 v = Push16(obj + offsetof(SceneOccluder, vertices), 0x10, true);
    W<float>(v, p[0]);
    W<float>(ItemAt<float>(v, 1), p[1]);
    W<float>(ItemAt<float>(v, 2), p[2]);
    W<u32>(ItemAt<float>(v, 3), 0x3f800000u);
    return n;
}
/// The occluder's mesh turned into its vertices, face planes (obj + 0x260), faces (+ 0x278: three vertices, plane) and edges (+ 0x290:
/// two vertices, the face, the face across it or -1; edges between faces of one plane are left out). The first triangle's normal times
/// obj + 0x2a8 pushes every vertex out. Done once (obj + 0x240).
void OccluderMesh(u64 obj) {
    volume_meshes.fetch_add(1, std::memory_order_relaxed);
    W<u32>(obj + offsetof(SceneOccluder, vertices.count), 0);
    W<u32>(obj + offsetof(SceneOccluder, face_planes.count), 0);
    W<u32>(obj + offsetof(SceneOccluder, faces.count), 0);
    W<u32>(obj + offsetof(SceneOccluder, edges.count), 0);
    const u64 mesh = R<u64>(obj + offsetof(SceneOccluder, mesh));
    if (mesh == 0) {
        return;
    }
    const u64 subs = R<u64>(mesh + offsetof(DrawItem, parts.data));
    const u32 nsub = R<u32>(mesh + offsetof(DrawItem, parts.count));
    const u32 first = R<u32>(R<u64>(subs) + offsetof(MeshPart, first_index));
    u32 indices = 0;
    for (u32 i = 0; i < nsub; ++i) {
        indices = R<u32>(R<u64>(subs + 8ull * i) + offsetof(MeshPart, triangle_count)) * 3 + indices;
    }
    const u64 buffers = R<u64>(R<u64>(mesh + offsetof(DrawItem, preferred_model)) != 0 ? mesh + offsetof(DrawItem, preferred_model) : mesh + offsetof(DrawItem, model));
    const auto stream = [](u64 s) {
        const u64 owner = R<u64>(s + offsetof(VertexBuffer, owner));
        return R<u64>((owner == 0 || R<u32>(s + offsetof(VertexBuffer, storage_kind)) - 1u < 2) ? s + offsetof(VertexBuffer, data) : R<u64>(owner + offsetof(BufferOwner, buffer)) + offsetof(MappedBuffer, data));
    };
    const u64 vdata = stream(R<u64>(buffers + offsetof(MeshBuffer, vertex_buffer)));
    const u64 idata = stream(R<u64>(buffers + offsetof(MeshBuffer, index_buffer)));
    const u32 vbase = R<u32>(mesh + offsetof(DrawItem, first_vertex));
    if (indices >= 3) {
        float off[3] = {0.0f, 0.0f, 0.0f};
        const float eps = R<float>(Global(At::Number1EMinus05_23));
        for (u64 t = 0; t < indices / 3; ++t) {
            const u32 tri = static_cast<u32>(t) * 3;
            const u64 v0 = vdata + (u64{static_cast<u32>(R<u16>(idata + 2ull * (tri + first)) + vbase)} * sizeof(OccluderVertex));
            const u64 v1 = vdata + (u64{static_cast<u32>(R<u16>(idata + 2ull * (first + 1 + tri)) + vbase)} * sizeof(OccluderVertex));
            const u64 v2 = vdata + (u64{static_cast<u32>(R<u16>(idata + 2ull * (tri + first + 2)) + vbase)} * sizeof(OccluderVertex));
            if (t == 0) {
                const float push = R<float>(obj + offsetof(SceneOccluder, push_out));
                if (Differs(0.0f, push)) {
                    const float e1x = R<float>(v1) - R<float>(v0), e1y = R<float>(ItemAt<float>(v1, 1)) - R<float>(ItemAt<float>(v0, 1)), e1z = R<float>(ItemAt<float>(v1, 2)) - R<float>(ItemAt<float>(v0, 2));
                    const float e2x = R<float>(v2) - R<float>(v0), e2y = R<float>(ItemAt<float>(v2, 1)) - R<float>(ItemAt<float>(v0, 1)), e2z = R<float>(ItemAt<float>(v2, 2)) - R<float>(ItemAt<float>(v0, 2));
                    const float nx = e2z * e1y - e2y * e1z, nz = e2y * e1x - e2x * e1y, ny = e2x * e1z - e2z * e1x;
                    const float len2 = (nx * nx + nz * nz) + ny * ny;
                    float s = 0.0f;
                    if (len2 + R<float>(Global(At::NumberMinus1EMinus10_6)) > 0.0f) {
                        const float r = Rsqrt(len2);
                        s = ((r * r) * len2 + -3.0f) * (r * -0.5f);
                    }
                    off[0] = (s * nx) * push;
                    off[1] = (s * ny) * push;
                    off[2] = (s * nz) * push;
                }
            }
            const float p0[3] = {off[0] + R<float>(v0), off[1] + R<float>(ItemAt<float>(v0, 1)), off[2] + R<float>(ItemAt<float>(v0, 2))};
            const u32 k0 = VertexIndex(obj, p0);
            const float p1[3] = {off[0] + R<float>(v1), off[1] + R<float>(ItemAt<float>(v1, 1)), off[2] + R<float>(ItemAt<float>(v1, 2))};
            const u32 k1 = VertexIndex(obj, p1);
            const float p2[3] = {off[0] + R<float>(v2), off[1] + R<float>(ItemAt<float>(v2, 1)), off[2] + R<float>(ItemAt<float>(v2, 2))};
            const u32 k2 = VertexIndex(obj, p2);
            const u64 vs = R<u64>(obj + offsetof(SceneOccluder, vertices.data));
            const u64 a = vs + sizeof(Float4) * static_cast<s64>(static_cast<s32>(k0)), b = vs + sizeof(Float4) * static_cast<s64>(static_cast<s32>(k1)),
                      c = vs + sizeof(Float4) * static_cast<s64>(static_cast<s32>(k2));
            const float e2y = R<float>(ItemAt<float>(c, 1)) - R<float>(ItemAt<float>(a, 1)), e1z = R<float>(ItemAt<float>(b, 2)) - R<float>(ItemAt<float>(a, 2)), e2z = R<float>(ItemAt<float>(c, 2)) - R<float>(ItemAt<float>(a, 2));
            const float e1y = R<float>(ItemAt<float>(b, 1)) - R<float>(ItemAt<float>(a, 1)), e2x = R<float>(c) - R<float>(a), e1x = R<float>(b) - R<float>(a);
            const float nx = e1z * e2y - e1y * e2z, ny = e1x * e2z - e1z * e2x, nz = e1y * e2x - e1x * e2y;
            const float len2 = (nx * nx + nz * nz) + ny * ny;
            const float r = Rsqrt(len2);
            const float s = ((r * r) * len2 + -3.0f) * (r * -0.5f);
            const float px = s * nx, py = s * ny, pz = s * nz;
            const float d = (py * R<float>(ItemAt<float>(a, 1)) + px * R<float>(a)) + pz * R<float>(ItemAt<float>(a, 2));
            u32 plane = 0;
            const u32 np = R<u32>(obj + offsetof(SceneOccluder, face_planes.count));
            bool found = false;
            for (; plane < np; ++plane) {
                const u64 q = R<u64>(obj + offsetof(SceneOccluder, face_planes.data)) + sizeof(Float4) * static_cast<s64>(static_cast<s32>(plane));
                if (!(AbsDiff(R<float>(q), px) >= eps) && !(AbsDiff(R<float>(ItemAt<float>(q, 1)), py) >= eps) && !(AbsDiff(R<float>(ItemAt<float>(q, 2)), pz) >= eps) &&
                    !(Abs(d + R<float>(ItemAt<float>(q, 3))) >= eps)) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                plane = R<u32>(obj + offsetof(SceneOccluder, face_planes.count));
                const u64 q = Push16(obj + offsetof(SceneOccluder, face_planes), 0x10, false);
                W<float>(q, px);
                W<float>(ItemAt<float>(q, 1), py);
                W<float>(ItemAt<float>(q, 2), pz);
                W<float>(ItemAt<float>(q, 3), -d);
            }
            const u64 f = Push16(obj + offsetof(SceneOccluder, faces), 4, false);
            W<u32>(f, k0);
            W<u32>(f + offsetof(OccluderFace, vertices[1]), k1);
            W<u32>(f + offsetof(OccluderFace, vertices[2]), k2);
            W<u32>(f + offsetof(OccluderFace, plane), plane);
        }
    }
    // Edges: each face side once (sides matched on another face are marked used); kept unless both faces share a plane.
    const u32 faces = R<u32>(obj + offsetof(SceneOccluder, faces.count));
    std::vector<u8> used(3ull * faces, 0);
    for (u32 f = 0; f < R<u32>(obj + offsetof(SceneOccluder, faces.count)); ++f) {
        for (u32 e = 0; e < 3; ++e) {
            if (used[3ull * f + e] != 0) {
                continue;
            }
            const u64 fa = R<u64>(obj + offsetof(SceneOccluder, faces.data)) + sizeof(OccluderFace) * static_cast<s64>(static_cast<s32>(f));
            const u32 a = R<u32>(fa + 4ull * e), b = R<u32>(fa + 4ull * (e + 1 == 3 ? 0 : e + 1));
            bool keep = true;
            s32 other = -1;
            const u32 n = R<u32>(obj + offsetof(SceneOccluder, faces.count));
            for (u32 g = 0; g < n; ++g) {
                if (g == f) {
                    continue;
                }
                const u64 fg = R<u64>(obj + offsetof(SceneOccluder, faces.data)) + sizeof(OccluderFace) * static_cast<s64>(static_cast<s32>(g));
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
                    keep = R<u32>(fa + offsetof(OccluderFace, plane)) != R<u32>(fg + offsetof(OccluderFace, plane)) ? keep : false;
                    other = static_cast<s32>(g);
                    break;
                }
            }
            if (!keep) {
                continue;
            }
            const u64 edge = Push16(obj + offsetof(SceneOccluder, edges), 4, false);
            W<u32>(edge, a);
            W<u32>(edge + offsetof(OccluderEdge, to_vertex), b);
            W<u32>(edge + offsetof(OccluderEdge, face), f);
            W<s32>(edge + offsetof(OccluderEdge, other_face), other);
        }
    }
}
/// ObjectVolume: occluder `obj` seen from `eye` into plane set `rec`: its face planes in world space that face the eye, then a plane through
/// the eye for each silhouette edge (faces on both sides facing opposite ways); the edges' directions from the eye give a spread (1 for
/// the first, times the clamped cosine to the first for each other). Kept (non-zero) when the spread is at most `scale`; with `main` the
/// result is noted in obj + 0x2ac (1, 0, or -1 when nothing faces the eye).
u32 VolumeOurs(float scale, u64 obj, u64 eye, u64 rec, bool main) {
    volume_calls.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(obj + offsetof(SceneOccluder, mesh_ready)) == 0) {
        OccluderMesh(obj);
        W<u32>(obj + offsetof(SceneOccluder, mesh_ready), 1);
    }
    if (R<u32>(obj + offsetof(SceneOccluder, faces.count)) == 0) {
        return 0;
    }
    const auto M = [obj](u32 off) { return R<float>(obj + off); };
    const s32 np = R<s32>(obj + offsetof(SceneOccluder, face_planes.count));
    std::vector<float> facing(np > 0 ? static_cast<u32>(np) : 0);
    for (s32 i = 0; i < np; ++i) {
        const u64 q = R<u64>(obj + offsetof(SceneOccluder, face_planes.data)) + sizeof(Float4) * static_cast<u32>(i);
        const float nx = R<float>(q), ny = R<float>(ItemAt<float>(q, 1)), nz = R<float>(ItemAt<float>(q, 2));
        const float w0 = (ny * M(offsetof(SceneNode, world_matrix[4])) + nx * M(offsetof(SceneNode, world_matrix[0]))) + nz * M(offsetof(SceneNode, world_matrix[8]));
        const float w1 = (ny * M(offsetof(SceneNode, world_matrix[5])) + nx * M(offsetof(SceneNode, world_matrix[1]))) + nz * M(offsetof(SceneNode, world_matrix[9]));
        const float w2 = (ny * M(offsetof(SceneNode, world_matrix[6])) + nx * M(offsetof(SceneNode, world_matrix[2]))) + nz * M(offsetof(SceneNode, world_matrix[10]));
        const float d = R<float>(ItemAt<float>(q, 3)) - ((w1 * M(offsetof(SceneNode, world_matrix[13])) + w0 * M(offsetof(SceneNode, world_matrix[12]))) + w2 * M(offsetof(SceneNode, world_matrix[14])));
        const float s = ((w1 * R<float>(ItemAt<float>(eye, 1)) + w0 * R<float>(eye)) + w2 * R<float>(ItemAt<float>(eye, 2))) + d * R<float>(ItemAt<float>(eye, 3));
        if (s > 0.0f) {
            const u64 p = Push16(rec, 0x10, true);
            W<float>(p, w0);
            W<float>(ItemAt<float>(p, 1), w1);
            W<float>(ItemAt<float>(p, 2), w2);
            W<float>(ItemAt<float>(p, 3), d);
        }
        facing[static_cast<u32>(i)] = s;
    }
    if (R<u32>(rec + offsetof(GameArray, count)) == 0) {
        if (main) {
            W<u32>(obj + offsetof(SceneOccluder, volume_result), 0xbf800000u);
        }
        return 0;
    }
    float spread = R<float>(Global(At::Number10_2));
    float first[3] = {0.0f, 0.0f, 0.0f};
    const u32 ne = R<u32>(obj + offsetof(SceneOccluder, edges.count));
    for (u32 e = 0; e != ne; ++e) {
        const u64 edge = R<u64>(obj + offsetof(SceneOccluder, edges.data)) + sizeof(OccluderEdge) * static_cast<s64>(static_cast<s32>(e));
        const auto face_facing = [&](s32 face) {
            return face < 0 ? -1.0f : facing[R<u32>(R<u64>(obj + offsetof(SceneOccluder, faces.data)) + sizeof(OccluderFace) * static_cast<s64>(face) + offsetof(OccluderFace, plane))];
        };
        const float fa = face_facing(R<s32>(edge + offsetof(OccluderEdge, face)));
        const float fb = face_facing(R<s32>(edge + offsetof(OccluderEdge, other_face)));
        if (fb * fa > 0.0f) {
            continue;
        }
        const bool flip = !(fb < 0.0f) && !std::isnan(fb);
        const u64 vs = R<u64>(obj + offsetof(SceneOccluder, vertices.data));
        const u64 A = vs + sizeof(Float4) * static_cast<s64>(R<s32>(flip ? edge + offsetof(OccluderEdge, to_vertex) : edge));
        const u64 B = vs + sizeof(Float4) * static_cast<s64>(R<s32>(flip ? edge : edge + offsetof(OccluderEdge, to_vertex)));
        const float ax = R<float>(A), ay = R<float>(ItemAt<float>(A, 1)), az = R<float>(ItemAt<float>(A, 2));
        const float bx = R<float>(B), by = R<float>(ItemAt<float>(B, 1)), bz = R<float>(ItemAt<float>(B, 2));
        const float a0 = (M(offsetof(SceneNode, world_matrix[4])) * ay + M(offsetof(SceneNode, world_matrix[0])) * ax) + M(offsetof(SceneNode, world_matrix[8])) * az;
        const float wa0 = a0 + M(offsetof(SceneNode, world_matrix[12]));
        const float a1 = (M(offsetof(SceneNode, world_matrix[5])) * ay + M(offsetof(SceneNode, world_matrix[1])) * ax) + M(offsetof(SceneNode, world_matrix[9])) * az;
        const float a2 = (M(offsetof(SceneNode, world_matrix[6])) * ay + M(offsetof(SceneNode, world_matrix[2])) * ax) + M(offsetof(SceneNode, world_matrix[10])) * az;
        const float b0 = (by * M(offsetof(SceneNode, world_matrix[4])) + bx * M(offsetof(SceneNode, world_matrix[0]))) + bz * M(offsetof(SceneNode, world_matrix[8]));
        const float wa1 = a1 + M(offsetof(SceneNode, world_matrix[13]));
        const float b1 = (by * M(offsetof(SceneNode, world_matrix[5])) + bx * M(offsetof(SceneNode, world_matrix[1]))) + bz * M(offsetof(SceneNode, world_matrix[9]));
        const float wa2 = a2 + M(offsetof(SceneNode, world_matrix[14]));
        const float b2 = (by * M(offsetof(SceneNode, world_matrix[6])) + bx * M(offsetof(SceneNode, world_matrix[2]))) + bz * M(offsetof(SceneNode, world_matrix[10]));
        const float e0 = b0 - a0, e1 = b1 - a1, e2 = b2 - a2;
        const float v1 = R<float>(ItemAt<float>(eye, 1)) - wa1, v2 = R<float>(ItemAt<float>(eye, 2)) - wa2, v0 = R<float>(eye) - wa0;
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
        W<float>(ItemAt<float>(p, 1), py);
        W<float>(ItemAt<float>(p, 2), pz);
        W<float>(ItemAt<float>(p, 3), -d);
        const float dx = ((wa0 + M(offsetof(SceneNode, world_matrix[12]))) + b0) * 0.5f - R<float>(eye);
        const float dz = ((wa2 + M(offsetof(SceneNode, world_matrix[14]))) + b2) * 0.5f - R<float>(ItemAt<float>(eye, 2));
        const float dy = ((wa1 + M(offsetof(SceneNode, world_matrix[13]))) + b1) * 0.5f - R<float>(ItemAt<float>(eye, 1));
        const float l2 = (dx * dx + dz * dz) + dy * dy;
        const float rl = Rsqrt(l2);
        const float len = l2 == 0.0f ? 0.0f : ((rl * rl) * l2 + -3.0f) * ((rl * -0.5f) * l2);
        const bool tiny = !(len >= R<float>(Global(At::Number1EMinus05_23)));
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
        W<float>(obj + offsetof(SceneOccluder, volume_result), spread <= scale ? 1.0f : 0.0f);
    }
    return !(spread > scale) ? 1 : 0;
}

/// The volume builder; TLG_SCENE_CULL_VERIFY=volume runs the engine's first on a
/// copy of the occluder (its mesh data made again) into a scratch plane set and compares the result, the planes, obj + 0x2ac and the
/// mesh data.
u32 VolumeCall(float scale, u64 obj, u64 eye, u64 rec, bool main) {
    if (!Verify("volume")) {
        return VolumeOurs(scale, obj, eye, rec, main);
    }
    volume_verify_runs.fetch_add(1, std::memory_order_relaxed);
    alignas(16) u8 copy[sizeof(SceneOccluder)];
    std::memcpy(copy, reinterpret_cast<const void*>(obj), sizeof(copy));
    const u64 c = reinterpret_cast<u64>(copy);
    W<u32>(c + offsetof(SceneOccluder, mesh_ready), 0);
    for (const u32 at : {u32{offsetof(SceneOccluder, vertices)}, u32{offsetof(SceneOccluder, face_planes)}, u32{offsetof(SceneOccluder, faces)}, u32{offsetof(SceneOccluder, edges)}}) {
        W<u64>(c + at, 0);
        W<u32>(c + at + offsetof(GameArray, count), 0);
        W<u32>(c + at + offsetof(GameArray, capacity), 0);
    }
    alignas(16) u8 scratch[0x20] = {};
    const u64 sr = reinterpret_cast<u64>(scratch);
    W<u32>(sr + offsetof(GameArray, allocator), R<u32>(rec + offsetof(GameArray, allocator)));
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
    if (R<u32>(sr + offsetof(GameArray, count)) != R<u32>(rec + offsetof(GameArray, count)) ||
        std::memcmp(reinterpret_cast<const void*>(R<u64>(sr)), reinterpret_cast<const void*>(R<u64>(rec)), sizeof(Float4) * R<u32>(rec + offsetof(GameArray, count))) != 0) {
        kind(1);
    }
    if (R<u32>(c + offsetof(SceneOccluder, volume_result)) != R<u32>(obj + offsetof(SceneOccluder, volume_result))) {
        kind(2);
    }
    for (const u32 at : {u32{offsetof(SceneOccluder, vertices)}, u32{offsetof(SceneOccluder, face_planes)}, u32{offsetof(SceneOccluder, faces)}, u32{offsetof(SceneOccluder, edges)}}) {
        if (R<u32>(c + at + offsetof(GameArray, count)) != R<u32>(obj + at + offsetof(GameArray, count)) ||
            std::memcmp(reinterpret_cast<const void*>(R<u64>(c + at)), reinterpret_cast<const void*>(R<u64>(obj + at)), sizeof(Float4) * R<u32>(obj + at + offsetof(GameArray, count))) != 0) {
            kind(at == offsetof(SceneOccluder, vertices) ? 3 : at == offsetof(SceneOccluder, face_planes) ? 4 : 5);
        }
        FreeBlock(R<u64>(c + at));
    }
    FreeBlock(R<u64>(sr));
    if (diffs != 0) {
        volume_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
    return ours;
}

/// the world's camera settings for the frame: the current instance becomes the previous (world + 0x2f8), a fresh instance
/// of the settings resource (world + 0x2e0; its class + 0x2c bit 1 = none) becomes current (+ 0x2f0); without a previous one both match.
void CameraSettings(u64 world) {
    SwapRef(world + offsetof(World, previous_settings), R<u64>(world + offsetof(World, settings)));
    u64 fresh = 0;
    if (const u64 d = R<u64>(world + offsetof(World, settings_resource)); d != 0) {
        const u64 cls = R<u64>(d + offsetof(CountedObject, class_record));
        if ((R<u8>(cls + offsetof(ClassRecord, flags)) & 2) == 0) {
            const u32 id = std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::LastObjectSerial))).fetch_add(1) + 1;
            fresh = CallA(At::CreatePooledObject, cls, u64{1}, d, u64{id});
        }
    }
    SwapRef(world + offsetof(World, settings), fresh);
    if (R<u64>(world + offsetof(World, previous_settings)) == 0) {
        SwapRef(world + offsetof(World, previous_settings), R<u64>(world + offsetof(World, settings)));
    }
}

/// A plane set record (data + 0, count + 8, capacity + 0xc = 6 planes of 16 bytes, allocator + 0x10) emptied and sized for six planes.
void SixPlanes(u64 set) {
    W<u32>(set + offsetof(GameArray, count), 0);
    if (R<u32>(set + offsetof(GameArray, capacity)) != 6) {
        W<u32>(set + offsetof(GameArray, capacity), 6);
        W<u64>(set, GrowRaw(R<u64>(set), R<u32>(set + offsetof(GameArray, allocator)), sizeof(Float4) * 6, 0x10));
    }
}
/// Occluder `o` (a scene volume, class SceneVolumeClass) for view `v`: when its box is in the frustum, a volume record (view + 0x160, used
/// + 0x190; records kept across frames) built by the engine's volume builder; its children of class OccluderOpeningClass add openings (+ 0x18,
/// counted in view + 0x194).
void Occluder(u64 v, u32 pass, u64 o) {
    const float lo[3] = {R<float>(o + offsetof(SceneNode, world_box_low[0])), R<float>(o + offsetof(SceneNode, world_box_low[1])), R<float>(o + offsetof(SceneNode, world_box_low[2]))};
    const float hi[3] = {R<float>(o + offsetof(SceneNode, world_box_high[0])), R<float>(o + offsetof(SceneNode, world_box_high[1])), R<float>(o + offsetof(SceneNode, world_box_high[2]))};
    if (OutsideAny(v + offsetof(CullView, frustum_planes), lo, hi)) {
        return;
    }
    const s32 index = R<s32>(v + offsetof(CullView, used_volume_count));
    W<u32>(v + offsetof(CullView, used_volume_count), static_cast<u32>(index) + 1);
    u64 rec;
    if (static_cast<u32>(index) < R<u32>(v + offsetof(CullView, volumes.count))) {
        rec = R<u64>(v + offsetof(CullView, volumes.data)) + sizeof(OccluderVolume) * static_cast<s64>(index);
    } else {
        const u32 at = R<u32>(v + offsetof(CullView, volumes.count));
        const u32 count = at + 1;
        W<u32>(v + offsetof(CullView, volumes.count), count);
        if (count > R<u32>(v + offsetof(CullView, volumes.capacity))) {
            const u32 capacity = GrowTo(count, 0x12492);
            W<u32>(v + offsetof(CullView, volumes.capacity), capacity);
            W<u64>(v + offsetof(CullView, volumes.data), Grow(R<u64>(v + offsetof(CullView, volumes.data)), R<u32>(v + offsetof(CullView, volumes.allocator)), u64{capacity} * sizeof(OccluderVolume), 8));
        }
        rec = R<u64>(v + offsetof(CullView, volumes.data)) + sizeof(OccluderVolume) * at;
        Zero(rec, 0x10);
        W<u32>(rec + offsetof(OccluderVolume, planes.allocator), ThreadAllocatorIndex());
        W<u32>(rec + offsetof(OccluderVolume, planes.lock), 0);
        Zero(rec + offsetof(OccluderVolume, openings), 0x10);
        W<u32>(rec + offsetof(OccluderVolume, openings.allocator), ThreadAllocatorIndex());
        W<u32>(rec + offsetof(OccluderVolume, openings.lock), 0);
    }
    SixPlanes(rec);
    for (u32 k = 0; k < R<u32>(rec + offsetof(OccluderVolume, openings.count)); ++k) {
        FreeBlock(R<u64>(R<u64>(rec + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * k));
    }
    W<u32>(rec + offsetof(OccluderVolume, openings.count), 0);
    W<u64>(rec + offsetof(OccluderVolume, occluder), o);
    if (VolumeCall(R<float>(Global(At::Number0_707)), o, v + offsetof(CullView, eye), rec, pass == 0) == 0) {
        W<u32>(v + offsetof(CullView, used_volume_count), R<u32>(v + offsetof(CullView, used_volume_count)) - 1);
        return;
    }
    volumes_built.fetch_add(1, std::memory_order_relaxed);
    // Its children, held while the world read lock is taken, then each opening built.
    std::vector<u64> kids;
    WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    {
        const u32 n = R<u32>(o + offsetof(SceneNode, children.count));
        const u64 data = R<u64>(o + offsetof(SceneNode, children.data));
        kids.reserve(n);
        for (u32 i = 0; i < n; ++i) {
            const u64 c = R<u64>(data + 8ull * i);
            kids.push_back(c);
            AddRef(c);
        }
    }
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    for (const u64 c : kids) {
        if (c == 0) {
            continue;
        }
        AddRef(c);
        if (IsClass(c, At::OccluderOpeningClass)) {
            const u32 at = R<u32>(rec + offsetof(OccluderVolume, openings.count));
            const u32 count = at + 1;
            W<u32>(rec + offsetof(OccluderVolume, openings.count), count);
            if (count > R<u32>(rec + offsetof(OccluderVolume, openings.capacity))) {
                const u32 capacity = GrowTo(count, 0x20000);
                W<u32>(rec + offsetof(OccluderVolume, openings.capacity), capacity);
                W<u64>(rec + offsetof(OccluderVolume, openings.data), Grow(R<u64>(rec + offsetof(OccluderVolume, openings.data)), R<u32>(rec + offsetof(OccluderVolume, openings.allocator)), u64{capacity} << 5, 8));
            }
            const u64 sub = R<u64>(rec + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * at;
            Zero(sub, 0x10);
            W<u32>(sub + offsetof(OccluderOpening, planes.allocator), ThreadAllocatorIndex());
            W<u32>(sub + offsetof(OccluderOpening, planes.lock), 0);
            SixPlanes(sub);
            W<u64>(sub + offsetof(OccluderOpening, object), c);
            if (VolumeCall(R<float>(Global(At::Number1_27)), c, v + offsetof(CullView, eye), sub, pass == 0) != 0) {
                W<u32>(v + offsetof(CullView, used_opening_count), R<u32>(v + offsetof(CullView, used_opening_count)) + 1);
                subvolumes_built.fetch_add(1, std::memory_order_relaxed);
            } else if (const u32 now = R<u32>(rec + offsetof(OccluderVolume, openings.count)); now != 0) {
                for (u32 k = now - 1; k < R<u32>(rec + offsetof(OccluderVolume, openings.count)); ++k) {
                    FreeBlock(R<u64>(R<u64>(rec + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * k));
                }
                W<u32>(rec + offsetof(OccluderVolume, openings.count), now - 1);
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
    const float big = R<float>(Global(At::Number1E09_3)), small = R<float>(Global(At::NumberMinus1E09_2));
    for (u32 i = 0; i < R<u32>(p + offsetof(Scene, lists.lights.count)); ++i) {
        const u64 l = R<u64>(R<u64>(p + offsetof(Scene, lists.lights.data)) + 8 * static_cast<s64>(static_cast<s32>(i)));
        const u32 f24 = R<u32>(l + offsetof(SceneNode, state_flags)), f240 = R<u32>(l + offsetof(Light, light_flags));
        if ((f24 & 1) == 0 || (f240 & 1) != 0 || R<u32>(l + offsetof(SceneNode, shown)) == 0 || (f240 & 0x2000) == 0) {
            continue;
        }
        const float range = R<float>(l + offsetof(Light, fade_distance));
        const float px = R<float>(l + offsetof(SceneNode, position[0])), py = R<float>(l + offsetof(SceneNode, position[1])), pz = R<float>(l + offsetof(SceneNode, position[2]));
        if (!(0.0f >= range)) {
            const float dx = px - R<float>(v + offsetof(CullView, eye[0])), dy = py - R<float>(v + offsetof(CullView, eye[1])), dz = pz - R<float>(v + offsetof(CullView, eye[2]));
            if ((dy * dy + dx * dx) + dz * dz >= range * range) {
                continue;
            }
        }
        const u32 kind = R<u32>(l + offsetof(Light, light_kind));
        if (kind == 0 || kind == 1) {
            const float r = Abs(kind == 1 ? R<float>(R<u64>(l + offsetof(Light, shadow_source)) + offsetof(SceneCamera, far_distance)) : R<float>(l + offsetof(Light, radius)));
            const float xl = MinSS(big, px), yl = MinSS(big, py), zl = MinSS(big, pz);
            const float xh = MaxSS(small, px), yh = MaxSS(small, py), zh = MaxSS(small, pz);
            const float xl1 = MinSS(xl, r + xh), yl1 = MinSS(yl, r + yh), zl1 = MinSS(zl, r + zh);
            const float xh1 = MaxSS(xh, r + xh), yh1 = MaxSS(yh, r + yh), zh1 = MaxSS(zh, r + zh);
            const float lo[3] = {MinSS(xl1, xl1 - r), MinSS(yl1, yl1 - r), MinSS(zl1, zl1 - r)};
            const float hi[3] = {MaxSS(xh1, xl1 - r), MaxSS(yh1, yl1 - r), MaxSS(zh1, zl1 - r)};
            if ((f24 & 0x10) == 0 && OutsideAny(v + offsetof(CullView, frustum_planes), lo, hi)) {
                continue;
            }
        }
        ArrayPush8(v + offsetof(CullView, lights), l);
        if (const u64 shadow = R<u64>(l + offsetof(Light, shadow_flags)); (shadow & 2) != 0) {
            if ((shadow >> 32) == 1) {
                if (const u32 n = R<u32>(v + offsetof(CullView, shadowed_light_count)); n <= 3) {
                    W<u32>(v + offsetof(CullView, shadowed_light_count), n + 1);
                    W<u64>(v + offsetof(CullView, shadowed_lights) + 8ull * n, l);
                }
            } else if ((shadow >> 32) == 3) {
                W<u64>(v + offsetof(CullView, sun), l);
            }
        }
    }
}
/// SpawnCullJobs: the cull of view `v` for pass `pass` (0 camera, 1 light, 2 cascade) over the `n` categories at `cats`: occluders first,
/// the lights for the camera pass, then per category the view's list sized for all its objects and the work split in two to four
/// ranges (by objects x (occluders + 1)): all but the last as jobs on the pool, the last here. The jobs count down + 0x5d0 + 4 * j;
/// + 0x624 + 4 * j counts the objects kept.
void SpawnOurs(u64 p, u64 v, u32 pass, u64 cats, u32 n) {
    spawn_runs.fetch_add(1, std::memory_order_relaxed);
    W<u64>(v + offsetof(CullView, used_volume_count), 0);
    for (u32 i = 0; i < R<u32>(p + offsetof(Scene, lists.volumes.count)); ++i) {
        const u64 o = R<u64>(R<u64>(p + offsetof(Scene, lists.volumes.data)) + 8 * static_cast<s64>(static_cast<s32>(i)));
        AddRef(o);
        if (R<u64>(o + offsetof(CountedObject, class_record)) == R<u64>(Global(At::SceneVolumeClass))) {
            Occluder(v, pass, o);
        }
        Release(o);
    }
    if (pass == 0 && R<u32>(p + offsetof(Scene, lists.lights.count)) != 0) {
        Lights(p, v);
    }
    W<u32>(v + offsetof(CullView, job_category_count), n);
    std::memcpy(reinterpret_cast<void*>(v + offsetof(CullView, job_categories)), reinterpret_cast<const void*>(cats), 4ull * n);
    for (u32 j = 0; j < n; ++j) {
        const s32 cat = R<s32>(cats + 4ull * j);
        const u32 count = R<u32>(p + offsetof(Scene, lists.view_lists[0].count) + sizeof(GameArray) * static_cast<s64>(cat));
        if (count == 0) {
            W<u32>(v + offsetof(CullView, pending_jobs) + 4ull * j, 0);
            W<u32>(v + offsetof(CullView, kept_objects) + 4ull * j, 0);
            continue;
        }
        const u64 list = v + offsetof(CullView, draw_lists) + sizeof(GameArray) * static_cast<s64>(cat);
        W<u32>(list + offsetof(GameArray, count), 0);
        if (R<u32>(list + offsetof(GameArray, capacity)) != count) {
            W<u32>(list + offsetof(GameArray, capacity), count);
            W<u64>(list, Grow(R<u64>(list), R<u32>(list + offsetof(GameArray, allocator)), u64{count} << 4, 8));
        }
        W<u32>(list + offsetof(GameArray, count), count);
        alignas(16) u8 job[sizeof(CullJobWork)] = {};
        const u64 J = reinterpret_cast<u64>(job);
        W<u64>(J, Global(At::CullJobFunctions));
        W<u64>(J + offsetof(CullJobWork, function), Global(At::CullJobEntry)); // the engine's member function slot (its trampoline calls it); ours ignores it
        W<u64>(J + offsetof(CullJobWork, scene), p);
        W<u64>(J + offsetof(CullJobWork, view), v);
        W<u64>(J + offsetof(CullJobWork, objects), p + offsetof(Scene, lists.view_lists) + sizeof(GameArray) * static_cast<s64>(cat));
        W<u32>(J + offsetof(CullJobWork, pass), pass);
        W<s32>(J + offsetof(CullJobWork, category), cat);
        W<u64>(J + offsetof(CullJobWork, kept_counter), v + offsetof(CullView, kept_objects) + 4ull * j);
        W<u64>(J + offsetof(CullJobWork, pending_counter), v + offsetof(CullView, pending_jobs) + 4ull * j);
        const u32 total = (R<u32>(v + offsetof(CullView, used_volume_count)) + 1) * count;
        u32 ranges = total >> 7;
        ranges = ranges >= 4 ? 4 : ranges;
        ranges = total < 0x100 ? 2 : ranges;
        const u32 per = count / ranges;
        W<u32>(v + offsetof(CullView, pending_jobs) + 4ull * j, ranges);
        W<u32>(v + offsetof(CullView, kept_objects) + 4ull * j, 0);
        s32 start = 0;
        W<s32>(J + offsetof(CullJobWork, first), start);
        for (u32 k = ranges - 1; ranges >= 2 && k != 0; --k) {
            W<s32>(J + offsetof(CullJobWork, last), start + static_cast<s32>(per) - 1);
            Job(reinterpret_cast<u64>(&CullJob), 0x10, At::CullJobFunctions, [J](u64 jb) { Copy(jb + offsetof(SceneJob, work.function), J + offsetof(CullJobWork, function), sizeof(CullJobWork) - offsetof(CullJobWork, function)); });
            jobs_queued.fetch_add(1, std::memory_order_relaxed);
            start += static_cast<s32>(per);
            W<s32>(J + offsetof(CullJobWork, first), start);
        }
        W<s32>(J + offsetof(CullJobWork, last), static_cast<s32>(count) - 1);
        CullRange(p, J);
    }
}

// The same-frame check (TLG_SCENE_CULL_VERIFY=spawn): the engine's SpawnCullJobs runs first on a copy of the view with its own arrays, its
// jobs are waited for and the objects' + 0x188 words it may change are put back; then ours runs on the view and is waited for; volumes,
// lights, shadowed lights, job fields and each category list (as a set of {object, key}) are compared; the copy's arrays are freed.
u64 CloneArray(u64 src, u64 elem) {
    const u32 n = R<u32>(src + offsetof(GameArray, count));
    if (n == 0) {
        return 0;
    }
    const u64 data = Grow(0, R<u32>(src + offsetof(GameArray, allocator)), u64{n} * elem, 8);
    Copy(data, R<u64>(src), u64{n} * elem);
    return data;
}
void WaitJobs(u64 v, u32 n) {
    for (u32 j = 0; j < n; ++j) {
        u32 tries = 0;
        while (std::atomic_ref<u32>(*reinterpret_cast<u32*>(v + offsetof(CullView, pending_jobs) + 4ull * j)).load(std::memory_order_acquire) != 0) {
            Backoff(tries);
        }
    }
}
/// The objects of the categories whose + 0x188 a cull may clear (skinned): refreshed first (UpdateSkinBounds runs once a frame, so the
/// engine's and our later calls see the same bounds), their words saved.
std::vector<std::pair<u64, u32>> SaveForced(u64 p, u32 pass, u64 cats, u32 n) {
    std::vector<std::pair<u64, u32>> saved;
    for (u32 j = 0; j < n; ++j) {
        const s32 cat = R<s32>(cats + 4ull * j);
        const u64 src = p + offsetof(Scene, lists.view_lists) + sizeof(GameArray) * static_cast<s64>(cat);
        for (u32 i = 0; i < R<u32>(src + offsetof(GameArray, count)); ++i) {
            const u64 o = R<u64>(R<u64>(src) + 8ull * i);
            const u64 state = R<u64>(o + offsetof(DrawItem, live));
            const u32 f = R<u32>(o + offsetof(DrawItem, draw_flags));
            const u64 d = R<u64>(o + offsetof(DrawItem, node));
            if (static_cast<u32>(state) == 0 || (f & 0x101) != 0 || d == 0 || R<u32>(d + offsetof(SceneNode, shown)) == 0 || (state >> 32) != 1 ||
                (R<u8>(d + offsetof(SceneNode, state_flags)) & 0x10) != 0 || R<u32>(o + offsetof(DrawItem, skinned_this_frame)) == 0) {
                continue;
            }
            if ((pass == 2 && (f & 0x109200) != 0) || (pass == 1 && (f & 0x101200) != 0) || (pass == 0 && (f & 0x400) != 0)) {
                continue;
            }
            SkinBounds(o);
            saved.emplace_back(o, R<u32>(o + offsetof(DrawItem, forced_views)));
        }
    }
    return saved;
}
void SpawnChecked(u64 p, u64 v, u32 pass, u64 cats, u32 n) {
    if (!Verify("spawn")) {
        SpawnOurs(p, v, pass, cats, n);
        return;
    }
    spawn_verify_runs.fetch_add(1, std::memory_order_relaxed);
    const auto saved = SaveForced(p, pass, cats, n);
    alignas(64) static thread_local u8 copy[sizeof(CullView)];
    const u64 c = reinterpret_cast<u64>(copy);
    std::memcpy(copy, reinterpret_cast<const void*>(v), sizeof(CullView));
    W<u64>(c + offsetof(CullView, volumes.data), 0);
    W<u32>(c + offsetof(CullView, volumes.count), 0);
    W<u32>(c + offsetof(CullView, volumes.capacity), 0);
    W<u64>(c + offsetof(CullView, lights.data), CloneArray(v + offsetof(CullView, lights), 8));
    W<u32>(c + offsetof(CullView, lights.capacity), R<u32>(v + offsetof(CullView, lights.count)));
    for (u32 i = 0; i < 13; ++i) {
        const u64 l = c + offsetof(CullView, draw_lists) + sizeof(GameArray) * i;
        W<u64>(l, 0);
        W<u32>(l + offsetof(GameArray, count), 0);
        W<u32>(l + offsetof(GameArray, capacity), 0);
    }
    CallA(At::SpawnCullJobs, p, c, u64{pass}, cats, u64{n});
    WaitJobs(c, n);
    for (const auto& [o, word] : saved) {
        W<u32>(o + offsetof(DrawItem, forced_views), word);
    }
    SpawnOurs(p, v, pass, cats, n);
    WaitJobs(v, n);
    // Compare.
    u32 diffs = 0;
    const auto kind = [&](u32 k) {
        spawn_diff_kind[k].fetch_add(1, std::memory_order_relaxed);
        ++diffs;
    };
    if (R<u64>(c + offsetof(CullView, used_volume_count)) != R<u64>(v + offsetof(CullView, used_volume_count))) {
        kind(0);
    }
    for (u32 r = 0; r < R<u32>(v + offsetof(CullView, used_volume_count)) && r < R<u32>(c + offsetof(CullView, used_volume_count)); ++r) {
        const u64 a = R<u64>(c + offsetof(CullView, volumes.data)) + sizeof(OccluderVolume) * r, b = R<u64>(v + offsetof(CullView, volumes.data)) + sizeof(OccluderVolume) * r;
        if (R<u32>(a + offsetof(OccluderVolume, planes.count)) != R<u32>(b + offsetof(OccluderVolume, planes.count)) || std::memcmp(reinterpret_cast<const void*>(R<u64>(a)), reinterpret_cast<const void*>(R<u64>(b)), sizeof(Float4) * R<u32>(a + offsetof(OccluderVolume, planes.count))) != 0 ||
            R<u64>(a + offsetof(OccluderVolume, occluder)) != R<u64>(b + offsetof(OccluderVolume, occluder)) || R<u32>(a + offsetof(OccluderVolume, openings.count)) != R<u32>(b + offsetof(OccluderVolume, openings.count))) {
            kind(1);
            continue;
        }
        for (u32 s = 0; s < R<u32>(a + offsetof(OccluderVolume, openings.count)); ++s) {
            const u64 sa = R<u64>(a + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * s, sb = R<u64>(b + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * s;
            if (R<u32>(sa + offsetof(OccluderOpening, planes.count)) != R<u32>(sb + offsetof(OccluderOpening, planes.count)) || R<u64>(sa + offsetof(OccluderOpening, object)) != R<u64>(sb + offsetof(OccluderOpening, object)) ||
                std::memcmp(reinterpret_cast<const void*>(R<u64>(sa)), reinterpret_cast<const void*>(R<u64>(sb)), sizeof(Float4) * R<u32>(sa + offsetof(OccluderOpening, planes.count))) != 0) {
                kind(1);
            }
        }
    }
    if (R<u32>(c + offsetof(CullView, lights.count)) != R<u32>(v + offsetof(CullView, lights.count)) ||
        std::memcmp(reinterpret_cast<const void*>(R<u64>(c + offsetof(CullView, lights.data))), reinterpret_cast<const void*>(R<u64>(v + offsetof(CullView, lights.data))), 8ull * R<u32>(v + offsetof(CullView, lights.count))) != 0) {
        kind(2);
    }
    if (std::memcmp(copy + offsetof(CullView, sun), reinterpret_cast<const void*>(v + offsetof(CullView, sun)), sizeof(CullView::sun) + sizeof(CullView::shadowed_lights)) != 0 || R<u32>(c + offsetof(CullView, shadowed_light_count)) != R<u32>(v + offsetof(CullView, shadowed_light_count))) {
        kind(3);
    }
    if (std::memcmp(copy + offsetof(CullView, pending_jobs), reinterpret_cast<const void*>(v + offsetof(CullView, pending_jobs)), offsetof(CullView, view_kind) - offsetof(CullView, pending_jobs)) != 0 || R<u32>(c + offsetof(CullView, job_category_count)) != R<u32>(v + offsetof(CullView, job_category_count))) {
        kind(4);
    }
    for (u32 j = 0; j < n; ++j) {
        const s32 cat = R<s32>(cats + 4ull * j);
        const u64 la = c + offsetof(CullView, draw_lists) + sizeof(GameArray) * static_cast<s64>(cat), lb = v + offsetof(CullView, draw_lists) + sizeof(GameArray) * static_cast<s64>(cat);
        const u32 seen = R<u32>(v + offsetof(CullView, kept_objects) + 4ull * j);
        if (R<u32>(la + offsetof(GameArray, count)) != R<u32>(lb + offsetof(GameArray, count)) || R<u32>(c + offsetof(CullView, kept_objects) + 4ull * j) != seen) {
            kind(5);
            continue;
        }
        std::vector<std::pair<u64, u32>> ea, eb;
        for (u32 i = 0; i < seen; ++i) {
            ea.emplace_back(R<u64>(R<u64>(la) + sizeof(DrawListEntry) * i), R<u32>(R<u64>(la) + sizeof(DrawListEntry) * i + offsetof(DrawListEntry, distance)));
            eb.emplace_back(R<u64>(R<u64>(lb) + sizeof(DrawListEntry) * i), R<u32>(R<u64>(lb) + sizeof(DrawListEntry) * i + offsetof(DrawListEntry, distance)));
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
    for (u32 r = 0; r < R<u32>(c + offsetof(CullView, volumes.count)); ++r) {
        const u64 a = R<u64>(c + offsetof(CullView, volumes.data)) + sizeof(OccluderVolume) * r;
        for (u32 s = 0; s < R<u32>(a + offsetof(OccluderVolume, openings.count)); ++s) {
            FreeBlock(R<u64>(R<u64>(a + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * s));
        }
        FreeBlock(R<u64>(a + offsetof(OccluderVolume, openings.data)));
        FreeBlock(R<u64>(a));
    }
    FreeBlock(R<u64>(c + offsetof(CullView, volumes.data)));
    FreeBlock(R<u64>(c + offsetof(CullView, lights.data)));
    for (u32 i = 0; i < 13; ++i) {
        FreeBlock(R<u64>(c + offsetof(CullView, draw_lists[0].data) + sizeof(GameArray) * i));
    }
}

/// The game's cull function with mode 0 (all our calls): the light view culled by jobs (pass 1, category list InlineCullStage), kind 1; the scene's and
/// the view's 13 list counts added to the statistics record.
void InlineCull(u64 p, u64 w, u64 stat) {
    SpawnCall(p, w, 1, At::InlineCullStage, 1);
    W<u32>(w + offsetof(CullView, view_kind), 1);
    if (stat != 0) {
        u32 scene = R<u32>(stat + offsetof(LightStatistic, scene_count)), view = R<u32>(stat);
        for (u32 i = 0; i < 13; ++i) {
            scene += R<u32>(p + offsetof(Scene, lists.view_lists[0].count) + sizeof(GameArray) * i);
            view += R<u32>(w + offsetof(CullView, draw_lists[0].count) + sizeof(GameArray) * i);
        }
        W<u32>(stat + offsetof(LightStatistic, scene_count), scene);
        W<u32>(stat, view);
    }
}

/// The camera's inverse view matrix (camera + 0x190) for the frame (scene + 0x1bf20): the engine's inlined 4x4 inverse (generated from
/// our asm trace with both arms; identity when |det| <= 1e-5).
void CameraInverse(u64 p, u64 cam) {
    const float t3 = (R<float>(cam + offsetof(SceneNode, world_matrix[7])) * R<float>(cam + offsetof(SceneNode, world_matrix[2]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[6])) * R<float>(cam + offsetof(SceneNode, world_matrix[3])));
    const float t6 = (R<float>(cam + offsetof(SceneNode, world_matrix[11])) * R<float>(cam + offsetof(SceneNode, world_matrix[2]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[10])) * R<float>(cam + offsetof(SceneNode, world_matrix[3])));
    const float t10 = (R<float>(cam + offsetof(SceneNode, world_matrix[15])) * R<float>(cam + offsetof(SceneNode, world_matrix[2]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[14])) * R<float>(cam + offsetof(SceneNode, world_matrix[3])));
    const float t12 = (R<float>(cam + offsetof(SceneNode, world_matrix[11])) * R<float>(cam + offsetof(SceneNode, world_matrix[6]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[10])) * R<float>(cam + offsetof(SceneNode, world_matrix[7])));
    const float t15 = (R<float>(cam + offsetof(SceneNode, world_matrix[15])) * R<float>(cam + offsetof(SceneNode, world_matrix[6]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[14])) * R<float>(cam + offsetof(SceneNode, world_matrix[7])));
    const float t18 = (R<float>(cam + offsetof(SceneNode, world_matrix[15])) * R<float>(cam + offsetof(SceneNode, world_matrix[10]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[14])) * R<float>(cam + offsetof(SceneNode, world_matrix[11])));
    const float t35 = ((R<float>(cam + offsetof(SceneNode, world_matrix[5])) * t18) - (R<float>(cam + offsetof(SceneNode, world_matrix[9])) * t15)) + (R<float>(cam + offsetof(SceneNode, world_matrix[13])) * t12);
    const float t36 = ((R<float>(cam + offsetof(SceneNode, world_matrix[13])) * t6) - (R<float>(cam + offsetof(SceneNode, world_matrix[9])) * t10)) + (R<float>(cam + offsetof(SceneNode, world_matrix[1])) * t18);
    const float t37 = ((R<float>(cam + offsetof(SceneNode, world_matrix[13])) * t3) - (R<float>(cam + offsetof(SceneNode, world_matrix[5])) * t10)) + (R<float>(cam + offsetof(SceneNode, world_matrix[1])) * t15);
    const float t38 = ((R<float>(cam + offsetof(SceneNode, world_matrix[9])) * t3) - (R<float>(cam + offsetof(SceneNode, world_matrix[5])) * t6)) + (R<float>(cam + offsetof(SceneNode, world_matrix[1])) * t12);
    const float t47 = (t37 * R<float>(cam + offsetof(SceneNode, world_matrix[8]))) + (t35 * R<float>(cam + offsetof(SceneNode, world_matrix[0])));
    const float t48 = (t36 * R<float>(cam + offsetof(SceneNode, world_matrix[4]))) + (t38 * R<float>(cam + offsetof(SceneNode, world_matrix[12])));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t55 = (R<float>(cam + offsetof(SceneNode, world_matrix[5])) * R<float>(cam + offsetof(SceneNode, world_matrix[0]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[1])) * R<float>(cam + offsetof(SceneNode, world_matrix[4])));
    const float t58 = (R<float>(cam + offsetof(SceneNode, world_matrix[9])) * R<float>(cam + offsetof(SceneNode, world_matrix[0]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[8])) * R<float>(cam + offsetof(SceneNode, world_matrix[1])));
    const float t61 = (R<float>(cam + offsetof(SceneNode, world_matrix[13])) * R<float>(cam + offsetof(SceneNode, world_matrix[0]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[12])) * R<float>(cam + offsetof(SceneNode, world_matrix[1])));
    const float t65 = (R<float>(cam + offsetof(SceneNode, world_matrix[4])) * R<float>(cam + offsetof(SceneNode, world_matrix[9]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[8])) * R<float>(cam + offsetof(SceneNode, world_matrix[5])));
    const float t68 = (R<float>(cam + offsetof(SceneNode, world_matrix[4])) * R<float>(cam + offsetof(SceneNode, world_matrix[13]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[12])) * R<float>(cam + offsetof(SceneNode, world_matrix[5])));
    const float t70 = (R<float>(cam + offsetof(SceneNode, world_matrix[8])) * R<float>(cam + offsetof(SceneNode, world_matrix[13]))) - (R<float>(cam + offsetof(SceneNode, world_matrix[12])) * R<float>(cam + offsetof(SceneNode, world_matrix[9])));
    const float t71 = 1.0f / t51;
    const float t88 = -t71;
    const float t108 = ((t70 * R<float>(cam + offsetof(SceneNode, world_matrix[7]))) + (t65 * R<float>(cam + offsetof(SceneNode, world_matrix[15])))) - (t68 * R<float>(cam + offsetof(SceneNode, world_matrix[11])));
    const float t113 = ((t70 * R<float>(cam + offsetof(SceneNode, world_matrix[3]))) + (t58 * R<float>(cam + offsetof(SceneNode, world_matrix[15])))) - (t61 * R<float>(cam + offsetof(SceneNode, world_matrix[11])));
    const float t118 = ((t68 * R<float>(cam + offsetof(SceneNode, world_matrix[3]))) + (t55 * R<float>(cam + offsetof(SceneNode, world_matrix[15])))) - (t61 * R<float>(cam + offsetof(SceneNode, world_matrix[7])));
    const float t123 = ((t65 * R<float>(cam + offsetof(SceneNode, world_matrix[3]))) + (t55 * R<float>(cam + offsetof(SceneNode, world_matrix[11])))) - (t58 * R<float>(cam + offsetof(SceneNode, world_matrix[7])));
    const float t129 = ((t70 * R<float>(cam + offsetof(SceneNode, world_matrix[6]))) + (t65 * R<float>(cam + offsetof(SceneNode, world_matrix[14])))) - (t68 * R<float>(cam + offsetof(SceneNode, world_matrix[10])));
    const float t134 = ((t70 * R<float>(cam + offsetof(SceneNode, world_matrix[2]))) + (t58 * R<float>(cam + offsetof(SceneNode, world_matrix[14])))) - (t61 * R<float>(cam + offsetof(SceneNode, world_matrix[10])));
    const float t140 = ((t68 * R<float>(cam + offsetof(SceneNode, world_matrix[2]))) + (t55 * R<float>(cam + offsetof(SceneNode, world_matrix[14])))) - (t61 * R<float>(cam + offsetof(SceneNode, world_matrix[6])));
    const float t143 = ((t65 * R<float>(cam + offsetof(SceneNode, world_matrix[2]))) + (t55 * R<float>(cam + offsetof(SceneNode, world_matrix[10])))) - (t58 * R<float>(cam + offsetof(SceneNode, world_matrix[6])));
    W<float>(p + offsetof(Scene, frustums.matrices[0]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t35) : 1.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[1]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t88 * t36) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[2]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t37) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[3]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t88 * t38) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[4]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t88 * (((R<float>(cam + offsetof(SceneNode, world_matrix[4])) * t18) - (R<float>(cam + offsetof(SceneNode, world_matrix[8])) * t15)) + (R<float>(cam + offsetof(SceneNode, world_matrix[12])) * t12))) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[5]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * (((R<float>(cam + offsetof(SceneNode, world_matrix[0])) * t18) - (R<float>(cam + offsetof(SceneNode, world_matrix[8])) * t10)) + (R<float>(cam + offsetof(SceneNode, world_matrix[12])) * t6))) : 1.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[6]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t88 * (((R<float>(cam + offsetof(SceneNode, world_matrix[0])) * t15) - (R<float>(cam + offsetof(SceneNode, world_matrix[4])) * t10)) + (R<float>(cam + offsetof(SceneNode, world_matrix[12])) * t3))) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[7]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * (((R<float>(cam + offsetof(SceneNode, world_matrix[0])) * t12) - (R<float>(cam + offsetof(SceneNode, world_matrix[4])) * t6)) + (R<float>(cam + offsetof(SceneNode, world_matrix[8])) * t3))) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[8]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t108) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[9]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t113 * t88) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[10]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t118) : 1.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[11]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t123 * t88) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[12]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t129 * t88) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[13]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t134) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[14]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t140 * t88) : 0.0f)));
    W<float>(p + offsetof(Scene, frustums.matrices[15]), ((((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t143) : 1.0f)));
}

/// A cull view of light `light` (its shadow camera + 0x398) appended to the light view list (scene + 0x1bb38); `index` is its place in
/// that list. Its frustum and matrix go to the shared slot index + 1; a statistics record is added; then the view is culled inline, or,
/// for a cached shadow (light + 0x238 bit 3), culled once into the light's cache view (first time only: light + 0x241 bit 3) and a
/// second view for the moving objects is made and culled by jobs.
void LightView(u64 p, u64 light, u32 index) {
    light_views.fetch_add(1, std::memory_order_relaxed);
    const u64 w = NewView(p);
    Link(p + offsetof(Scene, first_light_view), p + offsetof(Scene, last_light_view), w);
    W<u64>(w + offsetof(CullView, caster_list), R<u64>(light + offsetof(Light, caster_list)));
    Copy(w + offsetof(CullView, view_projection), R<u64>(light + offsetof(Light, shadow_source)) + offsetof(SceneCamera, view_projection), 0x40);
    SwapRef(w + offsetof(CullView, camera), Snapshot(R<u64>(light + offsetof(Light, shadow_source)), false));
    W<u64>(w + offsetof(CullView, render_target), R<u64>(p + offsetof(Scene, render_target)));
    Copy(w + offsetof(CullView, eye), R<u64>(w + offsetof(CullView, camera)) + offsetof(ViewCamera, position), 0x10);
    Planes(w, R<u64>(light + offsetof(Light, shadow_source)));
    const u32 slot = index + 1;
    ShareFrustum(p, slot, w + offsetof(CullView, frustum_planes));
    Copy(p + offsetof(Scene, frustums.matrices) + sizeof(Matrix) * slot, R<u64>(light + offsetof(Light, shadow_source)) + offsetof(SceneNode, world_to_local), 0x40);
    ArrayPush8(w + offsetof(CullView, lights), light);
    const u64 stat = PushStat(p + offsetof(Scene, light_statistics));
    if ((R<u8>(light + offsetof(Light, shadow_flags)) & 8) == 0) {
        InlineCull(p, w, stat);
        return;
    }
    // Cached shadow: which of the two cache slots (scene + 0x1bb48 / + 0x1bb50) holds the light, else the next one by turns.
    u8 cache = 0;
    if (R<u64>(p + offsetof(Scene, kept_shadow_lights[0])) != light) {
        cache = 1;
        if (R<u64>(p + offsetof(Scene, kept_shadow_lights[1])) != light) {
            const u32 turn = R<u32>(p + offsetof(Scene, kept_shadow_turn));
            cache = turn & 1;
            W<u32>(p + offsetof(Scene, kept_shadow_turn), turn + 1);
            W<u64>(p + offsetof(Scene, kept_shadow_lights) + 8ull * (turn & 1), light);
        }
    }
    const u32 flags = R<u32>(w + offsetof(CullView, view_flags));
    W<u32>(w + offsetof(CullView, view_flags), flags | 0x100);
    W<u8>(w + offsetof(CullView, kept_shadow_slot), cache);
    if ((R<u32>(light + offsetof(Light, light_flags)) & 0x800) == 0) {
        W<u32>(w + offsetof(CullView, view_flags), flags | 0x300);
        InlineCull(p, w, stat);
        W<u32>(light + offsetof(Light, light_flags), R<u32>(light + offsetof(Light, light_flags)) | 0x800);
    }
    cached_views.fetch_add(1, std::memory_order_relaxed);
    TLG_C_PATH("a3_cached_light_shadow", "cached light shadow view for light {:#x}", light);
    const u64 m = NewView(p);
    W<u64>(m + offsetof(CullView, caster_list), R<u64>(light + offsetof(Light, caster_list)));
    Copy(m + offsetof(CullView, view_projection), R<u64>(light + offsetof(Light, shadow_source)) + offsetof(SceneCamera, view_projection), 0x40);
    SwapRef(m + offsetof(CullView, camera), Snapshot(R<u64>(light + offsetof(Light, shadow_source)), false));
    W<u64>(m + offsetof(CullView, render_target), R<u64>(p + offsetof(Scene, render_target)));
    Copy(m + offsetof(CullView, eye), R<u64>(m + offsetof(CullView, camera)) + offsetof(ViewCamera, position), 0x10);
    Planes(m, R<u64>(light + offsetof(Light, shadow_source)));
    ArrayPush8(m + offsetof(CullView, lights), light);
    W<u64>(w + offsetof(CullView, moving_view), m);
    W<u32>(m + offsetof(CullView, view_flags), R<u32>(m + offsetof(CullView, view_flags)) | 0x500);
    W<u8>(m + offsetof(CullView, kept_shadow_slot), cache);
    SpawnCall(p, m, 1, At::InlineCullStage, 1);
    W<u32>(m + offsetof(CullView, view_kind), 1);
}

/// The sun's cascades for view `v0`: the engine's cascade setup (environment "_default_env_cs") fills a description copied to v0 + 0x340;
/// each cascade gets a view (in v0's list + 0x328) with its light matrices (+ 0x50, + 0x90) and their product (+ 0x10), its near plane
/// (+ 0x150) and frustum; the ones the setup marks for drawing this frame share their frustum (slot cascade + 5) and matrix (slot
/// cascade + 1) and are culled by jobs.
void Cascades(u64 p, u64 v0, u64 sun) {
    const u32 name = StaticName(At::DefaultEnvCascadesName, At::DefaultEnvCascadesNameReady, At::TextDefaultEnvCs, 0xf);
    const u64 env = NamedOfClass(name, At::EnvironmentClass);
    alignas(32) u8 out[sizeof(CascadeDescription)] = {};
    const u64 o = reinterpret_cast<u64>(out);
    CascadeSetup(env, R<u64>(v0 + offsetof(CullView, camera)), sun, o);
    Copy(v0 + offsetof(CullView, cascades), o, offsetof(CascadeDescription, stored_far) + sizeof(u64));
    const u32 n = R<u32>(o + offsetof(CascadeDescription, cascade_count));
    for (u32 c = 0; c < n; ++c) {
        cascade_views.fetch_add(1, std::memory_order_relaxed);
        const u64 w = NewView(p);
        Link(v0 + offsetof(CullView, first_cascade_view), v0 + offsetof(CullView, last_cascade_view), w);
        Copy(w + offsetof(CullView, light_view), o + sizeof(Matrix) * c, sizeof(Matrix));
        Copy(w + offsetof(CullView, light_projection), o + offsetof(CascadeDescription, projections) + sizeof(Matrix) * c, sizeof(Matrix));
        float r[16];
        for (u32 i = 0; i < 4; ++i) {
            const u64 a = w + offsetof(CullView, light_view) + sizeof(Float4) * i, b = w + offsetof(CullView, light_projection);
            for (u32 k = 0; k < 4; ++k) {
                r[4 * i + k] = (R<float>(ItemAt<float>(b, 4) + 4 * k) * R<float>(ItemAt<float>(a, 1)) + R<float>(b + 4 * k) * R<float>(a)) +
                               (R<float>(ItemAt<float>(b, 8) + 4 * k) * R<float>(ItemAt<float>(a, 2)) + R<float>(ItemAt<float>(b, 12) + 4 * k) * R<float>(ItemAt<float>(a, 3)));
            }
        }
        std::memcpy(reinterpret_cast<void*>(w + offsetof(CullView, view_projection)), r, 64);
        SwapRef(w + offsetof(CullView, camera), Snapshot(R<u64>(sun + offsetof(Light, shadow_source)), false));
        W<u64>(w + offsetof(CullView, render_target), R<u64>(p + offsetof(Scene, render_target)));
        const float x1 = -R<float>(w + offsetof(CullView, light_view[13])), x0 = R<float>(w + offsetof(CullView, light_view[12])), x2 = R<float>(w + offsetof(CullView, light_view[14]));
        W<float>(w + offsetof(CullView, eye[0]), ((x1 * R<float>(w + offsetof(CullView, light_view[1]))) - (x0 * R<float>(w + offsetof(CullView, light_view[0])))) - (x2 * R<float>(w + offsetof(CullView, light_view[2]))));
        W<float>(w + offsetof(CullView, eye[1]), ((x1 * R<float>(w + offsetof(CullView, light_view[5]))) - (x0 * R<float>(w + offsetof(CullView, light_view[4])))) - (x2 * R<float>(w + offsetof(CullView, light_view[6]))));
        W<float>(w + offsetof(CullView, eye[2]), ((x1 * R<float>(w + offsetof(CullView, light_view[9]))) - (x0 * R<float>(w + offsetof(CullView, light_view[8])))) - (x2 * R<float>(w + offsetof(CullView, light_view[10]))));
        W<u32>(w + offsetof(CullView, eye[3]), 0x3f800000u);
        PlanesCall(w + offsetof(CullView, frustum_planes), w + offsetof(CullView, view_projection));
        ArrayPush8(w + offsetof(CullView, lights), sun);
        const bool draw = (c > 1 || R<u32>(o + offsetof(CascadeDescription, drawn_near_count)) != 0) && (c != 2 || R<u32>(o + offsetof(CascadeDescription, near_redraw)) != 0) && (c != 3 || R<u32>(o + offsetof(CascadeDescription, far_redraw)) != 0) &&
                          (c != 2 || R<u64>(o + offsetof(CascadeDescription, stored_near)) == 0) && (c != 3 || R<u64>(o + offsetof(CascadeDescription, stored_far)) == 0) &&
                          (c != 0 || R<float>(o + offsetof(CascadeDescription, splits[0])) > R<float>(Global(At::Number0_16)));
        if (draw) {
            cascades_culled.fetch_add(1, std::memory_order_relaxed);
            ShareFrustum(p, c + 5, w + offsetof(CullView, frustum_planes));
            Copy(p + offsetof(Scene, frustums.matrices) + sizeof(Matrix) * (c + 1), w + offsetof(CullView, light_view), 0x40);
            SpawnCall(p, w, 2, At::CascadeCullStage, 1);
            W<u32>(w + offsetof(CullView, view_kind), 3);
        }
    }
}

void SpawnCall(u64 p, u64 v, u32 pass, u64 cats, u32 n) {
    SpawnChecked(p, v, pass, Global(cats), n);
    const u32 k = pass < 3 ? pass : 2;
    c_spawn[k].fetch_add(1, std::memory_order_relaxed);
    c_sources[k].fetch_add(R<u32>(p + offsetof(Scene, lists.volumes.count)), std::memory_order_relaxed);
    c_volumes[k].fetch_add(R<u32>(v + offsetof(CullView, used_volume_count)), std::memory_order_relaxed);
    c_subvolumes[k].fetch_add(R<u32>(v + offsetof(CullView, used_opening_count)), std::memory_order_relaxed);
    c_lights[k].fetch_add(R<u32>(v + offsetof(CullView, lights.count)), std::memory_order_relaxed);
    for (u32 i = 0; i < n; ++i) {
        c_objects[k].fetch_add(R<u32>(p + offsetof(Scene, lists.view_lists[0].count) + sizeof(GameArray) * R<s32>(Global(cats) + 4ull * i)), std::memory_order_relaxed);
    }
}

/// A draw list sorted by the C library qsort with the engine's order.
void Sort(u64 base, u32 n, u64 compare) {
    sorts.fetch_add(1, std::memory_order_relaxed);
    const u64 order = compare == At::CompareByPriority   ? reinterpret_cast<u64>(&ByPriority)
                      : compare == At::CompareByMaterialName ? reinterpret_cast<u64>(&ByMaterialName)
                      : compare == At::CompareNearFirst ? reinterpret_cast<u64>(&NearFirst)
                                              : reinterpret_cast<u64>(&FarFirst);
    CallA(At::Sort, base, u64{n}, u64{16}, order);
}

/// Waits for the view's cull jobs (pending counters + 0x5d0); a list keeps at most what its job saw (+ 0x624) for the category it filled
/// (+ 0x678).
void FinishView(u64 w) {
    for (u32 j = 0; j < R<u32>(w + offsetof(CullView, job_category_count)); ++j) {
        u32 tries = 0;
        while (std::atomic_ref<u32>(*reinterpret_cast<u32*>(w + offsetof(CullView, pending_jobs) + 4ull * j)).load(std::memory_order_acquire) != 0) {
            Backoff(tries);
        }
        const s32 list = R<s32>(w + offsetof(CullView, job_categories) + 4ull * j);
        const u32 seen = R<u32>(w + offsetof(CullView, kept_objects) + 4ull * j);
        const u64 at = w + offsetof(CullView, draw_lists[0].count) + sizeof(GameArray) * static_cast<s64>(list);
        if (R<u32>(at) > seen) {
            W<u32>(at, seen);
        }
    }
}

/// The lists of view `w` to sort and their orders, by the view's kind (+ 0x6d0): 1 extra camera / light, 2 the camera view (front to back
/// for the first camera view unless the render world asks otherwise, plus its six material lists), 3 cascade.
template <class F>
void ListsOf(u64 p, u64 w, F&& list) {
    const u32 kind = R<u32>(w + offsetof(CullView, view_kind));
    if (kind == 1 || kind == 2) {
        const u64 settings = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)) + offsetof(World, settings_resource));
        if (R<u32>(settings + offsetof(ViewEnvironment, sort_by_distance)) == 0 && R<u64>(p + offsetof(Scene, first_camera_view)) == w) {
            list(R<u64>(w + offsetof(CullView, draw_lists[0].data)), R<u32>(w + offsetof(CullView, draw_lists[0].count)), At::CompareByMaterialName);
        } else if (R<u32>(w + offsetof(CullView, draw_lists[0].count)) >= 2) {
            list(R<u64>(w + offsetof(CullView, draw_lists[0].data)), R<u32>(w + offsetof(CullView, draw_lists[0].count)), At::CompareNearFirst);
        }
        if (kind == 2) {
            for (u32 k = 0; k < 6; ++k) {
                const u64 l = w + offsetof(CullView, draw_lists[6]) + sizeof(GameArray) * k;
                if (R<u32>(l + offsetof(GameArray, count)) >= 2) {
                    list(R<u64>(l), R<u32>(l + offsetof(GameArray, count)), At::CompareViews);
                }
            }
        }
    } else if (kind == 3 && R<u32>(w + offsetof(CullView, draw_lists[0].count)) >= 2) {
        list(R<u64>(w + offsetof(CullView, draw_lists[0].data)), R<u32>(w + offsetof(CullView, draw_lists[0].count)), At::CompareByPriority);
    }
}

void CullViews(u64 p) {
    body_runs.fetch_add(1, std::memory_order_relaxed);
    SpinLock(p);
    W<u32>(p + offsetof(Scene, light_statistics.count), 0);
    Zero(p + offsetof(Scene, kept_object_count), 0x10);
    Zero(p + offsetof(Scene, cleared_by_cull), sizeof(Scene::cleared_by_cull));
    W<u32>(p + offsetof(Scene, view_count), 0);
    W<u32>(p + offsetof(Scene, frustums.used_bits), 0);
    Zero(p + offsetof(Scene, first_camera_view), offsetof(Scene, kept_shadow_lights) - offsetof(Scene, first_camera_view));
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    if (R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, paused)) == 0) {
        EnvScroll(R<u64>(R<u64>(world + offsetof(World, settings_resource)) + offsetof(ViewEnvironment, sky_settings)));
    }
    CameraSettings(world);
    {
        const u32 n = R<u32>(p + offsetof(Scene, lists.lights.count));
        const u64 list = R<u64>(p + offsetof(Scene, lists.lights.data));
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(list + 8ull * i);
            if ((R<u8>(o + offsetof(SceneNode, update_flags)) & 0x40) == 0) {
                CallA(At::ViewOfCamera, o);
            }
        }
    }
    const u64 cam = R<u64>(world + offsetof(World, active_camera));
    WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    CallA(At::SyncNodeTransform, cam);
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    CallA(At::RefreshNodeTree, cam, u64{0});
    WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
    CallA(At::StepCamera, cam);
    {
        // The camera cut flag for the frame: a cut was requested (App + 0xf80, cleared here) or the frame step is 0.
        const u64 app = R<u64>(Global(At::App));
        const bool cut = R<u32>(app + offsetof(GameApp, camera_cut_wanted)) != 0 || !Differs(0.0f, R<float>(app + offsetof(GameApp, scaled_step)));
        W<u32>(p + offsetof(Scene, lists.camera_cut), cut ? 1u : 0u);
        W<u32>(p + offsetof(Scene, lists.frame_step), R<u32>(app + offsetof(GameApp, scaled_step)));
        W<u32>(app + offsetof(GameApp, camera_cut_wanted), 0);
    }

    // The camera view: 10 categories of the scene, culled by jobs.
    camera_views.fetch_add(1, std::memory_order_relaxed);
    const u64 shot = Snapshot(cam, true);
    const u64 stamp = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, screen_target));
    const u64 v = NewView(p);
    Link(p + offsetof(Scene, first_camera_view), p + offsetof(Scene, last_camera_view), v);
    Copy(v + offsetof(CullView, view_projection), cam + offsetof(SceneCamera, view_projection), 0x40);
    SwapRef(v + offsetof(CullView, camera), shot);
    W<u64>(v + offsetof(CullView, render_target), stamp);
    Copy(v + offsetof(CullView, eye), shot + offsetof(ViewCamera, position), 0x10);
    Planes(v, cam);
    ShareFrustum(p, 0, cam + offsetof(SceneCamera, frustum_planes));
    CameraInverse(p, cam);
    SpawnCall(p, v, 0, At::ViewCullStage, 10);
    W<u32>(v + offsetof(CullView, view_kind), 2);
    {
        u32 drawn = R<u32>(p + offsetof(Scene, kept_object_count)), total = R<u32>(p + offsetof(Scene, object_count));
        for (u32 i = 0; i < 13; ++i) {
            drawn += R<u32>(v + offsetof(CullView, draw_lists[0].count) + sizeof(GameArray) * i);
            total += R<u32>(p + offsetof(Scene, lists.view_lists[0].count) + sizeof(GameArray) * i);
        }
        W<u32>(p + offsetof(Scene, kept_object_count), drawn);
        W<u32>(p + offsetof(Scene, object_count), total);
        W<u32>(p + offsetof(Scene, light_count), R<u32>(p + offsetof(Scene, lists.lights.count)));
        W<u32>(p + offsetof(Scene, kept_light_count), R<u32>(v + offsetof(CullView, lights.count)));
    }

    // Extra camera views (scene + 0x28, count + 0x30; the item's flags + 0xa0: bit 1 off, bit 2 = no shadows): one category, culled by
    // jobs; they share the camera snapshot.
    for (u32 i = 0; i < R<u32>(p + offsetof(Scene, extra_views.count)); ++i) {
        const u64 item = R<u64>(R<u64>(p + offsetof(Scene, extra_views.data)) + 8ull * i);
        if ((R<u8>(item + offsetof(RequestedView, flags)) & 2) != 0) {
            continue;
        }
        extra_views.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a3_extra_camera_view", "extra camera view");
        const u64 item_stamp = R<u64>(item + offsetof(RequestedView, render_target)), item_cam = R<u64>(item + offsetof(RequestedView, camera));
        const u64 w = NewView(p);
        Link(p + offsetof(Scene, first_camera_view), p + offsetof(Scene, last_camera_view), w);
        Copy(w + offsetof(CullView, view_projection), item_cam + offsetof(SceneCamera, view_projection), 0x40);
        SwapRef(w + offsetof(CullView, camera), shot);
        W<u64>(w + offsetof(CullView, render_target), item_stamp);
        Copy(w + offsetof(CullView, eye), shot + offsetof(ViewCamera, position), 0x10);
        if ((R<u8>(item + offsetof(RequestedView, flags)) & 4) != 0) {
            W<u32>(w + offsetof(CullView, view_flags), 0x80);
        }
        Planes(w, item_cam);
        SpawnCall(p, w, 0, At::ShadowViewCullStage, 1);
        W<u32>(w + offsetof(CullView, view_kind), 1);
    }
    W<u32>(p + offsetof(Scene, extra_views.count), 0);

    // Per camera view (shadows on: + 0x5b8 bit 7 clear): its shadowed lights (+ 0x2f0, count + 0x320; three when a sun takes the fourth
    // slot) each get one light view, shared between camera views; the views' indices go to + 0x310. Then the sun's cascades.
    for (u64 v0 = R<u64>(p + offsetof(Scene, first_camera_view)); v0 != 0; v0 = R<u64>(v0)) {
        if (static_cast<s8>(R<u8>(v0 + offsetof(CullView, view_flags))) < 0) {
            continue;
        }
        s32 found[4] = {-1, -1, -1, -1};
        const u32 count = R<u32>(v0 + offsetof(CullView, shadowed_light_count));
        if (R<u64>(v0 + offsetof(CullView, sun)) != 0 && count == 4) {
            W<u32>(v0 + offsetof(CullView, shadowed_light_count), 3);
        }
        if (R<u32>(v0 + offsetof(CullView, shadowed_light_count)) != 0) {
            for (u32 i = 0; i < R<u32>(v0 + offsetof(CullView, shadowed_light_count)); ++i) {
                const u64 light = R<u64>(v0 + offsetof(CullView, shadowed_lights) + 8ull * i);
                u32 index = 0;
                bool have = false;
                for (u64 w = R<u64>(p + offsetof(Scene, first_light_view)); w != 0; w = R<u64>(w), ++index) {
                    if (R<u64>(R<u64>(w + offsetof(CullView, lights.data))) == light) {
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
        std::memcpy(reinterpret_cast<void*>(v0 + offsetof(CullView, light_view_index)), found, 16);
        if (const u64 sun = R<u64>(v0 + offsetof(CullView, sun)); sun != 0) {
            Cascades(p, v0, sun);
        }
    }

    // Wait for every view's cull jobs, then the draw lists are sorted (FinishView, ListsOf).
    for (u32 vi = 0; vi < R<u32>(p + offsetof(Scene, view_count)); ++vi) {
        const u64 w = p + ViewBase + ViewStride * vi;
        FinishView(w);
        ListsOf(p, w, [](u64 base, u32 n, u64 compare) { Sort(base, n, compare); });
    }
    SpinUnlock(p);
}
} // namespace

u64 PS4_SYSV_ABI SceneCullBody(u64 p, u64, u64, u64, u64, u64, u64, u64) {
    CullViews(p);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SceneCullTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 p = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, scene));
    CullViews(p);
    return 1ull << 63;
}

u32 ShadowFilterSize(u32 real) {
    const u32 base = shadow_base.load(std::memory_order_relaxed);
    return base >= 64 && real > base ? base : real;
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
