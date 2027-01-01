// SPDX-License-Identifier: GPL-2.0-or-later
// The scene-to-frame snapshot (SceneDraw) done by our code. Written from the engine's code as it stands in the game program (asm
// and decompile side by side, float order traced from the asm; no decompiler output copied).

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <immintrin.h>
#include <string_view>
#include <utility>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "base/log.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/render_device.h"
#include "arico/binding/animation.h"
#include "arico/binding/batch.h"
#include "arico/binding/camera.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/decal.h"
#include "arico/binding/draw_item.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/frame_stack.h"
#include "arico/binding/game_function_tables.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/light.h"
#include "arico/binding/light_volume.h"
#include "arico/binding/material.h"
#include "arico/binding/mesh.h"
#include "arico/binding/occluder.h"
#include "arico/binding/particles.h"
#include "arico/binding/post_targets.h"
#include "arico/binding/primitives.h"
#include "arico/binding/render_view.h"
#include "arico/binding/scene.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/scene_views.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/skeleton.h"
#include "arico/binding/spawner.h"
#include "arico/binding/texture.h"
#include "arico/binding/view_environment.h"
#include "arico/binding/wind.h"
#include "arico/binding/world.h"
#include "arico/diag/switch_reader.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/slot_ring.h"
#include "arico/frame/native_scene_draw.h"
#include "arico/device/frame_features.h"
#include "arico/frame/native_render_scene.h"
#include "arico/diag/native_test_delay.h"
#include "arico/systems/native_frame_rates.h"
#include "arico/diag/trims.h"
#include "arico/systems/native_game_time.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/workers.h"
#include "platform/vkb_precise_wait.h"

namespace Core::NativeSceneDraw {
using namespace Core::Binding;
using namespace Core::NativeGuest;
namespace {
std::atomic<u64> task_runs{0}, body_runs{0}, views{0}, main_views{0}, extra_views{0}, spawners_stepped{0}, wind_sources{0};
float Neg(float x) {
    return -x;
}
u64 AlignUp16(u64 x) {
    return (x + 15) & ~u64{15};
}
void AddLight(u64 v, u64 l);
void BatchCall(u64 fd, u64 list, u64 obj, u64 mask, float dist);
void BatchConstants(u64 fd, u64 obj, u64 v, u64 head, bool near);
namespace SceneBatches {
void Begin();
void Flush(u64 fd);
void End(u64 fd);
} // namespace SceneBatches
void AddViewChecked(u64 fd, u64 cam, u64 v, u32 flags);
/// A view record (level 2; the engine's is AddSceneView).
void ViewCall(u64 fd, u64 cam, u64 v, u32 flags) {
    AddViewChecked(fd, cam, v, flags);
}
/// One light into a view record (level 2).
void LightCall(u64 v, u64 l) {
    AddLight(v, l);
}
} // namespace

// ===== part 1: head, skin records, extra views =====
namespace {
constexpr u64 ViewStride = sizeof(RenderView), ViewBase = offsetof(FrameData, views);
/// FrameData_BuildBatches BuildBatchesReturn for each 16-byte entry of a draw list (count read once): (fd, 0, object, 0, xmm0 = 0).
void AddBatches(u64 fd, u64 list, u32 n) {
    for (u32 i = 0; i < n; ++i) {
        BatchCall(fd, 0, R<u64>(list + sizeof(DrawListEntry) * i), 0, 0.f);
    }
}
/// The 64 bytes at DefaultMatrix (a default 4x4 matrix) into a view record field.
void DefaultMatrix(u64 at) {
    std::memcpy(reinterpret_cast<void*>(at), reinterpret_cast<const void*>(Global(At::DefaultMatrix)), 64);
}
/// The scene's spin lock (scene + 0): 0 -> 1; the engine waits 100 us PS4 timer steps between tries, ours backs off.
void SceneLock(u64 scene) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(scene));
    u32 tries = 0;
    for (u32 free = 0; !lock.compare_exchange_strong(free, 1u); free = 0) {
        Backoff(tries);
    }
}
/// A view's extra record (view + 0x5b0, e.g. a reflection or second eye): a copy of the current record's head, default matrices, its
/// own lights and batches; the current record pointer comes back after it.
void ExtraView(u64 fd, u64 view, u64 extra) {
    const u64 cur = R<u64>(fd + offsetof(FrameData, current_view));
    W<u64>(fd + offsetof(FrameData, outer_view), cur);
    const u32 n = R<u32>(fd + offsetof(FrameData, view_count));
    W<u32>(fd + offsetof(FrameData, view_count), n + 1);
    const u64 rec = fd + ViewBase + ViewStride * n;
    std::memcpy(reinterpret_cast<void*>(rec), reinterpret_cast<const void*>(cur), offsetof(RenderView, jittered_view_projection));
    std::memcpy(reinterpret_cast<void*>(rec + offsetof(RenderView, camera_position)), reinterpret_cast<const void*>(R<u64>(fd + offsetof(FrameData, outer_view)) + offsetof(RenderView, camera_position)), 16);
    DefaultMatrix(rec + offsetof(RenderView, jittered_view_projection));
    const u64 src = R<u64>(fd + offsetof(FrameData, outer_view));
    std::memcpy(reinterpret_cast<void*>(rec + offsetof(RenderView, forward)), reinterpret_cast<const void*>(src + offsetof(RenderView, forward)), 16);
    W<u64>(rec + offsetof(RenderView, output), R<u64>(src + offsetof(RenderView, output)));
    SwapRef(rec + offsetof(RenderView, camera), R<u64>(src + offsetof(RenderView, camera)));
    W<u64>(rec + offsetof(RenderView, sky_texture), 0);
    W<u32>(rec + offsetof(RenderView, view_flags), 0x504);
    DefaultMatrix(rec + offsetof(RenderView, viewport_scale));
    W<u64>(R<u64>(fd + offsetof(FrameData, outer_view)) + offsetof(RenderView, extra_view), rec);
    W<u64>(fd + offsetof(FrameData, current_view), rec);
    W<u8>(rec + offsetof(RenderView, kept_shadow_slot), R<u8>(extra + offsetof(CullView, kept_shadow_slot)));
    LightCall(R<u64>(fd + offsetof(FrameData, current_view)), R<u64>(R<u64>(extra + offsetof(CullView, lights.data))));
    AddBatches(fd, R<u64>(extra + offsetof(CullView, draw_lists[0].data)), R<u32>(extra + offsetof(CullView, draw_lists[0].count)));
    W<u64>(fd + offsetof(FrameData, current_view), R<u64>(fd + offsetof(FrameData, outer_view)));
    W<u64>(fd + offsetof(FrameData, outer_view), 0);
}
} // namespace

// ===== part 2: main view loop (1e16890 .. 1e195a6) =====
namespace {
struct M4 {
    float m[4][4];
};
M4 LoadM4(u64 at) {
    M4 r;
    std::memcpy(&r, reinterpret_cast<const void*>(at), 64);
    return r;
}
void StoreM4(u64 at, const M4& v) {
    std::memcpy(reinterpret_cast<void*>(at), &v, 64);
}
/// The engine's row-times-matrix sum: (a1 b1 + a0 b0) + (a2 b2 + a3 b3) per column (the order of its inlined 4x4 product).
float RowP(const float* a, const M4& b, int k) {
    return (a[1] * b.m[1][k] + a[0] * b.m[0][k]) + (a[2] * b.m[2][k] + a[3] * b.m[3][k]);
}
/// The other order seen for some rows: (a0 b0 + a3 b3) + (a1 b1 + a2 b2).
float RowQ(const float* a, const M4& b, int k) {
    return (a[0] * b.m[0][k] + a[3] * b.m[3][k]) + (a[1] * b.m[1][k] + a[2] * b.m[2][k]);
}
M4 MulP(const M4& a, const M4& b) {
    M4 r;
    for (int i = 0; i < 4; ++i) {
        for (int k = 0; k < 4; ++k) {
            r.m[i][k] = RowP(a.m[i], b, k);
        }
    }
    return r;
}
/// sqrt as the engine writes it (rsqrtss + one Newton step), 0 for 0.
float EngLen(float sq) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
    const float v = (((y * y) * sq) + -3.0f) * ((y * -0.5f) * sq);
    return sq == 0.f ? 0.f : v;
}
float LenRow3(u64 at) {
    const float x = R<float>(at), y = R<float>(ItemAt<float>(at, 1)), z = R<float>(ItemAt<float>(at, 2));
    return EngLen((y * y + x * x) + z * z);
}
/// The engine's 4x4 inverse by cofactors (|det| <= 1e-5 or NaN: the default matrix DefaultMatrix). Rows a, b, c, d of `e`.
M4 Inverse4(const M4& e) {
    const float *a = e.m[0], *b = e.m[1], *c = e.m[2], *d = e.m[3];
    const float t389 = b[3] * a[2] - b[2] * a[3];
    const float t392 = c[3] * a[2] - c[2] * a[3];
    const float t395 = a[2] * d[3] - d[2] * a[3];
    const float t398 = c[3] * b[2] - c[2] * b[3];
    const float t401 = b[2] * d[3] - d[2] * b[3];
    const float t404 = c[2] * d[3] - d[2] * c[3];
    const float t421 = ((b[1] * t404) - (c[1] * t401)) + (d[1] * t398);
    const float t422 = ((d[1] * t392) - (c[1] * t395)) + (a[1] * t404);
    const float t423 = ((d[1] * t389) - (b[1] * t395)) + (a[1] * t401);
    const float t424 = ((c[1] * t389) - (b[1] * t392)) + (a[1] * t398);
    const float p = (t423 * c[0]) + (t421 * a[0]);
    const float q = (t424 * d[0]) + (t422 * b[0]);
    const float det = p - q;
    const float absdet = 0.f < det ? det : (q - p);
    if (!(absdet > 1e-5f)) {
        return LoadM4(Global(At::DefaultMatrix));
    }
    const float t441 = b[1] * a[0] - a[1] * b[0];
    const float t445 = c[1] * a[0] - c[0] * a[1];
    const float t447 = d[1] * a[0] - d[0] * a[1];
    const float t450 = b[0] * c[1] - c[0] * b[1];
    const float t453 = b[0] * d[1] - d[0] * b[1];
    const float t456 = c[0] * d[1] - d[0] * c[1];
    const float inv = 1.0f / det, ninv = -inv;
    M4 r;
    r.m[0][0] = inv * t421;
    r.m[0][1] = ninv * t422;
    r.m[0][2] = inv * t423;
    r.m[0][3] = ninv * t424;
    r.m[1][0] = (((b[0] * t404) - (c[0] * t401)) + (d[0] * t398)) * ninv;
    r.m[1][1] = (((a[0] * t404) - (c[0] * t395)) + (d[0] * t392)) * inv;
    r.m[1][2] = (((a[0] * t401) - (b[0] * t395)) + (d[0] * t389)) * ninv;
    r.m[1][3] = (((a[0] * t398) - (b[0] * t392)) + (c[0] * t389)) * inv;
    r.m[2][0] = inv * (((t456 * b[3]) + (t450 * d[3])) - (t453 * c[3]));
    r.m[2][1] = (((t456 * a[3]) + (t445 * d[3])) - (t447 * c[3])) * ninv;
    r.m[2][2] = inv * (((t453 * a[3]) + (t441 * d[3])) - (t447 * b[3]));
    r.m[2][3] = (((t450 * a[3]) + (t441 * c[3])) - (t445 * b[3])) * ninv;
    r.m[3][0] = (((t456 * b[2]) + (t450 * d[2])) - (t453 * c[2])) * ninv;
    r.m[3][1] = inv * (((t456 * a[2]) + (t445 * d[2])) - (t447 * c[2]));
    r.m[3][2] = (((t453 * a[2]) + (t441 * d[2])) - (t447 * b[2])) * ninv;
    r.m[3][3] = inv * (((t450 * a[2]) + (t441 * c[2])) - (t445 * b[2]));
    return r;
}
/// One cascade-split record (main view node `n`, 0x50..0xd0 two matrices): view = node matrix A (0x50) times B (0x90) into + 0x40, the
/// camera position from A's last row, default matrices, the slot under the parent record (+ 0x7a8, count + 0xa49).
void SplitView(u64 fd, u64 n, u32 flags, u32 mask) {
    const u64 cur = R<u64>(fd + offsetof(FrameData, current_view));
    W<u64>(fd + offsetof(FrameData, outer_view), cur);
    const u32 idx = R<u32>(fd + offsetof(FrameData, view_count));
    W<u32>(fd + offsetof(FrameData, view_count), idx + 1);
    const u64 rec = fd + ViewBase + ViewStride * idx;
    std::memcpy(reinterpret_cast<void*>(rec), reinterpret_cast<const void*>(n + offsetof(CullView, light_view)), 0x40);
    std::memcpy(reinterpret_cast<void*>(rec + offsetof(RenderView, projection)), reinterpret_cast<const void*>(n + offsetof(CullView, light_projection)), 0x40);
    const float a = R<float>(n + offsetof(CullView, light_view[12])), b = Neg(R<float>(n + offsetof(CullView, light_view[13]))), c = R<float>(n + offsetof(CullView, light_view[14]));
    W<float>(rec + offsetof(RenderView, camera_position[0]), ((b * R<float>(n + offsetof(CullView, light_view[1]))) - a * R<float>(n + offsetof(CullView, light_view[0]))) - c * R<float>(n + offsetof(CullView, light_view[2])));
    W<float>(rec + offsetof(RenderView, camera_position[1]), ((b * R<float>(n + offsetof(CullView, light_view[5]))) - a * R<float>(n + offsetof(CullView, light_view[4]))) - c * R<float>(n + offsetof(CullView, light_view[6])));
    W<float>(rec + offsetof(RenderView, camera_position[2]), ((b * R<float>(n + offsetof(CullView, light_view[9]))) - a * R<float>(n + offsetof(CullView, light_view[8]))) - c * R<float>(n + offsetof(CullView, light_view[10])));
    W<u32>(rec + offsetof(RenderView, camera_position[3]), 0x3f800000u);
    DefaultMatrix(rec + offsetof(RenderView, jittered_view_projection));
    SwapRef(rec + offsetof(RenderView, camera), 0); // exchange with 0, the old one released
    W<u64>(rec + offsetof(RenderView, output), 0);
    W<u64>(rec + offsetof(RenderView, sky_texture), 0);
    W<u32>(rec + offsetof(RenderView, view_flags), flags);
    DefaultMatrix(rec + offsetof(RenderView, viewport_scale));
    StoreM4(rec + offsetof(RenderView, view_projection), MulP(LoadM4(n + offsetof(CullView, light_view)), LoadM4(n + offsetof(CullView, light_projection))));
    const u64 parent = R<u64>(fd + offsetof(FrameData, outer_view));
    W<u32>(rec + offsetof(RenderView, split_index), R<u8>(parent + offsetof(RenderView, cascade_count)));
    W<u64>(rec + offsetof(RenderView, parent_view), parent);
    W<u64>(parent + offsetof(RenderView, cascade_views) + 8ull * R<u8>(parent + offsetof(RenderView, cascade_count)), rec);
    W<u8>(parent + offsetof(RenderView, cascade_count), R<u8>(parent + offsetof(RenderView, cascade_count)) + 1);
    W<u64>(fd + offsetof(FrameData, current_view), rec);
    const u64 list = R<u64>(n + offsetof(CullView, draw_lists[0].data));
    const u32 count = R<u32>(n + offsetof(CullView, draw_lists[0].count));
    for (u32 i = 0; i < count; ++i) {
        BatchCall(fd, 0, R<u64>(list + sizeof(DrawListEntry) * i), mask, 0.f);
    }
    W<u64>(fd + offsetof(FrameData, current_view), R<u64>(fd + offsetof(FrameData, outer_view)));
    W<u64>(fd + offsetof(FrameData, outer_view), 0);
}
/// Triangle corners of a mesh piece (`o`: matrix rows + 0x190..0x1c0, vertices + 0x248 (16 B), triangles + 0x278 (16 B: 3 indices),
/// count + 0x280) into `out` (3 x 16 B per triangle); returns the next free byte.
u64 TransformTriangles(u64 o, u64 out) {
    const u32 tris = R<u32>(o + offsetof(SceneOccluder, faces.count));
    const u64 idx = R<u64>(o + offsetof(SceneOccluder, faces.data));
    float r0[4], r1[4], r2[4], r3[4];
    for (u32 t = 0; t < tris; ++t) {
        for (u32 j = 0; j < 3; ++j) {
            const u64 vtx = R<u64>(o + offsetof(SceneOccluder, vertices.data)) + sizeof(Float4) * static_cast<u64>(static_cast<s64>(R<s32>(idx + sizeof(OccluderFace) * t + 4 * j)));
            std::memcpy(r0, reinterpret_cast<const void*>(o + offsetof(SceneNode, world_matrix)), 16);
            std::memcpy(r1, reinterpret_cast<const void*>(o + offsetof(SceneNode, world_matrix[4])), 16);
            std::memcpy(r2, reinterpret_cast<const void*>(o + offsetof(SceneNode, world_matrix[8])), 16);
            std::memcpy(r3, reinterpret_cast<const void*>(o + offsetof(SceneNode, world_matrix[12])), 16);
            const float x = R<float>(vtx), y = R<float>(ItemAt<float>(vtx, 1)), z = R<float>(ItemAt<float>(vtx, 2)), w = R<float>(ItemAt<float>(vtx, 3));
            for (u32 k = 0; k < 4; ++k) {
                W<float>(out + 4 * k, (y * r1[k] + x * r0[k]) + (z * r2[k] + w * r3[k]));
            }
            out += 16;
        }
    }
    return out;
}
/// A decal of a decal group (`e`): its 0x140-byte frame record (material id, cos of the fade angle, look values, colour, the world matrix
/// O * S * G, its product with the view and the inverse, the projector axes) appended to the view's decal list (+ 0x6a0).
void DecalRecord(u64 fd, u64 g, u64 e) {
    const u64 d = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
    W<u64>(fd + offsetof(FrameData, next_free), d + sizeof(DecalValues));
    W<u32>(fd + offsetof(FrameData, decal_count), R<u32>(fd + offsetof(FrameData, decal_count)) + 1);
    W<u32>(d, R<u64>(e + offsetof(Decal, material)) != 0 ? R<u32>(R<u64>(e + offsetof(Decal, material)) + offsetof(DecalMaterial, material_id)) : 0u);
    alignas(16) float rot[16], o[16], pos[4] = {R<float>(e + offsetof(Decal, position[0])), R<float>(e + offsetof(Decal, position[1])), R<float>(e + offsetof(Decal, position[2])), 1.0f};
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(At::QuaternionFromEuler))(reinterpret_cast<u64>(rot), R<float>(e + offsetof(Decal, rotation[0])),
                                                                                       R<float>(e + offsetof(Decal, rotation[1])), R<float>(e + offsetof(Decal, rotation[2])));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float, float)>(Global(At::MatrixFromRotationPositionScale))(
        reinterpret_cast<u64>(o), reinterpret_cast<u64>(rot), reinterpret_cast<u64>(pos), R<float>(e + offsetof(Decal, scale[0])), R<float>(e + offsetof(Decal, scale[1])),
        R<float>(e + offsetof(Decal, scale[2])));
    // S: the group's inverse scale (row lengths), or the default matrix when the volume is ~0
    const float la = LenRow3(g + offsetof(SceneNode, local_to_world)), lb = LenRow3(g + offsetof(SceneNode, local_to_world[4])), lc = LenRow3(g + offsetof(SceneNode, local_to_world[8]));
    const float lcb = lc * lb;
    const float vol = lcb * la;
    M4 s;
    if (std::fabs(vol) > 1e-5f) {
        const float inv = 1.0f / vol;
        const float lba = lb * la;
        s = M4{};
        s.m[0][0] = inv * lcb;
        s.m[1][1] = (lc * la) * inv;
        s.m[2][2] = inv * lba;
        s.m[3][3] = (lc * lba) * inv;
    } else {
        s = LoadM4(Global(At::DefaultMatrix));
    }
    M4 om;
    std::memcpy(&om, o, 64);
    const M4 w = MulP(om, MulP(s, LoadM4(g + offsetof(SceneNode, local_to_world))));
    StoreM4(d + offsetof(DecalValues, world_matrix), w);
    const M4 c = LoadM4(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, view_projection));
    M4 ev;
    for (int i = 0; i < 4; ++i) {
        for (int k = 0; k < 4; ++k) {
            ev.m[i][k] = i < 3 ? RowP(w.m[i], c, k) : RowQ(w.m[i], c, k);
        }
    }
    StoreM4(d + offsetof(DecalValues, world_view_projection), ev);
    StoreM4(d + offsetof(DecalValues, inverse_world_view_projection), Inverse4(ev));
    std::memcpy(reinterpret_cast<void*>(d + offsetof(DecalValues, side_axis)), &w.m[0], 16);
    for (int k = 0; k < 4; ++k) {
        W<float>(d + offsetof(DecalValues, projection_axis) + 4 * k, -w.m[2][k]);
    }
    std::memcpy(reinterpret_cast<void*>(d + offsetof(DecalValues, up_axis)), &w.m[1], 16);
    std::memset(reinterpret_cast<void*>(d + offsetof(DecalValues, zero_row)), 0, 16);
    const u32 flags = R<u32>(e + offsetof(Decal, own_values));
    const u64 m = R<u64>(e + offsetof(Decal, material));
    W<float>(d + offsetof(DecalValues, fade_cosine), reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(At::LibQuarterSine))(0.01745329238f * R<float>(e + offsetof(Decal, fade_angle)), 1, 0));
    W<u32>(d + offsetof(DecalValues, looks[0]), R<u32>((flags & 5) != 0 ? e + offsetof(Decal, looks) : m + offsetof(DecalMaterial, looks)));
    W<u32>(d + offsetof(DecalValues, looks[1]), R<u32>((flags & 6) != 0 ? e + offsetof(Decal, looks[1]) : m + offsetof(DecalMaterial, looks[1])));
    W<u32>(d + offsetof(DecalValues, looks[2]), R<u32>((flags & 7) != 0 ? e + offsetof(Decal, looks[2]) : m + offsetof(DecalMaterial, looks[2])));
    W<u32>(d + offsetof(DecalValues, looks[3]), R<u32>((flags & 8) != 0 ? e + offsetof(Decal, looks[3]) : m + offsetof(DecalMaterial, looks[3])));
    W<u32>(d + offsetof(DecalValues, looks[4]), R<u32>((flags & 9) != 0 ? e + offsetof(Decal, looks[4]) : m + offsetof(DecalMaterial, looks[4])));
    W<u64>(d + offsetof(DecalValues, spare_words), 0);
    if ((flags & 0xa) != 0) {
        std::memcpy(reinterpret_cast<void*>(d + offsetof(DecalValues, colour)), reinterpret_cast<const void*>(e + offsetof(Decal, colour)), 16);
    } else {
        const float k = 0.003921568859f; // 1 / 255
        const float ka = k * R<float>(m + offsetof(DecalMaterial, colour_strength));
        W<float>(d + offsetof(DecalValues, colour[0]), ka * static_cast<float>(R<u8>(m + offsetof(DecalMaterial, colour_red))));
        W<float>(d + offsetof(DecalValues, colour[1]), static_cast<float>(R<u8>(m + offsetof(DecalMaterial, colour_green))) * ka);
        W<float>(d + offsetof(DecalValues, colour[2]), static_cast<float>(R<u8>(m + offsetof(DecalMaterial, colour_blue))) * ka);
        W<float>(d + offsetof(DecalValues, colour[3]), static_cast<float>(R<u8>(m + offsetof(DecalMaterial, colour_alpha))) * k);
    }
    ArrayPush8(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, deferred_decals), d);
}
/// The "Condor" (Trico) body's pin points for the view record: four bones named in the camera's pin table (camera + 0x50 ids, + 0x60
/// values) looked up in Trico's skeleton; a missing one gets (0, 0, 0, -1e9).
void CondorPins(u64 fd) {
    const u64 pins = R<u64>(R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)) + offsetof(World, settings_resource)) + offsetof(ViewEnvironment, scene_target));
    for (u32 i = 0; i < 4; ++i) {
        const u32 id = static_cast<u32>(CallA(At::NameId, Global(At::CondorName), CallA(At::NameHash, Global(At::CondorName)) & 0xffffffffu, u64{6}, u64{1}));
        const u64 condor = NamedOfClass(id, At::AnimEntityClass);
        NameUnref(id);
        u64 bone = 0;
        if (condor != 0) {
            const u64 x = CallA(At::AnimOf, condor);
            const u32 key = R<u32>(pins + offsetof(PinnedBones, names) + 4ull * i);
            u32 slot = 0xffff;
            bool found = false;
            if (R<u32>(x + offsetof(Skeleton, has_buckets)) != 0) {
                for (u64 node = R<u64>(x + offsetof(Skeleton, name_buckets) + 8ull * (key & 0x3f)); node != 0; node = R<u64>(node + offsetof(BoneName, next))) {
                    const u64 q = R<u64>(node);
                    if (static_cast<u32>(q) == key && static_cast<u32>(q >> 32) == key) {
                        slot = R<u16>(node + offsetof(BoneName, bone));
                        found = true;
                        break;
                    }
                }
            } else {
                const u32 n = R<u32>(x + offsetof(Skeleton, bones.count));
                for (u32 k = 0; k < n; ++k) {
                    if (R<u32>(R<u64>(R<u64>(x + offsetof(Skeleton, bones.data)) + 8ull * k) + offsetof(Bone, name_key)) == key) {
                        slot = k & 0xffff;
                        found = true;
                        break;
                    }
                }
            }
            if (found && slot != 0xffff) {
                bone = R<u64>(R<u64>(x + offsetof(Skeleton, bones.data)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s16>(slot))));
            }
        }
        const u64 at = R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, pin_points) + sizeof(Float4) * i;
        if (bone != 0) {
            W<u64>(at, R<u64>(bone + offsetof(SceneNode, position)));
            W<u32>(ItemAt<u32>(at, 2), R<u32>(bone + offsetof(SceneNode, position[2])));
            W<u32>(ItemAt<u32>(at, 3), R<u32>(pins + offsetof(PinnedBones, values) + 4ull * i));
        } else {
            W<u32>(at, 0);
            W<u64>(ItemAt<u32>(at, 1), 0);
            W<u32>(ItemAt<u32>(at, 3), 0xce6e6b28u);
        }
    }
}
} // namespace
namespace {
/// One main-chain view `p` (scene + 0x1bb28 list): its record (AddSceneView), the shadow caster's split records, look values, lights,
/// scene object lists, instanced groups, the 13 batch lists, triangle pieces, decal groups; the first (main) view also gets the scene
/// bounds, the pins on Trico, the debug batches and the probe count.
void MainView(u64 fd, u64 scene, u64 p, u64 main) {
    if (R<u64>(p + offsetof(CullView, render_target)) != 0) {
        ViewCall(fd, R<u64>(p + offsetof(CullView, render_target)), R<u64>(p + offsetof(CullView, camera)), R<u32>(p + offsetof(CullView, view_flags)));
        W<u32>(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, paused_index), R<u32>(p + offsetof(CullView, paused_index)));
        if (const u64 sh = R<u64>(p + offsetof(CullView, sun)); sh != 0) {
            CallA(At::SunRecord, R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, sun), sh);
            std::memcpy(reinterpret_cast<void*>(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, cascades)), reinterpret_cast<const void*>(p + offsetof(CullView, cascades)), offsetof(CascadeDescription, stored_far) + sizeof(u64));
            const u64 sh2 = R<u64>(p + offsetof(CullView, sun));
            const u32 bits = R<u32>(sh2 + offsetof(Light, shadow_index));
            const u32 mask = bits != 0 ? (1u << (bits & 31)) : 0u;
            if (u64 n = R<u64>(p + offsetof(CullView, first_cascade_view)); n != 0) {
                const u32 flags = (R<u32>(sh2 + offsetof(Light, shadow_flags)) & 0x400) * 8 + 0xc;
                for (; n != 0; n = R<u64>(n)) {
                    SplitView(fd, n, flags, mask);
                }
            }
        }
        const u64 cur = R<u64>(fd + offsetof(FrameData, current_view));
        const u32 looks = R<u32>(p + offsetof(CullView, shadowed_light_count));
        W<u8>(cur + offsetof(RenderView, shadowed_light_count), static_cast<u8>(looks));
        for (u32 i = 0; i < looks; ++i) {
            W<u8>(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, light_view_index) + i, R<u8>(p + offsetof(CullView, light_view_index) + 4ull * i));
        }
        for (u32 i = 0, n = R<u32>(p + offsetof(CullView, lights.count)); i < n; ++i) {
            LightCall(R<u64>(fd + offsetof(FrameData, current_view)), R<u64>(R<u64>(p + offsetof(CullView, lights.data)) + 8ull * i));
        }
        for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.custom_objects.count)); i < n; ++i) {
            ArrayPush8(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, instance_groups.data), R<u64>(R<u64>(scene + offsetof(Scene, lists.custom_objects.data)) + 8ull * i));
        }
        for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.custom_items.count)); i < n; ++i) {
            ArrayPush8(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, custom_items), R<u64>(R<u64>(scene + offsetof(Scene, lists.custom_items.data)) + 8ull * i));
        }
        // instanced groups (scene + 0x1c0): per group its instance records (0x38 B) and one 0x80-byte batch head (BatchConstantsOf)
        for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.instance_groups.count)); i < n; ++i) {
            const u64 g = R<u64>(R<u64>(scene + offsetof(Scene, lists.instance_groups.data)) + 8ull * i);
            const u64 source = R<u64>(R<u64>(g + offsetof(DrawItem, preferred_model)) != 0 ? g + offsetof(DrawItem, preferred_model) : g + offsetof(DrawItem, model));
            const u32 count = R<u32>(g + offsetof(DrawItem, parts.count));
            const u32 kind = R<u32>(g + offsetof(DrawItem, first_vertex));
            const u64 recs = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
            W<u64>(fd + offsetof(FrameData, next_free), recs + static_cast<u32>(count * sizeof(InstanceRecord)));
            if (count != 0) {
                for (u32 k = 0; k < count; ++k) {
                    W<u64>(recs + sizeof(InstanceRecord) * k, 0x3f800000ffffffffull);
                }
                W<u32>(fd + offsetof(FrameData, instance_count), R<u32>(fd + offsetof(FrameData, instance_count)) + count);
                for (u32 k = 0; k < count; ++k) {
                    const u64 inst = R<u64>(R<u64>(g + offsetof(DrawItem, parts.data)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k))));
                    const u64 r = recs + sizeof(InstanceRecord) * k;
                    const u64 src = R<u64>(inst + offsetof(MeshPart, material_source));
                    W<u8>(r + offsetof(InstanceRecord, primitive_kind), R<u8>(inst + offsetof(MeshPart, primitive_kind)));
                    W<u8>(r + offsetof(InstanceRecord, blend_bits), R<u8>(src + offsetof(PartGeometry, blend_bits)));
                    W<u64>(r + offsetof(InstanceRecord, material), R<u64>(R<u64>(inst + offsetof(MeshPart, override_material)) != 0 ? inst + offsetof(MeshPart, override_material) : inst + offsetof(MeshPart, material)));
                    W<u64>(r, R<u64>(src + offsetof(PartGeometry, blend_values)));
                    W<u64>(r + offsetof(InstanceRecord, texture), R<u64>(src + offsetof(PartGeometry, texture)));
                    W<u32>(r + offsetof(InstanceRecord, first_index), R<u32>(inst + offsetof(MeshPart, first_index)));
                    W<u32>(r + offsetof(InstanceRecord, primitive_count), R<u32>(inst + offsetof(MeshPart, triangle_count)));
                    W<u32>(r + offsetof(InstanceRecord, stored_variant), 0xffffffffu);
                    W<u64>(r + offsetof(InstanceRecord, part_data), 0);
                }
            }
            const u64 head = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
            W<u64>(fd + offsetof(FrameData, next_free), head + sizeof(BatchHead));
            std::memcpy(reinterpret_cast<void*>(head), reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN_4)), sizeof(Float4) * 2);
            W<u32>(fd + offsetof(FrameData, batch_count), R<u32>(fd + offsetof(FrameData, batch_count)) + 1);
            ArrayPush8(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, instanced_batches), head);
            BatchConstants(fd, g, R<u64>(fd + offsetof(FrameData, current_view)), head, false);
            W<u64>(head + offsetof(BatchHead, mesh_buffer), source);
            W<u64>(head + offsetof(BatchHead, carried_from_item), R<u64>(g + offsetof(DrawItem, carried_to_batch)));
            W<u64>(head + offsetof(BatchHead, shared_node), 0);
            std::memset(reinterpret_cast<void*>(head + offsetof(BatchHead, instance_source)), 0, 16);
            W<u64>(head + offsetof(BatchHead, parts), recs);
            W<u16>(head + offsetof(BatchHead, part_count), static_cast<u16>(count));
            W<u32>(head + offsetof(BatchHead, base_vertex), kind);
            W<u16>(head + offsetof(BatchHead, batch_flags), 0);
            W<u64>(head + offsetof(BatchHead, object), g);
            AddRef(g);
        }
        // the 13 batch lists of the view (p + 0x1b0, 0x18 apart): (fd, list index, object, 0, xmm0 = entry + 8)
        for (u32 l = 0; l < 13; ++l) {
            const u64 list = R<u64>(p + offsetof(CullView, draw_lists[0].data) + sizeof(GameArray) * l);
            const u32 n = R<u32>(p + offsetof(CullView, draw_lists[0].count) + sizeof(GameArray) * l);
            for (u32 k = 0; k < n; ++k) {
                BatchCall(fd, l, R<u64>(list + sizeof(DrawListEntry) * k), 0, R<float>(list + sizeof(DrawListEntry) * k + offsetof(DrawListEntry, distance)));
            }
        }
        SceneBatches::Flush(fd); // (what follows adds to the same lists)
        if (R<u32>(scene + offsetof(Scene, lists.probe_objects.count)) != 0) {
            W<u64>(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, extra_lighting), R<u64>(R<u64>(scene + offsetof(Scene, lists.probe_objects.data))));
        }
        // triangle pieces (p + 0x160, 0x38 B each): a header (main and sub-piece corner counts, corner buffer) and the corners
        for (u32 i = 0, n = R<u32>(p + offsetof(CullView, used_volume_count)); i < n; ++i) {
            const u64 piece = R<u64>(p + offsetof(CullView, volumes.data)) + sizeof(OccluderVolume) * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)));
            u32 subs = 0;
            for (u32 k = 0, m = R<u32>(piece + offsetof(OccluderVolume, openings.count)); k < m; ++k) {
                subs += R<u32>(R<u64>(R<u64>(piece + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * k + offsetof(OccluderOpening, object)) + offsetof(SceneOccluder, faces.count));
            }
            subs = subs * 3;
            const u64 mainpiece = R<u64>(piece + offsetof(OccluderVolume, occluder));
            const u64 hdr = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
            W<u64>(fd + offsetof(FrameData, next_free), hdr + sizeof(OccluderTriangles));
            const u32 mc = R<u32>(mainpiece + offsetof(SceneOccluder, faces.count)) * 3;
            W<u32>(hdr, mc);
            W<u32>(hdr + offsetof(OccluderTriangles, opening_corner_count), subs);
            const u64 corners = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
            W<u64>(fd + offsetof(FrameData, next_free), corners + static_cast<u32>((mc + subs) << 4));
            W<u64>(hdr + offsetof(OccluderTriangles, corners), corners);
            u64 out = TransformTriangles(mainpiece, corners);
            const u64 piece2 = R<u64>(p + offsetof(CullView, volumes.data)) + sizeof(OccluderVolume) * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)));
            for (u32 k = 0, m = R<u32>(piece2 + offsetof(OccluderVolume, openings.count)); k < m; ++k) {
                out = TransformTriangles(R<u64>(R<u64>(piece2 + offsetof(OccluderVolume, openings.data)) + sizeof(OccluderOpening) * k + offsetof(OccluderOpening, object)), out);
            }
            ArrayPush8(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, occluder_triangles), hdr);
        }
        for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.item_objects.count)); i < n; ++i) {
            const u64 o = R<u64>(R<u64>(scene + offsetof(Scene, lists.item_objects.data)) + 8ull * i);
            if ((R<u8>(o + offsetof(SceneNode, item_bits)) & 8) == 0 && R<u32>(o + offsetof(SceneNode, shown)) != 0) {
                ArrayPush8(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, items.data), o);
            }
        }
        // decal groups (scene + 0x270): under the group lock (UpdateDecals, released + 0x24c), one record per decal
        for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.decal_groups.count)); i < n; ++i) {
            const u64 g = R<u64>(R<u64>(scene + offsetof(Scene, lists.decal_groups.data)) + 8ull * i);
            CallA(At::UpdateDecals, g + offsetof(DecalGroup, decals));
            for (u32 k = 0, m = R<u32>(g + offsetof(DecalGroup, decals.count)); k < m; ++k) {
                const u64 e = R<u64>(R<u64>(g + offsetof(DecalGroup, decals.data)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k))));
                if (e == 0) {
                    continue;
                }
                AddRef(e);
                DecalRecord(fd, g, e);
                Release(e);
            }
            u32 held = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(g + offsetof(DecalGroup, decals.lock))).compare_exchange_strong(held, 0u);
        }
    }
    if (p == main) {
        CallA(At::OverlayDrawLists, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, overlay_batches[0]) + 8ull * R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, overlay_index))), fd);
        const u64 v = R<u64>(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, camera));
        const float r = R<float>(v + offsetof(ViewCamera, far_plane));
        alignas(16) float box[8];
        for (int k = 0; k < 3; ++k) {
            const float c = R<float>(v + offsetof(ViewCamera, world_matrix[12]) + 4 * k);
            const float lo = c - r, hi = c + r;
            box[k] = lo < hi ? lo : hi;
            box[4 + k] = lo > hi ? lo : hi;
        }
        std::memcpy(&box[3], reinterpret_cast<const void*>(v + offsetof(ViewCamera, world_matrix[15])), 4);
        std::memcpy(&box[7], reinterpret_cast<const void*>(v + offsetof(ViewCamera, world_matrix[15])), 4);
        std::memcpy(reinterpret_cast<void*>(fd + offsetof(FrameData, far_box_low)), box, 16);
        std::memcpy(reinterpret_cast<void*>(fd + offsetof(FrameData, far_box_high)), box + 4, 16);
        CallA(At::CollectProbes, reinterpret_cast<u64>(box), R<u64>(fd + offsetof(FrameData, particle_index_buffer)));
        CondorPins(fd);
        if (R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, debug_view)) != 0) {
            for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.batch_items.count)); i < n; ++i) {
                const u64 item = R<u64>(R<u64>(scene + offsetof(Scene, lists.batch_items.data)) + 8ull * i);
                BatchCall(fd, R<u32>(item + offsetof(DrawItem, category)), item, 0, 0.f);
            }
            SceneBatches::Flush(fd);
        }
        const u64 t = R<u64>(fd + offsetof(FrameData, view_values));
        alignas(16) u32 probe_block[8] = {}; // the engine's slot (rsp + 0x340) has room after the count
        u32& probes = probe_block[0];
        for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.light_probes.count)); i < n; ++i) {
            const u64 o = R<u64>(R<u64>(scene + offsetof(Scene, lists.light_probes.data)) + 8ull * i);
            if (o != 0) {
                AddRef(o);
                CallA(At::ObjectProbes, o, t, reinterpret_cast<u64>(&probes), scene + offsetof(Scene, lists.light_probes));
                Release(o);
            } else {
                CallA(At::ObjectProbes, u64{0}, t, reinterpret_cast<u64>(&probes), scene + offsetof(Scene, lists.light_probes));
            }
        }
        W<u32>(t + offsetof(FogBlockData, probe_count), probes);
        W<float>(t + offsetof(FogBlockData, frame_sample_count), static_cast<float>(static_cast<u64>(probes)));
    }
    // ("Cascade%u" debug names: a local buffer only)
    W<u64>(fd + offsetof(FrameData, current_view), 0);
    W<u64>(fd + offsetof(FrameData, outer_view), 0);
}
} // namespace


// ===== level 2: lights (with the records SpotRecord / SunRecord) =====
namespace {
std::atomic<u64> light_runs{0}, light_spots{0}, light_verify_runs{0}, light_verify_diffs{0};
std::atomic<u32> light_diff_at[0x1f0 / 4];
bool LightVerify() {
    static const char* v = Core::Diag::Raw("TLG_SCENE_DRAW_VERIFY");
    return v != nullptr && std::strstr(v, "lights") != nullptr;
}
/// One more element in an engine array (data + 0, count + 8, capacity + 0xc, allocator + 0x10; blocks aligned 16): grown by
/// (count / 2 + 1, at most `step_max`) when full, the block's allocator from its header word (- 0xe). Returns the data; `index` = old count.
u64 GrowSlot(u64 array_at, u32 elem, u32 step_max, u32& index) {
    const u32 old = R<u32>(array_at + offsetof(GameArray, count));
    const u32 n = old + 1;
    W<u32>(array_at + offsetof(GameArray, count), n);
    index = old;
    u64 data = R<u64>(array_at);
    if (n > R<u32>(array_at + offsetof(GameArray, capacity))) {
        const u32 half = (n >> 1) + 1;
        const u32 step = half < step_max ? half : step_max;
        const u32 want = step + n;
        const u32 cap = want < 0x1fffffffu ? want : 0x1fffffffu;
        W<u32>(array_at + offsetof(GameArray, capacity), cap);
        const u64 bytes = u64{static_cast<u32>(cap * elem)};
        if (data == 0) {
            const u64 a = AllocatorAt(R<u32>(array_at + offsetof(GameArray, allocator)));
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, 0x10, 1);
        } else {
            const u64 a = AllocatorAt(AllocatorIndexOf(data));
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, data, bytes, 0x10, 1);
        }
        W<u64>(array_at, data);
    }
    return data;
}
/// The light's distance fade at `p` (+ 0x370 fade distance, + 0x374 fade length): 1 unless + 0x370 > 0, then (dist - len) clamped 0..1.
float LightFade(u64 l, u64 p) {
    if (0.f >= R<float>(l + offsetof(Light, fade_distance))) {
        return 1.0f;
    }
    const float dx = R<float>(p) - R<float>(l + offsetof(SceneNode, world_matrix[12])), dy = R<float>(ItemAt<float>(p, 1)) - R<float>(l + offsetof(SceneNode, world_matrix[13])), dz = R<float>(ItemAt<float>(p, 2)) - R<float>(l + offsetof(SceneNode, world_matrix[14]));
    const float t = (R<float>(l + offsetof(Light, fade_distance)) - EngLen(((dy * dy) + (dx * dx)) + (dz * dz))) / R<float>(l + offsetof(Light, fade_length));
    const float m = t < 1.0f ? t : 1.0f;
    return t < 0.f ? 0.f : m;
}
/// The engine's cos (_FSin with the cos flag).
float EngCos(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(At::LibQuarterSine))(x, 1, 0);
}
/// SpotRecord: a spot light's 0x1f0-byte record: flags, colour (plain and faded), a column of the caster object's inverse matrix, the cone
/// (two cosines), parameters, the light matrix L and its projection P (x and y by 1 / aspect), the inverse of L * P (clip to world: the
/// inverse of L, then the product and its inverse; these float kernels are generated from our asm trace so every sum keeps the engine's
/// order), the caster's two extra matrices, shadow colour and two counted pointers (mask object, named projector texture).
void SpotRecord(u64 out, u64 l, u64 p) {
    const u64 o = R<u64>(l + offsetof(Light, shadow_source));
    W<u32>(out, R<u32>(l + offsetof(Light, shadow_flags)));
    const float k = R<float>(l + offsetof(Light, intensity)) * 0.003921568859f;
    const float c0 = k * static_cast<float>(R<u8>(l + offsetof(Light, colour_red))), c1 = static_cast<float>(R<u8>(l + offsetof(Light, colour_green))) * k,
                c2 = static_cast<float>(R<u8>(l + offsetof(Light, colour_blue))) * k;
    W<float>(out + offsetof(LightVolume, colour[0]), c0);
    W<float>(out + offsetof(LightVolume, colour[1]), c1);
    W<float>(out + offsetof(LightVolume, colour[2]), c2);
    W<u32>(out + offsetof(LightVolume, colour[3]), R<u32>(l + offsetof(Light, intensity)));
    const float fade = LightFade(l, p);
    W<float>(out + offsetof(LightVolume, faded_colour[0]), c0 * fade);
    W<float>(out + offsetof(LightVolume, faded_colour[1]), c1 * fade);
    W<float>(out + offsetof(LightVolume, faded_colour[2]), c2 * fade);
    W<u32>(out + offsetof(LightVolume, faded_colour[3]), R<u32>(l + offsetof(Light, intensity)));
    W<u32>(out + offsetof(LightVolume, direction[3]), 0x3f800000u);
    const float outer = EngCos((0.008726646192f * R<float>(l + offsetof(Light, cone_angle))) * R<float>(l + offsetof(Light, cone_edge)));
    const float inner = EngCos(0.008726646192f * R<float>(l + offsetof(Light, cone_angle)));
    const float span = outer - inner;
    W<float>(out + offsetof(LightVolume, cone_cosine), inner);
    W<float>(out + offsetof(LightVolume, cone_edge_scale), (span == 0.f || span != span) ? 100000000.0f : 1.0f / span);
    W<u32>(out + offsetof(LightVolume, far_distance), R<u32>(o + offsetof(SceneCamera, far_distance)));
    W<float>(out + offsetof(LightVolume, near_distance), R<float>(l + offsetof(Light, near_distance)) == 0.f ? 9.99999975e-06f : R<float>(l + offsetof(Light, near_distance)));
    W<u32>(out + offsetof(LightVolume, shader_value), R<u32>(l + offsetof(Light, softness)));
    W<u32>(out + offsetof(LightVolume, radius), R<u32>(l + offsetof(Light, radius)));
    W<u32>(out + offsetof(LightVolume, view_distance_word), R<u32>(o + offsetof(SceneCamera, view_distance_word)));
    W<u32>(out + offsetof(LightVolume, far_distance_again), R<u32>(o + offsetof(SceneCamera, far_distance)));
    std::memcpy(reinterpret_cast<void*>(out + offsetof(LightVolume, light_matrix)), reinterpret_cast<const void*>(l + offsetof(SceneNode, world_matrix)), 0x40);
    {
        const float f = 1.0f / R<float>(l + offsetof(Light, cone_aspect));
        for (u32 r = 0; r < 4; ++r) {
            W<float>(out + offsetof(LightVolume, projection) + sizeof(Float4) * r, f * R<float>(o + offsetof(SceneCamera, projection) + sizeof(Float4) * r));
            W<float>(out + offsetof(LightVolume, projection[1]) + sizeof(Float4) * r, f * R<float>(o + offsetof(SceneCamera, projection[1]) + sizeof(Float4) * r));
            W<u64>(out + offsetof(LightVolume, projection[2]) + sizeof(Float4) * r, R<u64>(o + offsetof(SceneCamera, projection[2]) + sizeof(Float4) * r));
        }
    }
    {
        // generated from one asm trace with both arms of each matrix check (the engine's default matrix DefaultMatrix when singular)
        const float t10 = (R<float>(o + offsetof(SceneNode, world_matrix[7])) * R<float>(o + offsetof(SceneNode, world_matrix[2]))) - (R<float>(o + offsetof(SceneNode, world_matrix[6])) * R<float>(o + offsetof(SceneNode, world_matrix[3])));
        const float t11 = (R<float>(o + offsetof(SceneNode, world_matrix[11])) * R<float>(o + offsetof(SceneNode, world_matrix[2]))) - (R<float>(o + offsetof(SceneNode, world_matrix[10])) * R<float>(o + offsetof(SceneNode, world_matrix[3])));
        const float t15 = (R<float>(o + offsetof(SceneNode, world_matrix[15])) * R<float>(o + offsetof(SceneNode, world_matrix[2]))) - (R<float>(o + offsetof(SceneNode, world_matrix[14])) * R<float>(o + offsetof(SceneNode, world_matrix[3])));
        const float t18 = (R<float>(o + offsetof(SceneNode, world_matrix[11])) * R<float>(o + offsetof(SceneNode, world_matrix[6]))) - (R<float>(o + offsetof(SceneNode, world_matrix[10])) * R<float>(o + offsetof(SceneNode, world_matrix[7])));
        const float t27 = (R<float>(o + offsetof(SceneNode, world_matrix[15])) * R<float>(o + offsetof(SceneNode, world_matrix[6]))) - (R<float>(o + offsetof(SceneNode, world_matrix[14])) * R<float>(o + offsetof(SceneNode, world_matrix[7])));
        const float t28 = (R<float>(o + offsetof(SceneNode, world_matrix[15])) * R<float>(o + offsetof(SceneNode, world_matrix[10]))) - (R<float>(o + offsetof(SceneNode, world_matrix[14])) * R<float>(o + offsetof(SceneNode, world_matrix[11])));
        const float t47 = (R<float>(o + offsetof(SceneNode, world_matrix[1])) * t27) + ((R<float>(o + offsetof(SceneNode, world_matrix[13])) * t10) - (t15 * R<float>(o + offsetof(SceneNode, world_matrix[5]))));
        const float t79 = (t47 * R<float>(o + offsetof(SceneNode, world_matrix[8]))) + ((((R<float>(o + offsetof(SceneNode, world_matrix[5])) * t28) - (R<float>(o + offsetof(SceneNode, world_matrix[9])) * t27)) + (R<float>(o + offsetof(SceneNode, world_matrix[13])) * t18)) * R<float>(o + offsetof(SceneNode, world_matrix[0])));
        const float t80 = (((R<float>(o + offsetof(SceneNode, world_matrix[1])) * t28) + ((R<float>(o + offsetof(SceneNode, world_matrix[13])) * t11) - (t15 * R<float>(o + offsetof(SceneNode, world_matrix[9]))))) * R<float>(o + offsetof(SceneNode, world_matrix[4]))) + ((((R<float>(o + offsetof(SceneNode, world_matrix[9])) * t10) - (R<float>(o + offsetof(SceneNode, world_matrix[5])) * t11)) + (R<float>(o + offsetof(SceneNode, world_matrix[1])) * t18)) * R<float>(o + offsetof(SceneNode, world_matrix[12])));
        const float t83 = t79 - t80;
        const float t84 = t80 - t79;
        const float t96 = R<float>(o + offsetof(SceneNode, world_matrix[4])) * t15;
        const float t97 = ((R<float>(o + offsetof(SceneNode, world_matrix[5])) * R<float>(o + offsetof(SceneNode, world_matrix[0]))) - (R<float>(o + offsetof(SceneNode, world_matrix[1])) * R<float>(o + offsetof(SceneNode, world_matrix[4])))) * R<float>(o + offsetof(SceneNode, world_matrix[15]));
        const float t99 = ((R<float>(o + offsetof(SceneNode, world_matrix[12])) * R<float>(o + offsetof(SceneNode, world_matrix[1]))) - (R<float>(o + offsetof(SceneNode, world_matrix[13])) * R<float>(o + offsetof(SceneNode, world_matrix[0])))) * R<float>(o + offsetof(SceneNode, world_matrix[7]));
        const float t100 = 1.0f / t83;
        const float t102 = (t27 * R<float>(o + offsetof(SceneNode, world_matrix[0]))) - t96;
        const float t105 = (t102 + (R<float>(o + offsetof(SceneNode, world_matrix[12])) * t10)) * t100;
        const float t106 = t100 * t47;
        const float t107 = t100 * (((((R<float>(o + offsetof(SceneNode, world_matrix[4])) * R<float>(o + offsetof(SceneNode, world_matrix[13]))) - (R<float>(o + offsetof(SceneNode, world_matrix[12])) * R<float>(o + offsetof(SceneNode, world_matrix[5])))) * R<float>(o + offsetof(SceneNode, world_matrix[3]))) + t97) + t99);
        const float t126 = (((0.f < t83 ? t83 : t84) > 9.999999747378752e-06f) ? t106 : R<float>(Global(At::DefaultMatrixElement2)));
        const float t127 = (((0.f < t83 ? t83 : t84) > 9.999999747378752e-06f) ? t107 : R<float>(Global(At::DefaultMatrixElement10)));
        const float t128 = (((0.f < t83 ? t83 : t84) > 9.999999747378752e-06f) ? (-t105) : R<float>(Global(At::DefaultMatrixElement6)));
        const float t129 = 1.0f / R<float>(l + offsetof(Light, cone_aspect));
        const float t160 = t129 * R<float>(o + offsetof(SceneCamera, projection[9]));
        const float t161 = t129 * R<float>(o + offsetof(SceneCamera, projection[0]));
        const float t162 = t129 * R<float>(o + offsetof(SceneCamera, projection[1]));
        const float t163 = t129 * R<float>(o + offsetof(SceneCamera, projection[4]));
        const float t164 = t129 * R<float>(o + offsetof(SceneCamera, projection[5]));
        const float t165 = t129 * R<float>(o + offsetof(SceneCamera, projection[8]));
        const float t166 = t129 * R<float>(o + offsetof(SceneCamera, projection[12]));
        const float t167 = t129 * R<float>(o + offsetof(SceneCamera, projection[13]));
        const float t170 = (R<float>(l + offsetof(SceneNode, world_matrix[7])) * R<float>(l + offsetof(SceneNode, world_matrix[2]))) - (R<float>(l + offsetof(SceneNode, world_matrix[6])) * R<float>(l + offsetof(SceneNode, world_matrix[3])));
        const float t173 = (R<float>(l + offsetof(SceneNode, world_matrix[11])) * R<float>(l + offsetof(SceneNode, world_matrix[2]))) - (R<float>(l + offsetof(SceneNode, world_matrix[10])) * R<float>(l + offsetof(SceneNode, world_matrix[3])));
        const float t176 = (R<float>(l + offsetof(SceneNode, world_matrix[15])) * R<float>(l + offsetof(SceneNode, world_matrix[2]))) - (R<float>(l + offsetof(SceneNode, world_matrix[14])) * R<float>(l + offsetof(SceneNode, world_matrix[3])));
        const float t179 = (R<float>(l + offsetof(SceneNode, world_matrix[11])) * R<float>(l + offsetof(SceneNode, world_matrix[6]))) - (R<float>(l + offsetof(SceneNode, world_matrix[10])) * R<float>(l + offsetof(SceneNode, world_matrix[7])));
        const float t182 = (R<float>(l + offsetof(SceneNode, world_matrix[15])) * R<float>(l + offsetof(SceneNode, world_matrix[6]))) - (R<float>(l + offsetof(SceneNode, world_matrix[14])) * R<float>(l + offsetof(SceneNode, world_matrix[7])));
        const float t185 = (R<float>(l + offsetof(SceneNode, world_matrix[15])) * R<float>(l + offsetof(SceneNode, world_matrix[10]))) - (R<float>(l + offsetof(SceneNode, world_matrix[14])) * R<float>(l + offsetof(SceneNode, world_matrix[11])));
        const float t202 = ((R<float>(l + offsetof(SceneNode, world_matrix[9])) * t170) - (t173 * R<float>(l + offsetof(SceneNode, world_matrix[5])))) + (R<float>(l + offsetof(SceneNode, world_matrix[1])) * t179);
        const float t203 = ((R<float>(l + offsetof(SceneNode, world_matrix[13])) * t170) - (t176 * R<float>(l + offsetof(SceneNode, world_matrix[5])))) + (R<float>(l + offsetof(SceneNode, world_matrix[1])) * t182);
        const float t204 = ((R<float>(l + offsetof(SceneNode, world_matrix[13])) * t173) - (t176 * R<float>(l + offsetof(SceneNode, world_matrix[9])))) + (R<float>(l + offsetof(SceneNode, world_matrix[1])) * t185);
        const float t205 = ((R<float>(l + offsetof(SceneNode, world_matrix[5])) * t185) - (t182 * R<float>(l + offsetof(SceneNode, world_matrix[9])))) + (R<float>(l + offsetof(SceneNode, world_matrix[13])) * t179);
        const float t214 = (t203 * R<float>(l + offsetof(SceneNode, world_matrix[8]))) + (t205 * R<float>(l + offsetof(SceneNode, world_matrix[0])));
        const float t215 = (t202 * R<float>(l + offsetof(SceneNode, world_matrix[12]))) + (t204 * R<float>(l + offsetof(SceneNode, world_matrix[4])));
        const float t218 = t214 - t215;
        const float t219 = t215 - t214;
        const float t222 = (R<float>(l + offsetof(SceneNode, world_matrix[5])) * R<float>(l + offsetof(SceneNode, world_matrix[0]))) - (R<float>(l + offsetof(SceneNode, world_matrix[1])) * R<float>(l + offsetof(SceneNode, world_matrix[4])));
        const float t225 = (R<float>(l + offsetof(SceneNode, world_matrix[9])) * R<float>(l + offsetof(SceneNode, world_matrix[0]))) - (R<float>(l + offsetof(SceneNode, world_matrix[8])) * R<float>(l + offsetof(SceneNode, world_matrix[1])));
        const float t228 = (R<float>(l + offsetof(SceneNode, world_matrix[13])) * R<float>(l + offsetof(SceneNode, world_matrix[0]))) - (R<float>(l + offsetof(SceneNode, world_matrix[12])) * R<float>(l + offsetof(SceneNode, world_matrix[1])));
        const float t231 = (R<float>(l + offsetof(SceneNode, world_matrix[4])) * R<float>(l + offsetof(SceneNode, world_matrix[9]))) - (R<float>(l + offsetof(SceneNode, world_matrix[8])) * R<float>(l + offsetof(SceneNode, world_matrix[5])));
        const float t234 = (R<float>(l + offsetof(SceneNode, world_matrix[4])) * R<float>(l + offsetof(SceneNode, world_matrix[13]))) - (R<float>(l + offsetof(SceneNode, world_matrix[12])) * R<float>(l + offsetof(SceneNode, world_matrix[5])));
        const float t237 = (R<float>(l + offsetof(SceneNode, world_matrix[8])) * R<float>(l + offsetof(SceneNode, world_matrix[13]))) - (R<float>(l + offsetof(SceneNode, world_matrix[12])) * R<float>(l + offsetof(SceneNode, world_matrix[9])));
        const float t238 = 1.0f / t218;
        const float t243 = -0.0f - t238;
        const float t244 = ((t237 * R<float>(l + offsetof(SceneNode, world_matrix[7]))) + (t231 * R<float>(l + offsetof(SceneNode, world_matrix[15])))) - (t234 * R<float>(l + offsetof(SceneNode, world_matrix[11])));
        const float t280 = ((t234 * R<float>(l + offsetof(SceneNode, world_matrix[3]))) + (t222 * R<float>(l + offsetof(SceneNode, world_matrix[15])))) - (t228 * R<float>(l + offsetof(SceneNode, world_matrix[7])));
        const float t289 = ((t231 * R<float>(l + offsetof(SceneNode, world_matrix[3]))) + (t222 * R<float>(l + offsetof(SceneNode, world_matrix[11])))) - (t225 * R<float>(l + offsetof(SceneNode, world_matrix[7])));
        const float t293 = ((t237 * R<float>(l + offsetof(SceneNode, world_matrix[6]))) + (t231 * R<float>(l + offsetof(SceneNode, world_matrix[14])))) - (t234 * R<float>(l + offsetof(SceneNode, world_matrix[10])));
        const float t310 = t238 * (((t237 * R<float>(l + offsetof(SceneNode, world_matrix[2]))) + (t225 * R<float>(l + offsetof(SceneNode, world_matrix[14])))) - (t228 * R<float>(l + offsetof(SceneNode, world_matrix[10]))));
        const float t311 = t243 * (((t237 * R<float>(l + offsetof(SceneNode, world_matrix[3]))) + (t225 * R<float>(l + offsetof(SceneNode, world_matrix[15])))) - (t228 * R<float>(l + offsetof(SceneNode, world_matrix[11]))));
        const float t319 = t222 * R<float>(l + offsetof(SceneNode, world_matrix[10]));
        const float t320 = (((t234 * R<float>(l + offsetof(SceneNode, world_matrix[2]))) + (t222 * R<float>(l + offsetof(SceneNode, world_matrix[14])))) - (t228 * R<float>(l + offsetof(SceneNode, world_matrix[6])))) * t243;
        const float t321 = t238 * t280;
        const float t328 = t293 * t243;
        const float t329 = t238 * t244;
        const float t336 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t238 * (((R<float>(l + offsetof(SceneNode, world_matrix[2])) * t231) + t319) - (t225 * R<float>(l + offsetof(SceneNode, world_matrix[6]))))) : R<float>(Global(At::DefaultMatrixElement15)));
        const float t337 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t289 * t243) : R<float>(Global(At::DefaultMatrixElement11)));
        const float t357 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t202 * t243) : R<float>(Global(At::DefaultMatrixElement3)));
        const float t358 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t203 * t238) : R<float>(Global(At::DefaultMatrixElement2)));
        const float t359 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t204 * t243) : R<float>(Global(At::DefaultMatrixElement1)));
        const float t360 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t205 * t238) : R<float>(Global(At::DefaultMatrix)));
        const float t371 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t238 * (((R<float>(l + offsetof(SceneNode, world_matrix[0])) * t179) - (R<float>(l + offsetof(SceneNode, world_matrix[4])) * t173)) + (R<float>(l + offsetof(SceneNode, world_matrix[8])) * t170))) : R<float>(Global(At::DefaultMatrixElement7)));
        const float t372 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t243 * (((R<float>(l + offsetof(SceneNode, world_matrix[0])) * t182) - (R<float>(l + offsetof(SceneNode, world_matrix[4])) * t176)) + (R<float>(l + offsetof(SceneNode, world_matrix[12])) * t170))) : R<float>(Global(At::DefaultMatrixElement6)));
        const float t373 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t238 * (((R<float>(l + offsetof(SceneNode, world_matrix[0])) * t185) - (R<float>(l + offsetof(SceneNode, world_matrix[8])) * t176)) + (R<float>(l + offsetof(SceneNode, world_matrix[12])) * t173))) : R<float>(Global(At::DefaultMatrixElement5)));
        const float t374 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t243 * (((R<float>(l + offsetof(SceneNode, world_matrix[4])) * t185) - (R<float>(l + offsetof(SceneNode, world_matrix[8])) * t182)) + (R<float>(l + offsetof(SceneNode, world_matrix[12])) * t179))) : R<float>(Global(At::DefaultMatrixElement4)));
        const float t392 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t320 : R<float>(Global(At::DefaultMatrixElement14)));
        const float t394 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t328 : R<float>(Global(At::DefaultMatrixElement12)));
        const float t398 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t310 : R<float>(Global(At::DefaultMatrixElement13)));
        const float t401 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t329 : R<float>(Global(At::DefaultMatrixElement8)));
        const float t404 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t311 : R<float>(Global(At::DefaultMatrixElement9)));
        const float t407 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t321 : R<float>(Global(At::DefaultMatrixElement10)));
        const float t419 = ((R<float>(o + offsetof(SceneCamera, projection[6])) * t359) + (R<float>(o + offsetof(SceneCamera, projection[2])) * t360)) + ((R<float>(o + offsetof(SceneCamera, projection[10])) * t358) + (t357 * R<float>(o + offsetof(SceneCamera, projection[14]))));
        const float t426 = ((R<float>(o + offsetof(SceneCamera, projection[7])) * t359) + (R<float>(o + offsetof(SceneCamera, projection[3])) * t360)) + ((t358 * R<float>(o + offsetof(SceneCamera, projection[11]))) + (R<float>(o + offsetof(SceneCamera, projection[15])) * t357));
        const float t447 = ((t161 * t360) + ((t163 * t359) + (t165 * t358))) + (t166 * t357);
        const float t448 = ((t161 * t374) + ((t163 * t373) + (t165 * t372))) + (t166 * t371);
        const float t475 = (((t164 * t373) + (t162 * t374)) + (t160 * t372)) + (t167 * t371);
        const float t476 = (((t164 * t359) + (t162 * t360)) + (t160 * t358)) + (t167 * t357);
        const float t485 = ((R<float>(o + offsetof(SceneCamera, projection[6])) * t373) + (R<float>(o + offsetof(SceneCamera, projection[2])) * t374)) + ((R<float>(o + offsetof(SceneCamera, projection[10])) * t372) + (R<float>(o + offsetof(SceneCamera, projection[14])) * t371));
        const float t492 = ((R<float>(o + offsetof(SceneCamera, projection[7])) * t373) + (R<float>(o + offsetof(SceneCamera, projection[3])) * t374)) + ((R<float>(o + offsetof(SceneCamera, projection[11])) * t372) + (t371 * R<float>(o + offsetof(SceneCamera, projection[15]))));
        const float t517 = (((t404 * t163) + (t161 * t401)) + (t165 * t407)) + (t337 * t166);
        const float t518 = (((t398 * t163) + (t161 * t394)) + (t165 * t392)) + (t336 * t166);
        const float t545 = (((t164 * t398) + (t394 * t162)) + (t160 * t392)) + (t167 * t336);
        const float t546 = (((t164 * t404) + (t401 * t162)) + (t160 * t407)) + (t167 * t337);
        const float t573 = ((R<float>(o + offsetof(SceneCamera, projection[6])) * t398) + (R<float>(o + offsetof(SceneCamera, projection[2])) * t394)) + ((R<float>(o + offsetof(SceneCamera, projection[10])) * t392) + (R<float>(o + offsetof(SceneCamera, projection[14])) * t336));
        const float t574 = ((R<float>(o + offsetof(SceneCamera, projection[6])) * t404) + (R<float>(o + offsetof(SceneCamera, projection[2])) * t401)) + ((R<float>(o + offsetof(SceneCamera, projection[10])) * t407) + (R<float>(o + offsetof(SceneCamera, projection[14])) * t337));
        const float t602 = ((R<float>(o + offsetof(SceneCamera, projection[7])) * t398) + (R<float>(o + offsetof(SceneCamera, projection[3])) * t394)) + ((R<float>(o + offsetof(SceneCamera, projection[11])) * t392) + (R<float>(o + offsetof(SceneCamera, projection[15])) * t336));
        const float t603 = ((R<float>(o + offsetof(SceneCamera, projection[7])) * t404) + (R<float>(o + offsetof(SceneCamera, projection[3])) * t401)) + ((R<float>(o + offsetof(SceneCamera, projection[11])) * t407) + (R<float>(o + offsetof(SceneCamera, projection[15])) * t337));
        const float t607 = (t492 * t419) - (t426 * t485);
        const float t616 = (t602 * t419) - (t426 * t573);
        const float t617 = (t603 * t419) - (t426 * t574);
        const float t628 = (t602 * t485) - (t492 * t573);
        const float t629 = (t603 * t485) - (t492 * t574);
        const float t634 = (t602 * t574) - (t603 * t573);
        const float t643 = (t634 * t475) - (t628 * t546);
        const float t644 = (t634 * t476) + (t617 * t545);
        const float t647 = t629 * t545;
        const float t648 = t616 * t546;
        const float t651 = t643 + t647;
        const float t656 = t644 - t648;
        const float t675 = ((t628 * t476) + (t607 * t545)) - (t475 * t616);
        const float t676 = ((t629 * t476) + (t607 * t546)) - (t475 * t617);
        const float t687 = (t675 * t517) + (t651 * t447);
        const float t688 = (t676 * t518) + (t656 * t448);
        const float t691 = t687 - t688;
        const float t692 = t688 - t687;
        const float t695 = (t475 * t447) - (t476 * t448);
        const float t698 = (t546 * t447) - (t476 * t517);
        const float t701 = (t545 * t447) - (t476 * t518);
        const float t705 = (t546 * t448) - (t475 * t517);
        const float t708 = (t545 * t448) - (t475 * t518);
        const float t710 = (t545 * t517) - (t546 * t518);
        const float t712 = 1.0f / t691;
        const float t713 = -t712;
        const float t717 = t712 * t651;
        const float t718 = t656 * t713;
        const float t719 = t712 * t675;
        const float t720 = t676 * t713;
        const float t740 = (((t629 * t518) + (t634 * t448)) - (t628 * t517)) * t713;
        const float t741 = t712 * (((t617 * t518) + (t634 * t447)) - (t616 * t517));
        const float t742 = (((t607 * t518) + (t628 * t447)) - (t616 * t448)) * t713;
        const float t743 = t712 * (((t607 * t517) + (t629 * t447)) - (t617 * t448));
        const float t748 = ((t602 * t705) + (t492 * t710)) - (t603 * t708);
        const float t773 = ((t573 * t705) + (t485 * t710)) - (t574 * t708);
        const float t775 = t419 * t705;
        const float t779 = ((t573 * t698) + (t419 * t710)) - (t574 * t701);
        const float t783 = t485 * t701;
        const float t785 = t485 * t698;
        const float t786 = ((t573 * t695) + (t419 * t708)) - t783;
        const float t792 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t773 * t713) : R<float>(Global(At::DefaultMatrixElement12)));
        const float t793 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t712 * t779) : R<float>(Global(At::DefaultMatrixElement13)));
        const float t794 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t786 * t713) : R<float>(Global(At::DefaultMatrixElement14)));
        const float t795 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t712 * (((t574 * t695) + t775) - t785)) : R<float>(Global(At::DefaultMatrixElement15)));
        const float t796 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t740 : R<float>(Global(At::DefaultMatrixElement4)));
        const float t797 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t741 : R<float>(Global(At::DefaultMatrixElement5)));
        const float t798 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t742 : R<float>(Global(At::DefaultMatrixElement6)));
        const float t799 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t743 : R<float>(Global(At::DefaultMatrixElement7)));
        const float t800 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t717 : R<float>(Global(At::DefaultMatrix)));
        const float t801 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t718 : R<float>(Global(At::DefaultMatrixElement1)));
        const float t802 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t719 : R<float>(Global(At::DefaultMatrixElement2)));
        const float t803 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t720 : R<float>(Global(At::DefaultMatrixElement3)));
        const float t841 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t712 * t748) : R<float>(Global(At::DefaultMatrixElement8)));
        const float t842 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? ((((t602 * t698) + (t426 * t710)) - (t603 * t701)) * t713) : R<float>(Global(At::DefaultMatrixElement9)));
        const float t843 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t712 * (((t602 * t695) + (t426 * t708)) - (t492 * t701))) : R<float>(Global(At::DefaultMatrixElement10)));
        const float t844 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? ((((t603 * t695) + (t426 * t705)) - (t492 * t698)) * t713) : R<float>(Global(At::DefaultMatrixElement11)));
        W<float>(out + offsetof(LightVolume, direction[0]), t126);
        W<float>(out + offsetof(LightVolume, direction[1]), t128);
        W<float>(out + offsetof(LightVolume, direction[2]), t127);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[0]), t800);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[1]), t801);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[2]), t802);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[3]), t803);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[4]), t796);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[5]), t797);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[6]), t798);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[7]), t799);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[8]), t841);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[9]), t842);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[10]), t843);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[11]), t844);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[12]), t792);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[13]), t793);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[14]), t794);
        W<float>(out + offsetof(LightVolume, inverse_view_projection[15]), t795);
    }
    std::memcpy(reinterpret_cast<void*>(out + offsetof(LightVolume, camera_view_projection)), reinterpret_cast<const void*>(o + offsetof(SceneCamera, view_projection)), 0x80);
    W<u32>(out + offsetof(LightVolume, lod_value), R<u32>(l + offsetof(Light, lod_value)));
    W<u32>(out + offsetof(LightVolume, shader_word), R<u32>(l + offsetof(Light, shader_word)));
    W<u32>(out + offsetof(LightVolume, shadow_shrink), R<u32>(l + offsetof(Light, cone_aspect)));
    W<u32>(out + offsetof(LightVolume, cone_angle), R<u32>(l + offsetof(Light, cone_angle)));
    SwapRef(out + offsetof(LightVolume, mask_texture), (R<u8>(l + offsetof(Light, light_flags)) & 0x20) != 0 ? R<u64>(l + offsetof(Light, mask_object)) : 0);
    W<u32>(out + offsetof(LightVolume, light_row[0]), R<u32>(l + offsetof(Light, shapes[1].extra_words[1])));
    W<u32>(out + offsetof(LightVolume, light_row[1]), R<u32>(l + offsetof(Light, shape_word_first)));
    W<u32>(out + offsetof(LightVolume, light_row[2]), R<u32>(l + offsetof(Light, shapes[1].extra_words[3])));
    W<u32>(out + offsetof(LightVolume, light_row[3]), R<u32>(l + offsetof(Light, shapes[1].extra_words[2])));
    W<float>(out + offsetof(LightVolume, shadow_colour[0]), static_cast<float>(R<u8>(l + offsetof(Light, shadow_red))) * 0.003921568859f);
    W<float>(out + offsetof(LightVolume, shadow_colour[1]), static_cast<float>(R<u8>(l + offsetof(Light, shadow_green))) * 0.003921568859f);
    W<float>(out + offsetof(LightVolume, shadow_colour[2]), static_cast<float>(R<u8>(l + offsetof(Light, shadow_blue))) * 0.003921568859f);
    W<float>(out + offsetof(LightVolume, shadow_colour[3]), (R<float>(l + offsetof(Light, shadow_gain)) + 1.0f) * R<float>(l + offsetof(Light, shadow_strength)));
    W<u32>(out + offsetof(LightVolume, shape_values[0]), R<u32>(l + offsetof(Light, shape_word_first)));
    W<u32>(out + offsetof(LightVolume, shape_values[1]), R<u32>(l + offsetof(Light, shape_word_second)));
    W<u32>(out + offsetof(LightVolume, shape_values[2]), R<u32>(l + offsetof(Light, shape_word_third)));
    W<u64>(out + offsetof(LightVolume, light), l);
    const u32 tex = R<u32>(l + offsetof(Light, projector_name));
    SwapRef(out + offsetof(LightVolume, projector_object), tex != 0 ? NamedOfClass(tex, At::ProjectorClass) : 0);
}
/// SunRecord: the view's sun block (+ 0x330): name, on, the cast flag, shadow index, colour, the negated direction, two parameters.
void SunBlock(u64 b, u64 l) {
    NameSet(b, R<u32>(l + offsetof(SceneNode, name)));
    W<u32>(b + offsetof(SunRecord, on), 1);
    W<u32>(b + offsetof(SunRecord, casts_shadow), (R<u32>(l + offsetof(Light, shadow_flags)) >> 1) & 1);
    W<u32>(b + offsetof(SunRecord, shadow_index), R<u32>(l + offsetof(Light, shadow_index)));
    const float k = R<float>(l + offsetof(Light, intensity)) * 0.003921568859f;
    W<float>(b + offsetof(SunRecord, colour[0]), k * static_cast<float>(R<u8>(l + offsetof(Light, colour_red))));
    W<float>(b + offsetof(SunRecord, colour[1]), static_cast<float>(R<u8>(l + offsetof(Light, colour_green))) * k);
    W<float>(b + offsetof(SunRecord, colour[2]), static_cast<float>(R<u8>(l + offsetof(Light, colour_blue))) * k);
    W<u32>(b + offsetof(SunRecord, colour[3]), R<u32>(l + offsetof(Light, intensity)));
    W<float>(b + offsetof(SunRecord, direction[0]), -R<float>(l + offsetof(SceneNode, world_to_local[2])));
    W<float>(b + offsetof(SunRecord, direction[1]), -R<float>(l + offsetof(SceneNode, world_to_local[6])));
    W<float>(b + offsetof(SunRecord, direction[2]), -R<float>(l + offsetof(SceneNode, world_to_local[10])));
    W<u32>(b + offsetof(SunRecord, direction[3]), 0);
    W<u32>(b + offsetof(SunRecord, lod_value), R<u32>(l + offsetof(Light, lod_value)));
    W<u32>(b + offsetof(SunRecord, shader_word), R<u32>(l + offsetof(Light, shader_word)));
}
/// The spot record, checked against the engine's when TLG_SCENE_DRAW_VERIFY=lights (the engine's into a scratch copy, compared bytewise).
void SpotRecordChecked(u64 rec, u64 l, u64 p) {
    SpotRecord(rec, l, p);
    if (!LightVerify()) {
        return;
    }
    constexpr u32 written = offsetof(LightVolume, projector_object) + sizeof(u64);
    alignas(16) u8 scratch[sizeof(LightVolume)] = {};
    CallA(At::SpotRecord, reinterpret_cast<u64>(scratch), l, p);
    light_verify_runs.fetch_add(1, std::memory_order_relaxed);
    // what follows projector_object: never written by the engine (left from the record's earlier use)
    if (std::memcmp(scratch, reinterpret_cast<const void*>(rec), written) != 0) {
        const bool print = light_verify_diffs.fetch_add(1, std::memory_order_relaxed) < 4;
        for (u32 i = 0; i < written; i += 4) {
            if (std::memcmp(scratch + i, reinterpret_cast<const void*>(rec + i), 4) != 0) {
                light_diff_at[i / 4].fetch_add(1, std::memory_order_relaxed);
                if (print) {
                    LOG_WARNING(Core, "scene_draw verify: spot record +0x{:x} ours {:08x} engine {:08x}", i, R<u32>(rec + i),
                                *reinterpret_cast<u32*>(scratch + i));
                }
            }
        }
    }
    SwapRef(reinterpret_cast<u64>(scratch) + offsetof(LightVolume, mask_texture), 0);
    SwapRef(reinterpret_cast<u64>(scratch) + offsetof(LightVolume, projector_object), 0);
}
/// one light into the view record `v`: kind 0 point light (0x60-byte record, at most 256), kind 1 spot (shadowed into one of
/// two cast lists of 64, else the plain list of 256; 0x1f0-byte record), kind 2 ambient (+ 0x310..0x32c), kind 3 sun (+ 0x330).
void AddLight(u64 v, u64 l) {
    light_runs.fetch_add(1, std::memory_order_relaxed);
    switch (R<u32>(l + offsetof(Light, light_kind))) {
    case 0: {
        if (R<u32>(v + offsetof(RenderView, point_lights.count)) >= 0x100) {
            return;
        }
        W<u32>(l + offsetof(Light, list_index), R<u32>(v + offsetof(RenderView, point_lights.count)));
        u32 i = 0;
        const u64 data = GrowSlot(v + offsetof(RenderView, point_lights), u32{sizeof(PointLightRecord)}, 0xaaaa, i);
        const float k = R<float>(l + offsetof(Light, intensity)) * 0.003921568859f;
        const float c0 = k * static_cast<float>(R<u8>(l + offsetof(Light, colour_red))), c1 = static_cast<float>(R<u8>(l + offsetof(Light, colour_green))) * k,
                    c2 = static_cast<float>(R<u8>(l + offsetof(Light, colour_blue))) * k;
        const float fade = LightFade(l, v + offsetof(RenderView, camera_position));
        const u64 r = data + sizeof(PointLightRecord) * i;
        W<float>(r, c0 * fade);
        W<float>(r + offsetof(PointLightRecord, colour[1]), c1 * fade);
        W<float>(r + offsetof(PointLightRecord, colour[2]), c2 * fade);
        W<u32>(r + offsetof(PointLightRecord, softness), R<u32>(l + offsetof(Light, softness)));
        W<u64>(r + offsetof(PointLightRecord, position), R<u64>(l + offsetof(SceneNode, world_matrix[12])));
        W<u32>(r + offsetof(PointLightRecord, position[2]), R<u32>(l + offsetof(SceneNode, world_matrix[14])));
        W<u32>(r + offsetof(PointLightRecord, radius), R<u32>(l + offsetof(Light, radius)));
        W<u64>(r + offsetof(PointLightRecord, more), R<u64>(l + offsetof(Light, shape_word_third)));
        W<u32>(r + offsetof(PointLightRecord, more[2]), R<u32>(l + offsetof(Light, near_distance)));
        W<u32>(r + offsetof(PointLightRecord, more[3]), 0);
        for (u32 s = 0; s < 2; ++s) {
            const u32 base = s == 0 ? u32{offsetof(Light, shapes[0])} : u32{offsetof(Light, shapes[1])};
            float x = 0.f, y = 0.f, z = 0.f, w = 9.99999972e-10f;
            if (R<s32>(l + offsetof(Light, shape_count)) > static_cast<s32>(s)) {
                const float lim = R<float>(l + base + offsetof(LightShape, limit));
                w = lim > 9.99999975e-06f ? lim : 9.99999975e-06f;
                if (!(0.f > R<float>(l + base + offsetof(LightShape, length)))) {
                    const float inv = 1.0f / R<float>(l + base + offsetof(LightShape, length));
                    const float sc = inv * R<float>(l + offsetof(Light, radius));
                    w = w * inv;
                    x = sc * R<float>(l + base);
                    y = sc * R<float>(l + base + offsetof(LightShape, direction[1]));
                    z = sc * R<float>(l + base + offsetof(LightShape, direction[2]));
                }
            }
            W<float>(r + offsetof(PointLightRecord, shapes) + sizeof(Float4) * s, x);
            W<float>(r + offsetof(PointLightRecord, shapes[1]) + sizeof(Float4) * s, y);
            W<float>(r + offsetof(PointLightRecord, shapes[2]) + sizeof(Float4) * s, z);
            W<float>(r + offsetof(PointLightRecord, shapes[3]) + sizeof(Float4) * s, w);
        }
        W<u32>(r + offsetof(PointLightRecord, shader_word), R<u32>(l + offsetof(Light, shapes[1].extra_words[0])));
        W<float>(r + offsetof(PointLightRecord, shape_count), static_cast<float>(R<s32>(l + offsetof(Light, shape_count_asked))));
        W<u64>(r + offsetof(PointLightRecord, spare_words), 0);
        return;
    }
    case 1: {
        light_spots.fetch_add(1, std::memory_order_relaxed);
        const u64 flags = R<u64>(l + offsetof(Light, shadow_flags));
        const bool cast = (flags >> 32) == 1 && R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, fallback_texture)) != R<u64>(l + offsetof(Light, first_texture)) &&
                          (flags & 2) == 0 && (R<u8>(v + offsetof(RenderView, view_flags)) & 4) == 0;
        u64 data = 0;
        u32 i = 0;
        if (cast) {
            const u64 list = v + offsetof(RenderView, light_volumes) + sizeof(GameArray) * ((flags >> 9) & 1);
            if (R<u32>(list + offsetof(GameArray, count)) >= 0x40) {
                return;
            }
            data = GrowSlot(list, u32{sizeof(LightVolume)}, 0x2108, i);
        } else {
            if (R<u32>(v + offsetof(RenderView, lights.count)) >= 0x100) {
                return;
            }
            W<u32>(l + offsetof(Light, list_index), R<u32>(v + offsetof(RenderView, lights.count)));
            data = GrowSlot(v + offsetof(RenderView, lights), u32{sizeof(LightVolume)}, 0x2108, i);
        }
        const u64 rec = data + sizeof(LightVolume) * i;
        W<u64>(rec + offsetof(LightVolume, mask_texture), 0);
        W<u64>(rec + offsetof(LightVolume, projector_object), 0);
        SpotRecordChecked(rec, l, v + offsetof(RenderView, camera_position));
        return;
    }
    case 2: {
        W<u32>(v + offsetof(RenderView, ambient_on), 1);
        const float k = R<float>(l + offsetof(Light, intensity)) * 0.003921568859f;
        W<float>(v + offsetof(RenderView, ambient_colour[0]), k * static_cast<float>(R<u8>(l + offsetof(Light, colour_red))));
        W<float>(v + offsetof(RenderView, ambient_colour[1]), static_cast<float>(R<u8>(l + offsetof(Light, colour_green))) * k);
        W<float>(v + offsetof(RenderView, ambient_colour[2]), static_cast<float>(R<u8>(l + offsetof(Light, colour_blue))) * k);
        W<u32>(v + offsetof(RenderView, ambient_colour[3]), R<u32>(l + offsetof(Light, intensity)));
        return;
    }
    case 3:
        SunBlock(v + offsetof(RenderView, sun), l);
        return;
    default:
        return;
    }
}
} // namespace

// ===== level 2: AddView (AddSceneView) =====
namespace {
std::atomic<u64> view_runs{0}, view_found{0}, view_verify_runs{0}, view_verify_diffs{0};
std::atomic<u32> view_diff_at[(sizeof(RenderView) + sizeof(FogBlockData)) / 4];
bool ViewVerify() {
    static const char* v = Core::Diag::Raw("TLG_SCENE_DRAW_VERIFY");
    return v != nullptr && std::strstr(v, "views") != nullptr;
}
/// The record cells and block cells AddView writes (record offsets from the record start; block offsets from the block start).
template <size_t N>
consteval std::array<u32, N> CellsOf(std::initializer_list<std::pair<u64, u64>> ranges) {
    std::array<u32, N> cells{};
    size_t n = 0;
    for (const auto& [from, to] : ranges) {
        for (u64 at = from; at < to; at += sizeof(u32)) {
            cells.at(n++) = static_cast<u32>(at);
        }
    }
    return n == N ? cells : throw "the ranges do not have N cells";
}
constexpr std::array kViewRecordCells = CellsOf<177>({
    {offsetof(RenderView, view), offsetof(RenderView, camera)},
    {offsetof(RenderView, forward), offsetof(RenderView, point_lights)},
    {offsetof(RenderView, sky_texture), offsetof(RenderView, instanced_batches)},
    {offsetof(RenderView, environment), offsetof(RenderView, extra_lighting)},
    {offsetof(RenderView, view_flags), offsetof(RenderView, light_view_index)},
});
constexpr std::array kViewBlockCells = CellsOf<50>({
    {offsetof(FogBlockData, inverse_matrix), offsetof(FogBlockData, plain_matrix) + sizeof(FogBlockData::plain_matrix)},
    {offsetof(FogBlockData, frame_sample_count), offsetof(FogBlockData, frame_sample_count) + sizeof(FogBlockData::frame_sample_count)},
    {offsetof(FogBlockData, probe_count), offsetof(FogBlockData, probe_count) + sizeof(FogBlockData::probe_count)},
    {offsetof(FogBlockData, second_inverse_matrix), offsetof(FogBlockData, second_inverse_matrix) + sizeof(FogBlockData::second_inverse_matrix)},
});
/// The view's TAA jitter (AddView's): the default matrix's row-3 x / y, plus +-0.5 / width and height on the TAA frames
void ViewJitter(u64 rec, u64 cam, u32 flags, float& JX, float& JY) {
    {
        const float d30 = R<float>(Global(At::DefaultMatrixElement12)), d31 = R<float>(Global(At::DefaultMatrixElement13));
        if ((flags & 0x71c) != 0) {
            JX = d30;
            JY = d31;
        } else {
            const u64 settings = R<u64>(Global(At::RenderDevice));
            const u64 aa = CallA(At::DefaultEnvTexture, settings, cam);
            const u64 c = R<u64>(R<u64>(rec + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, settings));
            float jx = 0.f, jy = 0.f;
            if ((R<u8>(c + offsetof(EnvironmentSettings, filter_flags)) & 4) != 0 && R<u32>(c + offsetof(EnvironmentSettings, antialiasing_kind)) == 3 && ((R<u32>(c + offsetof(EnvironmentSettings, change_flags)) & 1) | R<u32>(settings + offsetof(RenderOptions, antialiasing_off))) == 0) {
                const u64 w = R<u64>(aa + offsetof(AntialiasOwner, settings));
                const bool odd = R<u32>(w + offsetof(AntialiasSettings, odd_frame)) != 0;
                const u64 size = R<u64>(w + offsetof(AntialiasSettings, frame_size));
                jx = (odd ? 0.5f : -0.5f) / static_cast<float>(static_cast<s64>(static_cast<u32>(size)));
                jy = (odd ? -0.5f : 0.5f) / static_cast<float>(static_cast<s64>(size >> 32));
            }
            JX = jx + d30;
            JY = jy + d31;
        }
    }
}
/// AddView's generated matrices (the record's 164 cells and the shader block's 48) from camera `cam` and camera object `v`
void FillViewCells(u64 rec, u64 tb, u64 cam, u64 v, u32 flags, float JX, float JY, u64 vbuf) {
    {
    const float t3 = (R<float>(v + offsetof(ViewCamera, world_matrix[7])) * R<float>(v + offsetof(ViewCamera, world_matrix[2]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[6])) * R<float>(v + offsetof(ViewCamera, world_matrix[3])));
    const float t6 = (R<float>(v + offsetof(ViewCamera, world_matrix[11])) * R<float>(v + offsetof(ViewCamera, world_matrix[2]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[10])) * R<float>(v + offsetof(ViewCamera, world_matrix[3])));
    const float t11 = (R<float>(v + offsetof(ViewCamera, world_matrix[15])) * R<float>(v + offsetof(ViewCamera, world_matrix[2]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[14])) * R<float>(v + offsetof(ViewCamera, world_matrix[3])));
    const float t13 = (R<float>(v + offsetof(ViewCamera, world_matrix[11])) * R<float>(v + offsetof(ViewCamera, world_matrix[6]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[10])) * R<float>(v + offsetof(ViewCamera, world_matrix[7])));
    const float t16 = (R<float>(v + offsetof(ViewCamera, world_matrix[15])) * R<float>(v + offsetof(ViewCamera, world_matrix[6]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[14])) * R<float>(v + offsetof(ViewCamera, world_matrix[7])));
    const float t18 = (R<float>(v + offsetof(ViewCamera, world_matrix[15])) * R<float>(v + offsetof(ViewCamera, world_matrix[10]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[14])) * R<float>(v + offsetof(ViewCamera, world_matrix[11])));
    const float t35 = ((R<float>(v + offsetof(ViewCamera, world_matrix[5])) * t18) - (R<float>(v + offsetof(ViewCamera, world_matrix[9])) * t16)) + (R<float>(v + offsetof(ViewCamera, world_matrix[13])) * t13);
    const float t36 = ((R<float>(v + offsetof(ViewCamera, world_matrix[13])) * t6) - (R<float>(v + offsetof(ViewCamera, world_matrix[9])) * t11)) + (R<float>(v + offsetof(ViewCamera, world_matrix[1])) * t18);
    const float t37 = ((R<float>(v + offsetof(ViewCamera, world_matrix[13])) * t3) - (R<float>(v + offsetof(ViewCamera, world_matrix[5])) * t11)) + (R<float>(v + offsetof(ViewCamera, world_matrix[1])) * t16);
    const float t38 = ((R<float>(v + offsetof(ViewCamera, world_matrix[9])) * t3) - (R<float>(v + offsetof(ViewCamera, world_matrix[5])) * t6)) + (R<float>(v + offsetof(ViewCamera, world_matrix[1])) * t13);
    const float t47 = (t37 * R<float>(v + offsetof(ViewCamera, world_matrix[8]))) + (t35 * R<float>(v + offsetof(ViewCamera, world_matrix[0])));
    const float t48 = (t36 * R<float>(v + offsetof(ViewCamera, world_matrix[4]))) + (t38 * R<float>(v + offsetof(ViewCamera, world_matrix[12])));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t55 = (R<float>(v + offsetof(ViewCamera, world_matrix[5])) * R<float>(v + offsetof(ViewCamera, world_matrix[0]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[1])) * R<float>(v + offsetof(ViewCamera, world_matrix[4])));
    const float t58 = (R<float>(v + offsetof(ViewCamera, world_matrix[9])) * R<float>(v + offsetof(ViewCamera, world_matrix[0]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[8])) * R<float>(v + offsetof(ViewCamera, world_matrix[1])));
    const float t61 = (R<float>(v + offsetof(ViewCamera, world_matrix[13])) * R<float>(v + offsetof(ViewCamera, world_matrix[0]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[12])) * R<float>(v + offsetof(ViewCamera, world_matrix[1])));
    const float t64 = (R<float>(v + offsetof(ViewCamera, world_matrix[4])) * R<float>(v + offsetof(ViewCamera, world_matrix[9]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[8])) * R<float>(v + offsetof(ViewCamera, world_matrix[5])));
    const float t67 = (R<float>(v + offsetof(ViewCamera, world_matrix[4])) * R<float>(v + offsetof(ViewCamera, world_matrix[13]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[12])) * R<float>(v + offsetof(ViewCamera, world_matrix[5])));
    const float t70 = (R<float>(v + offsetof(ViewCamera, world_matrix[8])) * R<float>(v + offsetof(ViewCamera, world_matrix[13]))) - (R<float>(v + offsetof(ViewCamera, world_matrix[12])) * R<float>(v + offsetof(ViewCamera, world_matrix[9])));
    const float t71 = 1.0f / t51;
    const float t72 = -t71;
    const float t76 = t71 * t35;
    const float t77 = t72 * t36;
    const float t78 = t71 * t37;
    const float t79 = t72 * t38;
    const float t101 = (((R<float>(v + offsetof(ViewCamera, world_matrix[4])) * t18) - (R<float>(v + offsetof(ViewCamera, world_matrix[8])) * t16)) + (R<float>(v + offsetof(ViewCamera, world_matrix[12])) * t13)) * t72;
    const float t102 = (((R<float>(v + offsetof(ViewCamera, world_matrix[0])) * t18) - (R<float>(v + offsetof(ViewCamera, world_matrix[8])) * t11)) + (R<float>(v + offsetof(ViewCamera, world_matrix[12])) * t6)) * t71;
    const float t103 = (((R<float>(v + offsetof(ViewCamera, world_matrix[0])) * t16) - (R<float>(v + offsetof(ViewCamera, world_matrix[4])) * t11)) + (R<float>(v + offsetof(ViewCamera, world_matrix[12])) * t3)) * t72;
    const float t104 = (((R<float>(v + offsetof(ViewCamera, world_matrix[0])) * t13) - (R<float>(v + offsetof(ViewCamera, world_matrix[4])) * t6)) + (R<float>(v + offsetof(ViewCamera, world_matrix[8])) * t3)) * t71;
    const float t109 = ((t70 * R<float>(v + offsetof(ViewCamera, world_matrix[7]))) + (t64 * R<float>(v + offsetof(ViewCamera, world_matrix[15])))) - (t67 * R<float>(v + offsetof(ViewCamera, world_matrix[11])));
    const float t136 = t58 * R<float>(v + offsetof(ViewCamera, world_matrix[6]));
    const float t139 = t55 * R<float>(v + offsetof(ViewCamera, world_matrix[10]));
    const float t147 = ((t64 * R<float>(v + offsetof(ViewCamera, world_matrix[2]))) + t139) - t136;
    const float t152 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t109) : R<float>(Global(At::DefaultMatrixElement8)));
    const float t153 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? ((((t70 * R<float>(v + offsetof(ViewCamera, world_matrix[3]))) + (t58 * R<float>(v + offsetof(ViewCamera, world_matrix[15])))) - (t61 * R<float>(v + offsetof(ViewCamera, world_matrix[11])))) * t72) : R<float>(Global(At::DefaultMatrixElement9)));
    const float t154 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * (((t67 * R<float>(v + offsetof(ViewCamera, world_matrix[3]))) + (t55 * R<float>(v + offsetof(ViewCamera, world_matrix[15])))) - (t61 * R<float>(v + offsetof(ViewCamera, world_matrix[7]))))) : R<float>(Global(At::DefaultMatrixElement10)));
    const float t155 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? ((((t64 * R<float>(v + offsetof(ViewCamera, world_matrix[3]))) + (t55 * R<float>(v + offsetof(ViewCamera, world_matrix[11])))) - (t58 * R<float>(v + offsetof(ViewCamera, world_matrix[7])))) * t72) : R<float>(Global(At::DefaultMatrixElement11)));
    const float t156 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? ((((t70 * R<float>(v + offsetof(ViewCamera, world_matrix[6]))) + (t64 * R<float>(v + offsetof(ViewCamera, world_matrix[14])))) - (t67 * R<float>(v + offsetof(ViewCamera, world_matrix[10])))) * t72) : R<float>(Global(At::DefaultMatrixElement12)));
    const float t157 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * (((t70 * R<float>(v + offsetof(ViewCamera, world_matrix[2]))) + (t58 * R<float>(v + offsetof(ViewCamera, world_matrix[14])))) - (t61 * R<float>(v + offsetof(ViewCamera, world_matrix[10]))))) : R<float>(Global(At::DefaultMatrixElement13)));
    const float t158 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? ((((t67 * R<float>(v + offsetof(ViewCamera, world_matrix[2]))) + (t55 * R<float>(v + offsetof(ViewCamera, world_matrix[14])))) - (t61 * R<float>(v + offsetof(ViewCamera, world_matrix[6])))) * t72) : R<float>(Global(At::DefaultMatrixElement14)));
    const float t159 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t147) : R<float>(Global(At::DefaultMatrixElement15)));
    const float t160 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t76 : R<float>(Global(At::DefaultMatrix)));
    const float t161 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t77 : R<float>(Global(At::DefaultMatrixElement1)));
    const float t162 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t78 : R<float>(Global(At::DefaultMatrixElement2)));
    const float t163 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t79 : R<float>(Global(At::DefaultMatrixElement3)));
    const float t164 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t101 : R<float>(Global(At::DefaultMatrixElement4)));
    const float t165 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t102 : R<float>(Global(At::DefaultMatrixElement5)));
    const float t166 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t103 : R<float>(Global(At::DefaultMatrixElement6)));
    const float t167 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t104 : R<float>(Global(At::DefaultMatrixElement7)));
    const float t264 = ((R<float>(v + offsetof(ViewCamera, view_projection[1])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, view_projection[0])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[2])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, view_projection[3])) * JX));
    const float t265 = ((R<float>(v + offsetof(ViewCamera, view_projection[1])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, view_projection[0])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[2])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, view_projection[3])) * JY));
    const float t266 = ((R<float>(v + offsetof(ViewCamera, view_projection[1])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, view_projection[0])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[2])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, view_projection[3])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t267 = ((R<float>(v + offsetof(ViewCamera, view_projection[1])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, view_projection[0])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[2])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, view_projection[3])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t268 = ((R<float>(v + offsetof(ViewCamera, view_projection[5])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, view_projection[4])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[6])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, view_projection[7])) * JX));
    const float t269 = ((R<float>(v + offsetof(ViewCamera, view_projection[5])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, view_projection[4])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[6])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, view_projection[7])) * JY));
    const float t270 = ((R<float>(v + offsetof(ViewCamera, view_projection[5])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, view_projection[4])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[6])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, view_projection[7])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t271 = ((R<float>(v + offsetof(ViewCamera, view_projection[5])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, view_projection[4])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[6])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, view_projection[7])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t312 = ((R<float>(v + offsetof(ViewCamera, view_projection[9])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, view_projection[8])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[10])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, view_projection[11])) * JX));
    const float t313 = ((R<float>(v + offsetof(ViewCamera, view_projection[9])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, view_projection[8])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[10])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, view_projection[11])) * JY));
    const float t314 = ((R<float>(v + offsetof(ViewCamera, view_projection[9])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, view_projection[8])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[10])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, view_projection[11])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t315 = ((R<float>(v + offsetof(ViewCamera, view_projection[9])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, view_projection[8])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[10])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, view_projection[11])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t316 = ((R<float>(v + offsetof(ViewCamera, view_projection[13])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, view_projection[12])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[14])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, view_projection[15])) * JX));
    const float t317 = ((R<float>(v + offsetof(ViewCamera, view_projection[13])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, view_projection[12])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[14])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, view_projection[15])) * JY));
    const float t318 = ((R<float>(v + offsetof(ViewCamera, view_projection[13])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, view_projection[12])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[14])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, view_projection[15])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t319 = ((R<float>(v + offsetof(ViewCamera, view_projection[13])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, view_projection[12])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, view_projection[14])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, view_projection[15])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t368 = ((R<float>(v + offsetof(ViewCamera, projection[1])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, projection[0])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, projection[2])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, projection[3])) * JX));
    const float t369 = ((R<float>(v + offsetof(ViewCamera, projection[1])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, projection[0])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, projection[2])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, projection[3])) * JY));
    const float t370 = ((R<float>(v + offsetof(ViewCamera, projection[1])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, projection[0])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, projection[2])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, projection[3])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t371 = ((R<float>(v + offsetof(ViewCamera, projection[1])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, projection[0])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, projection[2])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, projection[3])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t372 = ((R<float>(v + offsetof(ViewCamera, projection[5])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, projection[4])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, projection[6])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, projection[7])) * JX));
    const float t373 = ((R<float>(v + offsetof(ViewCamera, projection[5])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, projection[4])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, projection[6])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, projection[7])) * JY));
    const float t374 = ((R<float>(v + offsetof(ViewCamera, projection[5])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, projection[4])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, projection[6])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, projection[7])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t375 = ((R<float>(v + offsetof(ViewCamera, projection[5])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, projection[4])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, projection[6])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, projection[7])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t424 = ((R<float>(v + offsetof(ViewCamera, projection[9])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, projection[8])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, projection[10])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, projection[11])) * JX));
    const float t425 = ((R<float>(v + offsetof(ViewCamera, projection[9])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, projection[8])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, projection[10])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, projection[11])) * JY));
    const float t426 = ((R<float>(v + offsetof(ViewCamera, projection[9])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, projection[8])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, projection[10])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, projection[11])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t427 = ((R<float>(v + offsetof(ViewCamera, projection[9])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, projection[8])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, projection[10])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, projection[11])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t428 = ((R<float>(v + offsetof(ViewCamera, projection[13])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, projection[12])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, projection[14])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, projection[15])) * JX));
    const float t429 = ((R<float>(v + offsetof(ViewCamera, projection[13])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, projection[12])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, projection[14])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, projection[15])) * JY));
    const float t430 = ((R<float>(v + offsetof(ViewCamera, projection[13])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, projection[12])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, projection[14])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, projection[15])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t431 = ((R<float>(v + offsetof(ViewCamera, projection[13])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, projection[12])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, projection[14])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, projection[15])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t484 = ((R<float>(v + offsetof(ViewCamera, world_to_view[1])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[2])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, world_to_view[3])) * JX));
    const float t485 = ((R<float>(v + offsetof(ViewCamera, world_to_view[1])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[2])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, world_to_view[3])) * JY));
    const float t486 = ((R<float>(v + offsetof(ViewCamera, world_to_view[1])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[2])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, world_to_view[3])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t487 = ((R<float>(v + offsetof(ViewCamera, world_to_view[1])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[2])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, world_to_view[3])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t488 = ((R<float>(v + offsetof(ViewCamera, world_to_view[5])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, world_to_view[4])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[6])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, world_to_view[7])) * JX));
    const float t489 = ((R<float>(v + offsetof(ViewCamera, world_to_view[5])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, world_to_view[4])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[6])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, world_to_view[7])) * JY));
    const float t490 = ((R<float>(v + offsetof(ViewCamera, world_to_view[5])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, world_to_view[4])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[6])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, world_to_view[7])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t491 = ((R<float>(v + offsetof(ViewCamera, world_to_view[5])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, world_to_view[4])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[6])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, world_to_view[7])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t516 = ((R<float>(v + offsetof(ViewCamera, world_to_view[9])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, world_to_view[8])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[0xa])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xb])) * JX));
    const float t517 = ((R<float>(v + offsetof(ViewCamera, world_to_view[9])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, world_to_view[8])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[0xa])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xb])) * JY));
    const float t518 = ((R<float>(v + offsetof(ViewCamera, world_to_view[9])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, world_to_view[8])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[0xa])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xb])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t519 = ((R<float>(v + offsetof(ViewCamera, world_to_view[9])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, world_to_view[8])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[0xa])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xb])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t540 = ((R<float>(v + offsetof(ViewCamera, world_to_view[0xd])) * R<float>(Global(At::DefaultMatrixElement4))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xc])) * R<float>(Global(At::DefaultMatrix)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[0xe])) * R<float>(Global(At::DefaultMatrixElement8))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xf])) * JX));
    const float t541 = ((R<float>(v + offsetof(ViewCamera, world_to_view[0xd])) * R<float>(Global(At::DefaultMatrixElement5))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xc])) * R<float>(Global(At::DefaultMatrixElement1)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[0xe])) * R<float>(Global(At::DefaultMatrixElement9))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xf])) * JY));
    const float t542 = ((R<float>(v + offsetof(ViewCamera, world_to_view[0xd])) * R<float>(Global(At::DefaultMatrixElement6))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xc])) * R<float>(Global(At::DefaultMatrixElement2)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[0xe])) * R<float>(Global(At::DefaultMatrixElement10))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xf])) * R<float>(Global(At::DefaultMatrixElement14))));
    const float t543 = ((R<float>(v + offsetof(ViewCamera, world_to_view[0xd])) * R<float>(Global(At::DefaultMatrixElement7))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xc])) * R<float>(Global(At::DefaultMatrixElement3)))) + ((R<float>(v + offsetof(ViewCamera, world_to_view[0xe])) * R<float>(Global(At::DefaultMatrixElement11))) + (R<float>(v + offsetof(ViewCamera, world_to_view[0xf])) * R<float>(Global(At::DefaultMatrixElement15))));
    const float t544 = -R<float>(v + offsetof(ViewCamera, world_matrix[8]));
    const float t548 = -R<float>(v + offsetof(ViewCamera, world_matrix[9]));
    const float t552 = -R<float>(v + offsetof(ViewCamera, world_matrix[10]));
    const float t558 = (t375 * t370) - (t374 * t371);
    const float t561 = (t427 * t370) - (t426 * t371);
    const float t565 = (t431 * t370) - (t430 * t371);
    const float t567 = (t427 * t374) - (t426 * t375);
    const float t570 = (t431 * t374) - (t430 * t375);
    const float t573 = (t431 * t426) - (t430 * t427);
    const float t590 = ((t373 * t573) - (t425 * t570)) + (t429 * t567);
    const float t591 = ((t429 * t561) - (t425 * t565)) + (t369 * t573);
    const float t592 = ((t429 * t558) - (t373 * t565)) + (t369 * t570);
    const float t593 = ((t425 * t558) - (t373 * t561)) + (t369 * t567);
    const float t602 = (t592 * t424) + (t590 * t368);
    const float t603 = (t593 * t428) + (t591 * t372);
    const float t606 = t602 - t603;
    const float t607 = t603 - t602;
    const float t610 = (t373 * t368) - (t369 * t372);
    const float t614 = (t425 * t368) - (t424 * t369);
    const float t616 = (t429 * t368) - (t428 * t369);
    const float t620 = (t372 * t425) - (t424 * t373);
    const float t623 = (t372 * t429) - (t428 * t373);
    const float t625 = (t424 * t429) - (t428 * t425);
    const float t626 = 1.0f / t606;
    const float t627 = -t626;
    const float t631 = t626 * t590;
    const float t632 = t627 * t591;
    const float t633 = t626 * t592;
    const float t634 = t627 * t593;
    const float t656 = (((t372 * t573) - (t424 * t570)) + (t428 * t567)) * t627;
    const float t657 = (((t368 * t573) - (t424 * t565)) + (t428 * t561)) * t626;
    const float t658 = (((t368 * t570) - (t372 * t565)) + (t428 * t558)) * t627;
    const float t659 = (((t368 * t567) - (t372 * t561)) + (t424 * t558)) * t626;
    const float t668 = ((t625 * t371) + (t614 * t431)) - (t616 * t427);
    const float t697 = t614 * t374;
    const float t698 = ((t623 * t370) + (t610 * t430)) - (t616 * t374);
    const float t700 = t610 * t426;
    const float t702 = ((t620 * t370) + t700) - t697;
    const float t707 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t631 : R<float>(Global(At::DefaultMatrix)));
    const float t708 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t632 : R<float>(Global(At::DefaultMatrixElement1)));
    const float t709 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t633 : R<float>(Global(At::DefaultMatrixElement2)));
    const float t710 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t634 : R<float>(Global(At::DefaultMatrixElement3)));
    const float t715 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? ((((t625 * t374) + (t620 * t430)) - (t623 * t426)) * t627) : R<float>(Global(At::DefaultMatrixElement12)));
    const float t716 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t626 * (((t625 * t370) + (t614 * t430)) - (t616 * t426))) : R<float>(Global(At::DefaultMatrixElement13)));
    const float t717 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t698 * t627) : R<float>(Global(At::DefaultMatrixElement14)));
    const float t718 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t626 * t702) : R<float>(Global(At::DefaultMatrixElement15)));
    const float t719 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t656 : R<float>(Global(At::DefaultMatrixElement4)));
    const float t720 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t657 : R<float>(Global(At::DefaultMatrixElement5)));
    const float t721 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t658 : R<float>(Global(At::DefaultMatrixElement6)));
    const float t722 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t659 : R<float>(Global(At::DefaultMatrixElement7)));
    const float t734 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t626 * (((t625 * t375) + (t620 * t431)) - (t623 * t427))) : R<float>(Global(At::DefaultMatrixElement8)));
    const float t735 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t668 * t627) : R<float>(Global(At::DefaultMatrixElement9)));
    const float t736 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t626 * (((t623 * t371) + (t610 * t431)) - (t616 * t375))) : R<float>(Global(At::DefaultMatrixElement10)));
    const float t737 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? ((((t620 * t371) + (t610 * t427)) - (t614 * t375)) * t627) : R<float>(Global(At::DefaultMatrixElement11)));
    const float t764 = t271 * R<float>(vbuf + offsetof(ViewShiftStack, row[0]));
    const float t810 = (((t265 * R<float>(Global(At::DefaultMatrixElement4))) + (t264 * R<float>(Global(At::DefaultMatrix)))) + (t266 * R<float>(Global(At::DefaultMatrixElement8)))) + (t267 * R<float>(vbuf + offsetof(ViewShiftStack, row[0])));
    const float t811 = (((t265 * R<float>(Global(At::DefaultMatrixElement5))) + (t264 * R<float>(Global(At::DefaultMatrixElement1)))) + (t266 * R<float>(Global(At::DefaultMatrixElement9)))) + (t267 * R<float>(vbuf + offsetof(ViewShiftStack, row[1])));
    const float t812 = (((t265 * R<float>(Global(At::DefaultMatrixElement6))) + (t264 * R<float>(Global(At::DefaultMatrixElement2)))) + (t266 * R<float>(Global(At::DefaultMatrixElement10)))) + (t267 * R<float>(vbuf + offsetof(ViewShiftStack, row[2])));
    const float t813 = (((t265 * R<float>(Global(At::DefaultMatrixElement7))) + (t264 * R<float>(Global(At::DefaultMatrixElement3)))) + (t266 * R<float>(Global(At::DefaultMatrixElement11)))) + t267;
    const float t814 = (((t269 * R<float>(Global(At::DefaultMatrixElement4))) + (t268 * R<float>(Global(At::DefaultMatrix)))) + (t270 * R<float>(Global(At::DefaultMatrixElement8)))) + t764;
    const float t815 = (((t269 * R<float>(Global(At::DefaultMatrixElement5))) + (t268 * R<float>(Global(At::DefaultMatrixElement1)))) + (t270 * R<float>(Global(At::DefaultMatrixElement9)))) + (t271 * R<float>(vbuf + offsetof(ViewShiftStack, row[1])));
    const float t816 = (((t269 * R<float>(Global(At::DefaultMatrixElement6))) + (t268 * R<float>(Global(At::DefaultMatrixElement2)))) + (t270 * R<float>(Global(At::DefaultMatrixElement10)))) + (t271 * R<float>(vbuf + offsetof(ViewShiftStack, row[2])));
    const float t817 = (((t269 * R<float>(Global(At::DefaultMatrixElement7))) + (t268 * R<float>(Global(At::DefaultMatrixElement3)))) + (t270 * R<float>(Global(At::DefaultMatrixElement11)))) + t271;
    const float t864 = (((t313 * R<float>(Global(At::DefaultMatrixElement4))) + (t312 * R<float>(Global(At::DefaultMatrix)))) + (t314 * R<float>(Global(At::DefaultMatrixElement8)))) + (t315 * R<float>(vbuf + offsetof(ViewShiftStack, row[0])));
    const float t865 = (((t313 * R<float>(Global(At::DefaultMatrixElement5))) + (t312 * R<float>(Global(At::DefaultMatrixElement1)))) + (t314 * R<float>(Global(At::DefaultMatrixElement9)))) + (t315 * R<float>(vbuf + offsetof(ViewShiftStack, row[1])));
    const float t866 = (((t313 * R<float>(Global(At::DefaultMatrixElement6))) + (t312 * R<float>(Global(At::DefaultMatrixElement2)))) + (t314 * R<float>(Global(At::DefaultMatrixElement10)))) + (t315 * R<float>(vbuf + offsetof(ViewShiftStack, row[2])));
    const float t867 = (((t313 * R<float>(Global(At::DefaultMatrixElement7))) + (t312 * R<float>(Global(At::DefaultMatrixElement3)))) + (t314 * R<float>(Global(At::DefaultMatrixElement11)))) + t315;
    const float t868 = (((t317 * R<float>(Global(At::DefaultMatrixElement4))) + (t316 * R<float>(Global(At::DefaultMatrix)))) + (t318 * R<float>(Global(At::DefaultMatrixElement8)))) + (t319 * R<float>(vbuf + offsetof(ViewShiftStack, row[0])));
    const float t869 = (((t317 * R<float>(Global(At::DefaultMatrixElement5))) + (t316 * R<float>(Global(At::DefaultMatrixElement1)))) + (t318 * R<float>(Global(At::DefaultMatrixElement9)))) + (t319 * R<float>(vbuf + offsetof(ViewShiftStack, row[1])));
    const float t870 = (((t317 * R<float>(Global(At::DefaultMatrixElement6))) + (t316 * R<float>(Global(At::DefaultMatrixElement2)))) + (t318 * R<float>(Global(At::DefaultMatrixElement10)))) + (t319 * R<float>(vbuf + offsetof(ViewShiftStack, row[2])));
    const float t871 = (((t317 * R<float>(Global(At::DefaultMatrixElement7))) + (t316 * R<float>(Global(At::DefaultMatrixElement3)))) + (t318 * R<float>(Global(At::DefaultMatrixElement11)))) + t319;
    const float t918 = (((t369 * R<float>(Global(At::DefaultMatrixElement4))) + (t368 * R<float>(Global(At::DefaultMatrix)))) + (t370 * R<float>(Global(At::DefaultMatrixElement8)))) + (t371 * R<float>(vbuf + offsetof(ViewShiftStack, row[0])));
    const float t919 = (((t369 * R<float>(Global(At::DefaultMatrixElement5))) + (t368 * R<float>(Global(At::DefaultMatrixElement1)))) + (t370 * R<float>(Global(At::DefaultMatrixElement9)))) + (t371 * R<float>(vbuf + offsetof(ViewShiftStack, row[1])));
    const float t920 = (((t369 * R<float>(Global(At::DefaultMatrixElement6))) + (t368 * R<float>(Global(At::DefaultMatrixElement2)))) + (t370 * R<float>(Global(At::DefaultMatrixElement10)))) + (t371 * R<float>(vbuf + offsetof(ViewShiftStack, row[2])));
    const float t921 = (((t369 * R<float>(Global(At::DefaultMatrixElement7))) + (t368 * R<float>(Global(At::DefaultMatrixElement3)))) + (t370 * R<float>(Global(At::DefaultMatrixElement11)))) + t371;
    const float t922 = (((t373 * R<float>(Global(At::DefaultMatrixElement4))) + (t372 * R<float>(Global(At::DefaultMatrix)))) + (t374 * R<float>(Global(At::DefaultMatrixElement8)))) + (t375 * R<float>(vbuf + offsetof(ViewShiftStack, row[0])));
    const float t923 = (((t373 * R<float>(Global(At::DefaultMatrixElement5))) + (t372 * R<float>(Global(At::DefaultMatrixElement1)))) + (t374 * R<float>(Global(At::DefaultMatrixElement9)))) + (t375 * R<float>(vbuf + offsetof(ViewShiftStack, row[1])));
    const float t924 = (((t373 * R<float>(Global(At::DefaultMatrixElement6))) + (t372 * R<float>(Global(At::DefaultMatrixElement2)))) + (t374 * R<float>(Global(At::DefaultMatrixElement10)))) + (t375 * R<float>(vbuf + offsetof(ViewShiftStack, row[2])));
    const float t925 = (((t373 * R<float>(Global(At::DefaultMatrixElement7))) + (t372 * R<float>(Global(At::DefaultMatrixElement3)))) + (t374 * R<float>(Global(At::DefaultMatrixElement11)))) + t375;
    const float t958 = ((t425 * R<float>(Global(At::DefaultMatrixElement4))) + (t424 * R<float>(Global(At::DefaultMatrix)))) + (t426 * R<float>(Global(At::DefaultMatrixElement8)));
    const float t959 = ((t425 * R<float>(Global(At::DefaultMatrixElement5))) + (t424 * R<float>(Global(At::DefaultMatrixElement1)))) + (t426 * R<float>(Global(At::DefaultMatrixElement9)));
    const float t960 = ((t425 * R<float>(Global(At::DefaultMatrixElement6))) + (t424 * R<float>(Global(At::DefaultMatrixElement2)))) + (t426 * R<float>(Global(At::DefaultMatrixElement10)));
    const float t961 = ((t425 * R<float>(Global(At::DefaultMatrixElement7))) + (t424 * R<float>(Global(At::DefaultMatrixElement3)))) + (t426 * R<float>(Global(At::DefaultMatrixElement11)));
    const float t962 = ((t429 * R<float>(Global(At::DefaultMatrixElement4))) + (t428 * R<float>(Global(At::DefaultMatrix)))) + (t430 * R<float>(Global(At::DefaultMatrixElement8)));
    const float t963 = ((t429 * R<float>(Global(At::DefaultMatrixElement5))) + (t428 * R<float>(Global(At::DefaultMatrixElement1)))) + (t430 * R<float>(Global(At::DefaultMatrixElement9)));
    const float t964 = ((t429 * R<float>(Global(At::DefaultMatrixElement6))) + (t428 * R<float>(Global(At::DefaultMatrixElement2)))) + (t430 * R<float>(Global(At::DefaultMatrixElement10)));
    const float t965 = ((t429 * R<float>(Global(At::DefaultMatrixElement7))) + (t428 * R<float>(Global(At::DefaultMatrixElement3)))) + (t430 * R<float>(Global(At::DefaultMatrixElement11)));
    const float t966 = t431 * R<float>(vbuf + offsetof(ViewShiftStack, row[0]));
    const float t967 = t431 * R<float>(vbuf + offsetof(ViewShiftStack, row[1]));
    const float t968 = t431 * R<float>(vbuf + offsetof(ViewShiftStack, row[2]));
    const float t969 = t427 * R<float>(vbuf + offsetof(ViewShiftStack, row[0]));
    const float t970 = t427 * R<float>(vbuf + offsetof(ViewShiftStack, row[1]));
    const float t972 = t958 + t969;
    const float t973 = t959 + t970;
    const float t974 = t960 + (t427 * R<float>(vbuf + offsetof(ViewShiftStack, row[2])));
    const float t975 = t961 + t427;
    const float t976 = t962 + t966;
    const float t977 = t963 + t967;
    const float t978 = t964 + t968;
    const float t979 = t965 + t431;
    const float t1064 = (((flags & 0x1000u) != 0.f) ? t922 : t372);
    const float t1065 = (((flags & 0x1000u) != 0.f) ? t973 : t425);
    const float t1066 = (((flags & 0x1000u) != 0.f) ? t923 : t373);
    const float t1067 = (((flags & 0x1000u) != 0.f) ? t919 : t369);
    const float t1068 = (((flags & 0x1000u) != 0.f) ? t869 : t317);
    const float t1069 = (((flags & 0x1000u) != 0.f) ? t924 : t374);
    const float t1070 = (((flags & 0x1000u) != 0.f) ? t920 : t370);
    const float t1071 = (((flags & 0x1000u) != 0.f) ? t870 : t318);
    const float t1072 = (((flags & 0x1000u) != 0.f) ? t866 : t314);
    const float t1073 = (((flags & 0x1000u) != 0.f) ? t921 : t371);
    const float t1074 = (((flags & 0x1000u) != 0.f) ? t871 : t319);
    const float t1075 = (((flags & 0x1000u) != 0.f) ? t867 : t315);
    const float t1076 = (((flags & 0x1000u) != 0.f) ? t817 : t271);
    const float t1077 = (((flags & 0x1000u) != 0.f) ? t918 : t368);
    const float t1078 = (((flags & 0x1000u) != 0.f) ? t868 : t316);
    const float t1079 = (((flags & 0x1000u) != 0.f) ? t864 : t312);
    const float t1080 = (((flags & 0x1000u) != 0.f) ? t814 : t268);
    const float t1081 = (((flags & 0x1000u) != 0.f) ? t865 : t313);
    const float t1082 = (((flags & 0x1000u) != 0.f) ? t815 : t269);
    const float t1083 = (((flags & 0x1000u) != 0.f) ? t811 : t265);
    const float t1084 = (((flags & 0x1000u) != 0.f) ? t977 : t429);
    const float t1085 = (((flags & 0x1000u) != 0.f) ? t816 : t270);
    const float t1086 = (((flags & 0x1000u) != 0.f) ? t812 : t266);
    const float t1087 = (((flags & 0x1000u) != 0.f) ? t978 : t430);
    const float t1088 = (((flags & 0x1000u) != 0.f) ? t974 : t426);
    const float t1089 = (((flags & 0x1000u) != 0.f) ? t813 : t267);
    const float t1090 = (((flags & 0x1000u) != 0.f) ? t979 : t431);
    const float t1091 = (((flags & 0x1000u) != 0.f) ? t975 : t427);
    const float t1092 = (((flags & 0x1000u) != 0.f) ? t925 : t375);
    const float t1093 = (((flags & 0x1000u) != 0.f) ? t810 : t264);
    const float t1094 = (((flags & 0x1000u) != 0.f) ? t976 : t428);
    const float t1095 = (((flags & 0x1000u) != 0.f) ? t972 : t424);
    const float t1096 = 1.0f / static_cast<float>(static_cast<s64>(R<u32>(cam + offsetof(ViewOutput, width))));
    const float t1101 = 1.0f / (-static_cast<float>(static_cast<s64>(R<u32>(cam + offsetof(ViewOutput, height)))));
    const float t1103 = t1096 + t1096;
    const float t1104 = -(static_cast<float>(static_cast<s64>(R<u32>(cam + offsetof(ViewOutput, width)))) * t1096);
    const float t1109 = t1101 + t1101;
    const float t1110 = -(static_cast<float>(static_cast<s64>(R<u32>(cam + offsetof(ViewOutput, height)))) * t1101);
    const float t1116 = (t1092 * t1070) - (t1069 * t1073);
    const float t1119 = (t1091 * t1070) - (t1088 * t1073);
    const float t1123 = (t1090 * t1070) - (t1087 * t1073);
    const float t1125 = (t1091 * t1069) - (t1088 * t1092);
    const float t1129 = (t1090 * t1069) - (t1087 * t1092);
    const float t1131 = (t1090 * t1088) - (t1087 * t1091);
    const float t1148 = ((t1066 * t1131) - (t1065 * t1129)) + (t1084 * t1125);
    const float t1149 = ((t1084 * t1119) - (t1065 * t1123)) + (t1067 * t1131);
    const float t1150 = ((t1084 * t1116) - (t1066 * t1123)) + (t1067 * t1129);
    const float t1151 = ((t1065 * t1116) - (t1066 * t1119)) + (t1067 * t1125);
    const float t1160 = (t1150 * t1095) + (t1148 * t1077);
    const float t1161 = (t1151 * t1094) + (t1149 * t1064);
    const float t1164 = t1160 - t1161;
    const float t1165 = t1161 - t1160;
    const float t1168 = (t1066 * t1077) - (t1067 * t1064);
    const float t1171 = (t1065 * t1077) - (t1095 * t1067);
    const float t1174 = (t1084 * t1077) - (t1094 * t1067);
    const float t1178 = (t1064 * t1065) - (t1095 * t1066);
    const float t1181 = (t1064 * t1084) - (t1094 * t1066);
    const float t1183 = (t1095 * t1084) - (t1094 * t1065);
    const float t1184 = 1.0f / t1164;
    const float t1185 = -t1184;
    const float t1189 = t1184 * t1148;
    const float t1190 = t1185 * t1149;
    const float t1191 = t1184 * t1150;
    const float t1192 = t1185 * t1151;
    const float t1214 = (((t1064 * t1131) - (t1095 * t1129)) + (t1094 * t1125)) * t1185;
    const float t1215 = (((t1077 * t1131) - (t1095 * t1123)) + (t1094 * t1119)) * t1184;
    const float t1216 = (((t1077 * t1129) - (t1064 * t1123)) + (t1094 * t1116)) * t1185;
    const float t1217 = (((t1077 * t1125) - (t1064 * t1119)) + (t1095 * t1116)) * t1184;
    const float t1221 = ((t1183 * t1092) + (t1178 * t1090)) - (t1181 * t1091);
    const float t1245 = t1171 * t1069;
    const float t1248 = ((t1183 * t1069) + (t1178 * t1087)) - (t1181 * t1088);
    const float t1250 = t1178 * t1070;
    const float t1253 = ((t1183 * t1070) + (t1171 * t1087)) - (t1174 * t1088);
    const float t1256 = t1174 * t1069;
    const float t1259 = ((t1181 * t1070) + (t1168 * t1087)) - t1256;
    const float t1265 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1189 : R<float>(Global(At::DefaultMatrix)));
    const float t1266 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1190 : R<float>(Global(At::DefaultMatrixElement1)));
    const float t1267 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1191 : R<float>(Global(At::DefaultMatrixElement2)));
    const float t1268 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1192 : R<float>(Global(At::DefaultMatrixElement3)));
    const float t1269 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1214 : R<float>(Global(At::DefaultMatrixElement4)));
    const float t1270 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1215 : R<float>(Global(At::DefaultMatrixElement5)));
    const float t1271 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1216 : R<float>(Global(At::DefaultMatrixElement6)));
    const float t1272 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1217 : R<float>(Global(At::DefaultMatrixElement7)));
    const float t1273 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1248 * t1185) : R<float>(Global(At::DefaultMatrixElement12)));
    const float t1274 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1184 * t1253) : R<float>(Global(At::DefaultMatrixElement13)));
    const float t1275 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1259 * t1185) : R<float>(Global(At::DefaultMatrixElement14)));
    const float t1276 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1184 * ((t1250 + (t1168 * t1088)) - t1245)) : R<float>(Global(At::DefaultMatrixElement15)));
    const float t1300 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1184 * t1221) : R<float>(Global(At::DefaultMatrixElement8)));
    const float t1301 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? ((((t1183 * t1073) + (t1171 * t1090)) - (t1174 * t1091)) * t1185) : R<float>(Global(At::DefaultMatrixElement9)));
    const float t1302 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1184 * (((t1181 * t1073) + (t1168 * t1090)) - (t1174 * t1092))) : R<float>(Global(At::DefaultMatrixElement10)));
    const float t1303 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? ((((t1178 * t1073) + (t1168 * t1091)) - (t1171 * t1092)) * t1185) : R<float>(Global(At::DefaultMatrixElement11)));
    const float t1324 = (t1076 * t1086) - (t1085 * t1089);
    const float t1327 = (t1075 * t1086) - (t1072 * t1089);
    const float t1331 = (t1074 * t1086) - (t1071 * t1089);
    const float t1333 = (t1075 * t1085) - (t1072 * t1076);
    const float t1337 = (t1074 * t1085) - (t1071 * t1076);
    const float t1339 = (t1074 * t1072) - (t1071 * t1075);
    const float t1356 = ((t1082 * t1339) - (t1081 * t1337)) + (t1068 * t1333);
    const float t1357 = ((t1068 * t1327) - (t1081 * t1331)) + (t1083 * t1339);
    const float t1358 = ((t1068 * t1324) - (t1082 * t1331)) + (t1083 * t1337);
    const float t1359 = ((t1081 * t1324) - (t1082 * t1327)) + (t1083 * t1333);
    const float t1368 = (t1358 * t1079) + (t1356 * t1093);
    const float t1369 = (t1359 * t1078) + (t1357 * t1080);
    const float t1372 = t1368 - t1369;
    const float t1373 = t1369 - t1368;
    const float t1376 = (t1082 * t1093) - (t1083 * t1080);
    const float t1379 = (t1081 * t1093) - (t1079 * t1083);
    const float t1382 = (t1068 * t1093) - (t1078 * t1083);
    const float t1386 = (t1080 * t1081) - (t1079 * t1082);
    const float t1389 = (t1080 * t1068) - (t1078 * t1082);
    const float t1391 = (t1079 * t1068) - (t1078 * t1081);
    const float t1392 = 1.0f / t1372;
    const float t1393 = -t1392;
    const float t1397 = t1392 * t1356;
    const float t1398 = t1393 * t1357;
    const float t1399 = t1392 * t1358;
    const float t1400 = t1393 * t1359;
    const float t1422 = (((t1080 * t1339) - (t1079 * t1337)) + (t1078 * t1333)) * t1393;
    const float t1423 = (((t1093 * t1339) - (t1079 * t1331)) + (t1078 * t1327)) * t1392;
    const float t1424 = (((t1093 * t1337) - (t1080 * t1331)) + (t1078 * t1324)) * t1393;
    const float t1425 = (((t1093 * t1333) - (t1080 * t1327)) + (t1079 * t1324)) * t1392;
    const float t1429 = ((t1391 * t1076) + (t1386 * t1074)) - (t1389 * t1075);
    const float t1453 = t1379 * t1085;
    const float t1456 = ((t1391 * t1085) + (t1386 * t1071)) - (t1389 * t1072);
    const float t1458 = t1386 * t1086;
    const float t1461 = ((t1391 * t1086) + (t1379 * t1071)) - (t1382 * t1072);
    const float t1464 = t1382 * t1085;
    const float t1467 = ((t1389 * t1086) + (t1376 * t1071)) - t1464;
    const float t1473 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1397 : R<float>(Global(At::DefaultMatrix)));
    const float t1474 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1398 : R<float>(Global(At::DefaultMatrixElement1)));
    const float t1475 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1399 : R<float>(Global(At::DefaultMatrixElement2)));
    const float t1476 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1400 : R<float>(Global(At::DefaultMatrixElement3)));
    const float t1477 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1422 : R<float>(Global(At::DefaultMatrixElement4)));
    const float t1478 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1423 : R<float>(Global(At::DefaultMatrixElement5)));
    const float t1479 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1424 : R<float>(Global(At::DefaultMatrixElement6)));
    const float t1480 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1425 : R<float>(Global(At::DefaultMatrixElement7)));
    const float t1481 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1456 * t1393) : R<float>(Global(At::DefaultMatrixElement12)));
    const float t1482 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1392 * t1461) : R<float>(Global(At::DefaultMatrixElement13)));
    const float t1483 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1467 * t1393) : R<float>(Global(At::DefaultMatrixElement14)));
    const float t1484 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1392 * ((t1458 + (t1376 * t1072)) - t1453)) : R<float>(Global(At::DefaultMatrixElement15)));
    const float t1508 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1392 * t1429) : R<float>(Global(At::DefaultMatrixElement8)));
    const float t1509 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? ((((t1391 * t1089) + (t1379 * t1074)) - (t1382 * t1075)) * t1393) : R<float>(Global(At::DefaultMatrixElement9)));
    const float t1510 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1392 * (((t1389 * t1089) + (t1376 * t1074)) - (t1382 * t1076))) : R<float>(Global(At::DefaultMatrixElement10)));
    const float t1511 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? ((((t1386 * t1089) + (t1376 * t1075)) - (t1379 * t1076)) * t1393) : R<float>(Global(At::DefaultMatrixElement11)));
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[0]), t1265);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[1]), t1266);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[2]), t1267);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[3]), t1268);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[4]), t1269);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[5]), t1270);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[6]), t1271);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[7]), t1272);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[8]), t1300);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[9]), t1301);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[0xa]), t1302);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[0xb]), t1303);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[0xc]), t1273);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[0xd]), t1274);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[0xe]), t1275);
    W<float>(tb + offsetof(FogBlockData, inverse_matrix[0xf]), t1276);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[0]), t160);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[1]), t161);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[2]), t162);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[3]), t163);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[4]), t164);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[5]), t165);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[6]), t166);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[7]), t167);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[8]), t152);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[9]), t153);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[0xa]), t154);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[0xb]), t155);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[0xc]), t156);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[0xd]), t157);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[0xe]), t158);
    W<float>(tb + offsetof(FogBlockData, plain_matrix[0xf]), t159);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[0]), t1473);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[1]), t1474);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[2]), t1475);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[3]), t1476);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[4]), t1477);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[5]), t1478);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[6]), t1479);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[7]), t1480);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[8]), t1508);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[9]), t1509);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[0xa]), t1510);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[0xb]), t1511);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[0xc]), t1481);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[0xd]), t1482);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[0xe]), t1483);
    W<float>(tb + offsetof(FogBlockData, second_inverse_matrix[0xf]), t1484);
    W<float>(rec + offsetof(RenderView, view[0]), t160);
    W<float>(rec + offsetof(RenderView, view[1]), t161);
    W<float>(rec + offsetof(RenderView, view[2]), t162);
    W<float>(rec + offsetof(RenderView, view[3]), t163);
    W<float>(rec + offsetof(RenderView, view[4]), t164);
    W<float>(rec + offsetof(RenderView, view[5]), t165);
    W<float>(rec + offsetof(RenderView, view[6]), t166);
    W<float>(rec + offsetof(RenderView, view[7]), t167);
    W<float>(rec + offsetof(RenderView, view[8]), t152);
    W<float>(rec + offsetof(RenderView, view[9]), t153);
    W<float>(rec + offsetof(RenderView, view[10]), t154);
    W<float>(rec + offsetof(RenderView, view[11]), t155);
    W<float>(rec + offsetof(RenderView, view[12]), t156);
    W<float>(rec + offsetof(RenderView, view[13]), t157);
    W<float>(rec + offsetof(RenderView, view[14]), t158);
    W<float>(rec + offsetof(RenderView, view[15]), t159);
    W<float>(rec + offsetof(RenderView, view_projection[0]), t1093);
    W<float>(rec + offsetof(RenderView, view_projection[1]), t1083);
    W<float>(rec + offsetof(RenderView, view_projection[2]), t1086);
    W<float>(rec + offsetof(RenderView, view_projection[3]), t1089);
    W<float>(rec + offsetof(RenderView, view_projection[4]), t1080);
    W<float>(rec + offsetof(RenderView, view_projection[5]), t1082);
    W<float>(rec + offsetof(RenderView, view_projection[6]), t1085);
    W<float>(rec + offsetof(RenderView, view_projection[7]), t1076);
    W<float>(rec + offsetof(RenderView, view_projection[8]), t1079);
    W<float>(rec + offsetof(RenderView, view_projection[9]), t1081);
    W<float>(rec + offsetof(RenderView, view_projection[10]), t1072);
    W<float>(rec + offsetof(RenderView, view_projection[11]), t1075);
    W<float>(rec + offsetof(RenderView, view_projection[12]), t1078);
    W<float>(rec + offsetof(RenderView, view_projection[13]), t1068);
    W<float>(rec + offsetof(RenderView, view_projection[14]), t1071);
    W<float>(rec + offsetof(RenderView, view_projection[15]), t1074);
    W<float>(rec + offsetof(RenderView, projection[0]), t1077);
    W<float>(rec + offsetof(RenderView, projection[1]), t1067);
    W<float>(rec + offsetof(RenderView, projection[2]), t1070);
    W<float>(rec + offsetof(RenderView, projection[3]), t1073);
    W<float>(rec + offsetof(RenderView, projection[4]), t1064);
    W<float>(rec + offsetof(RenderView, projection[5]), t1066);
    W<float>(rec + offsetof(RenderView, projection[6]), t1069);
    W<float>(rec + offsetof(RenderView, projection[7]), t1092);
    W<float>(rec + offsetof(RenderView, projection[8]), t1095);
    W<float>(rec + offsetof(RenderView, projection[9]), t1065);
    W<float>(rec + offsetof(RenderView, projection[10]), t1088);
    W<float>(rec + offsetof(RenderView, projection[11]), t1091);
    W<float>(rec + offsetof(RenderView, projection[12]), t1094);
    W<float>(rec + offsetof(RenderView, projection[13]), t1084);
    W<float>(rec + offsetof(RenderView, projection[14]), t1087);
    W<float>(rec + offsetof(RenderView, projection[15]), t1090);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[0]), t484);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[1]), t485);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[2]), t486);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[3]), t487);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[4]), t488);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[5]), t489);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[6]), t490);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[7]), t491);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[8]), t516);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[9]), t517);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[0xa]), t518);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[0xb]), t519);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[0xc]), t540);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[0xd]), t541);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[0xe]), t542);
    W<float>(rec + offsetof(RenderView, jittered_view_projection[0xf]), t543);
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[0]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[0])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[1]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[1])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[2]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[2])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[3]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[3])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[4]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[4])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[5]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[5])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[6]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[6])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[7]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[7])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[8]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[8])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[9]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[9])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[10]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[10])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[11]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[11])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[12]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[12])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[13]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[13])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[14]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[14])));
    W<float>(rec + offsetof(RenderView, previous_camera_matrix[15]), R<float>(v + offsetof(ViewCamera, previous_world_matrix[15])));
    W<float>(rec + offsetof(RenderView, camera_position[0]), R<float>(v + offsetof(ViewCamera, world_matrix[12])));
    W<float>(rec + offsetof(RenderView, camera_position[1]), R<float>(v + offsetof(ViewCamera, world_matrix[13])));
    W<float>(rec + offsetof(RenderView, camera_position[2]), R<float>(v + offsetof(ViewCamera, world_matrix[14])));
    W<float>(rec + offsetof(RenderView, camera_position[3]), R<float>(v + offsetof(ViewCamera, world_matrix[15])));
    W<float>(rec + offsetof(RenderView, viewport_scale[0]), t1103);
    W<float>(rec + offsetof(RenderView, viewport_scale[1]), 0.f);
    W<float>(rec + offsetof(RenderView, viewport_scale[2]), 0.f);
    W<float>(rec + offsetof(RenderView, viewport_scale[3]), 0.f);
    W<float>(rec + offsetof(RenderView, viewport_scale[4]), 0.f);
    W<float>(rec + offsetof(RenderView, viewport_scale[5]), t1109);
    W<float>(rec + offsetof(RenderView, viewport_scale[6]), 0.f);
    W<float>(rec + offsetof(RenderView, viewport_scale[7]), 0.f);
    W<float>(rec + offsetof(RenderView, viewport_scale[8]), 0.f);
    W<float>(rec + offsetof(RenderView, viewport_scale[9]), 0.f);
    W<float>(rec + offsetof(RenderView, viewport_scale[12]), t1104);
    W<float>(rec + offsetof(RenderView, viewport_scale[13]), t1110);
    W<float>(rec + offsetof(RenderView, plain_view_projection[0]), R<float>(v + offsetof(ViewCamera, view_projection[0])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[1]), R<float>(v + offsetof(ViewCamera, view_projection[1])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[2]), R<float>(v + offsetof(ViewCamera, view_projection[2])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[3]), R<float>(v + offsetof(ViewCamera, view_projection[3])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[4]), R<float>(v + offsetof(ViewCamera, view_projection[4])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[5]), R<float>(v + offsetof(ViewCamera, view_projection[5])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[6]), R<float>(v + offsetof(ViewCamera, view_projection[6])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[7]), R<float>(v + offsetof(ViewCamera, view_projection[7])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[8]), R<float>(v + offsetof(ViewCamera, view_projection[8])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[9]), R<float>(v + offsetof(ViewCamera, view_projection[9])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[10]), R<float>(v + offsetof(ViewCamera, view_projection[10])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[11]), R<float>(v + offsetof(ViewCamera, view_projection[11])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[12]), R<float>(v + offsetof(ViewCamera, view_projection[12])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[13]), R<float>(v + offsetof(ViewCamera, view_projection[13])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[14]), R<float>(v + offsetof(ViewCamera, view_projection[14])));
    W<float>(rec + offsetof(RenderView, plain_view_projection[15]), R<float>(v + offsetof(ViewCamera, view_projection[15])));
    W<float>(rec + offsetof(RenderView, plain_projection[0]), R<float>(v + offsetof(ViewCamera, projection[0])));
    W<float>(rec + offsetof(RenderView, plain_projection[1]), R<float>(v + offsetof(ViewCamera, projection[1])));
    W<float>(rec + offsetof(RenderView, plain_projection[2]), R<float>(v + offsetof(ViewCamera, projection[2])));
    W<float>(rec + offsetof(RenderView, plain_projection[3]), R<float>(v + offsetof(ViewCamera, projection[3])));
    W<float>(rec + offsetof(RenderView, plain_projection[4]), R<float>(v + offsetof(ViewCamera, projection[4])));
    W<float>(rec + offsetof(RenderView, plain_projection[5]), R<float>(v + offsetof(ViewCamera, projection[5])));
    W<float>(rec + offsetof(RenderView, plain_projection[6]), R<float>(v + offsetof(ViewCamera, projection[6])));
    W<float>(rec + offsetof(RenderView, plain_projection[7]), R<float>(v + offsetof(ViewCamera, projection[7])));
    W<float>(rec + offsetof(RenderView, plain_projection[8]), R<float>(v + offsetof(ViewCamera, projection[8])));
    W<float>(rec + offsetof(RenderView, plain_projection[9]), R<float>(v + offsetof(ViewCamera, projection[9])));
    W<float>(rec + offsetof(RenderView, plain_projection[10]), R<float>(v + offsetof(ViewCamera, projection[10])));
    W<float>(rec + offsetof(RenderView, plain_projection[11]), R<float>(v + offsetof(ViewCamera, projection[11])));
    W<float>(rec + offsetof(RenderView, plain_projection[12]), R<float>(v + offsetof(ViewCamera, projection[12])));
    W<float>(rec + offsetof(RenderView, plain_projection[13]), R<float>(v + offsetof(ViewCamera, projection[13])));
    W<float>(rec + offsetof(RenderView, plain_projection[14]), R<float>(v + offsetof(ViewCamera, projection[14])));
    W<float>(rec + offsetof(RenderView, plain_projection[15]), R<float>(v + offsetof(ViewCamera, projection[15])));
    W<float>(rec + offsetof(RenderView, camera_matrix[0]), R<float>(v + offsetof(ViewCamera, world_matrix[0])));
    W<float>(rec + offsetof(RenderView, camera_matrix[1]), R<float>(v + offsetof(ViewCamera, world_matrix[1])));
    W<float>(rec + offsetof(RenderView, camera_matrix[2]), R<float>(v + offsetof(ViewCamera, world_matrix[2])));
    W<float>(rec + offsetof(RenderView, camera_matrix[3]), R<float>(v + offsetof(ViewCamera, world_matrix[3])));
    W<float>(rec + offsetof(RenderView, camera_matrix[4]), R<float>(v + offsetof(ViewCamera, world_matrix[4])));
    W<float>(rec + offsetof(RenderView, camera_matrix[5]), R<float>(v + offsetof(ViewCamera, world_matrix[5])));
    W<float>(rec + offsetof(RenderView, camera_matrix[6]), R<float>(v + offsetof(ViewCamera, world_matrix[6])));
    W<float>(rec + offsetof(RenderView, camera_matrix[7]), R<float>(v + offsetof(ViewCamera, world_matrix[7])));
    W<float>(rec + offsetof(RenderView, camera_matrix[8]), R<float>(v + offsetof(ViewCamera, world_matrix[8])));
    W<float>(rec + offsetof(RenderView, camera_matrix[9]), R<float>(v + offsetof(ViewCamera, world_matrix[9])));
    W<float>(rec + offsetof(RenderView, camera_matrix[10]), R<float>(v + offsetof(ViewCamera, world_matrix[10])));
    W<float>(rec + offsetof(RenderView, camera_matrix[11]), R<float>(v + offsetof(ViewCamera, world_matrix[11])));
    W<float>(rec + offsetof(RenderView, camera_matrix[12]), R<float>(v + offsetof(ViewCamera, world_matrix[12])));
    W<float>(rec + offsetof(RenderView, camera_matrix[13]), R<float>(v + offsetof(ViewCamera, world_matrix[13])));
    W<float>(rec + offsetof(RenderView, camera_matrix[14]), R<float>(v + offsetof(ViewCamera, world_matrix[14])));
    W<float>(rec + offsetof(RenderView, camera_matrix[15]), R<float>(v + offsetof(ViewCamera, world_matrix[15])));
    W<float>(rec + offsetof(RenderView, inverse_projection[0]), t707);
    W<float>(rec + offsetof(RenderView, inverse_projection[1]), t708);
    W<float>(rec + offsetof(RenderView, inverse_projection[2]), t709);
    W<float>(rec + offsetof(RenderView, inverse_projection[3]), t710);
    W<float>(rec + offsetof(RenderView, inverse_projection[4]), t719);
    W<float>(rec + offsetof(RenderView, inverse_projection[5]), t720);
    W<float>(rec + offsetof(RenderView, inverse_projection[6]), t721);
    W<float>(rec + offsetof(RenderView, inverse_projection[7]), t722);
    W<float>(rec + offsetof(RenderView, inverse_projection[8]), t734);
    W<float>(rec + offsetof(RenderView, inverse_projection[9]), t735);
    W<float>(rec + offsetof(RenderView, inverse_projection[10]), t736);
    W<float>(rec + offsetof(RenderView, inverse_projection[11]), t737);
    W<float>(rec + offsetof(RenderView, inverse_projection[12]), t715);
    W<float>(rec + offsetof(RenderView, inverse_projection[13]), t716);
    W<float>(rec + offsetof(RenderView, inverse_projection[14]), t717);
    W<float>(rec + offsetof(RenderView, inverse_projection[15]), t718);
    W<float>(rec + offsetof(RenderView, forward[0]), t544);
    W<float>(rec + offsetof(RenderView, forward[1]), t548);
    W<float>(rec + offsetof(RenderView, forward[2]), t552);
    W<float>(rec + offsetof(RenderView, forward[3]), R<float>(v + offsetof(ViewCamera, world_matrix[11])));
    }
    W<u32>(tb + offsetof(FogBlockData, probe_count), 0);
    W<u32>(tb + offsetof(FogBlockData, frame_sample_count), 0);
}
/// AddSceneView: the view record for camera `cam` and projection object `v` (found if this frame already has it, else made): the camera and
/// two scene pointers, the TAA jitter offset (half a pixel, sign by frame parity, unless flags & 0x71c), the view and projection matrices,
/// their inverses and products (generated from our asm trace: every inverse check keeps both arms, the engine's default matrix when
/// singular), with flags & 0x1000 the main camera's extra matrix (App + 0x48, vtable + 0x68), the viewport scale, and a fresh 0x1140-byte
/// block (fd + 0x31ef0) with the matrices the shaders read. The record becomes current (fd + 0x31e20).
void AddView(u64 fd, u64 cam, u64 v, u32 flags) {
    view_runs.fetch_add(1, std::memory_order_relaxed);
    const u32 n = R<u32>(fd + offsetof(FrameData, view_count));
    for (u32 i = 0; i < n; ++i) {
        const u64 r = fd + offsetof(FrameData, views) + sizeof(RenderView) * i;
        if (R<u64>(r + offsetof(RenderView, output)) == cam && R<u64>(r + offsetof(RenderView, camera)) == v) {
            view_found.fetch_add(1, std::memory_order_relaxed);
            W<u64>(fd + offsetof(FrameData, current_view), r);
            return;
        }
    }
    W<u32>(fd + offsetof(FrameData, view_count), n + 1);
    const u64 rec = fd + offsetof(FrameData, views) + sizeof(RenderView) * n;
    W<u64>(rec + offsetof(RenderView, output), cam);
    const u64 app = R<u64>(Global(At::App));
    W<u64>(rec + offsetof(RenderView, environment), R<u64>(R<u64>(app + offsetof(GameApp, world)) + offsetof(World, settings)));
    W<u64>(rec + offsetof(RenderView, previous_environment), R<u64>(R<u64>(app + offsetof(GameApp, world)) + offsetof(World, previous_settings)));
    // the jitter: the default matrix's row-3 x / y, plus +-0.5 / width and height on the TAA frames
    float JX, JY;
    ViewJitter(rec, cam, flags, JX, JY);
    alignas(16) u8 vbuf_store[sizeof(ViewShiftStack)] = {};
    const u64 vbuf = reinterpret_cast<u64>(vbuf_store);
    if ((flags & 0x1000) != 0) {
        const u64 o = R<u64>(app + offsetof(GameApp, graphics));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, offsetof(GraphicsOwnerFunctions, write_view_row)))(vbuf + offsetof(ViewShiftStack, row), o);
    }
    SwapRef(rec + offsetof(RenderView, camera), v);
    W<u64>(rec + offsetof(RenderView, sky_texture), R<u64>(R<u64>(R<u64>(app + offsetof(GameApp, world)) + offsetof(World, settings_resource)) + offsetof(ViewEnvironment, sky)));
    W<u32>(rec + offsetof(RenderView, view_flags), flags);
    W<u32>(rec + offsetof(RenderView, viewport_scale[10]), 0xbf800000u);
    W<u32>(rec + offsetof(RenderView, viewport_scale[11]), 0);
    W<u32>(rec + offsetof(RenderView, viewport_scale[14]), 0x80000000u);
    W<u32>(rec + offsetof(RenderView, viewport_scale[15]), 0x3f800000u);
    W<u64>(fd + offsetof(FrameData, current_view), rec);
    W<u64>(fd + offsetof(FrameData, outer_view), 0);
    const u64 tb = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
    W<u64>(fd + offsetof(FrameData, next_free), tb + sizeof(FogBlockData));
    W<u64>(fd + offsetof(FrameData, view_values), tb);
    std::memset(reinterpret_cast<void*>(tb), 0, sizeof(FogBlockData));
    FillViewCells(rec, tb, cam, v, flags, JX, JY, vbuf);
}
} // namespace

/// Decoupling prototype (extra frames): the view record `rec` of frame data `fd` rebuilt as AddView builds it, with the camera matrix
/// (v + 0x10, 16 floats) and v + 0x100 (4 floats) replaced; the shader block too when `with_block` (fd + 0x31ef0 is this view's)
bool RefillView(u64 fd, u64 rec, const float* matrix16, const float* p4, bool with_block) {
    const u64 cam = R<u64>(rec + offsetof(RenderView, output)), v = R<u64>(rec + offsetof(RenderView, camera));
    if (cam == 0 || v == 0) {
        return false;
    }
    const u32 flags = R<u32>(rec + offsetof(RenderView, view_flags));
    alignas(16) u8 vcopy[offsetof(ViewCamera, field_of_view)];
    std::memcpy(vcopy, reinterpret_cast<const void*>(v), sizeof(vcopy));
    std::memcpy(vcopy + offsetof(ViewCamera, world_matrix), matrix16, 64);
    std::memcpy(vcopy + offsetof(ViewCamera, projection[12]), p4, 16);
    float JX, JY;
    ViewJitter(rec, cam, flags, JX, JY);
    alignas(16) u8 vbuf_store[sizeof(ViewShiftStack)] = {};
    const u64 vbuf = reinterpret_cast<u64>(vbuf_store);
    if ((flags & 0x1000) != 0) {
        const u64 o = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, graphics));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, offsetof(GraphicsOwnerFunctions, write_view_row)))(vbuf + offsetof(ViewShiftStack, row), o);
    }
    alignas(16) static thread_local u8 scratch[sizeof(FogBlockData)];
    const u64 tb = with_block ? R<u64>(fd + offsetof(FrameData, view_values)) : reinterpret_cast<u64>(scratch);
    if (tb == 0) {
        return false;
    }
    // the block's two cells SceneDraw sets after AddView (the probe count: the fog's sample count + 0x9c, + 0xa8) stay the tick's
    const u32 c9c = R<u32>(tb + offsetof(FogBlockData, frame_sample_count)), ca8 = R<u32>(tb + offsetof(FogBlockData, probe_count));
    FillViewCells(rec, tb, cam, reinterpret_cast<u64>(vcopy), flags, JX, JY, vbuf);
    W<u32>(tb + offsetof(FogBlockData, frame_sample_count), c9c);
    W<u32>(tb + offsetof(FogBlockData, probe_count), ca8);
    return true;
}


namespace {
/// AddView, checked against the engine's when TLG_SCENE_DRAW_VERIFY=views: the engine's runs on a scratch frame (count 0, its own block
/// arena) and every cell AddView writes is compared.
void AddViewChecked(u64 fd, u64 cam, u64 v, u32 flags) {
    const u32 before = R<u32>(fd + offsetof(FrameData, view_count));
    AddView(fd, cam, v, flags);
    if (!ViewVerify() || R<u32>(fd + offsetof(FrameData, view_count)) == before) {
        return;
    }
    static thread_local std::vector<u8> scratch;
    scratch.assign(sizeof(FrameData) + 0x1200, 0);
    const u64 s = (reinterpret_cast<u64>(scratch.data()) + 15) & ~u64{15};
    W<u64>(s + offsetof(FrameData, next_free), s + sizeof(FrameData));
    CallA(At::AddSceneView, s, cam, v, u64{flags});
    view_verify_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 ours = R<u64>(fd + offsetof(FrameData, current_view)), theirs = s + offsetof(FrameData, views);
    const u64 ours_tb = R<u64>(fd + offsetof(FrameData, view_values)), theirs_tb = R<u64>(s + offsetof(FrameData, view_values));
    bool diff = false;
    const auto cmp = [&](u64 a, u64 b, u32 off, u32 slot) {
        if (R<u32>(a + off) != R<u32>(b + off)) {
            view_diff_at[slot].fetch_add(1, std::memory_order_relaxed);
            if (!diff && view_verify_diffs.load() < 4) {
                LOG_WARNING(Core, "scene_draw verify: view {} +0x{:x} ours {:08x} engine {:08x}", slot < u32{sizeof(RenderView)} / 4 ? "record" : "block", off,
                            R<u32>(a + off), R<u32>(b + off));
            }
            diff = true;
        }
    };
    for (const u32 off : kViewRecordCells) {
        cmp(ours, theirs, off, off / 4);
    }
    for (const u32 off : kViewBlockCells) {
        cmp(ours_tb, theirs_tb, off, u32{sizeof(RenderView)} / 4 + off / 4);
    }
    if (diff) {
        view_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
    SwapRef(theirs + offsetof(RenderView, camera), 0);
}
} // namespace

// ===== part 3: tail, the swaying-spawner system (1e195a6 .. 1e1a628) =====
namespace {
/// A local engine array (data, count, capacity, allocator from the thread's allocator + 0x18).
struct LocalArray {
    u64 data = 0;
    u32 count = 0, capacity = 0;
    u32 allocator = 0, pad = 0;
};
LocalArray NewLocalArray() {
    LocalArray a;
    a.allocator = ThreadAllocatorIndex();
    return a;
}
/// The registry's live objects gathered into `a` (LiveObjectsOfClass); the count (eax).
u32 Collect(u64 registry, LocalArray& a) {
    return static_cast<u32>(CallA(At::LiveObjectsOfClass, registry, reinterpret_cast<u64>(&a)));
}
void FreeLocalArray(LocalArray& a) {
    if (a.data != 0) {
        FreeBlock(a.data);
    }
}
// ===== level 2: BuildBatches (BuildBatchesReturn) =====
Core::Trims::Tally batch_runs{0}, batch_heads{0}, batch_objects{0};
/// One more element in an engine array (data + 0, count + 8, capacity + 0xc, allocator + 0x10): grown by (count / 2 + 1, at most
/// `step_max`) when full (blocks aligned `align`, the block's allocator from its header word - 0xe). Returns the data; `index` = old count.
u64 GrowN(u64 array_at, u32 elem, u32 align, u32 step_max, u32& index) {
    const u32 old = R<u32>(array_at + offsetof(GameArray, count));
    const u32 n = old + 1;
    W<u32>(array_at + offsetof(GameArray, count), n);
    index = old;
    u64 data = R<u64>(array_at);
    if (n > R<u32>(array_at + offsetof(GameArray, capacity))) {
        const u32 half = (n >> 1) + 1;
        const u32 step = half < step_max ? half : step_max;
        const u32 want = step + n;
        const u32 cap = want < 0x1fffffffu ? want : 0x1fffffffu;
        W<u32>(array_at + offsetof(GameArray, capacity), cap);
        const u64 bytes = u64{static_cast<u32>(cap * elem)};
        if (data == 0) {
            const u64 a = AllocatorAt(R<u32>(array_at + offsetof(GameArray, allocator)));
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, align, 1);
        } else {
            const u64 a = AllocatorAt(AllocatorIndexOf(data));
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, data, bytes, align, 1);
        }
        W<u64>(array_at, data);
    }
    return data;
}
void PushPtr(u64 array_at, u64 value) {
    u32 i = 0;
    const u64 d = GrowN(array_at, 8, 8, 0x80000, i);
    W<u64>(d + 8ull * i, value);
}
/// `value` inserted at `pos` of an engine array (count read before the insert), elements above moved up (the engine's memmove Memmove).
void InsertAt(u64 array_at, u32 elem, u32 step_max, u32 pos, u64 value) {
    const u32 above = R<u32>(array_at + offsetof(GameArray, count)) - pos;
    u32 i = 0;
    const u64 d = GrowN(array_at, elem, elem, step_max, i);
    if (above == 0) {
        if (elem == 8) {
            W<u64>(d + 8ull * i, value);
        } else {
            W<u32>(d + 4ull * i, static_cast<u32>(value));
        }
        return;
    }
    std::memmove(reinterpret_cast<void*>(d + elem + u64{elem} * pos), reinterpret_cast<const void*>(d + u64{elem} * pos), u64{above * elem});
    const u64 at = R<u64>(array_at) + u64{elem} * pos;
    if (elem == 8) {
        W<u64>(at, value);
    } else {
        W<u32>(at, static_cast<u32>(value));
    }
}
Core::Trims::Tally constants_ours{0}, constants_engine{0};
float rsqrt(float x) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
}
/// vmaxss a, b: a when a > b, else b (b for NaN).
float maxss(float a, float b) {
    return a > b ? a : b;
}
/// BatchConstantsOf: a batch head's per-object constants into its slot buffer (head + 0x68 -> + 0x130 -> + 0x30) and its bounds. The usual
/// object (flags & 0x10109e == 0): the model matrix and its previous frame, the model times the view rows (row 3 from the default matrix,
/// the position made camera-relative), those times the projection (`near`: the near projection v + 0x80, else v + 0x1d0) and the axis
/// scales' reciprocals (generated from our asm trace). Flags 0x101000: the default matrix and the model scaled by two screen constants;
/// flags 0x10: the view's own matrices. The billboard paths (flags 0x80 / 8 / 4 / 2; none seen in the cave or the heaviest save) still run
/// in the engine's function (counted).
/// The usual object's block (flags & 0x10109e == 0): `s` from model / previous model `m` (+ 0x190 .. + 0x20c) and view record `v`
void ObjectConstants(u64 s, u64 m, u64 v, bool near) {
    {
        const u64 pv = v + (near ? offsetof(RenderView, projection) : offsetof(RenderView, plain_projection));
        const float t53 = ((R<float>(v + offsetof(RenderView, view[4])) * R<float>(m + offsetof(SceneNode, world_matrix[1]))) + (R<float>(v) * R<float>(m + offsetof(SceneNode, world_matrix[0])))) + ((R<float>(v + offsetof(RenderView, view[8])) * R<float>(m + offsetof(SceneNode, world_matrix[2]))) + (R<float>(Global(At::DefaultMatrixElement12)) * R<float>(m + offsetof(SceneNode, world_matrix[3]))));
        const float t54 = ((R<float>(v + offsetof(RenderView, view[5])) * R<float>(m + offsetof(SceneNode, world_matrix[1]))) + (R<float>(v + offsetof(RenderView, view[1])) * R<float>(m + offsetof(SceneNode, world_matrix[0])))) + ((R<float>(v + offsetof(RenderView, view[9])) * R<float>(m + offsetof(SceneNode, world_matrix[2]))) + (R<float>(Global(At::DefaultMatrixElement13)) * R<float>(m + offsetof(SceneNode, world_matrix[3]))));
        const float t55 = ((R<float>(v + offsetof(RenderView, view[6])) * R<float>(m + offsetof(SceneNode, world_matrix[1]))) + (R<float>(v + offsetof(RenderView, view[2])) * R<float>(m + offsetof(SceneNode, world_matrix[0])))) + ((R<float>(v + offsetof(RenderView, view[10])) * R<float>(m + offsetof(SceneNode, world_matrix[2]))) + (R<float>(Global(At::DefaultMatrixElement14)) * R<float>(m + offsetof(SceneNode, world_matrix[3]))));
        const float t56 = ((R<float>(v + offsetof(RenderView, view[7])) * R<float>(m + offsetof(SceneNode, world_matrix[1]))) + (R<float>(v + offsetof(RenderView, view[3])) * R<float>(m + offsetof(SceneNode, world_matrix[0])))) + ((R<float>(v + offsetof(RenderView, view[11])) * R<float>(m + offsetof(SceneNode, world_matrix[2]))) + (R<float>(Global(At::DefaultMatrixElement15)) * R<float>(m + offsetof(SceneNode, world_matrix[3]))));
        const float t57 = ((R<float>(v + offsetof(RenderView, view[4])) * R<float>(m + offsetof(SceneNode, world_matrix[5]))) + (R<float>(v) * R<float>(m + offsetof(SceneNode, world_matrix[4])))) + ((R<float>(v + offsetof(RenderView, view[8])) * R<float>(m + offsetof(SceneNode, world_matrix[6]))) + (R<float>(Global(At::DefaultMatrixElement12)) * R<float>(m + offsetof(SceneNode, world_matrix[7]))));
        const float t58 = ((R<float>(v + offsetof(RenderView, view[5])) * R<float>(m + offsetof(SceneNode, world_matrix[5]))) + (R<float>(v + offsetof(RenderView, view[1])) * R<float>(m + offsetof(SceneNode, world_matrix[4])))) + ((R<float>(v + offsetof(RenderView, view[9])) * R<float>(m + offsetof(SceneNode, world_matrix[6]))) + (R<float>(Global(At::DefaultMatrixElement13)) * R<float>(m + offsetof(SceneNode, world_matrix[7]))));
        const float t59 = ((R<float>(v + offsetof(RenderView, view[6])) * R<float>(m + offsetof(SceneNode, world_matrix[5]))) + (R<float>(v + offsetof(RenderView, view[2])) * R<float>(m + offsetof(SceneNode, world_matrix[4])))) + ((R<float>(v + offsetof(RenderView, view[10])) * R<float>(m + offsetof(SceneNode, world_matrix[6]))) + (R<float>(Global(At::DefaultMatrixElement14)) * R<float>(m + offsetof(SceneNode, world_matrix[7]))));
        const float t60 = ((R<float>(v + offsetof(RenderView, view[7])) * R<float>(m + offsetof(SceneNode, world_matrix[5]))) + (R<float>(v + offsetof(RenderView, view[3])) * R<float>(m + offsetof(SceneNode, world_matrix[4])))) + ((R<float>(v + offsetof(RenderView, view[11])) * R<float>(m + offsetof(SceneNode, world_matrix[6]))) + (R<float>(Global(At::DefaultMatrixElement15)) * R<float>(m + offsetof(SceneNode, world_matrix[7]))));
        const float t83 = R<float>(m + offsetof(SceneNode, world_matrix[13])) - R<float>(v + offsetof(RenderView, camera_position[1]));
        const float t84 = ((R<float>(v + offsetof(RenderView, view[4])) * R<float>(m + offsetof(SceneNode, world_matrix[9]))) + (R<float>(v) * R<float>(m + offsetof(SceneNode, world_matrix[8])))) + ((R<float>(v + offsetof(RenderView, view[8])) * R<float>(m + offsetof(SceneNode, world_matrix[10]))) + (R<float>(Global(At::DefaultMatrixElement12)) * R<float>(m + offsetof(SceneNode, world_matrix[11]))));
        const float t85 = ((R<float>(v + offsetof(RenderView, view[5])) * R<float>(m + offsetof(SceneNode, world_matrix[9]))) + (R<float>(v + offsetof(RenderView, view[1])) * R<float>(m + offsetof(SceneNode, world_matrix[8])))) + ((R<float>(v + offsetof(RenderView, view[9])) * R<float>(m + offsetof(SceneNode, world_matrix[10]))) + (R<float>(Global(At::DefaultMatrixElement13)) * R<float>(m + offsetof(SceneNode, world_matrix[11]))));
        const float t86 = ((R<float>(v + offsetof(RenderView, view[6])) * R<float>(m + offsetof(SceneNode, world_matrix[9]))) + (R<float>(v + offsetof(RenderView, view[2])) * R<float>(m + offsetof(SceneNode, world_matrix[8])))) + ((R<float>(v + offsetof(RenderView, view[10])) * R<float>(m + offsetof(SceneNode, world_matrix[10]))) + (R<float>(Global(At::DefaultMatrixElement14)) * R<float>(m + offsetof(SceneNode, world_matrix[11]))));
        const float t87 = ((R<float>(v + offsetof(RenderView, view[7])) * R<float>(m + offsetof(SceneNode, world_matrix[9]))) + (R<float>(v + offsetof(RenderView, view[3])) * R<float>(m + offsetof(SceneNode, world_matrix[8])))) + ((R<float>(v + offsetof(RenderView, view[11])) * R<float>(m + offsetof(SceneNode, world_matrix[10]))) + (R<float>(Global(At::DefaultMatrixElement15)) * R<float>(m + offsetof(SceneNode, world_matrix[11]))));
        const float t88 = R<float>(m + offsetof(SceneNode, world_matrix[12])) - R<float>(v + offsetof(RenderView, camera_position[0]));
        const float t101 = R<float>(m + offsetof(SceneNode, world_matrix[14])) - R<float>(v + offsetof(RenderView, camera_position[2]));
        const float t114 = ((t83 * R<float>(v + offsetof(RenderView, view[4]))) + (t88 * R<float>(v))) + ((t101 * R<float>(v + offsetof(RenderView, view[8]))) + (R<float>(Global(At::DefaultMatrixElement12)) * R<float>(m + offsetof(SceneNode, world_matrix[15]))));
        const float t115 = ((t83 * R<float>(v + offsetof(RenderView, view[5]))) + (t88 * R<float>(v + offsetof(RenderView, view[1])))) + ((t101 * R<float>(v + offsetof(RenderView, view[9]))) + (R<float>(Global(At::DefaultMatrixElement13)) * R<float>(m + offsetof(SceneNode, world_matrix[15]))));
        const float t116 = ((t83 * R<float>(v + offsetof(RenderView, view[6]))) + (t88 * R<float>(v + offsetof(RenderView, view[2])))) + ((t101 * R<float>(v + offsetof(RenderView, view[10]))) + (R<float>(Global(At::DefaultMatrixElement14)) * R<float>(m + offsetof(SceneNode, world_matrix[15]))));
        const float t117 = ((t83 * R<float>(v + offsetof(RenderView, view[7]))) + (t88 * R<float>(v + offsetof(RenderView, view[3])))) + ((t101 * R<float>(v + offsetof(RenderView, view[11]))) + (R<float>(Global(At::DefaultMatrixElement15)) * R<float>(m + offsetof(SceneNode, world_matrix[15]))));
        const float t128 = ((R<float>(m + offsetof(SceneNode, world_matrix[9])) * R<float>(m + offsetof(SceneNode, world_matrix[9]))) + (R<float>(m + offsetof(SceneNode, world_matrix[8])) * R<float>(m + offsetof(SceneNode, world_matrix[8])))) + (R<float>(m + offsetof(SceneNode, world_matrix[10])) * R<float>(m + offsetof(SceneNode, world_matrix[10])));
        const float t129 = ((R<float>(m + offsetof(SceneNode, world_matrix[1])) * R<float>(m + offsetof(SceneNode, world_matrix[1]))) + (R<float>(m + offsetof(SceneNode, world_matrix[0])) * R<float>(m + offsetof(SceneNode, world_matrix[0])))) + (R<float>(m + offsetof(SceneNode, world_matrix[2])) * R<float>(m + offsetof(SceneNode, world_matrix[2])));
        const float t130 = ((R<float>(m + offsetof(SceneNode, world_matrix[5])) * R<float>(m + offsetof(SceneNode, world_matrix[5]))) + (R<float>(m + offsetof(SceneNode, world_matrix[4])) * R<float>(m + offsetof(SceneNode, world_matrix[4])))) + (R<float>(m + offsetof(SceneNode, world_matrix[6])) * R<float>(m + offsetof(SceneNode, world_matrix[6])));
        const float t131 = rsqrt(t129);
        const float t132 = rsqrt(t130);
        const float t138 = rsqrt(t128);
        W<float>(s + offsetof(ObjectValues, world_matrix[8]), R<float>(m + offsetof(SceneNode, world_matrix[8])));
        W<float>(s + offsetof(ObjectValues, world_matrix[9]), R<float>(m + offsetof(SceneNode, world_matrix[9])));
        W<float>(s + offsetof(ObjectValues, world_matrix[10]), R<float>(m + offsetof(SceneNode, world_matrix[10])));
        W<float>(s + offsetof(ObjectValues, world_matrix[11]), R<float>(m + offsetof(SceneNode, world_matrix[11])));
        W<float>(s + offsetof(ObjectValues, world_matrix[12]), R<float>(m + offsetof(SceneNode, world_matrix[12])));
        W<float>(s + offsetof(ObjectValues, world_matrix[13]), R<float>(m + offsetof(SceneNode, world_matrix[13])));
        W<float>(s + offsetof(ObjectValues, world_matrix[14]), R<float>(m + offsetof(SceneNode, world_matrix[14])));
        W<float>(s + offsetof(ObjectValues, world_matrix[15]), R<float>(m + offsetof(SceneNode, world_matrix[15])));
        W<float>(s + offsetof(ObjectValues, world_matrix[0]), R<float>(m + offsetof(SceneNode, world_matrix[0])));
        W<float>(s + offsetof(ObjectValues, world_matrix[1]), R<float>(m + offsetof(SceneNode, world_matrix[1])));
        W<float>(s + offsetof(ObjectValues, world_matrix[2]), R<float>(m + offsetof(SceneNode, world_matrix[2])));
        W<float>(s + offsetof(ObjectValues, world_matrix[3]), R<float>(m + offsetof(SceneNode, world_matrix[3])));
        W<float>(s + offsetof(ObjectValues, world_matrix[4]), R<float>(m + offsetof(SceneNode, world_matrix[4])));
        W<float>(s + offsetof(ObjectValues, world_matrix[5]), R<float>(m + offsetof(SceneNode, world_matrix[5])));
        W<float>(s + offsetof(ObjectValues, world_matrix[6]), R<float>(m + offsetof(SceneNode, world_matrix[6])));
        W<float>(s + offsetof(ObjectValues, world_matrix[7]), R<float>(m + offsetof(SceneNode, world_matrix[7])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[8]), R<float>(m + offsetof(SceneNode, previous_world_matrix[8])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[9]), R<float>(m + offsetof(SceneNode, previous_world_matrix[9])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[10]), R<float>(m + offsetof(SceneNode, previous_world_matrix[10])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[11]), R<float>(m + offsetof(SceneNode, previous_world_matrix[11])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[12]), R<float>(m + offsetof(SceneNode, previous_world_matrix[12])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[13]), R<float>(m + offsetof(SceneNode, previous_world_matrix[13])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[14]), R<float>(m + offsetof(SceneNode, previous_world_matrix[14])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[15]), R<float>(m + offsetof(SceneNode, previous_world_matrix[15])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[0]), R<float>(m + offsetof(SceneNode, previous_world_matrix[0])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[1]), R<float>(m + offsetof(SceneNode, previous_world_matrix[1])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[2]), R<float>(m + offsetof(SceneNode, previous_world_matrix[2])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[3]), R<float>(m + offsetof(SceneNode, previous_world_matrix[3])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[4]), R<float>(m + offsetof(SceneNode, previous_world_matrix[4])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[5]), R<float>(m + offsetof(SceneNode, previous_world_matrix[5])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[6]), R<float>(m + offsetof(SceneNode, previous_world_matrix[6])));
        W<float>(s + offsetof(ObjectValues, previous_world_matrix[7]), R<float>(m + offsetof(SceneNode, previous_world_matrix[7])));
        W<float>(s + offsetof(ObjectValues, inverse_scale[0]), (1.0f / (maxss(9.999999747378752e-06f, (t129 == 0.f ? 0.f : ((((t131 * t131) * t129) + -3.0f) * ((t131 * -0.5f) * t129)))))));
        W<float>(s + offsetof(ObjectValues, inverse_scale[1]), (1.0f / (maxss(9.999999747378752e-06f, (t130 == 0.f ? 0.f : ((((t132 * t132) * t130) + -3.0f) * ((t132 * -0.5f) * t130)))))));
        W<float>(s + offsetof(ObjectValues, inverse_scale[2]), (1.0f / (maxss(9.999999747378752e-06f, (t128 == 0.f ? 0.f : ((((t138 * t138) * t128) + -3.0f) * ((t138 * -0.5f) * t128)))))));
        W<u32>(s + offsetof(ObjectValues, inverse_scale[3]), 0x3f800000u);
        W<float>(s + offsetof(ObjectValues, world_view[0]), t53);
        W<float>(s + offsetof(ObjectValues, world_view[1]), t54);
        W<float>(s + offsetof(ObjectValues, world_view[2]), t55);
        W<float>(s + offsetof(ObjectValues, world_view[3]), t56);
        W<float>(s + offsetof(ObjectValues, world_view[4]), t57);
        W<float>(s + offsetof(ObjectValues, world_view[5]), t58);
        W<float>(s + offsetof(ObjectValues, world_view[6]), t59);
        W<float>(s + offsetof(ObjectValues, world_view[7]), t60);
        W<float>(s + offsetof(ObjectValues, world_view[8]), t84);
        W<float>(s + offsetof(ObjectValues, world_view[9]), t85);
        W<float>(s + offsetof(ObjectValues, world_view[10]), t86);
        W<float>(s + offsetof(ObjectValues, world_view[11]), t87);
        W<float>(s + offsetof(ObjectValues, world_view[12]), t114);
        W<float>(s + offsetof(ObjectValues, world_view[13]), t115);
        W<float>(s + offsetof(ObjectValues, world_view[14]), t116);
        W<float>(s + offsetof(ObjectValues, world_view[15]), t117);
        W<float>(s + offsetof(ObjectValues, world_view_projection[0]), (((R<float>(ItemAt<float>(pv, 4)) * t54) + (R<float>(pv) * t53)) + ((R<float>(ItemAt<float>(pv, 8)) * t55) + (R<float>(ItemAt<float>(pv, 12)) * t56))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[1]), (((R<float>(ItemAt<float>(pv, 5)) * t54) + (R<float>(ItemAt<float>(pv, 1)) * t53)) + ((R<float>(ItemAt<float>(pv, 9)) * t55) + (R<float>(ItemAt<float>(pv, 13)) * t56))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[2]), (((R<float>(ItemAt<float>(pv, 6)) * t54) + (R<float>(ItemAt<float>(pv, 2)) * t53)) + ((R<float>(ItemAt<float>(pv, 10)) * t55) + (R<float>(ItemAt<float>(pv, 14)) * t56))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[3]), (((R<float>(ItemAt<float>(pv, 7)) * t54) + (R<float>(ItemAt<float>(pv, 3)) * t53)) + ((R<float>(ItemAt<float>(pv, 11)) * t55) + (R<float>(ItemAt<float>(pv, 15)) * t56))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[4]), (((R<float>(ItemAt<float>(pv, 4)) * t58) + (R<float>(pv) * t57)) + ((R<float>(ItemAt<float>(pv, 8)) * t59) + (R<float>(ItemAt<float>(pv, 12)) * t60))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[5]), (((R<float>(ItemAt<float>(pv, 5)) * t58) + (R<float>(ItemAt<float>(pv, 1)) * t57)) + ((R<float>(ItemAt<float>(pv, 9)) * t59) + (R<float>(ItemAt<float>(pv, 13)) * t60))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[6]), (((R<float>(ItemAt<float>(pv, 6)) * t58) + (R<float>(ItemAt<float>(pv, 2)) * t57)) + ((R<float>(ItemAt<float>(pv, 10)) * t59) + (R<float>(ItemAt<float>(pv, 14)) * t60))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[7]), (((R<float>(ItemAt<float>(pv, 7)) * t58) + (R<float>(ItemAt<float>(pv, 3)) * t57)) + ((R<float>(ItemAt<float>(pv, 11)) * t59) + (R<float>(ItemAt<float>(pv, 15)) * t60))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[8]), (((R<float>(ItemAt<float>(pv, 4)) * t85) + (R<float>(pv) * t84)) + ((R<float>(ItemAt<float>(pv, 8)) * t86) + (R<float>(ItemAt<float>(pv, 12)) * t87))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[9]), (((R<float>(ItemAt<float>(pv, 5)) * t85) + (R<float>(ItemAt<float>(pv, 1)) * t84)) + ((R<float>(ItemAt<float>(pv, 9)) * t86) + (R<float>(ItemAt<float>(pv, 13)) * t87))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[10]), (((R<float>(ItemAt<float>(pv, 6)) * t85) + (R<float>(ItemAt<float>(pv, 2)) * t84)) + ((R<float>(ItemAt<float>(pv, 10)) * t86) + (R<float>(ItemAt<float>(pv, 14)) * t87))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[11]), (((R<float>(ItemAt<float>(pv, 7)) * t85) + (R<float>(ItemAt<float>(pv, 3)) * t84)) + ((R<float>(ItemAt<float>(pv, 11)) * t86) + (R<float>(ItemAt<float>(pv, 15)) * t87))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[12]), (((R<float>(ItemAt<float>(pv, 4)) * t115) + (R<float>(pv) * t114)) + ((R<float>(ItemAt<float>(pv, 8)) * t116) + (R<float>(ItemAt<float>(pv, 12)) * t117))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[13]), (((R<float>(ItemAt<float>(pv, 5)) * t115) + (R<float>(ItemAt<float>(pv, 1)) * t114)) + ((R<float>(ItemAt<float>(pv, 9)) * t116) + (R<float>(ItemAt<float>(pv, 13)) * t117))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[14]), (((R<float>(ItemAt<float>(pv, 6)) * t115) + (R<float>(ItemAt<float>(pv, 2)) * t114)) + ((R<float>(ItemAt<float>(pv, 10)) * t116) + (R<float>(ItemAt<float>(pv, 14)) * t117))));
        W<float>(s + offsetof(ObjectValues, world_view_projection[15]), (((R<float>(ItemAt<float>(pv, 7)) * t115) + (R<float>(ItemAt<float>(pv, 3)) * t114)) + ((R<float>(ItemAt<float>(pv, 11)) * t116) + (R<float>(ItemAt<float>(pv, 15)) * t117))));
    }
}

/// Where SceneDraw's time goes, in cycles (TLG_NE_STEP_TIME=1; the task's thread only): scene_draw.split of /stats
enum class Part : u32 { WaitFrame, Reset, Head, PlainViews, MainViews, Tail, Batches, Body, Constants, Count };
constexpr const char* PartNames[] = {"wait_for_the_frame_data", "reset", "head", "plain_views", "main_views", "tail", "batches", "batches_without_ring_copy", "of_it_constants"};
std::array<std::atomic<u64>, static_cast<size_t>(Part::Count)> split{};
struct Timed {
    explicit Timed(Part p) : part(p), from(Core::NewEngine::TimesSteps() ? __rdtsc() : 0) {}
    ~Timed() {
        if (from != 0) {
            auto& c = split[static_cast<size_t>(part)];
            c.store(c.load(std::memory_order_relaxed) + (__rdtsc() - from), std::memory_order_relaxed);
        }
    }
    Part part;
    u64 from;
};
/// Extra frames: the usual-object blocks of a tick (by frame data), for RefillObjects
struct ObjectLog {
    u64 s, v;
    bool near;
    std::array<u8, 0x80> m; ///< the model and the previous model (m + 0x190 .. + 0x20c) as SceneDraw read them
};
std::mutex object_log_mutex;
std::unordered_map<u64, std::vector<ObjectLog>> object_log;
std::atomic<u64> c_obj_logged{0}, c_obj_refilled{0}, c_obj_refill_runs{0};
bool ObjectLogOn() {
    return Core::TestDelay::ExtraFrames() != 0 && Core::TestDelay::ExtraObjects() != 0;
}
void ObjectLogBegin(u64 fd) {
    if (!ObjectLogOn()) {
        return;
    }
    std::scoped_lock lock{object_log_mutex};
    object_log[fd].clear();
}

void BatchConstants(u64 fd, u64 obj, u64 v, u64 head, bool near) {
    const u64 m = R<u64>(obj + offsetof(DrawItem, node));
    if (m == 0) {
        return;
    }
    const u32 flags = R<u32>(obj + offsetof(DrawItem, draw_flags));
    const u64 s = R<u64>(R<u64>(R<u64>(head + offsetof(BatchHead, scene_slot)) + offsetof(SceneSlot, buffer)) + offsetof(MappedBuffer, data));
    if ((flags & 0x10109e) == 0) {
        ObjectConstants(s, m, v, near);
        if (ObjectLogOn()) [[unlikely]] {
            ObjectLog e{s, v, near, {}};
            std::memcpy(e.m.data(), reinterpret_cast<const void*>(m + offsetof(SceneNode, world_matrix)), 0x80);
            std::scoped_lock lock{object_log_mutex};
            object_log[fd].push_back(e);
            c_obj_logged.fetch_add(1, std::memory_order_relaxed);
        }
    } else if ((flags & 0x10) != 0) {
        std::memcpy(reinterpret_cast<void*>(s + offsetof(ObjectValues, previous_world_matrix)), reinterpret_cast<const void*>(m + offsetof(SceneNode, previous_world_matrix)), 0x40);
        std::memcpy(reinterpret_cast<void*>(s + offsetof(ObjectValues, world_view)), reinterpret_cast<const void*>(v), 0x40);
        std::memcpy(reinterpret_cast<void*>(s + offsetof(ObjectValues, world_view_projection)), reinterpret_cast<const void*>(v + (near ? offsetof(RenderView, view_projection) : offsetof(RenderView, plain_view_projection))), 0x40);
    } else if ((flags & 0x101000) != 0) {
        std::memcpy(reinterpret_cast<void*>(s + offsetof(ObjectValues, previous_world_matrix)), reinterpret_cast<const void*>(m + offsetof(SceneNode, previous_world_matrix)), 0x40);
        std::memcpy(reinterpret_cast<void*>(s + offsetof(ObjectValues, world_view)), reinterpret_cast<const void*>(Global(At::DefaultMatrix)), 0x40);
        const float sx = R<float>(Global(At::Number1_04167)), sy = R<float>(Global(At::Number1_85185));
        for (u32 r = 0; r < 4; ++r) {
            W<float>(s + offsetof(ObjectValues, world_view_projection) + sizeof(Float4) * r, sx * R<float>(m + offsetof(SceneNode, world_matrix) + sizeof(Float4) * r));
            W<float>(s + offsetof(ObjectValues, world_view_projection[1]) + sizeof(Float4) * r, sy * R<float>(m + offsetof(SceneNode, world_matrix[1]) + sizeof(Float4) * r));
            W<u32>(s + offsetof(ObjectValues, world_view_projection[2]) + sizeof(Float4) * r, 0);
            W<u32>(s + offsetof(ObjectValues, world_view_projection[3]) + sizeof(Float4) * r, R<u32>(m + offsetof(SceneNode, world_matrix[3]) + sizeof(Float4) * r));
        }
    } else {
        constants_engine.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a1_billboard_constants", "billboard batch constants (object flags {:#x}), engine function", flags);
        CallA(At::BatchConstantsOf, fd, obj, v, head, u64{near ? 1u : 0u});
        return;
    }
    constants_ours.fetch_add(1, std::memory_order_relaxed);
    if (const u64 shared = R<u64>(obj + offsetof(DrawItem, shared_object)); shared != 0) {
        std::memcpy(reinterpret_cast<void*>(head), reinterpret_cast<const void*>(shared + offsetof(SharedObject, bounds)), sizeof(SharedObject::bounds));
        W<u32>(head + offsetof(BatchHead, bounds[3]), R<u32>(obj + offsetof(DrawItem, local_box[2])));
        W<u32>(head + offsetof(BatchHead, bounds[7]), R<u32>(obj + offsetof(DrawItem, local_box[6])));
    } else {
        std::memcpy(reinterpret_cast<void*>(head), reinterpret_cast<const void*>(obj + offsetof(DrawItem, local_box)), sizeof(DrawItem::local_box));
    }
}
/// The next scene slot (ring SceneSlotRing + group SceneSlotGroup, index fd + 0x31ea4): when the ring is used up, 256 more slot objects (0x140
/// bytes each, with a 0x130-byte GPU buffer made by CreateBuffer at + 0x130) are added first.
u64 NextSlot(u64 fd) {
    u32 group = R<u32>(Global(At::SceneSlotGroup));
    u32 at = R<u32>(fd + offsetof(FrameData, used_slot_count));
    {
        const u64 ring = Global(At::SceneSlotRing) + sizeof(GameArray) * group;
        if (R<u32>(ring + offsetof(GameArray, count)) <= at) {
            const u32 want = R<u32>(ring + offsetof(GameArray, count)) + 0x100;
            if (R<u32>(ring + offsetof(GameArray, capacity)) < want) {
                W<u32>(ring + offsetof(GameArray, capacity), want);
                const u64 bytes = u64{static_cast<u32>(want << 3)};
                const u64 data = R<u64>(ring);
                u64 fresh;
                if (data == 0) {
                    const u64 a = AllocatorAt(R<u32>(ring + offsetof(GameArray, allocator)));
                    fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, 8, 1);
                } else {
                    const u64 a = AllocatorAt(AllocatorIndexOf(data));
                    fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, data, bytes, 8, 1);
                }
                W<u64>(ring, fresh);
            }
            for (int k = 0; k < 0x100; ++k) {
                const u64 o = CallA(At::OperatorNew, u64{sizeof(SceneSlot)});
                std::memset(reinterpret_cast<void*>(o), 0, offsetof(SceneSlot, buffer) + sizeof(u64));
                struct alignas(16) BufferDesc {
                    u32 size, pad0, kind, pad1;
                    u64 extra;
                } desc{u32{sizeof(ObjectValues)}, 0, 4, 0, 0};
                CallA(At::CreateBuffer, R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(RenderDevice, graphics_device)), reinterpret_cast<u64>(&desc), u64{0}, o + offsetof(SceneSlot, buffer));
                PushPtr(Global(At::SceneSlotRing) + sizeof(GameArray) * R<u32>(Global(At::SceneSlotGroup)), o);
            }
            group = R<u32>(Global(At::SceneSlotGroup));
            at = R<u32>(fd + offsetof(FrameData, used_slot_count));
        }
    }
    const u64 slot = R<u64>(R<u64>(Global(At::SceneSlotRing) + sizeof(GameArray) * group) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(at))));
    W<u32>(fd + offsetof(FrameData, used_slot_count), at + 1);
    return slot;
}
/// A mesh's render object (0x500 bytes, made on first use: constructor LightBufferConstruct, vtable LightBufferFunctions, set up by LightBufferInit / LightBufferFill).
void MakeRenderObject(u64 mesh) {
    batch_objects.fetch_add(1, std::memory_order_relaxed);
    W<u32>(mesh + offsetof(Material, render_object_made), 1);
    const u64 o = CallA(At::OperatorNew, u64{sizeof(RenderObject)});
    CallA(At::LightBufferConstruct, o);
    W<u64>(o, Global(At::LightBufferFunctions));
    for (u32 k = 0; k < 6; ++k) {
        const u64 base = offsetof(RenderObject, first_block) + sizeof(RenderObjectBlock) * k;
        std::memset(reinterpret_cast<void*>(o + base), 0, sizeof(RenderObjectBlock::values));
        W<u64>(o + base + offsetof(RenderObjectBlock, buffer), 0);
    }
    W<u32>(o + offsetof(RenderObject, slot_index), 0);
    W<u32>(o + offsetof(RenderObject, has_second_slots), 0);
    W<u32>(o + offsetof(RenderObject, not_ready), 1);
    W<u64>(o + offsetof(RenderObject, more_pixel_views), 0);
    W<u32>(o + offsetof(RenderObject, more_pixel_view_count), 0);
    W<u64>(o + offsetof(RenderObject, vertex_views), 0);
    W<u32>(o + offsetof(RenderObject, vertex_view_count), 0);
    CallA(At::LightBufferInit, o, mesh);
    W<u64>(mesh + offsetof(Material, render_object), o);
    CallA(At::LightBufferFill, o, mesh);
}
/// BuildBatchesReturn: the batches of one scene object `obj` for draw list `list` of the current view (fd + 0x31e20), `mask` the view's LOD bits,
/// `dist` its distance. Its instances (the LOD sub-list when the mask picks one, else the instance source / + 0x68) are sorted into six
/// mesh kinds; each kind gets 0x38-byte instance records and a 0x80-byte batch head (kinds 2 and 4: one head per instance, kept sorted
/// by the mesh key in the view's sorted lists) with a scene slot, pushed to the view's list for its kind and the object's flags; the
/// head's shader data comes from BatchConstantsOf.
void BuildBatches(u64 fd, u32 list, u64 obj, u32 mask, float dist) {
    batch_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(obj + offsetof(DrawItem, node)) == 0) {
        return;
    }
    const u64 src = R<u64>(obj + offsetof(DrawItem, instance_source));
    const u32 flags = R<u32>(obj + offsetof(DrawItem, draw_flags));
    const bool via_src = src != 0 && R<u64>(src + offsetof(InstanceSource, first_object)) == obj;
    u64 inst = via_src ? reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(src, offsetof(InstanceSourceFunctions, parts)))(src) : obj + offsetof(DrawItem, parts);
    LocalArray lod = NewLocalArray();
    const u64 lod_at = reinterpret_cast<u64>(&lod);
    const u32 objmask = R<u32>(obj + offsetof(DrawItem, lod_mask));
    bool proceed = true;
    if ((objmask & mask) >= 2 && R<u32>(obj + offsetof(DrawItem, lod_lists.count)) != 0) {
        const u32 pick = static_cast<u32>(std::popcount(objmask & (mask - 1)));
        if (R<u32>(obj + offsetof(DrawItem, lod_lists.count)) > pick) {
            const u64 lists = R<u64>(obj + offsetof(DrawItem, lod_lists.data));
            const u32 n0 = R<u32>(R<u64>(lists + 8ull * pick) + offsetof(LodPartList, parts.count));
            if (n0 == 0) {
                proceed = false;
            } else {
                if (lod.capacity < n0) {
                    lod.capacity = n0;
                    const u64 bytes = u64{static_cast<u32>(n0 << 3)};
                    const u64 a = AllocatorAt(lod.allocator);
                    lod.data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, bytes, 8, 1);
                }
                for (u32 i = 0; i < R<u32>(R<u64>(lists + 8ull * pick) + offsetof(LodPartList, parts.count)); ++i) {
                    const u64 p = R<u64>(R<u64>(R<u64>(lists + 8ull * pick) + offsetof(LodPartList, parts.data)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
                    AddRef(p);
                    u32 at = 0;
                    const u64 d = GrowN(lod_at, 8, 8, 0x80000, at);
                    W<u64>(d + 8ull * at, p);
                    AddRef(p);
                    Release(p);
                }
                inst = lod_at;
            }
        }
    }
    if (proceed) {
        u64 model;
        u32 kind;
        if (via_src) {
            model = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(src, offsetof(InstanceSourceFunctions, model)))(src);
            kind = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(src, offsetof(InstanceSourceFunctions, first_vertex)))(src));
        } else {
            model = R<u64>(R<u64>(obj + offsetof(DrawItem, preferred_model)) != 0 ? obj + offsetof(DrawItem, preferred_model) : obj + offsetof(DrawItem, model));
            kind = R<u32>(obj + offsetof(DrawItem, first_vertex));
        }
        u64 mat = 0;
        if ((flags & 0x40) == 0) {
            if (const u64 p = R<u64>(obj + offsetof(DrawItem, extra_vertex_buffer)); p != 0) {
                AddRef(p);
                Release(p);
                mat = R<u32>(p + offsetof(VertexBuffer, vertex_count)) == R<u32>(R<u64>(model + offsetof(MeshBuffer, vertex_buffer)) + offsetof(VertexBuffer, vertex_count)) ? p : 0;
            }
        }
        const u32 n = R<u32>(inst + offsetof(GameArray, count));
        if (n != 0) {
            u32 counts[6] = {0, 0, 0, 0, 0, 0};
            const u64 recs = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
            W<u64>(fd + offsetof(FrameData, next_free), recs + static_cast<u32>(n * sizeof(PartSortKey)));
            for (u32 i = 0; i < n; ++i) {
                const u64 e = R<u64>(R<u64>(inst) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
                const u64 sub = R<u64>(e + offsetof(MeshPart, material_source));
                u64 mesh = R<u64>(R<u64>(e + offsetof(MeshPart, override_material)) != 0 ? e + offsetof(MeshPart, override_material) : e + offsetof(MeshPart, material));
                u32 k = 0;
                bool classify = mesh != 0;
                if (mesh == 0 && sub != 0 && (mesh = R<u64>(sub + offsetof(PartGeometry, fallback_material))) != 0) {
                    AddRef(mesh);
                    Release(mesh);
                    classify = true;
                }
                if (!classify) {
                    mesh = CallA(At::DecalObject, u64{0});
                } else {
                    switch (R<u32>(mesh + offsetof(Material, material_kind))) {
                    case 1: k = 3; break;
                    case 2: k = R<u32>(mesh + offsetof(Material, blend_kind)) != 0 ? 2 : 1; break;
                    case 3: k = 4; break;
                    case 4: k = 5; break;
                    default: k = 0; break;
                    }
                }
                const u32 mf = R<u32>(mesh + offsetof(Material, material_flags));
                const u64 r = recs + sizeof(PartSortKey) * i;
                if ((mf & 0x200) == 0 && ((mf & 0x800) == 0 || (R<u8>(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, view_flags)) & 0xc) == 0)) {
                    ++counts[k];
                    W<u64>(r + offsetof(PartSortKey, geometry), sub);
                    W<u64>(r + offsetof(PartSortKey, material), mesh);
                    W<u32>(r, k);
                } else {
                    W<u32>(r, 0xffffffffu);
                }
            }
            u64 groups[6] = {0, 0, 0, 0, 0, 0};
            for (u32 k = 0; k < 6; ++k) {
                if (counts[k] == 0) {
                    continue;
                }
                const u64 g = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
                W<u64>(fd + offsetof(FrameData, next_free), g + static_cast<u32>(counts[k] * sizeof(InstanceRecord)));
                for (u32 j = 0; j < counts[k]; ++j) {
                    W<u64>(g + sizeof(InstanceRecord) * j, 0x3f800000ffffffffull);
                }
                W<u32>(fd + offsetof(FrameData, instance_count), R<u32>(fd + offsetof(FrameData, instance_count)) + counts[k]);
                groups[k] = g;
            }
            u32 fill[6] = {0, 0, 0, 0, 0, 0};
            for (u32 i = 0; i < n; ++i) {
                const u64 r = recs + sizeof(PartSortKey) * i;
                const u32 k = R<u32>(r);
                if (k == 0xffffffffu) {
                    continue;
                }
                const u64 g = groups[k] + sizeof(InstanceRecord) * fill[k]++;
                const u64 sub = R<u64>(r + offsetof(PartSortKey, geometry)), mesh = R<u64>(r + offsetof(PartSortKey, material));
                const u64 e = R<u64>(R<u64>(inst) + 8ull * i);
                W<u8>(g + offsetof(InstanceRecord, primitive_kind), R<u8>(e + offsetof(MeshPart, primitive_kind)));
                W<u32>(g + offsetof(InstanceRecord, first_index), R<u32>(e + offsetof(MeshPart, first_index)));
                W<u32>(g + offsetof(InstanceRecord, primitive_count), R<u32>(e + offsetof(MeshPart, triangle_count)));
                W<u64>(g + offsetof(InstanceRecord, material), mesh);
                if (sub != 0) {
                    W<u8>(g + offsetof(InstanceRecord, blend_bits), R<u8>(sub + offsetof(PartGeometry, blend_bits)));
                    W<u64>(g, R<u64>(sub + offsetof(PartGeometry, blend_values)));
                    W<u64>(g + offsetof(InstanceRecord, texture), R<u64>(sub + offsetof(PartGeometry, texture)));
                }
                W<u32>(g + offsetof(InstanceRecord, stored_variant), 0xffffffffu);
                W<u64>(g + offsetof(InstanceRecord, part_data), e);
                if (R<u64>(mesh + offsetof(Material, render_object)) == 0) {
                    MakeRenderObject(mesh);
                    W<u32>(g + offsetof(InstanceRecord, not_ready), 1);
                } else {
                    W<u32>(g + offsetof(InstanceRecord, not_ready), R<u32>(R<u64>(mesh + offsetof(Material, render_object)) + offsetof(RenderObject, not_ready)) == 0 ? 0u : 1u);
                }
            }
            const bool special = mat != 0 && list == 0;
            for (u32 k = 0; k < 6; ++k) {
                u32 count = counts[k];
                if (count == 0) {
                    continue;
                }
                u32 nth = 0, sorted = 0;
                bool more = false;
                do {
                    const u64 g0 = groups[k];
                    u64 grec = g0;
                    const u64 head = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
                    W<u64>(fd + offsetof(FrameData, next_free), head + sizeof(BatchHead));
                    std::memcpy(reinterpret_cast<void*>(head), reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN_3)), sizeof(Float4) * 2);
                    W<u32>(fd + offsetof(FrameData, batch_count), R<u32>(fd + offsetof(FrameData, batch_count)) + 1);
                    batch_heads.fetch_add(1, std::memory_order_relaxed);
                    const u64 slot = NextSlot(fd);
                    W<u64>(head + offsetof(BatchHead, scene_slot), slot);
                    const u64 cb = R<u64>(R<u64>(slot + offsetof(SceneSlot, buffer)) + offsetof(MappedBuffer, data));
                    W<u32>(cb + offsetof(ObjectValues, first_vertex), kind);
                    more = false;
                    if ((flags & 0x101020) == 0) {
                        const u64 v = R<u64>(fd + offsetof(FrameData, current_view));
                        const u64 vo = R<u64>(v + offsetof(RenderView, output));
                        if (vo == 0 || R<s32>(vo + offsetof(ViewOutput, view_kind)) > 1) {
                            PushPtr(v + offsetof(RenderView, draw_lists) + sizeof(GameArray) * list, head);
                        } else if (k == 2 || k == 4) {
                            if (k == 4) {
                                sorted = 1;
                            }
                            grec = g0 + sizeof(InstanceRecord) * nth;
                            const u32 key = R<u32>(R<u64>(g0 + offsetof(InstanceRecord, material)) + offsetof(Material, sort_key));
                            const u64 keys = v + offsetof(RenderView, sort_keys) + sizeof(GameArray) * sorted, heads = v + offsetof(RenderView, sorted_batches) + sizeof(GameArray) * sorted;
                            const u32 kn = R<u32>(keys + offsetof(GameArray, count));
                            u32 pos = 0;
                            while (pos < kn && key > R<u32>(R<u64>(keys) + 4ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(pos))))) {
                                ++pos;
                            }
                            InsertAt(heads, 8, 0x80000, pos, head);
                            InsertAt(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, sort_keys) + sizeof(GameArray) * sorted, 4, 0x100000, pos, key);
                            count = 1;
                            ++nth;
                            more = nth < counts[k];
                        } else if (k == 0) {
                            PushPtr(special ? v + offsetof(RenderView, extra_vertex_batches) : v + offsetof(RenderView, draw_lists) + sizeof(GameArray) * list, head);
                        } else if (k == 1) {
                            PushPtr(v + offsetof(RenderView, prepass_draws), head);
                        } else if (k == 3) {
                            PushPtr(v + offsetof(RenderView, late_draws), head);
                        } else {
                            PushPtr(special ? v + offsetof(RenderView, extra_vertex_batches) : (dist >= 200.0f ? v + offsetof(RenderView, far_batches) : v + offsetof(RenderView, near_batches)), head);
                        }
                    }
                    {
                        const Timed timed{Part::Constants};
                        BatchConstants(fd, obj, R<u64>(fd + offsetof(FrameData, current_view)), head, static_cast<s32>(list) < 0xd);
                    }
                    W<u64>(head + offsetof(BatchHead, mesh_buffer), model);
                    u32 shade = 0;
                    if (R<u32>(obj + offsetof(DrawItem, draw_kind)) == 1) {
                        W<u64>(head + offsetof(BatchHead, skinned_source), R<u64>(obj + offsetof(DrawItem, skinned_buffers) + 8ull * (R<u32>(obj + offsetof(DrawItem, skinned_buffer_index)) ^ 1)));
                        shade = R<u32>(obj + offsetof(DrawItem, shade_word));
                    } else {
                        W<u64>(head + offsetof(BatchHead, skinned_source), 0);
                    }
                    W<u32>(cb + offsetof(ObjectValues, shade_word), shade);
                    W<u32>(cb + offsetof(ObjectValues, item_word), R<u32>(obj + offsetof(DrawItem, constant_word)));
                    W<u64>(head + offsetof(BatchHead, carried_from_item), R<u64>(obj + offsetof(DrawItem, carried_to_batch)));
                    W<u64>(head + offsetof(BatchHead, extra_vertex_buffer), mat);
                    W<u64>(head + offsetof(BatchHead, shared_node), 0);
                    W<u64>(head + offsetof(BatchHead, instance_source), src);
                    W<u64>(head + offsetof(BatchHead, decal_source), 0);
                    W<u64>(head + offsetof(BatchHead, parts), grec);
                    W<u16>(head + offsetof(BatchHead, part_count), static_cast<u16>(count));
                    W<u32>(head + offsetof(BatchHead, base_vertex), kind);
                    W<u16>(head + offsetof(BatchHead, batch_flags), 0);
                    W<u64>(head + offsetof(BatchHead, object), obj);
                    u16 bits = 0;
                    if (!(0.f >= R<float>(obj + offsetof(DrawItem, constant_word)))) {
                        bits = 0x10;
                        W<u16>(head + offsetof(BatchHead, batch_flags), bits);
                    }
                    for (const auto [flag, at] : {std::pair<u32, u32>{0x20, u32{offsetof(RenderView, flagged_batches[2])}}, {0x1000, u32{offsetof(RenderView, flagged_batches[0])}}, {0x100000, u32{offsetof(RenderView, flagged_batches[1])}}}) {
                        if ((flags & flag) != 0) {
                            PushPtr(R<u64>(fd + offsetof(FrameData, current_view)) + at, head);
                            bits = static_cast<u16>(R<u16>(head + offsetof(BatchHead, batch_flags)) | 1);
                            W<u16>(head + offsetof(BatchHead, batch_flags), bits);
                        }
                    }
                    if (((0xcull >> (R<u8>(obj + offsetof(DrawItem, pass_kind)) & 63)) & 1) != 0) {
                        bits |= 4;
                        W<u16>(head + offsetof(BatchHead, batch_flags), bits);
                    }
                    if ((R<u32>(obj + offsetof(DrawItem, draw_flags)) & 0x10000) != 0) {
                        bits |= 8;
                        W<u16>(head + offsetof(BatchHead, batch_flags), bits);
                    }
                    const u64 shared = R<u64>(obj + offsetof(DrawItem, shared_object));
                    if (shared != 0) {
                        u64 node = R<u64>(fd + offsetof(FrameData, first_shared_node));
                        while (node != 0 && R<u64>(node + offsetof(SharedObjectNode, shared_object)) != shared) {
                            node = R<u64>(node);
                        }
                        if (node == 0) {
                            node = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
                            W<u64>(fd + offsetof(FrameData, next_free), node + sizeof(SharedObjectNode));
                            if (R<u64>(fd + offsetof(FrameData, first_shared_node)) == 0) {
                                W<u64>(fd + offsetof(FrameData, first_shared_node), node);
                            }
                            if (const u64 tail = R<u64>(fd + offsetof(FrameData, last_shared_node)); tail != 0) {
                                W<u64>(tail, node);
                            }
                            W<u64>(node, 0);
                            W<u64>(node + offsetof(SharedObjectNode, shared_object), shared);
                            W<u64>(fd + offsetof(FrameData, last_shared_node), node);
                        }
                        W<u64>(node + offsetof(SharedObjectNode, last_batch), head);
                        W<u64>(head + offsetof(BatchHead, shared_node), node);
                    }
                    if (R<u32>(obj + offsetof(DrawItem, draw_kind)) == 1) {
                        W<u8>(head + offsetof(BatchHead, batch_flags), R<u8>(head + offsetof(BatchHead, batch_flags)) | 2);
                    }
                    if (shared != 0) {
                        W<u8>(head + offsetof(BatchHead, batch_flags), R<u8>(head + offsetof(BatchHead, batch_flags)) | 2);
                    }
                } while (more);
            }
        }
    }
    for (u32 i = 0; i < lod.count; ++i) {
        const u64 slot = lod.data + 8ull * i;
        if (const u64 p = R<u64>(slot); p != 0) {
            W<u64>(slot, 0);
            Release(p);
        }
    }
    FreeLocalArray(lod);
}
/// One BuildBatches call: ours inside the same slot ring copy as the engine's hook (BuildBatchesReturn).
struct BatchArgs {
    u64 fd, obj;
    u32 list, mask;
    float dist;
};
std::atomic<u64> batch_verify_runs{0}, batch_verify_diffs{0};
std::atomic<u32> batch_diff_kind[6];
bool BatchVerify() {
    static const char* v = Core::Diag::Raw("TLG_SCENE_DRAW_VERIFY");
    return v != nullptr && std::strstr(v, "batches") != nullptr;
}
/// BuildBatches checked against the engine's (TLG_SCENE_DRAW_VERIFY=batches): the engine's runs once to learn its arena block and slots, the
/// state it changed is put back (frame counters, arena pointer, slot index, shared-node tail, the view's lists: count and contents), arena
/// block and slot memory filled with 0xcd, the engine's runs again (its result kept), state back and filled again, ours runs; then the frame
/// counters, arena block, slot memory, view lists and node tail are compared. Ours runs last, so its result is the one that stays.
void BuildBatchesChecked(u64 fd, u32 list, u64 obj, u32 mask, float dist) {
    static const u64 engine = [] { const u64 e = Core::GuestHooks::OriginalEntry("SceneSlotWrites"); return e != 0 ? e : Global(At::BuildBatchesReturn); }();
    const auto run_engine = [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, float)>(engine)(fd, list, obj, mask, dist); };
    const u64 v = R<u64>(fd + offsetof(FrameData, current_view));
    if (v == 0) {
        BuildBatches(fd, list, obj, mask, dist);
        return;
    }
    const u32 offs[] = {u32{offsetof(RenderView, draw_lists)} + u32{sizeof(GameArray)} * list, u32{offsetof(RenderView, flagged_batches[0])}, u32{offsetof(RenderView, flagged_batches[1])}, u32{offsetof(RenderView, flagged_batches[2])}, u32{offsetof(RenderView, extra_vertex_batches)}, u32{offsetof(RenderView, near_batches)}, u32{offsetof(RenderView, far_batches)}, u32{offsetof(RenderView, prepass_draws)}, u32{offsetof(RenderView, late_draws)}, u32{offsetof(RenderView, sort_keys[0])}, u32{offsetof(RenderView, sort_keys[1])}, u32{offsetof(RenderView, sorted_batches[0])}, u32{offsetof(RenderView, sorted_batches[1])}};
    struct Arr {
        u32 off, elem, count;
        std::vector<u8> bytes;
    };
    std::vector<Arr> before;
    for (const u32 off : offs) {
        Arr a{off, off == offsetof(RenderView, sort_keys[0]) || off == offsetof(RenderView, sort_keys[1]) ? 4u : 8u, R<u32>(v + off + offsetof(GameArray, count)), {}};
        a.bytes.resize(u64{a.count} * a.elem);
        if (!a.bytes.empty()) {
            std::memcpy(a.bytes.data(), reinterpret_cast<const void*>(R<u64>(v + off)), a.bytes.size());
        }
        before.push_back(std::move(a));
    }
    const u64 a0 = R<u64>(fd + offsetof(FrameData, next_free));
    const u32 de4 = R<u32>(fd + offsetof(FrameData, instance_count)), dd4 = R<u32>(fd + offsetof(FrameData, batch_count)), slot0 = R<u32>(fd + offsetof(FrameData, used_slot_count));
    const u64 lhead = R<u64>(fd + offsetof(FrameData, first_shared_node)), ltail = R<u64>(fd + offsetof(FrameData, last_shared_node));
    const u64 tail_next = ltail != 0 ? R<u64>(ltail) : 0;
    const auto rollback = [&] {
        W<u64>(fd + offsetof(FrameData, next_free), a0);
        W<u32>(fd + offsetof(FrameData, instance_count), de4);
        W<u32>(fd + offsetof(FrameData, batch_count), dd4);
        W<u32>(fd + offsetof(FrameData, used_slot_count), slot0);
        W<u64>(fd + offsetof(FrameData, first_shared_node), lhead);
        W<u64>(fd + offsetof(FrameData, last_shared_node), ltail);
        if (ltail != 0) {
            W<u64>(ltail, tail_next);
        }
        for (const Arr& a : before) {
            W<u32>(v + a.off + offsetof(GameArray, count), a.count);
            if (!a.bytes.empty()) {
                std::memcpy(reinterpret_cast<void*>(R<u64>(v + a.off)), a.bytes.data(), a.bytes.size());
            }
        }
    };
    run_engine();
    const u64 a1 = R<u64>(fd + offsetof(FrameData, next_free));
    const u32 slot1 = R<u32>(fd + offsetof(FrameData, used_slot_count));
    const u32 group = R<u32>(Global(At::SceneSlotGroup));
    std::vector<u64> slots;
    for (u32 i = slot0; i < slot1; ++i) {
        const u64 s = R<u64>(R<u64>(Global(At::SceneSlotRing) + sizeof(GameArray) * group) + 8ull * i);
        slots.push_back(R<u64>(R<u64>(s + offsetof(SceneSlot, buffer)) + offsetof(MappedBuffer, data)));
    }
    const auto fill = [&] {
        std::memset(reinterpret_cast<void*>(a0), 0xcd, a1 - a0);
        for (const u64 m : slots) {
            std::memset(reinterpret_cast<void*>(m), 0xcd, sizeof(ObjectValues));
        }
    };
    struct Out {
        u64 arena_end = 0, lhead = 0, ltail = 0, tail_next = 0;
        u32 de4 = 0, dd4 = 0, slot = 0;
        std::vector<u8> arena, slot_mem;
        std::vector<std::vector<u8>> arrays;
        std::vector<u32> counts;
    };
    const auto take = [&] {
        Out o;
        o.arena_end = R<u64>(fd + offsetof(FrameData, next_free));
        o.de4 = R<u32>(fd + offsetof(FrameData, instance_count));
        o.dd4 = R<u32>(fd + offsetof(FrameData, batch_count));
        o.slot = R<u32>(fd + offsetof(FrameData, used_slot_count));
        o.lhead = R<u64>(fd + offsetof(FrameData, first_shared_node));
        o.ltail = R<u64>(fd + offsetof(FrameData, last_shared_node));
        o.tail_next = ltail != 0 ? R<u64>(ltail) : 0;
        o.arena.assign(reinterpret_cast<const u8*>(a0), reinterpret_cast<const u8*>(a1));
        for (const u64 m : slots) {
            o.slot_mem.insert(o.slot_mem.end(), reinterpret_cast<const u8*>(m), reinterpret_cast<const u8*>(m) + sizeof(ObjectValues));
        }
        for (const Arr& a : before) {
            const u32 n = R<u32>(v + a.off + offsetof(GameArray, count));
            o.counts.push_back(n);
            const u8* d = reinterpret_cast<const u8*>(R<u64>(v + a.off));
            o.arrays.emplace_back(d, d + u64{n} * a.elem);
        }
        return o;
    };
    rollback();
    fill();
    run_engine();
    const Out e = take();
    rollback();
    fill();
    BuildBatches(fd, list, obj, mask, dist);
    const Out o = take();
    batch_verify_runs.fetch_add(1, std::memory_order_relaxed);
    int kind = -1;
    u64 at = 0;
    if (o.arena_end != e.arena_end || o.slot != e.slot) {
        kind = 0;
    } else if (o.de4 != e.de4 || o.dd4 != e.dd4 || o.lhead != e.lhead || o.ltail != e.ltail || o.tail_next != e.tail_next) {
        kind = 1;
    } else if (o.arena != e.arena) {
        kind = 2;
        while (o.arena[at] == e.arena[at]) {
            ++at;
        }
    } else if (o.slot_mem != e.slot_mem) {
        kind = 3;
        while (o.slot_mem[at] == e.slot_mem[at]) {
            ++at;
        }
    } else if (o.counts != e.counts || o.arrays != e.arrays) {
        kind = 4;
        while (at < o.counts.size() && o.counts[at] == e.counts[at] && o.arrays[at] == e.arrays[at]) {
            ++at;
        }
        at = at < o.counts.size() ? offs[at] : 0;
    }
    if (kind >= 0) {
        batch_diff_kind[kind].fetch_add(1, std::memory_order_relaxed);
        if (batch_verify_diffs.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Core, "scene_draw verify: batches kind {} at +0x{:x} (list {} obj {:#x} arena {:#x}/{:#x} slots {}/{})", kind, at, list, obj,
                        o.arena_end - a0, e.arena_end - a0, o.slot - slot0, e.slot - slot0);
        }
    }
}
void BatchBody(void* p) {
    const BatchArgs& a = *static_cast<const BatchArgs*>(p);
    const Timed timed{Part::Body};
    if (BatchVerify()) {
        BuildBatchesChecked(a.fd, a.list, a.obj, a.mask, a.dist);
    } else {
        BuildBatches(a.fd, a.list, a.obj, a.mask, a.dist);
    }
}
#include "arico/systems/new_engine/scene_batches.inc"
void BatchCall(u64 fd, u64 list, u64 obj, u64 mask, float dist) {
    if (SceneBatches::Collect(fd, static_cast<u32>(list), obj, static_cast<u32>(mask), dist)) {
        return;
    }
    BatchArgs a{fd, obj, static_cast<u32>(list), static_cast<u32>(mask), dist};
    const Timed timed{Part::Batches};
    Core::NativeDraw::SlotRingAround(fd, &BatchBody, &a);
}
/// The engine's angle wrap into (-pi, pi]: -2 pi when above pi, + 2 pi added back when below -pi (in that order).
float WrapAngle(float a) {
    float adj = 3.14159274f < a ? -6.28318548f : 0.f;
    if (a < -3.14159274f) {
        adj = adj + 6.28318548f;
    }
    return adj + a;
}
float RandUnitAngle() {
    const s32 r = static_cast<s32>(CallA(At::LibRandom));
    return 3.14159274f - static_cast<float>(r) * 5.85167248e-09f;
}
using QuatFn = void(PS4_SYSV_ABI*)(u64, float, float, float, float, float, float);
/// The spawner's child (0..1) velocity in world units: 0.1 * dir * speed.
void ChildVelocity(u64 child, float& vx, float& vy, float& vz) {
    const float w = R<float>(child + offsetof(SpawnerChild, speed));
    vx = (0.1f * R<float>(child + offsetof(SpawnerChild, direction[0]))) * w;
    vy = (0.1f * R<float>(child + offsetof(SpawnerChild, direction[1]))) * w;
    vz = (0.1f * R<float>(child + offsetof(SpawnerChild, direction[2]))) * w;
}
/// One child of a spawner fires: its timer gets a new random wait, a new object (class [SpawnedObjectClassRecord]) is placed on the spawner's box face
/// the child's direction points to, with random spin phases, oriented along the direction, and kept in the spawner's list (+ 0x268).
void SpawnChild(u64 o, u32 i, float dt) {
    u64 child = R<u64>(R<u64>(o + offsetof(Spawner, children)) + 8ull * i);
    {
        const float lo = R<float>(child + offsetof(SpawnerChild, shortest_wait)), span = R<float>(child + offsetof(SpawnerChild, longest_wait)) - lo;
        const s32 r = static_cast<s32>(CallA(At::LibRandom));
        W<float>(child + offsetof(SpawnerChild, wait_left), (lo + R<float>(child + offsetof(SpawnerChild, wait_left))) + ((span * 9.31322575e-10f) * static_cast<float>(r)));
    }
    child = R<u64>(R<u64>(o + offsetof(Spawner, children)) + 8ull * i);
    const float bx = R<float>(o + offsetof(SceneNode, scale[0])), by = R<float>(o + offsetof(SceneNode, scale[1])), bz = R<float>(o + offsetof(SceneNode, scale[2]));
    float vx, vy, vz;
    ChildVelocity(child, vx, vy, vz);
    // the direction in the spawner's frame (rows + 0xb0 / 0xc0 / 0xd0)
    const float a = (vy * R<float>(o + offsetof(SceneNode, world_to_local[4])) + vx * R<float>(o + offsetof(SceneNode, world_to_local[0]))) + vz * R<float>(o + offsetof(SceneNode, world_to_local[8]));
    const float b = (vy * R<float>(o + offsetof(SceneNode, world_to_local[5])) + vx * R<float>(o + offsetof(SceneNode, world_to_local[1]))) + vz * R<float>(o + offsetof(SceneNode, world_to_local[9]));
    const float c = (vy * R<float>(o + offsetof(SceneNode, world_to_local[6])) + vx * R<float>(o + offsetof(SceneNode, world_to_local[2]))) + vz * R<float>(o + offsetof(SceneNode, world_to_local[10]));
    const float sa = 0.f < a ? -1.0f : 1.0f, sb = 0.f < b ? -1.0f : 1.0f, sc = 0.f < c ? -1.0f : 1.0f;
    // the nearest box face along the direction (scale of 1e5 when none)
    float best = 100000.0f;
    if (const float da = sa * (a * bx); !(da == 0.f || da != da)) {
        const float q = bx / da;
        if (!(std::fabs(q) >= 100000.0f)) {
            best = q;
        }
    }
    if (const float db = (sb * b) * by; !(db == 0.f || db != db)) {
        const float q = by / db;
        if (std::fabs(best) > std::fabs(q)) {
            best = q;
        }
    }
    if (const float dc = (bz * c) * sc; !(dc == 0.f || dc != dc)) {
        const float q = bz / dc;
        if (std::fabs(best) > std::fabs(q)) {
            best = q;
        }
    }
    const float ax = (a * 0.5f) * best, ay = (b * 0.5f) * best, az = (c * 0.5f) * best;
    alignas(16) float pos[4] = {(((ay * R<float>(o + offsetof(SceneNode, local_to_world[4]))) + (ax * R<float>(o + offsetof(SceneNode, local_to_world[0])))) + (az * R<float>(o + offsetof(SceneNode, local_to_world[8])))) + R<float>(o + offsetof(SceneNode, local_to_world[12])),
                                (((ay * R<float>(o + offsetof(SceneNode, local_to_world[5]))) + (ax * R<float>(o + offsetof(SceneNode, local_to_world[1])))) + (az * R<float>(o + offsetof(SceneNode, local_to_world[9])))) + R<float>(o + offsetof(SceneNode, local_to_world[13])),
                                (((ay * R<float>(o + offsetof(SceneNode, local_to_world[6]))) + (ax * R<float>(o + offsetof(SceneNode, local_to_world[2])))) + (az * R<float>(o + offsetof(SceneNode, local_to_world[10])))) + R<float>(o + offsetof(SceneNode, local_to_world[14])), 1.0f};
    u32 key = 0;
    const u64 obj = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(At::SpawnedObjectClassRecord)), reinterpret_cast<u64>(&key), u64{0});
    W<u64>(obj + offsetof(SpawnedObject, spawner), o);
    W<u32>(obj + offsetof(SpawnedObject, child_index), i);
    const float p0 = RandUnitAngle();
    const float p1 = RandUnitAngle();
    W<float>(obj + offsetof(SpawnedObject, spin[0]), p0);
    W<float>(obj + offsetof(SpawnedObject, spin[1]), p1);
    const float p2 = RandUnitAngle();
    const float p3 = RandUnitAngle();
    W<float>(obj + offsetof(SpawnedObject, spin[2]), p2);
    W<float>(obj + offsetof(SpawnedObject, spin[3]), p3);
    const u64 ch = R<u64>(R<u64>(o + offsetof(Spawner, children)) + 8ull * static_cast<u64>(static_cast<s64>(R<s32>(obj + offsetof(SpawnedObject, child_index)))));
    ChildVelocity(ch, vx, vy, vz);
    alignas(16) float q[4];
    reinterpret_cast<QuatFn>(Global(At::RotationBetween))(reinterpret_cast<u64>(q), R<float>(Global(At::SpawnForwardX)), R<float>(Global(At::SpawnForwardY)),
                                                 R<float>(Global(At::SpawnForwardZ)), vx, vy, vz);
    alignas(16) float rot[4];
    std::memcpy(rot, q, 16);
    CallA(At::PlaceNode, obj, reinterpret_cast<u64>(pos));
    CallA(At::TurnNode, obj, reinterpret_cast<u64>(rot));
    W<u8>(obj + offsetof(SceneNode, state_flags), R<u8>(obj + offsetof(SceneNode, state_flags)) | 2);
    VcallVoid(obj, offsetof(SpawnedObjectFunctions, moved));
    u64 holder = obj;
    if (obj != 0) {
        AddRef(obj);
        CallA(At::AppendSpawned, o + offsetof(Spawner, spawned_objects), reinterpret_cast<u64>(&holder));
        holder = 0;
        Release(obj);
    } else {
        CallA(At::AppendSpawned, o + offsetof(Spawner, spawned_objects), reinterpret_cast<u64>(&holder));
    }
    (void)dt;
}
/// One swaying spawner (`o`, from registry SwaySpawnerClassRecord): its age, its box, its phase wrap, its two children firing, and the spawned objects
/// drifting along their child direction; one that left the box fades out (+ 0x254) and is dropped (swap with the last).
void SpawnerStep(u64 o, float frame_dt) {
    const u32 bits = R<u32>(o + offsetof(Spawner, spawner_flags));
    if ((bits & 1) != 0) {
        return;
    }
    const float dt = (bits & 2) != 0 ? 0.f : frame_dt;
    W<float>(o + offsetof(Spawner, age), dt + R<float>(o + offsetof(Spawner, age)));
    const u32 w = R<u32>(o + offsetof(SceneNode, scale[3]));
    for (int k = 0; k < 3; ++k) {
        const float h = 0.5f * R<float>(o + offsetof(SceneNode, scale) + 4 * k);
        const float nh = -h;
        W<float>(o + offsetof(Spawner, local_box_low) + 4 * k, nh < h ? nh : h);
        W<float>(o + offsetof(Spawner, local_box_high) + 4 * k, nh > h ? nh : h);
    }
    W<u32>(o + offsetof(Spawner, local_box_low[3]), w);
    W<u32>(o + offsetof(Spawner, local_box_high[3]), w);
    if (const u64 ph = R<u64>(o + offsetof(Spawner, sway_phase)); ph != 0) {
        float x = (dt * R<float>(ph + offsetof(SwayPhase, phase_speed[0]))) + R<float>(ph + offsetof(SwayPhase, phase[0]));
        W<float>(ph + offsetof(SwayPhase, phase[0]), x);
        float y = (dt * R<float>(ph + offsetof(SwayPhase, phase_speed[1]))) + R<float>(ph + offsetof(SwayPhase, phase[1]));
        W<float>(ph + offsetof(SwayPhase, phase[1]), y);
        if (x > 1e9f) {
            x = x + -2e9f;
            W<float>(ph + offsetof(SwayPhase, phase[0]), x);
        }
        if (!(x >= -1e9f)) {
            W<float>(ph + offsetof(SwayPhase, phase[0]), x + 2e9f);
        }
        if (y > 1e9f) {
            y = y + -2e9f;
            W<float>(ph + offsetof(SwayPhase, phase[1]), y);
        }
        if (!(y >= -1e9f)) {
            W<float>(ph + offsetof(SwayPhase, phase[1]), y + 2e9f);
        }
    }
    for (u32 i = 0; i < 2; ++i) {
        const u64 child = R<u64>(R<u64>(o + offsetof(Spawner, children)) + 8ull * i);
        const float t = R<float>(child + offsetof(SpawnerChild, wait_left)) - dt;
        W<float>(child + offsetof(SpawnerChild, wait_left), t);
        if (!(t >= 0.f)) {
            SpawnChild(o, i, dt);
        }
    }
    s64 n = static_cast<s64>(R<s32>(o + offsetof(Spawner, spawned_objects.count)));
    if (n <= 0) {
        return;
    }
    const float move = dt * 10.0f;
    float spin = dt < 3.14159274f ? dt : 3.14159274f;
    spin = spin > -3.14159274f ? spin : -3.14159274f;
    for (; n > 0; --n) {
        const u64 s = R<u64>(R<u64>(o + offsetof(Spawner, spawned_objects.data)) + 8ull * static_cast<u64>(n - 1));
        const u64 child = R<u64>(R<u64>(R<u64>(s + offsetof(SpawnedObject, spawner)) + offsetof(Spawner, children)) + 8ull * static_cast<u64>(static_cast<s64>(R<s32>(s + offsetof(SpawnedObject, child_index)))));
        float vx, vy, vz;
        ChildVelocity(child, vx, vy, vz);
        alignas(16) float pos[4] = {(move * vx) + R<float>(s + offsetof(SceneNode, position[0])), (move * vy) + R<float>(s + offsetof(SceneNode, position[1])), (move * vz) + R<float>(s + offsetof(SceneNode, position[2])), 0.f};
        std::memcpy(&pos[3], reinterpret_cast<const void*>(s + offsetof(SceneNode, position[3])), 4);
        alignas(16) float q[4];
        reinterpret_cast<QuatFn>(Global(At::RotationBetween))(reinterpret_cast<u64>(q), R<float>(Global(At::SpawnForwardX)), R<float>(Global(At::SpawnForwardY)),
                                                     R<float>(Global(At::SpawnForwardZ)), vx, vy, vz);
        alignas(16) float rot[4];
        std::memcpy(rot, q, 16);
        CallA(At::PlaceNode, s, reinterpret_cast<u64>(pos));
        CallA(At::TurnNode, s, reinterpret_cast<u64>(rot));
        VcallVoid(s, offsetof(SpawnedObjectFunctions, moved));
        const u64 sp = R<u64>(s + offsetof(SpawnedObject, spawner));
        const float p0 = R<float>(s + offsetof(SceneNode, position[0])), p1 = R<float>(s + offsetof(SceneNode, position[1])), p2 = R<float>(s + offsetof(SceneNode, position[2]));
        const auto local = [&](u32 axis) {
            const u32 k = u32{sizeof(float)} * axis;
            return (((p1 * R<float>(sp + offsetof(SceneNode, world_to_local[4]) + k)) + (p0 * R<float>(sp + offsetof(SceneNode, world_to_local) + k))) + (p2 * R<float>(sp + offsetof(SceneNode, world_to_local[8]) + k))) + R<float>(sp + offsetof(SceneNode, world_to_local[12]) + k);
        };
        float fade = R<float>(s + offsetof(SpawnedObject, fade));
        bool alive = true;
        if (std::fabs(local(0)) > 0.5f || std::fabs(local(1)) > 0.5f || std::fabs(local(2)) > 0.5f) {
            fade = fade - dt;
            W<float>(s + offsetof(SpawnedObject, fade), fade);
            alive = fade >= 0.f;
        } else if (!(fade >= R<float>(child + offsetof(SpawnerChild, fade_time)))) {
            W<float>(s + offsetof(SpawnedObject, fade), fade + dt);
        }
        if (alive) {
            const float a0 = (spin * R<float>(child + offsetof(SpawnerChild, spin_speed[0]))) + R<float>(s + offsetof(SpawnedObject, spin[0]));
            const float a1 = (spin * R<float>(child + offsetof(SpawnerChild, spin_speed[1]))) + R<float>(s + offsetof(SpawnedObject, spin[1]));
            W<float>(s + offsetof(SpawnedObject, spin[0]), WrapAngle(a0));
            W<float>(s + offsetof(SpawnedObject, spin[1]), WrapAngle(a1));
            const float a2 = (spin * R<float>(child + offsetof(SpawnerChild, second_spin_speed[0]))) + R<float>(s + offsetof(SpawnedObject, spin[2]));
            const float a3 = (spin * R<float>(child + offsetof(SpawnerChild, second_spin_speed[1]))) + R<float>(s + offsetof(SpawnedObject, spin[3]));
            W<float>(s + offsetof(SpawnedObject, spin[2]), WrapAngle(a2));
            W<float>(s + offsetof(SpawnedObject, spin[3]), WrapAngle(a3));
            continue;
        }
        const u32 last = R<u32>(o + offsetof(Spawner, spawned_objects.count)) - 1;
        const u32 idx = static_cast<u32>(n - 1);
        if (last > idx) {
            const u64 arr = R<u64>(o + offsetof(Spawner, spawned_objects.data));
            SwapRef(arr + 8ull * idx, R<u64>(arr + 8ull * last));
        }
        {
            const u32 l2 = R<u32>(o + offsetof(Spawner, spawned_objects.count)) - 1;
            const u64 slot = R<u64>(o + offsetof(Spawner, spawned_objects.data)) + 8ull * l2;
            if (const u64 x = R<u64>(slot); x != 0) {
                W<u64>(slot, 0);
                Release(x);
            }
            W<u32>(o + offsetof(Spawner, spawned_objects.count), R<u32>(o + offsetof(Spawner, spawned_objects.count)) - 1);
        }
    }
}
} // namespace

// ===== part 4: tail, registries, camera box, wind field, epilogue (1e1a605 .. 1e1bb73) =====
namespace {
/// The world position of an object's local point (`at`: x, y, z) by its matrix (rows + 0x70 / 0x80 / 0x90, translation + 0xa0).
void WorldPoint(u64 o, u64 at, float* out) {
    const float l0 = R<float>(at), l1 = R<float>(ItemAt<float>(at, 1)), l2 = R<float>(ItemAt<float>(at, 2));
    for (u32 k = 0; k < 3; ++k) {
        out[k] = (((l1 * R<float>(o + offsetof(SceneNode, local_to_world[4]) + 4 * k)) + (l0 * R<float>(o + offsetof(SceneNode, local_to_world) + 4 * k))) + (l2 * R<float>(o + offsetof(SceneNode, local_to_world[8]) + 4 * k))) +
                 R<float>(o + offsetof(SceneNode, local_to_world[12]) + 4 * k);
    }
}
/// The engine's reciprocal: rcpps with one Newton step, r + r (1 - v r).
void RcpNewton(const float* v, float* out) {
    const __m128 x = _mm_loadu_ps(v);
    const __m128 r = _mm_rcp_ps(x);
    const __m128 e = _mm_sub_ps(_mm_set1_ps(1.0f), _mm_mul_ps(x, r));
    _mm_storeu_ps(out, _mm_add_ps(r, _mm_mul_ps(r, e)));
}
/// The gust table step (GustTable floors, thresholds GustLimitFirst..GustLimitFourth): each axis of `acc` below its threshold becomes 0, the
/// others are divided by the magnitude `m` (the floor when below it) by the engine reciprocal.
void GustClamp(float* acc, float m) {
    const u64 t = Global(At::GustTable);
    const float t0 = R<float>(Global(At::GustLimitFirst)), t1 = R<float>(Global(At::GustLimitSecond)), t2 = R<float>(Global(At::GustLimitThird)),
                t3 = R<float>(Global(At::GustLimitFourth));
    alignas(16) float lane[4] = {m < t0 ? R<float>(t) : m, m < t1 ? R<float>(ItemAt<float>(t, 1)) : m, m < t2 ? R<float>(ItemAt<float>(t, 2)) : m,
                                 m < t3 ? R<float>(ItemAt<float>(t, 3)) : m};
    alignas(16) float r[4];
    RcpNewton(lane, r);
    const float o0 = acc[0] * r[0], o1 = acc[1] * r[1], o2 = acc[2] * r[2];
    acc[0] = m < t0 ? 0.f : o0;
    acc[1] = m < t1 ? 0.f : o1;
    acc[2] = m < t2 ? 0.f : o2;
}
float InvLenGuarded(float sq) {
    // 0 unless sq - 1e-10 > 0, else ((y y) sq - 3) (y -0.5) with y = rsqrtss(sq)
    if (!(sq + -9.99999944e-11f > 0.f)) {
        return 0.f;
    }
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
    return (((y * y) * sq) + -3.0f) * (y * -0.5f);
}
/// The wind field (registry WindSourceClass sources, WindReceiverClassRecord receivers): each active source sums the pushes of the receivers near it
/// (distance falloff over their radius, a direction or a radial one), optionally a gust table step and its own motion, hands the sum to
/// the swaying spawners, and keeps the result (+ 0x60 force, + 0x70 direction, + 0x80 strength).
void WindField(u64 frame_app) {
    LocalArray sources = NewLocalArray();
    W<u32>(Global(At::WindSourceCount), 0);
    const u32 ns = Collect(R<u64>(Global(At::WindSourceClass)), sources);
    if (ns != 0) {
        LocalArray recv = NewLocalArray();
        Collect(R<u64>(Global(At::WindReceiverClassRecord)), recv);
        for (u32 si = 0; si < ns; ++si) {
            if (R<float>(frame_app + offsetof(GameApp, scaled_step)) == 0.f || R<float>(frame_app + offsetof(GameApp, scaled_step)) != R<float>(frame_app + offsetof(GameApp, scaled_step))) {
                continue;
            }
            const u64 s = R<u64>(sources.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(si))));
            const u32 bits0 = R<u32>(s + offsetof(WindSource, wind_flags));
            if ((bits0 & 0x48000) == 0) {
                continue;
            }
            W<u32>(s + offsetof(WindSource, wind_flags), bits0 & 0xfffbffffu);
            if ((bits0 & 0x2000) != 0 || R<u32>(s + offsetof(WindSource, enabled)) == 0) {
                W<u32>(s + offsetof(WindSource, strength), 0);
                continue;
            }
            W<u32>(Global(At::WindSourceCount), R<u32>(Global(At::WindSourceCount)) + 1);
            wind_sources.fetch_add(1, std::memory_order_relaxed);
            // the source's sum block as the engine keeps it (force + 0, direction + 0x10, flags + 0x20): WindAt below takes the block
            struct alignas(32) WindSum {
                float acc[4];
                float dir[4];
                u32 flags;
                u32 pad[7];
            } sum{};
            float* const acc = sum.acc;
            float* const dir = sum.dir;
            u32& have_dir = sum.flags;
            alignas(16) float pos[4];
            WorldPoint(R<u64>(s + offsetof(WindSource, node)), s + offsetof(WindSource, local_point), pos);
            pos[3] = 1.0f;
            u32 bits = R<u32>(s + offsetof(WindSource, wind_flags));
            if ((bits & 0x7ff) != 0) {
                u32 seen = 0;
                if (recv.count != 0) {
                    const float radius = R<float>(s + offsetof(WindSource, radius));
                    const u32 any = bits & 0x7f, kinds = bits & 0x780;
                    float sx = 0.f, sy = 0.f, sz = 0.f;
                    for (u32 ri = 0; ri < recv.count; ++ri) {
                        const u64 r = R<u64>(recv.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(ri))));
                        if (R<u32>(r + offsetof(WindReceiver, enabled)) == 0) {
                            continue;
                        }
                        const u32 rb = R<u32>(r + offsetof(WindReceiver, wind_flags));
                        if ((kinds & rb) == 0 || (rb & 0x800) != 0 || (any != 0 && (rb & any) == 0)) {
                            continue;
                        }
                        bool excluded = false;
                        for (s64 k = R<s32>(s + offsetof(WindSource, excluded_names.count)); k > 0; --k) {
                            if (R<u32>(r + offsetof(WindReceiver, name_id)) == R<u32>(R<u64>(s + offsetof(WindSource, excluded_names.data)) + 4ull * static_cast<u64>(k - 1))) {
                                excluded = true;
                                break;
                            }
                        }
                        const u64 ro = R<u64>(r + offsetof(WindReceiver, node));
                        if (excluded || ro == 0) {
                            continue;
                        }
                        float rp[3];
                        const float rl0 = R<float>(r + offsetof(WindReceiver, local_point[0])), rl1 = R<float>(r + offsetof(WindReceiver, local_point[1])), rl2 = R<float>(r + offsetof(WindReceiver, local_point[2]));
                        for (u32 k = 0; k < 3; ++k) {
                            rp[k] = (pos[k] - R<float>(ro + offsetof(SceneNode, local_to_world[12]) + 4 * k)) -
                                    (((rl1 * R<float>(ro + offsetof(SceneNode, local_to_world[4]) + 4 * k)) + (rl0 * R<float>(ro + offsetof(SceneNode, local_to_world) + 4 * k))) + (rl2 * R<float>(ro + offsetof(SceneNode, local_to_world[8]) + 4 * k)));
                        }
                        const float len = EngLen((rp[1] * rp[1] + rp[0] * rp[0]) + rp[2] * rp[2]);
                        float nx = 0.f, ny = 1.0f, nz = 0.f;
                        u32 nw = 0;
                        if (len > 0.f) {
                            nw = 0x3f800000u;
                            const float inv = 1.0f / len;
                            nx = inv * rp[0];
                            ny = inv * rp[1];
                            nz = inv * rp[2];
                        }
                        const float sc = R<float>(ro + offsetof(SceneNode, scale[0]));
                        const float v0 = sc * R<float>(r + offsetof(WindReceiver, outer_radius)), v1 = sc * R<float>(r + offsetof(WindReceiver, inner_radius));
                        const float m = v0 == v1 ? v0 + -9.99999975e-06f : v1;
                        const float da = len - radius, db = v0;
                        const float a = 0.f > (da - m) ? 0.f : (da - m);
                        const float b = 0.f > (db - m) ? 0.f : (db - m);
                        if (a >= b) {
                            continue;
                        }
                        const float rz = R<float>(r + offsetof(WindReceiver, strength));
                        float f = 0.f;
                        if (b > 0.f) {
                            f = a / b;
                        }
                        const float one_f = 1.0f - f;
                        const float w = 1.0f < one_f ? 1.0f : one_f;
                        float cx, cy, cz;
                        if ((rb & 2) == 0) {
                            float ox = nx, oy = ny, oz = nz;
                            if ((have_dir & 1) != 0) {
                                const float x = nx + dir[0], z = nz + dir[2], y = ny + dir[1];
                                const float inv = InvLenGuarded(((x * x) + (z * z)) + (y * y));
                                ox = inv * x;
                                oz = inv * z;
                                oy = inv * y;
                            }
                            have_dir |= 1;
                            dir[0] = ox;
                            dir[1] = oy;
                            dir[2] = oz;
                            std::memcpy(&dir[3], &nw, 4);
                            cx = nx;
                            cy = ny;
                            cz = nz;
                        } else {
                            if ((have_dir & 1) == 0) {
                                std::memcpy(dir, reinterpret_cast<const void*>(r + offsetof(WindReceiver, direction)), 16);
                            } else {
                                const float x = dir[0] + R<float>(r + offsetof(WindReceiver, direction[0])), y = dir[1] + R<float>(r + offsetof(WindReceiver, direction[1])), z = R<float>(r + offsetof(WindReceiver, direction[2])) + dir[2];
                                const u32 rw = R<u32>(r + offsetof(WindReceiver, direction[3]));
                                const float inv = InvLenGuarded((y * y + x * x) + z * z);
                                dir[0] = inv * x;
                                dir[1] = inv * y;
                                dir[2] = inv * z;
                                std::memcpy(&dir[3], &rw, 4);
                            }
                            have_dir |= 1;
                            cx = R<float>(r + offsetof(WindReceiver, direction[0]));
                            cy = R<float>(r + offsetof(WindReceiver, direction[1]));
                            cz = R<float>(r + offsetof(WindReceiver, direction[2]));
                        }
                        seen |= rb;
                        sx = ((w * cx) * rz) + sx;
                        sz = ((w * cz) * rz) + sz;
                        sy = ((w * cy) * rz) + sy;
                    }
                    acc[0] = sx;
                    acc[1] = sy;
                    acc[2] = sz;
                }
                W<u32>(s + offsetof(WindSource, receiver_flags_seen), seen);
                if ((bits & 0x10000) != 0) {
                    const float m = EngLen((acc[1] * acc[1] + acc[0] * acc[0]) + acc[2] * acc[2]);
                    GustClamp(acc, m);
                    const float q0 = m * R<float>(s + offsetof(WindSource, gust_scale));
                    const float q = q0 < R<float>(s + offsetof(WindSource, highest_gust)) ? q0 : R<float>(s + offsetof(WindSource, highest_gust));
                    const float cur = R<float>(s + offsetof(WindSource, gust_level));
                    const float rate = NativeFrameRates::GustShare(q > cur ? R<float>(s + offsetof(WindSource, gust_rise_rate)) : R<float>(s + offsetof(WindSource, gust_fall_rate)));
                    const float level = ((q - cur) * rate) + cur;
                    W<float>(s + offsetof(WindSource, gust_level), level);
                    acc[0] = acc[0] * level;
                    acc[1] = acc[1] * level;
                    acc[2] = acc[2] * level;
                }
            }
            if ((bits & 0x800) != 0) {
                const u32 flags = bits;
                CallA(At::WindBegin);
                const u32 n = R<u32>(Global(At::ActiveWindListCount));
                const u64 base = R<u64>(Global(At::ActiveWindList));
                for (u32 k = 0; k < n; ++k) {
                    const u64 x = R<u64>(base + 8ull * k);
                    const u64 local = (flags & 0x4000) == 0 ? 1 : 0;
                    if (x != 0) {
                        AddRef(x);
                        CallA(At::WindAt, x, reinterpret_cast<u64>(acc), reinterpret_cast<u64>(pos), local);
                        Release(x);
                    } else {
                        CallA(At::WindAt, u64{0}, reinterpret_cast<u64>(acc), reinterpret_cast<u64>(pos), local);
                    }
                }
                u32 held = 1;
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::ActiveWindListLock))).compare_exchange_strong(held, 0u);
                bits = R<u32>(s + offsetof(WindSource, wind_flags));
            }
            if ((bits & 0x1000) != 0) {
                const float k = R<float>(s + offsetof(WindSource, motion_scale));
                const float d0 = k * (pos[0] - R<float>(s + offsetof(WindSource, last_position[0]))), d1 = k * (pos[1] - R<float>(s + offsetof(WindSource, last_position[1]))), d2 = k * (pos[2] - R<float>(s + offsetof(WindSource, last_position[2])));
                if ((have_dir & 1) == 0) {
                    dir[0] = -d0;
                    dir[1] = -d1;
                    dir[2] = -d2;
                } else {
                    const float x = dir[0] - d0, z = dir[2] - d2, y = dir[1] - d1;
                    const float inv = InvLenGuarded(((x * x) + (z * z)) + (y * y));
                    dir[0] = inv * x;
                    dir[1] = inv * y;
                    dir[2] = inv * z;
                }
                have_dir |= 1;
                std::memcpy(&dir[3], &pos[3], 4);
                acc[1] = acc[1] - d1;
                acc[0] = acc[0] - d0;
                acc[2] = acc[2] - d2;
            }
            std::memcpy(reinterpret_cast<void*>(s + offsetof(WindSource, last_position)), pos, 16);
            const float m2 = EngLen((acc[1] * acc[1] + acc[0] * acc[0]) + acc[2] * acc[2]);
            GustClamp(acc, m2);
            const float cap = R<float>(s + offsetof(WindSource, highest_strength));
            const float mn = cap < m2 ? cap : m2;
            const float strength = 0.f < cap ? mn : m2;
            W<float>(s + offsetof(WindSource, strength), strength);
            if (strength > 0.f) {
                std::memcpy(reinterpret_cast<void*>(s + offsetof(WindSource, force)), acc, 16);
                std::memcpy(reinterpret_cast<void*>(s + offsetof(WindSource, direction)), dir, 16);
            }
        }
        FreeLocalArray(recv);
    }
    FreeLocalArray(sources);
}
} // namespace

// ===== level 2: the immediate-primitive drawer (CollectPrimitives) =====
namespace {
std::atomic<u64> prim_runs{0}, prim_engine{0}, prim_quads{0}, prim_verify_runs{0}, prim_verify_diffs{0}, prim_verify_skipped{0};
std::atomic<u32> prim_diff_kind[4];
bool PrimVerify() {
    static const char* v = Core::Diag::Raw("TLG_SCENE_DRAW_VERIFY");
    return v != nullptr && std::strstr(v, "prims") != nullptr;
}
/// Ours writing into side buffers instead of the engine's rings, the DrawPrimitives calls recorded (the check).
struct PrimShadow {
    std::vector<u8> rects, verts;
    std::vector<std::array<u64, 6>> calls;
    float header[4] = {};
};
/// n more elements from an engine vertex ring (+ 0x38 upload, + 0x40 kind, + 0x44 stride, + 0x48 count, + 0x50 data, + 0x58 bytes): when
/// full, a kind-2 ring grows (GrowVertexRing; the old upload handed to ReleaseResource), any other kind gives up (`failed`). The first new element.
u64 RingTake(u64 rb, u32 n, bool& failed) {
    failed = false;
    const u32 stride = R<u32>(rb + offsetof(VertexBuffer, stride));
    const u32 cap = R<u32>(rb + offsetof(VertexBuffer, byte_count)) / stride;
    u32 want = R<u32>(rb + offsetof(VertexBuffer, vertex_count)) + n;
    u64 dest;
    if (cap < want) {
        if (R<u32>(rb + offsetof(VertexBuffer, storage_kind)) != 2) {
            failed = true;
            return 0;
        }
        CallA(At::GrowVertexRing, rb + offsetof(VertexBuffer, data), u64{static_cast<u32>((cap + n) * stride)});
        if (const u64 old = R<u64>(rb + offsetof(VertexBuffer, owner)); old != 0) {
            if (const u64 o = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, graphics)); o != 0) {
                CallA(At::ReleaseResource, o, old);
            }
        }
        W<u64>(rb + offsetof(VertexBuffer, owner), 0);
        want = R<u32>(rb + offsetof(VertexBuffer, vertex_count)) + n;
        dest = u64{static_cast<u32>(R<u32>(rb + offsetof(VertexBuffer, stride)) * R<u32>(rb + offsetof(VertexBuffer, vertex_count)))} + R<u64>(rb + offsetof(VertexBuffer, data));
    } else {
        dest = u64{static_cast<u32>(R<u32>(rb + offsetof(VertexBuffer, vertex_count)) * stride)} + R<u64>(rb + offsetof(VertexBuffer, data));
    }
    W<u32>(rb + offsetof(VertexBuffer, vertex_count), want);
    return dest;
}
u64 Take(u64 rb, u32 n, bool& failed, PrimShadow* sh, bool rects) {
    if (sh == nullptr) {
        return RingTake(rb, n, failed);
    }
    failed = false;
    std::vector<u8>& b = rects ? sh->rects : sh->verts;
    const u64 at = b.size();
    b.resize(at + u64{n} * R<u32>(rb + offsetof(VertexBuffer, stride)));
    return reinterpret_cast<u64>(b.data()) + at;
}
void PrimDraw(PrimShadow* sh, u64 fd, u32 tris, u64 mat, u64 rings, u32 start) {
    if (sh != nullptr) {
        sh->calls.push_back({fd, 0x14, 0, tris, mat, rings});
    } else {
        CallA(At::DrawPrimitives, fd, u64{0x14}, u64{0}, u64{tris}, mat, rings, u64{start});
    }
}
/// One vertex: position x y, depth, colour (bits), texture u v.
void Vert(u64 d, u32 k, float x, float y, float z, u32 col, float u, float v) {
    const u64 a = d + sizeof(PrimitiveVertex) * k;
    W<float>(a, x);
    W<float>(a + offsetof(PrimitiveVertex, y), y);
    W<float>(a + offsetof(PrimitiveVertex, depth), z);
    W<u32>(a + offsetof(PrimitiveVertex, colour), col);
    W<float>(a + offsetof(PrimitiveVertex, texture_x), u);
    W<float>(a + offsetof(PrimitiveVertex, texture_y), v);
}
/// The engine's own function is needed when a debug section (boxes, lines, triangles, custom draws, points) has items or a text item uses
/// the custom font (item + 0x36 bit 0): none seen in the cave or the heaviest save.
bool PrimsSupported(u64 p) {
    for (const u32 off : {u32{offsetof(PrimitiveDrawer, boxes.count)}, u32{offsetof(PrimitiveDrawer, lines.count)}, u32{offsetof(PrimitiveDrawer, triangles.count)}, u32{offsetof(PrimitiveDrawer, custom_draws.count)}, u32{offsetof(PrimitiveDrawer, points.count)}}) {
        if (R<u32>(p + off) != 0) {
            return false;
        }
    }
    const u32 n = R<u32>(p + offsetof(PrimitiveDrawer, items.count));
    const u64 items = R<u64>(p + offsetof(PrimitiveDrawer, items.data));
    for (u32 i = 0; i < n; ++i) {
        const u64 it = items + sizeof(PrimitiveItem) * i;
        if (R<u32>(it + offsetof(PrimitiveItem, string_offset)) != 0 && (R<u8>(it + offsetof(PrimitiveItem, item_flags)) & 1) != 0) {
            return false;
        }
    }
    return true;
}
/// CollectPrimitives (p = CurrentFrame's object): the screen rect list (entry 0 = the whole screen, from DisplayWidth / 26) into its ring, the 2D view
/// (AddView with camera App + 0x118), then the 2D items (0x38 bytes each): text in the builtin font (glyphs at p + 0x28, string pool
/// p + 0x228, optional clip rect; 6 vertices per glyph, one draw per item) and textured quads (runs of items with one texture: one draw;
/// item + 0x36 bit 2: a line of thickness + 0x28), each draw with the texture set in the material's slot (p + 0x160 -> + 0x40). Last the
/// current view is cleared. `sh`: the check's side buffers (no rings, no slot, no view, no draws).
void Prims(u64 p, u64 fd, u64 cam, PrimShadow* sh) {
    const u64 app = R<u64>(Global(At::App));
    const u64 rects = R<u64>(p + offsetof(PrimitiveDrawer, rects.data));
    const float hw = static_cast<float>(static_cast<s32>(R<u16>(Global(At::DisplayWidth))));
    const float hh = static_cast<float>(static_cast<s32>(R<u16>(Global(At::DisplayHeight))));
    if (sh == nullptr) {
        W<u32>(rects, 0);
        W<u32>(rects + offsetof(ScreenRect, y), 0);
        W<float>(rects + offsetof(ScreenRect, width), static_cast<float>(static_cast<s64>(R<u32>(app + offsetof(GameApp, display_width)))));
        W<float>(rects + offsetof(ScreenRect, height), static_cast<float>(static_cast<s64>(R<u32>(app + offsetof(GameApp, display_height)))));
        W<float>(rects + offsetof(ScreenRect, width), hw);
        W<float>(rects + offsetof(ScreenRect, height), hh);
    } else {
        sh->header[0] = 0.f;
        sh->header[1] = 0.f;
        sh->header[2] = hw;
        sh->header[3] = hh;
    }
    const u32 nr = R<u32>(p + offsetof(PrimitiveDrawer, rects.count));
    bool failed = false;
    const u64 rd = Take(R<u64>(R<u64>(p + offsetof(PrimitiveDrawer, buffers)) + offsetof(PrimitiveBuffers, rects)), nr, failed, sh, true);
    if (failed || rd == 0) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(rd), reinterpret_cast<const void*>(rects), static_cast<u32>(nr << 4));
    if (sh == nullptr) {
        ViewCall(fd, R<u64>(app + offsetof(GameApp, screen_target)), cam, 0);
    }
    const u32 count = R<u32>(p + offsetof(PrimitiveDrawer, items.count));
    if (count != 0) {
        const u64 holder = R<u64>(p + offsetof(PrimitiveDrawer, font_texture));
        const u64 img = R<u64>(holder + offsetof(Texture, loaded_level));
        const u32 tw = R<u32>(img != 0 ? img + offsetof(TextureLevel, width) : holder + offsetof(Texture, width)), th = R<u32>(img != 0 ? img + offsetof(TextureLevel, height) : holder + offsetof(Texture, height));
        const float one = R<float>(Global(At::Number1_25));
        const float inv_w = one / static_cast<float>(static_cast<s64>(tw)), inv_h = one / static_cast<float>(static_cast<s64>(th));
        const float c3 = R<float>(Global(At::NumberMinus3_21)), c5 = R<float>(Global(At::NumberMinus0_5_22));
        const u64 slot = R<u64>(p + offsetof(PrimitiveDrawer, material)) + offsetof(PrimitiveMaterial, texture);
        u32 i = 0;
        while (i < count) {
            const u64 items = R<u64>(p + offsetof(PrimitiveDrawer, items.data));
            const u64 it = items + sizeof(PrimitiveItem) * i;
            const u8 bits = R<u8>(it + offsetof(PrimitiveItem, item_flags));
            u32 clip = 0;
            float x0c = 0.f, y0c = 0.f, x1c = 0.f, y1c = 0.f;
            if ((bits & 2) != 0) {
                clip = R<u16>(it + offsetof(PrimitiveItem, clip_rect));
                const u64 r = R<u64>(p + offsetof(PrimitiveDrawer, rects.data)) + sizeof(ScreenRect) * clip;
                x0c = R<float>(r);
                y0c = R<float>(r + offsetof(ScreenRect, y));
                x1c = x0c + R<float>(r + offsetof(ScreenRect, width));
                y1c = y0c + R<float>(r + offsetof(ScreenRect, height));
            }
            const u32 str = R<u32>(it + offsetof(PrimitiveItem, string_offset));
            u32 next = i + 1;
            if (str != 0) {
                const float sy = R<float>(it + offsetof(PrimitiveItem, height)), sx = R<float>(it + offsetof(PrimitiveItem, width));
                float x = R<float>(it + offsetof(PrimitiveItem, x)), y = R<float>(it + offsetof(PrimitiveItem, y));
                const u32 col = R<u32>(it + offsetof(PrimitiveItem, colour));
                const u64 s = R<u64>(p + offsetof(PrimitiveDrawer, strings)) + str;
                const u32 len = static_cast<u32>(std::strlen(reinterpret_cast<const char*>(s)));
                if (len != 0) {
                    if (sh == nullptr) {
                        SwapRef(slot, R<u64>(p + offsetof(PrimitiveDrawer, font_texture)));
                    }
                    const float z = static_cast<float>(static_cast<s32>(clip));
                    const u32 start = R<u32>(R<u64>(R<u64>(p + offsetof(PrimitiveDrawer, buffers)) + offsetof(PrimitiveBuffers, vertices)) + offsetof(VertexBuffer, vertex_count));
                    u32 tris = 0;
                    for (u32 k = 0; k < len; ++k) {
                        const s8 c = R<s8>(s + k);
                        if (c == 0) {
                            break;
                        }
                        const float p0 = R<float>(p);
                        if (c == 9) {
                            x = (p0 + p0) + x;
                        } else if (c == 10) {
                            y = (sy * p0) + y;
                            x = R<float>(it + offsetof(PrimitiveItem, x));
                        } else if (c >= 0x20) {
                            const u64 g = R<u64>(p + offsetof(PrimitiveDrawer, glyphs)) + static_cast<u64>((static_cast<s64>(c) - 0x1f) * s64{sizeof(FontGlyph)});
                            const float y1 = (sy * p0) + y;
                            const float gx0 = (static_cast<float>(R<s16>(g + offsetof(FontGlyph, offset))) * sx) + x;
                            const float gx1 = (static_cast<float>(R<s16>(g + offsetof(FontGlyph, width))) * sx) + gx0;
                            x = gx0 + (static_cast<float>(R<s16>(g + offsetof(FontGlyph, advance))) * sx);
                            if ((bits & 2) != 0 && !(y1 > y0c && !(y >= y1c) && !(gx0 >= x1c) && gx1 > x0c)) {
                                continue;
                            }
                            const float u0 = static_cast<float>(static_cast<s32>(R<u16>(g))) * inv_w;
                            const float v0 = static_cast<float>(static_cast<s32>(R<u16>(g + offsetof(FontGlyph, top)))) * inv_h;
                            const float u1 = static_cast<float>(static_cast<s32>(R<u16>(g + offsetof(FontGlyph, right)))) * inv_w;
                            const float v1 = static_cast<float>(static_cast<s32>(R<u16>(g + offsetof(FontGlyph, bottom)))) * inv_h;
                            bool f = false;
                            const u64 d = Take(R<u64>(R<u64>(p + offsetof(PrimitiveDrawer, buffers)) + offsetof(PrimitiveBuffers, vertices)), 6, f, sh, false);
                            if (f || d == 0) {
                                break;
                            }
                            Vert(d, 0, gx0, y, z, col, u0, v0);
                            Vert(d, 1, gx1, y, z, col, u1, v0);
                            Vert(d, 2, gx1, y1, z, col, u1, v1);
                            Vert(d, 3, gx0, y, z, col, u0, v0);
                            Vert(d, 4, gx1, y1, z, col, u1, v1);
                            Vert(d, 5, gx0, y1, z, col, u0, v1);
                            tris += 2;
                        }
                    }
                    prim_quads.fetch_add(tris / 2, std::memory_order_relaxed);
                    if (tris != 0) {
                        PrimDraw(sh, fd, tris, R<u64>(p + offsetof(PrimitiveDrawer, material)), R<u64>(p + offsetof(PrimitiveDrawer, buffers)), start);
                    }
                    if (sh == nullptr) {
                        SwapRef(slot, 0);
                    }
                }
            } else if (const u64 tex = R<u64>(it); tex != 0) {
                u32 end = i + 1;
                while (end < count && R<u32>(items + sizeof(PrimitiveItem) * end + offsetof(PrimitiveItem, string_offset)) == 0 && R<u64>(items + sizeof(PrimitiveItem) * end) == tex) {
                    ++end;
                }
                next = end;
                if (sh == nullptr) {
                    SwapRef(slot, tex);
                }
                const u32 n = end - i;
                const u64 vr = R<u64>(R<u64>(p + offsetof(PrimitiveDrawer, buffers)) + offsetof(PrimitiveBuffers, vertices));
                const u32 start = R<u32>(vr + offsetof(VertexBuffer, vertex_count));
                bool f = false;
                const u64 d = Take(vr, n * 6, f, sh, false);
                if (f || d == 0) {
                    break; // the engine gives up on the rest of the items (the texture stays in the slot)
                }
                for (u32 k = 0; k < n; ++k) {
                    const u64 q = R<u64>(p + offsetof(PrimitiveDrawer, items.data)) + sizeof(PrimitiveItem) * (i + k);
                    const u64 o = d + sizeof(PrimitiveVertex) * 6 * k;
                    const u32 col = R<u32>(q + offsetof(PrimitiveItem, colour));
                    const float u0 = R<float>(q + offsetof(PrimitiveItem, texture_left)), v0 = R<float>(q + offsetof(PrimitiveItem, texture_top)), u1 = R<float>(q + offsetof(PrimitiveItem, texture_right)), v1 = R<float>(q + offsetof(PrimitiveItem, texture_bottom));
                    const float x0 = R<float>(q + offsetof(PrimitiveItem, x)), y0 = R<float>(q + offsetof(PrimitiveItem, y)), a = R<float>(q + offsetof(PrimitiveItem, width)), b = R<float>(q + offsetof(PrimitiveItem, height));
                    const float z = static_cast<float>(static_cast<s32>(R<u16>(q + offsetof(PrimitiveItem, clip_rect))));
                    if ((R<u8>(q + offsetof(PrimitiveItem, item_flags)) & 4) == 0) {
                        const float x1 = a + x0, y1 = b + y0;
                        Vert(o, 0, x0, y0, z, col, u0, v0);
                        Vert(o, 1, x1, y0, z, col, u1, v0);
                        Vert(o, 2, x1, y1, z, col, u1, v1);
                        Vert(o, 3, x0, y0, z, col, u0, v0);
                        Vert(o, 4, x1, y1, z, col, u1, v1);
                        Vert(o, 5, x0, y1, z, col, u0, v1);
                    } else {
                        const float dx = a - x0, dy = b - y0;
                        const float sq = (dy * dy) + (dx * dx);
                        const float r = rsqrt(sq);
                        const float sc = ((r * r) * sq + c3) * (r * c5);
                        const float th2 = R<float>(q + offsetof(PrimitiveItem, line_thickness));
                        const float ox = sc * (dx * th2), oy = sc * (dy * th2);
                        Vert(o, 0, x0 - oy, ox + y0, z, col, u0, v0);
                        Vert(o, 1, a - oy, ox + b, z, col, u1, v0);
                        Vert(o, 2, oy + a, b - ox, z, col, u1, v1);
                        Vert(o, 3, x0 - oy, ox + y0, z, col, u0, v0);
                        Vert(o, 4, oy + a, b - ox, z, col, u1, v1);
                        Vert(o, 5, oy + x0, y0 - ox, z, col, u0, v1);
                    }
                }
                prim_quads.fetch_add(n, std::memory_order_relaxed);
                PrimDraw(sh, fd, n * 2, R<u64>(p + offsetof(PrimitiveDrawer, material)), R<u64>(p + offsetof(PrimitiveDrawer, buffers)), start);
                if (sh == nullptr) {
                    SwapRef(slot, 0);
                }
            }
            i = next;
        }
    }
    if (sh == nullptr) {
        W<u64>(fd + offsetof(FrameData, current_view), 0);
        W<u64>(fd + offsetof(FrameData, outer_view), 0);
    }
}
/// The drawer: ours, or the engine's when a section ours does not cover has items (counted). With
/// TLG_SCENE_DRAW_VERIFY=prims the engine's runs for real (its DrawPrimitives calls logged), ours into side buffers, and the rect and
/// vertex bytes, the screen rect and the draw calls are compared.
void PrimsCall(u64 p, u64 fd, u64 cam) {
    prim_runs.fetch_add(1, std::memory_order_relaxed);
    if (!PrimsSupported(p)) {
        prim_engine.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a1_debug_prims", "debug primitive section or custom-font text, engine function");
        CallA(At::CollectPrimitives, p, fd, cam);
        return;
    }
    if (!PrimVerify()) {
        Prims(p, fd, cam, nullptr);
        return;
    }
    const u64 rings = R<u64>(p + offsetof(PrimitiveDrawer, buffers));
    const u64 vr = R<u64>(rings + offsetof(PrimitiveBuffers, vertices)), rr = R<u64>(rings + offsetof(PrimitiveBuffers, rects));
    const u64 vdata = R<u64>(vr + offsetof(VertexBuffer, data)), rdata = R<u64>(rr + offsetof(VertexBuffer, data));
    const u32 vc0 = R<u32>(vr + offsetof(VertexBuffer, vertex_count)), rc0 = R<u32>(rr + offsetof(VertexBuffer, vertex_count));
    std::vector<std::array<u64, 6>> log;
    Core::NativeDraw::SetMatrixCallLog(&log);
    CallA(At::CollectPrimitives, p, fd, cam);
    Core::NativeDraw::SetMatrixCallLog(nullptr);
    const u32 vc1 = R<u32>(vr + offsetof(VertexBuffer, vertex_count)), rc1 = R<u32>(rr + offsetof(VertexBuffer, vertex_count));
    if (R<u64>(vr + offsetof(VertexBuffer, data)) != vdata || R<u64>(rr + offsetof(VertexBuffer, data)) != rdata || vc1 < vc0 || rc1 < rc0) {
        prim_verify_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    PrimShadow sh;
    Prims(p, fd, cam, &sh);
    prim_verify_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 rects = R<u64>(p + offsetof(PrimitiveDrawer, rects.data));
    const u32 vs = R<u32>(vr + offsetof(VertexBuffer, stride)), rs = R<u32>(rr + offsetof(VertexBuffer, stride));
    int kind = -1;
    u64 at = 0;
    if (std::memcmp(sh.header, reinterpret_cast<const void*>(rects), 16) != 0) {
        kind = 0;
    } else if (sh.rects.size() != u64{rc1 - rc0} * rs ||
               std::memcmp(sh.rects.data(), reinterpret_cast<const void*>(rdata + u64{rc0} * rs), sh.rects.size()) != 0) {
        kind = 1;
    } else if (sh.verts.size() != u64{vc1 - vc0} * vs) {
        kind = 2;
        at = sh.verts.size();
    } else if (!sh.verts.empty() && std::memcmp(sh.verts.data(), reinterpret_cast<const void*>(vdata + u64{vc0} * vs), sh.verts.size()) != 0) {
        kind = 2;
        const u8* e = reinterpret_cast<const u8*>(vdata + u64{vc0} * vs);
        while (sh.verts[at] == e[at]) {
            ++at;
        }
    } else if (sh.calls != log) {
        kind = 3;
        at = log.size() * 1000 + sh.calls.size();
    }
    if (kind >= 0) {
        prim_diff_kind[kind].fetch_add(1, std::memory_order_relaxed);
        if (prim_verify_diffs.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Core, "scene_draw verify: prims kind {} at {:#x} (vertex bytes ours {} engine {})", kind, at, sh.verts.size(),
                        u64{vc1 - vc0} * vs);
        }
    }
}
} // namespace

// ===== part 5: the tail driver (1e195a6 .. 1e1bb73) =====
namespace {
/// Everything after the views: the swaying spawners (registry SwaySpawnerClassRecord, kept sorted in the list ActiveWindList under lock ActiveWindListLock), the
/// three ticked registries, the wind receivers near the camera and their motion, the wind field, then the cascades (CollectPrimitives), the
/// shadow setup (ShadowSetup), the frame's job list (PrepareDynamicBuffers) and the scene's added / removed lists; the scene lock is released last.
void SceneTail(u64 fd, u64 scene, u64 main) {
    const Timed timed{Part::Tail};
    const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    LocalArray spawners = NewLocalArray(), ticked = NewLocalArray(), gathered = NewLocalArray();
    CallA(At::WindBegin);
    ReleaseAllAndShrink(Global(At::ActiveWindList));
    if (Collect(R<u64>(Global(At::SwaySpawnerClassRecord)), gathered) != 0) {
        for (u32 i = 0; i < gathered.count; ++i) {
            const u64 o = R<u64>(gathered.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if ((R<u8>(o + offsetof(SceneNode, state_flags)) & 1) == 0 || (R<u8>(o + offsetof(Spawner, spawner_flags)) & 1) != 0) {
                continue;
            }
            AddRef(o);
            ArrayPush8(Global(At::ActiveWindList), o);
            AddRef(o);
            Release(o);
            spawners_stepped.fetch_add(1, std::memory_order_relaxed);
            SpawnerStep(o, dt);
        }
    }
    if (const u32 n = R<u32>(Global(At::ActiveWindListCount)); n != 0) {
        CallA(At::Sort, R<u64>(Global(At::ActiveWindList)), u64{n}, u64{8}, Global(At::CompareWindSources));
    }
    {
        u32 held = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::ActiveWindListLock))).compare_exchange_strong(held, 0u);
    }
    FreeLocalArray(gathered);
    Collect(R<u64>(Global(At::SwaySpawnerClassRecord)), spawners);
    if (const u32 n = Collect(R<u64>(Global(At::SceneTailFirstClassRecord)), ticked); n != 0) {
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(ticked.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if ((R<u8>(o + offsetof(CountedObject, state_bits)) & 2) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::StepWindSource))(o, dt);
            }
        }
    }
    ShrinkToNothing(reinterpret_cast<u64>(&ticked));
    if (Collect(R<u64>(Global(At::SceneTailSecondClassRecord)), ticked) != 0) {
        for (u32 i = 0; i < ticked.count; ++i) {
            const u64 o = R<u64>(ticked.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if ((R<u8>(o + offsetof(CountedObject, state_bits)) & 2) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(o, offsetof(TickedObjectFunctions, step)))(o, reinterpret_cast<u64>(&spawners), dt);
            }
        }
    }
    ShrinkToNothing(reinterpret_cast<u64>(&ticked));
    if (Collect(R<u64>(Global(At::SkinnedClass)), ticked) != 0) {
        for (u32 i = 0; i < ticked.count; ++i) {
            const u64 o = R<u64>(ticked.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if ((R<u8>(o + offsetof(CountedObject, state_bits)) & 2) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::StepSceneObject))(o, dt);
            }
        }
    }
    // the wind receivers within 40 units of the camera (CollectProbes into the list at NearWindReceivers)
    {
        const u64 cam = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)) + offsetof(World, active_camera));
        alignas(16) float box[8];
        for (u32 k = 0; k < 3; ++k) {
            const float c = R<float>(cam + offsetof(SceneNode, position) + 4 * k);
            const float lo = c + -40.0f, hi = c + 40.0f;
            box[k] = lo < hi ? lo : hi;
            box[4 + k] = lo > hi ? lo : hi;
        }
        std::memcpy(&box[3], reinterpret_cast<const void*>(cam + offsetof(SceneNode, position[3])), 4);
        std::memcpy(&box[7], reinterpret_cast<const void*>(cam + offsetof(SceneNode, position[3])), 4);
        CallA(At::CollectProbes, reinterpret_cast<u64>(box), R<u64>(Global(At::NearWindReceivers)));
        W<u32>(Global(At::NearWindReceiversFrame), R<u32>(R<u64>(Global(At::NearWindReceivers)) + offsetof(ActiveObjectList, count)));
    }
    // receiver motion: once per frame (+ 0xb0) the world position (+ 0xa0) and its change (+ 0x60); bit 0x1000 clears + 0x80
    {
        const u32 frame = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number));
        LocalArray recv = NewLocalArray();
        const u32 n = Collect(R<u64>(Global(At::WindReceiverClassRecord)), recv);
        for (u32 i = 0; i < n; ++i) {
            const u64 r = R<u64>(recv.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if (R<u32>(r + offsetof(WindReceiver, enabled)) == 0) {
                continue;
            }
            const u32 rb = R<u32>(r + offsetof(WindReceiver, wind_flags));
            const u64 o = R<u64>(r + offsetof(WindReceiver, node));
            if ((rb & 0x800) != 0 || o == 0) {
                continue;
            }
            if (R<u32>(r + offsetof(WindReceiver, last_frame)) != frame) {
                float w[3];
                WorldPoint(o, r + offsetof(WindReceiver, local_point), w);
                W<float>(r + offsetof(WindReceiver, direction[0]), w[0] - R<float>(r + offsetof(WindReceiver, last_position[0])));
                W<float>(r + offsetof(WindReceiver, direction[1]), w[1] - R<float>(r + offsetof(WindReceiver, last_position[1])));
                W<float>(r + offsetof(WindReceiver, direction[2]), w[2] - R<float>(r + offsetof(WindReceiver, last_position[2])));
                W<u32>(r + offsetof(WindReceiver, direction[3]), 0x3f800000u);
                W<float>(r + offsetof(WindReceiver, last_position[0]), w[0]);
                W<float>(r + offsetof(WindReceiver, last_position[1]), w[1]);
                W<float>(r + offsetof(WindReceiver, last_position[2]), w[2]);
                W<u32>(r + offsetof(WindReceiver, last_position[3]), 0x3f800000u);
                W<u32>(r + offsetof(WindReceiver, last_frame), frame);
            }
            if ((rb & 0x1000) != 0) {
                std::memset(reinterpret_cast<void*>(r + offsetof(WindReceiver, cleared_values)), 0, sizeof(WindReceiver::cleared_values));
            }
        }
        FreeLocalArray(recv);
    }
    if (dt > 0.f) {
        WindField(R<u64>(Global(At::App)));
    }
    FreeLocalArray(ticked);
    FreeLocalArray(spawners);
    PrimsCall(R<u64>(Global(At::CurrentFrame)), fd, R<u64>(main + offsetof(CullView, camera)));
    CallA(At::ShadowSetup, R<u64>(Global(At::CurrentFrame)));
    CallA(At::PrepareDynamicBuffers, fd + offsetof(FrameData, dynamic_buffers));
    for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, added_objects.count)); i < n; ++i) {
        CallA(At::PushAddedObject, fd + offsetof(FrameData, ray_test_groups), R<u64>(R<u64>(scene + offsetof(Scene, added_objects.data)) + 8ull * i));
    }
    for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, removed_objects.count)); i < n; ++i) {
        CallA(At::PushToObjectList, fd + offsetof(FrameData, ray_test_groups), R<u64>(R<u64>(scene + offsetof(Scene, removed_objects.data)) + 8ull * i));
    }
    W<u32>(scene + offsetof(Scene, added_objects.count), 0);
    W<u32>(scene + offsetof(Scene, removed_objects.count), 0);
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(scene)).compare_exchange_strong(held, 0u);
}
} // namespace

namespace {
/// SnapshotToFrameData: under the scene lock (+ 0), the scene's frame state copied into the frame data `fd`: the head
/// block, the skin slots and jobs, one record per view (+ 0x1bb38 chain) with its lights, batches and extra record, the main view chain
/// (+ 0x1bb28) with everything drawn in it, then the tail (spawners, wind, cascades, the frame's lists) that releases the lock.
void SceneSnapshot(u64 scene, u64 fd) {
    body_runs.fetch_add(1, std::memory_order_relaxed);
    SceneLock(scene);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::SnapshotStep))(fd, R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step)));
    std::memcpy(reinterpret_cast<void*>(fd), reinterpret_cast<const void*>(scene + offsetof(Scene, frustums)), sizeof(SharedFrustums));
    W<u64>(fd + offsetof(FrameData, particle_buffers), R<u64>(Global(At::ParticleBufferSource)));
    {
        const u32 k = R<u32>(Global(At::GlobalParticleListIndex));
        W<u32>(fd + offsetof(FrameData, particle_count), R<u32>(Global(At::GlobalParticleCounts) + 4ull * k));
        W<u64>(fd + offsetof(FrameData, particle_groups), R<u64>(Global(At::GlobalParticleLists) + 8ull * k));
    }
    // skin slots: a visible skinned object's 16-byte slot value at its slot index (< 0x800)
    for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.skinned_objects.count)); i < n; ++i) {
        const u64 e = R<u64>(R<u64>(scene + offsetof(Scene, lists.skinned_objects.data)) + 8ull * i);
        const u64 v = R<u64>(e + offsetof(DrawItem, skin_slot_flags));
        if ((v & 6) == 0 || (R<u16>(e + offsetof(DrawItem, draw_flags)) & 0x101) != 0) {
            continue;
        }
        const u64 m = R<u64>(e + offsetof(DrawItem, node));
        if (m == 0 || R<u32>(m + offsetof(SceneNode, shown)) == 0 || static_cast<u32>(v >> 32) > 0x7ff) {
            continue;
        }
        std::memcpy(reinterpret_cast<void*>(fd + offsetof(FrameData, skin_slot_values) + sizeof(Float4) * static_cast<u64>(static_cast<s64>(v) >> 32)),
                    reinterpret_cast<const void*>(e + offsetof(DrawItem, skin_slot_value)), 16);
    }
    // skin jobs (AddSkinJob) for the objects that skin this frame
    for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.skin_job_objects.count)); i < n; ++i) {
        const u64 e = R<u64>(R<u64>(scene + offsetof(Scene, lists.skin_job_objects.data)) + 8ull * i);
        if (R<u32>(e + offsetof(DrawItem, skinned_this_frame)) == 0) {
            continue;
        }
        const u32 flags = R<u32>(e + offsetof(DrawItem, draw_flags));
        bool run = (flags & 0x40000) != 0;
        if (!run && (flags & 0x101) == 0) {
            const u64 m = R<u64>(e + offsetof(DrawItem, node));
            run = m != 0 && R<u32>(m + offsetof(SceneNode, shown)) != 0;
        }
        if (run) {
            CallA(At::AddSkinJob, fd, e, u64{0});
        }
    }
    const u64 main = R<u64>(scene + offsetof(Scene, first_camera_view));
    if (main != 0) {
        W<u32>(main + offsetof(CullView, view_flags), R<u32>(main + offsetof(CullView, view_flags)) | 0x1000);
    }
    if (R<u32>(scene + offsetof(Scene, lists.camera_cut)) != 0) {
        W<u32>(fd + offsetof(FrameData, camera_cut), 1);
        const u64 t = R<u64>(R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)) + offsetof(World, settings)) + offsetof(ViewEnvironment, settings));
        W<u32>(t + offsetof(EnvironmentSettings, change_flags), R<u32>(t + offsetof(EnvironmentSettings, change_flags)) | 4);
    }
    W<u32>(fd + offsetof(FrameData, frame_step), R<u32>(scene + offsetof(Scene, lists.frame_step)));
    // the plain views (+ 0x1bb38 chain)
    SceneBatches::Begin();
    for (u64 p = R<u64>(scene + offsetof(Scene, first_light_view)); p != 0; p = R<u64>(p)) {
        const Timed timed{Part::PlainViews};
        views.fetch_add(1, std::memory_order_relaxed);
        ViewCall(fd, R<u64>(p + offsetof(CullView, render_target)), R<u64>(p + offsetof(CullView, camera)), R<u32>(p + offsetof(CullView, view_flags)) | 4);
        W<u8>(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, kept_shadow_slot), R<u8>(p + offsetof(CullView, kept_shadow_slot)));
        LightCall(R<u64>(fd + offsetof(FrameData, current_view)), R<u64>(R<u64>(p + offsetof(CullView, lights.data))));
        NameSet(R<u64>(fd + offsetof(FrameData, current_view)) + offsetof(RenderView, light_name), R<u32>(R<u64>(R<u64>(p + offsetof(CullView, lights.data))) + offsetof(SceneNode, name)));
        AddBatches(fd, R<u64>(p + offsetof(CullView, draw_lists[0].data)), R<u32>(p + offsetof(CullView, draw_lists[0].count)));
        if (const u64 extra = R<u64>(p + offsetof(CullView, moving_view)); extra != 0) {
            extra_views.fetch_add(1, std::memory_order_relaxed);
            ExtraView(fd, p, extra);
        }
        // (with 0x399a+ instances the engine prints "Cascade%u" names into a local buffer: nothing kept)
        W<u64>(fd + offsetof(FrameData, current_view), 0);
        W<u64>(fd + offsetof(FrameData, outer_view), 0);
    }
    {
        const Timed timed{Part::PlainViews};
        SceneBatches::Flush(fd);
    }
    for (u64 p = main; p != 0; p = R<u64>(p)) {
        const Timed timed{Part::MainViews};
        main_views.fetch_add(1, std::memory_order_relaxed);
        MainView(fd, scene, p, main);
    }
    SceneBatches::End(fd);
    SceneTail(fd, scene, main);
}
} // namespace

u64 PS4_SYSV_ABI SceneDrawBody(u64 scene, u64 fd, u64, u64, u64, u64, u64, u64) {
    SceneSnapshot(scene, fd);
    return 1ull << 63;
}

u32 RefillObjects(u64 fd, u64 view, float f, bool move, std::vector<SavedBlock>& saved) {
    std::scoped_lock lock{object_log_mutex};
    const auto it = object_log.find(fd);
    if (it == object_log.end()) {
        return 0;
    }
    alignas(16) std::array<u8, 0x210> mbuf{};
    const u64 m = reinterpret_cast<u64>(mbuf.data()); // read at m + 0x190 .. + 0x20c
    u32 made = 0;
    for (const ObjectLog& e : it->second) {
        if (e.v != view || e.s == 0) {
            continue;
        }
        SavedBlock b{e.s, {}};
        std::memcpy(b.bytes.data(), reinterpret_cast<const void*>(e.s), sizeof(ObjectValues));
        saved.push_back(b);
        std::memcpy(mbuf.data() + offsetof(SceneNode, world_matrix), e.m.data(), 0x80);
        if (move) { // model = tick + f (tick - previous); its previous = the tick model (what the last frame shown drew)
            float cur[16], prev[16], out[16];
            std::memcpy(cur, e.m.data(), 64);
            std::memcpy(prev, e.m.data() + 64, 64);
            for (int k = 0; k < 16; ++k) {
                out[k] = cur[k] + f * (cur[k] - prev[k]);
            }
            std::memcpy(mbuf.data() + offsetof(SceneNode, world_matrix), out, 64);
            std::memcpy(mbuf.data() + offsetof(SceneNode, previous_world_matrix), cur, 64);
        }
        ObjectConstants(e.s, m, e.v, e.near);
        ++made;
    }
    c_obj_refilled.fetch_add(made, std::memory_order_relaxed);
    c_obj_refill_runs.fetch_add(1, std::memory_order_relaxed);
    return made;
}

void RestoreObjects(std::vector<SavedBlock>& saved) {
    for (auto it = saved.rbegin(); it != saved.rend(); ++it) { // (newest first: a block saved twice gets its oldest bytes back)
        std::memcpy(reinterpret_cast<void*>(it->s), it->bytes.data(), sizeof(ObjectValues));
    }
    saved.clear();
}

std::atomic<u64> frame_waits_napped{0}, frame_naps{0};
/// A task's wait for the render thread's word in the frame data (TLG_WAIT_NAP). The word is written by the game's own render thread, with no hook of ours at the store, so nobody can wake
/// a sleeper, and a nap ends up to half a millisecond late: at full speed that cost 3 % of the pictures. So it only naps while the end is not near: the
/// shortest of the last waits at this place says when that is. At a fixed 30 FPS a wait of 27 ms sleeps nearly all of it; at full speed the waits are short and it stays awake.
struct WaitPlace {
    std::array<u32, 4> last_us{}; ///< (one task at a time)
    u32 at{};
};
constexpr u32 AwakeBefore = 2000; ///< us before the expected end
template <typename Ready>
void NapUntil(WaitPlace& place, Ready&& ready, u32 setting) {
    const auto start = std::chrono::steady_clock::now();
    const auto waited = [&] { return static_cast<u32>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()); };
    const u32 expected = *std::min_element(place.last_us.begin(), place.last_us.end());
    const u32 nap_until = expected > AwakeBefore ? expected - AwakeBefore : 0;
    bool napped = false;
    while (!ready()) {
        if (setting == 1 ? waited() < nap_until : waited() >= setting) { // (another number: awake for so long, then naps to the end; for tests)
            napped = true;
            frame_naps.fetch_add(1, std::memory_order_relaxed);
            VkbVulkan::Nap();
            continue;
        }
        for (u32 i = 0; i < 32; ++i) {
            _mm_pause();
        }
    }
    place.last_us[place.at++ & 3] = waited();
    frame_waits_napped.fetch_add(napped ? 1 : 0, std::memory_order_relaxed);
}
/// 0x01d0afa0, whole (RenderFrameTask): the frame data goes to the render thread, and this task ends when that thread has begun with it (state 2 or more)
u64 PS4_SYSV_ABI FramePost(u64, u64, u64, u64, u64, u64, u64, u64) {
    const u64 app = R<u64>(Global(At::App));
    const u64 fd = R<u64>(app + offsetof(GameApp, frame_data) + 8ull * R<u32>(app + offsetof(GameApp, frame_data_index)));
    W<u32>(fd + offsetof(FrameData, cleared_at_post), 0);
    CallA(At::FrameDataBeforePost, fd);
    std::atomic_ref<s32> state(*reinterpret_cast<s32*>(fd + offsetof(FrameData, state)));
    const auto begun = [&] { return state.load(std::memory_order_acquire) > 1; };
    if (const u32 nap = Core::TestDelay::WaitNap(); nap != 0) {
        static WaitPlace place;
        NapUntil(place, begun, nap);
    } else {
        while (!begun()) { // (the game's loop: no pause)
        }
    }
    return R<u64>(R<u64>(Global(At::FinishReturnValue))); // (what the game's own leaves in the register: its stack guard)
}

u64 PS4_SYSV_ABI SceneDrawTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(At::App));
    const u32 side = 1 - R<u32>(app + offsetof(GameApp, frame_data_index));
    W<u32>(app + offsetof(GameApp, frame_data_index), side);
    const u64 fd = R<u64>(app + offsetof(GameApp, frame_data) + 8ull * side);
    std::atomic_ref<u32> state(*reinterpret_cast<u32*>(fd + offsetof(FrameData, state)));
    if (state.load(std::memory_order_acquire) != 0) {
        const Timed timed{Part::WaitFrame};
        if (const u32 nap = Core::TestDelay::WaitNap(); nap != 0) {
            static WaitPlace place;
            NapUntil(place, [&] { return state.load(std::memory_order_acquire) == 3; }, nap);
        } else {
            while (state.load(std::memory_order_acquire) != 3) {
                _mm_pause();
            }
        }
    }
    state.store(1, std::memory_order_release);
    ObjectLogBegin(fd); // extra frames: this frame data's object blocks are logged again
    Core::NativeRenderScene::SampleObjectListAtSceneDraw(); // decoupling stage 2 census
    Core::NativeRenderScene::PublishObjectIds(side, fd); // decoupling stage 2: this frame's object ids, before the game rebuilds the list
    {
        const Timed timed{Part::Reset};
        CallA(At::SceneDrawTaskBody, fd);
    }
    const u64 scene = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, scene));
    SceneSnapshot(scene, fd);
    Core::TestDelay::XtickPublished(fd); // decoupling stage 2 cross-tick probe: generation fd published
    Core::Device::Markers().FrameDataFilled(fd); // this tick's frame
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "frame_post") {
        return reinterpret_cast<u64>(&FramePost);
    }
    if (n == "scene_draw_task") {
        return reinterpret_cast<u64>(&SceneDrawTask);
    }
    if (n == "scene_draw_body") {
        return reinterpret_cast<u64>(&SceneDrawBody);
    }
    return 0;
}

void SetBatchCheck(bool on) {
    SceneBatches::check.store(on);
}
nlohmann::json Report() {
    nlohmann::json diff_at = nlohmann::json::array();
    for (u32 i = 0; i < 0x1f0 / 4; ++i) {
        if (const u32 n = light_diff_at[i].load(); n != 0) {
            diff_at.push_back({fmt::format("{:x}", i * 4), n});
        }
    }
    nlohmann::json view_diffs = nlohmann::json::array();
    for (u32 i = 0; i < (sizeof(RenderView) + sizeof(FogBlockData)) / 4; ++i) {
        if (const u32 k = view_diff_at[i].load(); k != 0) {
            view_diffs.push_back({i < u32{sizeof(RenderView)} / 4 ? fmt::format("r{:x}", i * 4) : fmt::format("b{:x}", i * 4 - u32{sizeof(RenderView)}), k});
        }
    }
    nlohmann::json split_us;
    {
        static const double per_us = [] { // cycles a microsecond
            const auto t0 = std::chrono::steady_clock::now();
            const u64 c0 = __rdtsc();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2)) {
            }
            return static_cast<double>(__rdtsc() - c0) / (std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
        }();
        for (size_t i = 0; i < split.size(); ++i) {
            split_us[PartNames[i]] = static_cast<double>(split[i].load()) / per_us;
        }
    }
    return {{"frame_waits", {{"napped", frame_waits_napped.load()}, {"naps", frame_naps.load()}}},
            {"shared_out", SceneBatches::Report()}, {"split_us_sum", split_us}, {"batches", {{"runs", batch_runs.load()}, {"heads", batch_heads.load()}, {"render_objects_made", batch_objects.load()},
                         {"constants_ours", constants_ours.load()}, {"constants_engine", constants_engine.load()},
                         {"verify_runs", batch_verify_runs.load()}, {"verify_diffs", batch_verify_diffs.load()},
                         {"diff_kinds", {batch_diff_kind[0].load(), batch_diff_kind[1].load(), batch_diff_kind[2].load(), batch_diff_kind[3].load(), batch_diff_kind[4].load(), batch_diff_kind[5].load()}}}},
            {"prims", {{"runs", prim_runs.load()}, {"engine", prim_engine.load()}, {"quads", prim_quads.load()}, {"verify_runs", prim_verify_runs.load()},
                       {"verify_diffs", prim_verify_diffs.load()}, {"verify_skipped", prim_verify_skipped.load()},
                       {"diff_kinds", {prim_diff_kind[0].load(), prim_diff_kind[1].load(), prim_diff_kind[2].load(), prim_diff_kind[3].load()}}}},
            {"views", {{"runs", view_runs.load()}, {"found", view_found.load()}, {"verify_runs", view_verify_runs.load()},
                       {"verify_diffs", view_verify_diffs.load()}, {"diff_at", view_diffs}}},
            {"lights", {{"runs", light_runs.load()}, {"spots", light_spots.load()}, {"verify_runs", light_verify_runs.load()},
                        {"verify_diffs", light_verify_diffs.load()}, {"diff_at", diff_at}}},
            {"task_runs", task_runs.load()},   {"body_runs", body_runs.load()},     {"views", views.load()},
            {"main_views", main_views.load()}, {"extra_views", extra_views.load()}, {"spawners", spawners_stepped.load()},
            {"wind_sources", wind_sources.load()}};
}

} // namespace Core::NativeSceneDraw
