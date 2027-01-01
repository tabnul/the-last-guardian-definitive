// SPDX-License-Identifier: GPL-2.0-or-later
// See native_post_effects.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include "arico/binding/game_addresses.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/frame_stack.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/game_array.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/light.h"
#include "arico/binding/light_volume.h"
#include "arico/binding/post_targets.h"
#include "arico/binding/render_device.h"
#include "arico/binding/render_targets.h"
#include "arico/binding/render_texture.h"
#include "arico/binding/render_view.h"
#include "arico/binding/shader_tables.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/shadow_view_pass.h"
#include "arico/binding/tile_targets.h"
#include "arico/binding/view_environment.h"
#include "arico/binding/volume_list.h"
#include "arico/diag/switch_reader.h"
#include "platform/native_intrin.h"
#include "arico/diag/trims.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <initializer_list>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <utility>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/diag/native_c_path.h"
#include "arico/diag/native_ctx_trace.h"
#include "arico/binding/game_image.h"
#include "arico/binding/graphics_state.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/object_functions.h"
#include "arico/frame/native_post_effects.h"
#include "arico/frame/native_scene_cull.h"
#include "platform/settings/tlg_settings.h"

namespace Core::NativePostEffects {
using namespace Core::Binding;
namespace {

using NativeGuest::CallA;
using NativeGuest::Global;
using NativeGuest::R;
using NativeGuest::Vcall;
using NativeGuest::W;
u64 Device() {
    return R<u64>(Global(At::RenderDevice));
}
/// The engine's device context interface (Direct3D-11 shaped virtual slots).
struct Context {
    u64 self;
    u64 Slot(u32 offset) const {
        return R<u64>(R<u64>(self) + offset);
    }
    void SetCsConstants(u32 first, u32 count, const u64* buffers) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(Slot(offsetof(ContextFunctions, set_constant_buffers)))(self, first, count, buffers);
    }
    void SetCsShader(u64 shader) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Slot(offsetof(ContextFunctions, set_compute_shader)))(self, shader, 0, 0);
    }
    void SetCsResources(u32 first, u32 count, const u64* views) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(Slot(offsetof(ContextFunctions, set_shader_views)))(self, first, count, views);
    }
    void SetCsUavs(u32 first, u32 count, const u64* views, const u32* initial_counts) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*, const u32*)>(Slot(offsetof(ContextFunctions, set_write_views)))(self, first, count, views, initial_counts);
    }
    void Dispatch(u32 x, u32 y, u32 z) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Slot(offsetof(ContextFunctions, dispatch_with_fence)))(self, x, y, z);
    }
    /// virtual + 0x58: the dispatch whose group counts come from the cull set's list (first argument a 32-bit field of the set).
    void Dispatch58(u32 a, u32 b, u32 c) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Slot(offsetof(ContextFunctions, dispatch)))(self, a, b, c);
    }
    void UpdateSubresource(u64 buffer, u64 source) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Slot(offsetof(ContextFunctions, update_buffer)))(self, buffer, 0, 0, source, 0, 0);
    }
};

std::atomic<u64> cull_calls{0};
std::atomic<u64> sv_calls{0}, sv_points{0}, sv_views{0}, sv_singular{0}, sv_map_failed{0};
std::atomic<u64> svv_calls{0}, svv_views{0}, svv_words_differ{0};

std::atomic<u64> vl_calls{0}, vl_rows{0}, vl_dispatches{0}, vl_added{0}, vl_removed{0}, vlv_calls{0}, vlv_words_differ{0};

/// A 32-bit counted engine object (+ 8, 0xdeadc0de once destroyed): one reference dropped as the engine does.
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + offsetof(CountedObject, references)) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + offsetof(CountedObject, references)));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if (NativeGuest::ThreadDestroys()) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::DeferredDelete))(object); // the engine's deferred delete
    }
}
/// Engine arrays {ptr, u32 count, u32 capacity, u32 allocator id}: allocation and growth by the engine's allocators.
u64 Resize(u64 items, u32 allocator_id, u64 bytes) {
    if (items == 0) {
        const u64 allocator = NativeGuest::AllocatorAt(allocator_id);
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, bytes, 8, 1);
    }
    const u64 allocator = NativeGuest::AllocatorOf(items);
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, items, bytes, 8, 1);
}

/// The volume objects' intrusive lists: next at + 0x238, + 0x240 the address of the slot that points at the object (the head or the previous object's + 0x238).
void ListUnlink(u64 object) {
    const u64 next = R<u64>(object + offsetof(VolumeObject, next)), back = R<u64>(object + offsetof(VolumeObject, back));
    if (next != 0) {
        W<u64>(next + offsetof(VolumeObject, back), back);
    }
    if (back != 0) {
        W<u64>(back, next);
    }
    W<u64>(object + offsetof(VolumeObject, next), 0);
    W<u64>(object + offsetof(VolumeObject, back), 0);
}
void ListPushFront(u64 head, u64 object) {
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + offsetof(VolumeObject, back), object + offsetof(VolumeObject, next));
    }
    W<u64>(object + offsetof(VolumeObject, next), first);
    W<u64>(object + offsetof(VolumeObject, back), head);
    W<u64>(head, object);
}
/// The active array (volume list + 0xb0, count + 0xb8, capacity + 0xbc, allocator + 0xc0) grown as the engine grows it.
void ArrayAppend(u64 list, u64 object) {
    const u32 index = R<u32>(list + offsetof(VolumeList, active.count)), wanted = index + 1;
    W<u32>(list + offsetof(VolumeList, active.count), wanted);
    if (wanted > R<u32>(list + offsetof(VolumeList, active.capacity))) {
        u32 step = (wanted >> 1) + 1;
        step = step >= 0x80000 ? 0x80000 : step;
        const u32 grown = step + wanted;
        const u32 capacity = grown >= 0x1fffffff ? 0x1fffffff : grown;
        W<u32>(list + offsetof(VolumeList, active.capacity), capacity);
        W<u64>(list + offsetof(VolumeList, active.data), Resize(R<u64>(list + offsetof(VolumeList, active.data)), R<u32>(list + offsetof(VolumeList, active.allocator)), static_cast<u64>(capacity) << 3));
    }
    W<u64>(R<u64>(list + offsetof(VolumeList, active.data)) + 8ull * index, object);
}

#pragma clang fp contract(off)
/// The constant row of one active volume (the engine keeps one row: the last active object's): its three axes with, per axis, the
/// negated plane [-(a . (c + e)), -a] and the far distance -(-a . (e - c)), c = (a0 + a1 + a2) * K, e = its position.
void VolumeRow(u64 object, u64 row) {
    const float half = R<float>(Global(At::Number0_5_13));
    const auto f = [object](u64 offset) { return R<float>(object + offset); };
    const float cx = ((f(offsetof(VolumeObject, axes[0][0])) + f(offsetof(VolumeObject, axes[1][0]))) + f(offsetof(VolumeObject, axes[2][0]))) * half, cy = ((f(offsetof(VolumeObject, axes[0][1])) + f(offsetof(VolumeObject, axes[1][1]))) + f(offsetof(VolumeObject, axes[2][1]))) * half, cz = ((f(offsetof(VolumeObject, axes[0][2])) + f(offsetof(VolumeObject, axes[1][2]))) + f(offsetof(VolumeObject, axes[2][2]))) * half;
    const float px = cx + f(offsetof(VolumeObject, position[0])), py = cy + f(offsetof(VolumeObject, position[1])), pz = cz + f(offsetof(VolumeObject, position[2]));
    const float nx = f(offsetof(VolumeObject, position[0])) - cx, ny = f(offsetof(VolumeObject, position[1])) - cy, nz = f(offsetof(VolumeObject, position[2])) - cz;
    for (u32 axis = 0; axis < 3; ++axis) {
        const u64 at = offsetof(VolumeObject, axes) + sizeof(VolumeObject::axes[0]) * axis;
        const float ax = f(at), ay = f(at + sizeof(float)), az = f(at + 2 * sizeof(float));
        const u64 out = row + sizeof(VolumeAxis) * axis;
        W<float>(out + offsetof(VolumeConstants, axes[0].x), ax);
        W<float>(out + offsetof(VolumeConstants, axes[0].y), ay);
        W<float>(out + offsetof(VolumeConstants, axes[0].z), az);
        const float d = (ax * px + ay * py) + az * pz;
        const float plane[4] = {-d, -ax, -ay, -az};
        std::memcpy(reinterpret_cast<void*>(out + offsetof(VolumeConstants, axes[0].near_plane)), plane, sizeof(plane));
        W<float>(out + offsetof(VolumeConstants, axes[0].far_distance), -((nx * plane[1] + ny * plane[2]) + nz * plane[3]));
    }
    W<u32>(row + offsetof(VolumeConstants, shader_word), R<u32>(object + offsetof(VolumeObject, shader_word)));
    W<u64>(row + offsetof(VolumeConstants, zeros[0]), 0);
    W<float>(row + offsetof(VolumeConstants, one), 1.0f);
}
#pragma clang fp contract(on)

bool VerifyOn(const char* what) {
    static const std::string modes = std::string(Core::Diag::Text("TLG_VKB_PE_VERIFY", ""));
    return modes.find(what) != std::string::npos;
}

/// The engine's spin lock of a pass object (32-bit word, 0 free / 1 held).
void Lock(u64 word) {
    auto lock = std::atomic_ref<u32>(*reinterpret_cast<u32*>(word));
    Core::Trims::LockWait wait{Core::Trims::Place::PostEffects};
    for (u32 expected = 0; !lock.compare_exchange_strong(expected, 1); expected = 0) {
        wait.Step();
    }
}
void Unlock(u64 word) {
    u32 expected = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(expected, 0);
}

#pragma clang fp contract(off)
/// One shadow view's 4x4 (the light's matrix holder + 0x110, rows of 4) inverted by cofactors, in the engine's operation order (plain multiply / add, no FMA).
/// out: 16 floats (+ 0x4010 / + 0x4030 of the pass object); false when |det| <= the engine's epsilon (the caller writes the engine's default rows).
bool InvertShadowMatrix(u64 m, float* out, float epsilon) {
    const auto e = [m](u32 r, u32 c) { return R<float>(m + offsetof(ShadowHolder, shadow_matrix) + sizeof(Float4) * r + 4 * c); };
    const float m00 = e(0, 0), m01 = e(0, 1), m02 = e(0, 2), m03 = e(0, 3);
    const float m10 = e(1, 0), m11 = e(1, 1), m12 = e(1, 2), m13 = e(1, 3);
    const float m20 = e(2, 0), m21 = e(2, 1), m22 = e(2, 2), m23 = e(2, 3);
    const float m30 = e(3, 0), m31 = e(3, 1), m32 = e(3, 2), m33 = e(3, 3);
    // 2x2 minors of the right columns (2, 3) ...
    const float r01 = m13 * m02 - m12 * m03, r02 = m23 * m02 - m22 * m03, r03 = m33 * m02 - m32 * m03;
    const float r12 = m23 * m12 - m22 * m13, r13 = m33 * m12 - m32 * m13, r23 = m33 * m22 - m32 * m23;
    // ... and of the left columns (0, 1)
    const float l01 = m11 * m00 - m01 * m10, l02 = m21 * m00 - m20 * m01, l03 = m31 * m00 - m30 * m01;
    const float l12 = m10 * m21 - m20 * m11, l13 = m10 * m31 - m30 * m11, l23 = m20 * m31 - m30 * m21;
    // column 0 / 1 cofactors (unsigned)
    const float p0 = (m11 * r23 - m21 * r13) + m31 * r12, p1 = (m31 * r02 - m21 * r03) + m01 * r23;
    const float p2 = (m31 * r01 - m11 * r03) + m01 * r13, p3 = (m21 * r01 - m11 * r02) + m01 * r12;
    const float even = p2 * m20 + p0 * m00, odd = p3 * m30 + p1 * m10;
    const float det = even - odd;
    const float abs_det = 0.0f < det ? det : odd - even;
    if (!(abs_det > epsilon)) {
        return false;
    }
    const float q0 = (m10 * r23 - m20 * r13) + m30 * r12, q1 = (m00 * r23 - m20 * r03) + m30 * r02;
    const float q2 = (m00 * r13 - m10 * r03) + m30 * r01, q3 = (m00 * r12 - m10 * r02) + m20 * r01;
    // columns 2 / 3 from the left minors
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
#pragma clang fp contract(on)

/// The shadow views' rows of the pass object (+ 0x4010 + 0x40 k matrices, + 0x4110 + 0x10 k size words), from the device's shadow view table.
template <class Sink>
void ShadowViewRows(Sink&& sink) {
    const u64 device = Device();
    const float epsilon = R<float>(Global(At::Number1EMinus05_17));
    for (u32 i = 0; i < R<u32>(device + offsetof(Binding::RenderDevice, shadowed_light_count)); ++i) {
        const u32 id = R<u32>(device + offsetof(Binding::RenderDevice, shadowed_light_ids) + 4ull * i);
        const u64 light = R<u64>(device + offsetof(Binding::RenderDevice, shadowed_lights) + sizeof(ShadowedLight) * id);
        const u32 slot = R<u32>(device + offsetof(Binding::RenderDevice, shadowed_lights[0].atlas_slot) + sizeof(Binding::ShadowedLight) * id);
        const u64 holder = R<u64>(light + offsetof(RenderView, lights.data));
        float matrix[16];
        const bool regular = InvertShadowMatrix(holder, matrix, epsilon);
        if (!regular) {
            std::memcpy(matrix, reinterpret_cast<const void*>(Global(At::ShadowMatrixHead)), sizeof(Float4) * 2);
            std::memcpy(matrix + 8, reinterpret_cast<const void*>(Global(At::ShadowMatrixTail)), sizeof(Float4) * 2);
        }
        const float size = static_cast<float>(Core::NativeSceneCull::ShadowFilterSize(R<u32>(device + offsetof(Binding::RenderDevice, small_targets[1].shadow_map_size))));
        const u32 words[4] = {std::bit_cast<u32>(size), std::bit_cast<u32>(R<float>(Global(At::Number1_22)) / size), R<u32>(holder + offsetof(LightVolume, shader_word)), R<u32>(holder + offsetof(LightVolume, lod_value))};
        sink(slot, matrix, words, regular);
    }
}

} // namespace

namespace {
/// The arguments of the engine call being checked (TLG_VKB_PE_VERIFY trace modes): kept from its call hook to its end hook.
thread_local std::array<u64, 8> traced_args{};

void TileLightCullBody(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64 frame);
} // namespace

u64 PS4_SYSV_ABI TileLightCull(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64, u64 caller_rsp) {
    const u64 frame = R<u64>(caller_rsp); // the 7th argument: the frame's view constants
    if (VerifyOn("tc")) {
        traced_args = {cull, ctx_object, in0, in1, in2, view, frame, 0};
        NativeCtxTrace::BeginEngine(ctx_object);
        return 0;
    }
    TileLightCullBody(cull, ctx_object, in0, in1, in2, view, frame);
    cull_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI TileLightCullEnd(GuestHooks::MidContext*) {
    if (NativeCtxTrace::Active()) {
        const auto a = traced_args;
        NativeCtxTrace::Finish("tile_cull", [&] { TileLightCullBody(a[0], a[1], a[2], a[3], a[4], a[5], a[6]); });
    }
    return 0;
}

namespace {
void TileLightCullBody(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64 frame) {
    const u64 device = Device();
    const Context ctx{ctx_object};
    const u64 tiles = R<u64>(cull); // tile counts x / y (two 32-bit words)
    // the cull constants at + 0xa0: the 4 rows at frame + 0x00 (projection), the first three columns of the 4x4 at frame + 0x80 (as rows), the depth range of the
    // object at frame + 0x298, tile counts, the device's screen size words, the view's two words
    std::memcpy(reinterpret_cast<void*>(cull + offsetof(TileBuffers, projection)), reinterpret_cast<const void*>(frame), 0x40);
    for (u32 column = 0; column < 3; ++column) {
        for (u32 row = 0; row < 4; ++row) {
            W<u32>(cull + offsetof(TileBuffers, other_projection_columns) + sizeof(Float4) * column + 4 * row, R<u32>(frame + offsetof(RenderView, projection) + sizeof(Float4) * row + 4 * column));
        }
    }
    const u64 range = R<u64>(frame + offsetof(RenderView, camera));
    W<u64>(cull + offsetof(TileBuffers, near_plane), R<u64>(range + offsetof(ViewCamera, near_plane)));
    W<u32>(cull + offsetof(TileBuffers, depth_words[0]), R<u32>(range + offsetof(ViewCamera, depth_words[0])));
    W<u32>(cull + offsetof(TileBuffers, depth_words[1]), R<u32>(range + offsetof(ViewCamera, depth_words[1])));
    W<u64>(cull + offsetof(TileBuffers, tiles[0]), tiles);
    W<u64>(cull + offsetof(TileBuffers, grid[0]), R<u64>(cull + offsetof(TileBuffers, grid_width)));
    W<u64>(cull + offsetof(TileBuffers, screen_size_words[0]), R<u64>(device + offsetof(Binding::RenderDevice, scene_constants.light_count)));
    W<u64>(cull + offsetof(TileBuffers, screen_size_words[1]), R<u64>(device + offsetof(Binding::RenderDevice, scene_constants.tiles_x)));
    W<u32>(cull + offsetof(TileBuffers, view_words[0]), R<u32>(view + offsetof(GraphicsView, kind)));
    W<u32>(cull + offsetof(TileBuffers, view_words[1]), R<u32>(view + offsetof(GraphicsView, format)));
    W<u32>(cull + offsetof(TileBuffers, zeros[0]), 0);
    W<u32>(cull + offsetof(TileBuffers, zeros[1]), 0);
    const u64 constants = R<u64>(cull + offsetof(TileBuffers, constant_buffer));
    ctx.UpdateSubresource(constants, cull + offsetof(TileBuffers, projection));
    ctx.SetCsConstants(0, 1, &constants);
    const u64 shared[4] = {R<u64>(device + offsetof(Binding::RenderDevice, other_light_buffer_view)), R<u64>(device + offsetof(Binding::RenderDevice, light_buffer_view)), R<u64>(device + offsetof(Binding::RenderDevice, item_buffer_views[0])), R<u64>(device + offsetof(Binding::RenderDevice, item_buffer_views[1]))};
    {
        const u64 uavs[3] = {R<u64>(cull + offsetof(TileBuffers, tile_word_write_view)), R<u64>(cull + offsetof(TileBuffers, grid_write_view)), R<u64>(cull + offsetof(TileBuffers, counter_write_view))};
        ctx.SetCsUavs(0, 3, uavs, nullptr);
        const u64 inputs[7] = {in0, in1, in2, shared[0], shared[1], shared[2], shared[3]};
        ctx.SetCsResources(0, 7, inputs);
        ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[41].shader))); // clear
        ctx.Dispatch(1, 1, 1);
        ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[42].shader))); // per tile
        ctx.Dispatch(static_cast<u32>(tiles), static_cast<u32>(tiles >> 32), 1);
    }
    {
        const u64 uavs[3] = {R<u64>(cull + offsetof(TileBuffers, light_index_write_view)), R<u64>(cull + offsetof(TileBuffers, list_write_views[0])), R<u64>(cull + offsetof(TileBuffers, list_write_views[1]))};
        ctx.SetCsUavs(0, 3, uavs, nullptr);
        const u64 inputs[8] = {in0, in1, in2, shared[0], shared[1], shared[2], shared[3], R<u64>(cull + offsetof(TileBuffers, tile_word_view))};
        ctx.SetCsResources(0, 8, inputs);
        ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[43].shader))); // list pass
        ctx.Dispatch58(R<u32>(cull + offsetof(TileBuffers, dispatch_groups)), static_cast<u32>(tiles >> 32), 1);
    }
    const u64 none[8] = {};
    ctx.SetCsUavs(0, 6, none, nullptr);
    ctx.SetCsResources(0, 8, none);
    ctx.SetCsShader(0);
}
} // namespace

u64 PS4_SYSV_ABI ShadowViewPass(u64 pass, u64 ctx_object, u64 frame, u64 view, u64 scene, u64, u64, u64) {
    if (VerifyOn("sv")) {
        return 0;
    }
    const Context ctx{ctx_object};
    const u64 device = Device();
    Lock(pass + offsetof(ShadowViewPassState, lock));
    const u32 points = R<u32>(pass + offsetof(ShadowViewPassState, point_count));
    if (points != 0) {
        u64 mapped[2] = {}; // the engine's mapped record is 16 bytes (pointer, row pitch, depth pitch)
        using Map = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64*);
        const s32 mapped_ok = reinterpret_cast<Map>(ctx.Slot(offsetof(ContextFunctions, map_for_writing)))(ctx_object, R<u64>(pass + offsetof(ShadowViewPassState, point_buffer)), 0, 4, 0, points << 4, mapped);
        if (mapped_ok >= 0) {
            std::memcpy(reinterpret_cast<void*>(mapped[0]), reinterpret_cast<const void*>(frame + offsetof(FrameData, skin_slot_values)), sizeof(Float4) * points);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(ctx.Slot(offsetof(ContextFunctions, unmap)))(ctx_object, R<u64>(pass + offsetof(ShadowViewPassState, point_buffer)), 0);
        } else {
            sv_map_failed.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 k = 0; k < 4; ++k) {
            W<u32>(pass + offsetof(ShadowViewPassState, point_counts) + 4 * k, points);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64)>(Global(At::BindEnvironmentTextures))(device, ctx_object, 1, scene); // the environment textures, compute stage
        {
            const u64 target_set = R<u64>(view + offsetof(TileTargets, tile_buffers));
            const u64 inputs[7] = {R<u64>(R<u64>(R<u64>(view + offsetof(TileTargets, target_sets[4])) + offsetof(Binding::TargetSet, textures[0])) + offsetof(RenderTexture, shader_view)), R<u64>(device + offsetof(Binding::RenderDevice, light_buffer_view)), R<u64>(device + offsetof(Binding::RenderDevice, other_light_buffer_view)), R<u64>(target_set + offsetof(TileBuffers, light_index_view)),
                                   R<u64>(device + offsetof(Binding::RenderDevice, caster_lists[0].view)), R<u64>(device + offsetof(Binding::RenderDevice, item_buffer_views[0])), R<u64>(target_set + offsetof(TileBuffers, list_views[0]))};
            ctx.SetCsResources(0x20, 7, inputs);
        }
        ShadowViewRows([&](u32 slot, const float* matrix, const u32* words, bool regular) {
            std::memcpy(reinterpret_cast<void*>(pass + offsetof(ShadowViewPassState, matrices) + sizeof(Matrix4) * slot), matrix, sizeof(Matrix4));
            std::memcpy(reinterpret_cast<void*>(pass + offsetof(ShadowViewPassState, shadow_sizes) + sizeof(Float4) * slot), words, sizeof(Float4));
            sv_views.fetch_add(1, std::memory_order_relaxed);
            if (!regular) {
                sv_singular.fetch_add(1, std::memory_order_relaxed);
            }
        });
        W<u64>(pass + offsetof(ShadowViewPassState, target_size), R<u64>(R<u64>(R<u64>(scene + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, scene_target)) + offsetof(SceneTarget, width))); // the scene target size
        W<u64>(pass + offsetof(ShadowViewPassState, zeros), 0);
        const u64 constants = R<u64>(pass + offsetof(ShadowViewPassState, constant_buffer));
        ctx.UpdateSubresource(constants, pass + offsetof(ShadowViewPassState, matrices));
        ctx.SetCsConstants(0xb, 1, &constants);
        const u64 inputs[6] = {R<u64>(device + offsetof(Binding::RenderDevice, cascade_shadow_view)), R<u64>(device + offsetof(Binding::RenderDevice, shadow_views[0])), R<u64>(device + offsetof(Binding::RenderDevice, shadow_views[1])), R<u64>(device + offsetof(Binding::RenderDevice, shadow_views[2])), R<u64>(device + offsetof(Binding::RenderDevice, shadow_views[3])),
                               R<u64>(pass + offsetof(ShadowViewPassState, point_view))};
        ctx.SetCsResources(100, 6, inputs);
        ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[11].shader)));
        u64 uav = R<u64>(pass + offsetof(ShadowViewPassState, result_write_view));
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.Dispatch((points + 0x3f) >> 6, 1, 1);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(ctx.Slot(offsetof(ContextFunctions, after_last_dispatch)))(ctx_object);
        uav = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        sv_points.fetch_add(points, std::memory_order_relaxed);
    }
    Unlock(pass + offsetof(ShadowViewPassState, lock));
    sv_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI ShadowViewVerify(GuestHooks::MidContext* c) {
    // the engine's pass after its shadow view loop: r13 = the pass object
    if (!VerifyOn("sv")) {
        return 0;
    }
    const u64 pass = c->r13;
    ShadowViewRows([&](u32 slot, const float* matrix, const u32* words, bool) {
        for (u32 k = 0; k < 16; ++k) {
            if (std::bit_cast<u32>(matrix[k]) != R<u32>(pass + offsetof(ShadowViewPassState, matrices) + sizeof(Matrix4) * slot + 4 * k)) {
                svv_words_differ.fetch_add(1, std::memory_order_relaxed);
            }
        }
        for (u32 k = 0; k < 4; ++k) {
            if (words[k] != R<u32>(pass + offsetof(ShadowViewPassState, shadow_sizes) + sizeof(Float4) * slot + 4 * k)) {
                svv_words_differ.fetch_add(1, std::memory_order_relaxed);
            }
        }
        svv_views.fetch_add(1, std::memory_order_relaxed);
    });
    svv_calls.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

u64 PS4_SYSV_ABI VolumeListPass(u64 ctx_object, u64 scene, u64, u64, u64, u64, u64, u64) {
    if (VerifyOn("vl")) {
        return 0;
    }
    const u64 list = R<u64>(Global(At::LightVolumeList));
    vl_calls.fetch_add(1, std::memory_order_relaxed);
    if (list == 0 || R<u64>(list + offsetof(VolumeList, constant_buffer)) == 0) {
        return 1;
    }
    const float parameter = R<float>(R<u64>(R<u64>(scene + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, settings)) + offsetof(EnvironmentSettings, volume_list_parameter));
    Lock(list + offsetof(VolumeList, active.lock)); // the array's lock (released below)
    // objects queued for removal (+ 0xa0): the last reference dropped, others back to the active list
    for (u64 object = R<u64>(list + offsetof(VolumeList, removed_objects)); object != 0;) {
        const u64 next = R<u64>(object + offsetof(VolumeObject, next));
        ListUnlink(object);
        if (R<u32>(object + offsetof(VolumeObject, references)) == 1) {
            ReleaseRef32(object);
        } else {
            ListPushFront(list + offsetof(VolumeList, active_objects), object);
            ArrayAppend(list, object);
        }
        object = next;
    }
    Lock(list + offsetof(VolumeList, new_objects_lock));
    // new objects (+ 0x98): ones nobody else holds go to the free list, others are made active
    for (u64 object = R<u64>(list + offsetof(VolumeList, new_objects)); object != 0;) {
        const u64 next = R<u64>(object + offsetof(VolumeObject, next));
        ListUnlink(object);
        if (R<u32>(object + offsetof(VolumeObject, references)) == 1) {
            ListPushFront(list + offsetof(VolumeList, removed_objects), object);
        } else {
            ListPushFront(list + offsetof(VolumeList, active_objects), object);
            ArrayAppend(list, object);
            vl_added.fetch_add(1, std::memory_order_relaxed);
        }
        object = next;
    }
    Unlock(list + offsetof(VolumeList, new_objects_lock));
    // active objects nobody else holds any more: to the free list, out of the array (swap with the last)
    u32 end = R<u32>(list + offsetof(VolumeList, active.count));
    for (u32 i = 0; i < end; ++i) {
        const u64 object = R<u64>(R<u64>(list + offsetof(VolumeList, active.data)) + 8ull * static_cast<s32>(i));
        if (R<u32>(object + offsetof(VolumeObject, references)) != 1) {
            continue;
        }
        ListUnlink(object);
        ListPushFront(list + offsetof(VolumeList, removed_objects), object);
        const u32 count = R<u32>(list + offsetof(VolumeList, active.count));
        if (i < count - 1) {
            W<u64>(R<u64>(list + offsetof(VolumeList, active.data)) + 8ull * i, R<u64>(R<u64>(list + offsetof(VolumeList, active.data)) + 8ull * (count - 1)));
        }
        W<u32>(list + offsetof(VolumeList, active.count), R<u32>(list + offsetof(VolumeList, active.count)) - 1);
        --end;
        --i;
        vl_removed.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(list + offsetof(VolumeList, active_count), R<u32>(list + offsetof(VolumeList, active.count)));
    Unlock(list + offsetof(VolumeList, active.lock));
    const float before = R<float>(list + offsetof(VolumeList, last_parameter));
    const bool changed = parameter < before || parameter > before; // the engine's ucomiss / jne: NaN counts as equal
    if (!changed && R<u64>(list + offsetof(VolumeList, active_objects)) == 0 && R<u8>(scene + offsetof(RenderView, cascade_count)) == 0) {
        return 1;
    }
    W<float>(list + offsetof(VolumeList, last_parameter), parameter);
    for (u64 object = R<u64>(list + offsetof(VolumeList, active_objects)); object != 0; object = R<u64>(object + offsetof(VolumeObject, next))) {
        if ((R<u8>(object + offsetof(VolumeObject, state_bits)) & 1) != 0 && (R<u8>(object + offsetof(VolumeObject, left_out_bits)) & 0x10) == 0) {
            VolumeRow(object, list + offsetof(VolumeList, constants));
            vl_rows.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const Context ctx{ctx_object};
    const u64 device = Device();
    ctx.UpdateSubresource(R<u64>(list + offsetof(VolumeList, constant_buffer)), list + offsetof(VolumeList, constants));
    u64 constants = R<u64>(list + offsetof(VolumeList, constant_buffer)), uav = R<u64>(R<u64>(list + offsetof(VolumeList, texture)) + offsetof(GpuTexture, write_view)), input = R<u64>(device + offsetof(Binding::RenderDevice, cascade_shadow_view));
    ctx.SetCsConstants(10, 1, &constants);
    ctx.SetCsUavs(0, 1, &uav, nullptr);
    ctx.SetCsResources(0, 1, &input);
    ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[10].shader)));
    ctx.Dispatch58(1, R<u32>(list + offsetof(VolumeList, dispatch_height)), 1);
    constants = uav = input = 0;
    ctx.SetCsConstants(10, 1, &constants);
    ctx.SetCsUavs(0, 1, &uav, nullptr);
    ctx.SetCsResources(0, 1, &input);
    vl_dispatches.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI VolumeListVerify(GuestHooks::MidContext* c) {
    // the engine's pass before its UpdateSubresource: r8 = the volume list; our row from the same active list
    if (!VerifyOn("vl")) {
        return 0;
    }
    const u64 list = c->r8;
    u8 row[sizeof(VolumeConstants)];
    std::memcpy(row, reinterpret_cast<const void*>(list + offsetof(VolumeList, constants)), sizeof(row));
    for (u64 object = R<u64>(list + offsetof(VolumeList, active_objects)); object != 0; object = R<u64>(object + offsetof(VolumeObject, next))) {
        if ((R<u8>(object + offsetof(VolumeObject, state_bits)) & 1) != 0 && (R<u8>(object + offsetof(VolumeObject, left_out_bits)) & 0x10) == 0) {
            VolumeRow(object, reinterpret_cast<u64>(row));
        }
    }
    for (u32 k = 0; k < sizeof(row); k += 4) {
        if (std::memcmp(row + k, reinterpret_cast<const void*>(list + offsetof(VolumeList, constants) + k), 4) != 0) {
            vlv_words_differ.fetch_add(1, std::memory_order_relaxed);
        }
    }
    vlv_calls.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

namespace {
std::atomic<u64> pf_calls{0}, pf_engine_variant{0}, pf_skipped{0}, pf_mode[4]{}, pf_exposure{0}, pf_bloom{0}, pf_lens{0};

/// A 64-bit counted engine object (+ 8): its two size words (+ 0x180 / + 0x184) read under one held reference, as the engine reads them.
std::pair<u32, u32> HeldSize(u64 object) {
    std::atomic_ref<s64> refs(*reinterpret_cast<s64*>(object + offsetof(GraphicsTexture, references)));
    refs.fetch_add(1);
    const std::pair<u32, u32> size{R<u32>(object + offsetof(GraphicsTexture, width)), R<u32>(object + offsetof(GraphicsTexture, height))};
    if (refs.fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(object, offsetof(ObjectFunctions, destroy)))(object);
    }
    return size;
}
u64 GpuTextureView(u64 device, u64 texture) {
    const u64 holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(At::RenderDataOf))(device, texture);
    return holder != 0 ? R<u64>(holder + offsetof(GpuTexture, shader_view)) : 0;
}
u32 DivUp8(u32 v) {
    return (v >> 3) + ((v & 7) != 0 ? 1 : 0);
}

/// The post filter's final shader variant: the key from the frame's filter flags and the mode, the device's variant list for the mode (+ 0x18b0 + 0x38 m).
/// Returns the shader, or 0 when the variant is not built yet (the engine's function builds it).
u64 PostVariantShader(u64 device, u32 flags, u32 mode) {
    u32 f = mode == 3 ? flags : (flags | 0x200);
    if (mode == 0) {
        f &= ~0x10u;
    }
    const u32 low = ((f * 2) & 0x40) | ((f * 2) & 0x20) | (f & 0xb);
    const u32 high = (f >> 2) & 0x10;
    u32 key = ((f >> 1) & 0x380) | ((f & 0x80) != 0 ? low + high + 4 : low + high);
    switch (mode) {
    case 0:
        key &= 0x3f0;
        break;
    case 1:
        key &= 0x287;
        break;
    case 2:
        key &= 0x28e;
        break;
    case 3:
        key &= 0x2a0;
        break;
    default:
        break;
    }
    const u64 table = device + offsetof(Binding::RenderDevice, post_shader_variants) + sizeof(ShaderVariantList) * mode;
    for (u32 i = 0; i < R<u32>(table + offsetof(ShaderVariantList, entries.count)); ++i) {
        const u64 entry = R<u64>(R<u64>(table) + 8ull * static_cast<s32>(i));
        if (R<u32>(entry + offsetof(ShaderEntry, key)) == key) {
            return R<u32>(entry + offsetof(ShaderEntry, use_default)) == 0 ? R<u64>(entry + offsetof(ShaderEntry, shader)) : R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders) + sizeof(ShaderSlot) * R<u32>(device + offsetof(Binding::RenderDevice, post_shader_variants[0].default_shader) + sizeof(ShaderVariantList) * mode));
        }
    }
    return 0;
}

struct PostInputs {
    u64 set, env;
    u32 flags;
    u64 a, b;
};
/// The post filter's inputs: the view's tile cull set, the environment, the filter flags; false when post filtering is off (no first / second target).
bool PostFilterInputs(u64 device, u64 view, u32 second, PostInputs& in) {
    in.set = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(At::DefaultEnvTexture))(device, R<u64>(view + offsetof(RenderView, output)));
    in.env = R<u64>(R<u64>(view + (second != 0 ? offsetof(RenderView, environment) : offsetof(RenderView, previous_environment))) + offsetof(ViewEnvironment, settings));
    in.flags = R<u32>(in.set + offsetof(TileTargets, filter_flags));
    if (in.flags == 0) {
        in.flags = R<u32>(in.env + offsetof(EnvironmentSettings, filter_flags));
    }
    if (R<u8>(device + offsetof(Binding::RenderDevice, hdr_output)) != 0) {
        in.flags |= 0x400;
    }
    in.a = R<u64>(device + offsetof(Binding::RenderDevice, lit_export_view));
    if (in.a == 0) {
        return false;
    }
    in.b = R<u64>(R<u64>(R<u64>(device + (second != 0 ? offsetof(Binding::RenderDevice, scene_depth) : offsetof(Binding::RenderDevice, depth_copy))) + offsetof(DepthTarget, texture)) + offsetof(GpuTexture, shader_view));
    return in.b != 0;
}

void PostFilterBody(u64 out, u64 device, u64 ctx_object, u64 view, u32 mode, u32 second, u64 shader) {
    const Context ctx{ctx_object};
    std::memset(reinterpret_cast<void*>(out), 0, sizeof(PostFilterFences));
    PostInputs in{};
    if (!PostFilterInputs(device, view, second, in)) {
        return;
    }
    const auto fence = [&] { return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(ctx.Slot(offsetof(ContextFunctions, signal_label)))(ctx_object); };
    const auto limits = [&](u32 value) {
        if (reinterpret_cast<u8(PS4_SYSV_ABI*)(u64)>(ctx.Slot(offsetof(ContextFunctions, keeps_compute_limit)))(ctx_object) == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(ctx.Slot(offsetof(ContextFunctions, set_compute_limit)))(ctx_object, value, 0, 0);
        }
    };
    const auto samplers = [&](u32 first, u32 count, const u64* items) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(ctx.Slot(offsetof(ContextFunctions, set_samplers)))(ctx_object, first, count, items);
    };
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::JitterTable))(device + offsetof(Binding::RenderDevice, frame_constants), ctx_object, view, second); // environment constants
    const u64 post = R<u64>(in.set + offsetof(TileTargets, post));
    const u64 target = R<u64>(post + offsetof(PostTargets, post_targets[2].write_view));
    // the scene inputs: [exposure, scene colour, environment A, environment B] and [first, second target]
    u64 scene[4] = {0, R<u64>(R<u64>(R<u64>(R<u64>(in.set + offsetof(TileTargets, occlusion_history)) + offsetof(OcclusionHistory, targets)) + offsetof(Binding::TargetSet, textures[1])) + offsetof(RenderTexture, shader_view)), GpuTextureView(device, R<u64>(in.env + offsetof(EnvironmentSettings, blend_textures[0]))),
                    GpuTextureView(device, R<u64>(in.env + offsetof(EnvironmentSettings, blend_textures[1])))};
    if ((in.flags & 0x20) != 0 && R<u32>(in.env + offsetof(EnvironmentSettings, exposure_source)) == 1) {
        u32 index = R<u32>(device + offsetof(Binding::RenderDevice, velocity_index));
        if ((R<u8>(in.env + offsetof(EnvironmentSettings, change_flags)) & 2) != 0) {
            index ^= 1;
        }
        scene[0] = R<u64>(R<u64>(device + offsetof(Binding::RenderDevice, velocity_targets) + 8ull * index) + offsetof(GpuTexture, shader_view));
    }
    u64 targets[2] = {in.a, in.b};
    const u64 none[8] = {};
    const u64 shared_constants[10] = {R<u64>(device + offsetof(Binding::RenderDevice, frame_constant_buffer)), R<u64>(device + offsetof(Binding::RenderDevice, object_constant_buffer)), R<u64>(device + offsetof(Binding::RenderDevice, colour_constant_buffer)), 0, R<u64>(device + offsetof(Binding::RenderDevice, light_mask_buffer)),
                                      R<u64>(device + offsetof(Binding::RenderDevice, cascade_constant_buffer)), R<u64>(device + offsetof(Binding::RenderDevice, scene_constant_buffer)), R<u64>(device + offsetof(Binding::RenderDevice, sky_constant_buffer)), R<u64>(device + offsetof(Binding::RenderDevice, screen_constant_buffer)),
                                      R<u64>(device + offsetof(Binding::RenderDevice, decal_constant_buffer))};
    if (mode == 0) {
        // the luminance histogram
        u64 uav = R<u64>(post + offsetof(PostTargets, exposure.write_view)), input = in.a;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.SetCsResources(0, 1, &input);
        ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[50].shader)));
        ctx.Dispatch(0x10, 0x10, 1);
        uav = input = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.SetCsResources(0, 1, &input);
        pf_exposure.fetch_add(1, std::memory_order_relaxed);
        if ((in.flags & 0x10) != 0) {
            // the bloom chain: a pass over the scene, then per level down and up
            limits(0x5a);
            u64 colour = R<u64>(device + offsetof(Binding::RenderDevice, lighting_view));
            if (colour == 0) {
                colour = R<u64>(device + offsetof(Binding::RenderDevice, lit_export_view));
            }
            const u32 wide = R<u32>(in.env + offsetof(EnvironmentSettings, extra_bloom_level));
            const u64 constants[2] = {R<u64>(post + offsetof(PostTargets, bloom_level_buffer)), R<u64>(post + offsetof(PostTargets, bloom_constant_buffer))};
            ctx.SetCsConstants(0, 2, constants);
            const u64 sampler = R<u64>(device + offsetof(Binding::RenderDevice, bloom_sampler));
            samplers(0, 1, &sampler);
            const u64 size = R<u64>(post + offsetof(PostTargets, bloom_chains[0].width));
            std::memcpy(reinterpret_cast<void*>(post + offsetof(PostTargets, bloom_constants)), reinterpret_cast<const void*>(device + offsetof(Binding::RenderDevice, bloom_values)), 0x10);
            ctx.UpdateSubresource(R<u64>(post + offsetof(PostTargets, bloom_constant_buffer)), post + offsetof(PostTargets, bloom_constants));
            W<u8>(Global(At::BloomIsWide), wide != 0 ? 1 : 0);
            W<u64>(post + offsetof(PostTargets, bloom_level_width), size);
            W<u64>(post + offsetof(PostTargets, bloom_level), 0);
            ctx.UpdateSubresource(R<u64>(post + offsetof(PostTargets, bloom_level_buffer)), post + offsetof(PostTargets, bloom_level_width));
            {
                const u64 alternative = R<u64>(device + offsetof(Binding::RenderDevice, scene_copy_view));
                const u64 inputs[5] = {colour, 0, R<u64>(R<u64>(R<u64>(in.set) + offsetof(Binding::TargetSet, textures[3])) + offsetof(RenderTexture, shader_view)), R<u64>(device + offsetof(Binding::RenderDevice, shared_input_view)), alternative != 0 ? alternative : colour};
                ctx.SetCsResources(0, 5, inputs);
                u64 uavs[5];
                std::memcpy(uavs, reinterpret_cast<const void*>(post + offsetof(PostTargets, bloom_chains[0].level_write_views)), sizeof(uavs));
                ctx.SetCsUavs(0, 5, uavs, nullptr);
            }
            const u32 variant = (R<u8>(Global(At::BloomIsWide)) & 1) != 0 ? 0x31 : (R<u8>(device + offsetof(Binding::RenderDevice, hdr_output)) != 0 ? 0x2f : 0x2e);
            ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders) + sizeof(ShaderSlot) * variant));
            const u32 w0 = static_cast<u32>(size), h0 = static_cast<u32>(size >> 32);
            ctx.Dispatch((w0 >> 4) + ((w0 & 0xe) != 0 ? 1 : 0), (h0 >> 4) + ((h0 & 0xe) != 0 ? 1 : 0), 1);
            ctx.SetCsResources(0, 5, none);
            ctx.SetCsUavs(0, 5, none, nullptr);
            const u32 levels = (wide != 0 ? 1 : 0) + 4;
            const u64 base = post + offsetof(PostTargets, bloom_chains[3].level_write_views) + 8ull * (levels - 1);
            for (u32 count = levels, step = 0; count != 0; --count, ++step) {
                const u32 level = count - 1;
                const u32 w = w0 >> level, h = h0 >> level;
                W<u32>(post + offsetof(PostTargets, bloom_level_width), w);
                W<u32>(post + offsetof(PostTargets, bloom_level_height), h);
                W<u32>(post + offsetof(PostTargets, bloom_level), level);
                W<u32>(post + offsetof(PostTargets, bloom_levels_left), count);
                ctx.UpdateSubresource(R<u64>(post + offsetof(PostTargets, bloom_level_buffer)), post + offsetof(PostTargets, bloom_level_width));
                const u64 at = base - 8ull * step;
                const u32 gx = DivUp8(w), gy = DivUp8(h);
                u64 uav = 0;
                if (step != 0) {
                    uav = R<u64>(at);
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs[2] = {R<u64>(post + offsetof(PostTargets, bloom_chains[0].shader_view)), R<u64>(post + offsetof(PostTargets, bloom_chains[1].shader_view))};
                    ctx.SetCsResources(0, 2, inputs);
                    ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[48].shader)));
                    ctx.Dispatch(gx, gy, 1);
                    uav = 0;
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    ctx.SetCsResources(0, 2, none);
                    uav = R<u64>(at - sizeof(BloomChain));
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs2[2] = {R<u64>(post + offsetof(PostTargets, bloom_chains[3].shader_view)), 0};
                    ctx.SetCsResources(0, 2, inputs2);
                } else {
                    uav = R<u64>(at - sizeof(BloomChain));
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs[2] = {R<u64>(post + offsetof(PostTargets, bloom_chains[0].shader_view)), 0};
                    ctx.SetCsResources(0, 2, inputs);
                }
                ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[44].shader)));
                ctx.Dispatch(gx, gy, 1);
                uav = 0;
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                ctx.SetCsResources(0, 2, none);
                uav = R<u64>(at - 2 * sizeof(BloomChain));
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                const u64 inputs3[2] = {R<u64>(post + offsetof(PostTargets, bloom_chains[2].shader_view)), 0};
                ctx.SetCsResources(0, 2, inputs3);
                ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[45].shader)));
                ctx.Dispatch(gx, gy, 1);
                uav = 0;
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                ctx.SetCsResources(0, 2, none);
            }
            W<u64>(out, fence());
            pf_bloom.fetch_add(1, std::memory_order_relaxed);
        }
        if ((in.flags & 0x20) != 0) {
            // two passes at the target's size (exposure-dependent)
            const auto [w, h] = HeldSize(R<u64>(target + offsetof(GraphicsView, texture)));
            ctx.SetCsConstants(0, 10, shared_constants);
            limits(0);
            u64 inputs[8] = {targets[0], targets[1], 0, R<u64>(post + offsetof(PostTargets, bloom_chains[1].shader_view)), 0, scene[1], scene[2], scene[3]};
            u64 uav = R<u64>(post + offsetof(PostTargets, post_targets[3].write_view));
            ctx.SetCsUavs(0, 1, &uav, nullptr);
            ctx.SetCsResources(0, 8, inputs);
            ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[34].shader)));
            ctx.Dispatch((w + 7) >> 3, (h + 7) >> 3, 1);
            inputs[0] = R<u64>(post + offsetof(PostTargets, post_targets[3].shader_view));
            inputs[1] = in.b;
            uav = R<u64>(post + offsetof(PostTargets, post_targets[4].write_view));
            ctx.SetCsUavs(0, 1, &uav, nullptr);
            ctx.SetCsResources(0, 8, inputs);
            ctx.SetCsShader(R<u64>(device + offsetof(Binding::RenderDevice, compute_shaders[35].shader)));
            ctx.Dispatch((w + 7) >> 3, (h + 7) >> 3, 1);
            targets[0] = R<u64>(post + offsetof(PostTargets, post_targets[4].shader_view));
            W<u64>(out + offsetof(PostFilterFences, lens), fence());
            pf_lens.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // the final filter into the target
    const auto [w, h] = HeldSize(R<u64>(target + offsetof(GraphicsView, texture)));
    limits(0x5a);
    ctx.SetCsConstants(0, 10, shared_constants);
    limits(0x90);
    {
        u64 uav = target;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        const u64 inputs[8] = {targets[0], targets[1], 0, R<u64>(post + offsetof(PostTargets, bloom_chains[1].shader_view)), scene[0], scene[1], scene[2], scene[3]};
        ctx.SetCsResources(0, 8, inputs);
    }
    ctx.SetCsShader(shader);
    ctx.Dispatch(mode == 3 ? (w + 0xf) >> 4 : (w + 7) >> 3, (h + 7) >> 3, 1);
    {
        u64 uav = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(ctx.Slot(offsetof(ContextFunctions, after_last_dispatch)))(ctx_object);
    limits(0);
    W<u64>(out + offsetof(PostFilterFences, last), fence());
    if (second == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(At::JitterTable))(device + offsetof(Binding::RenderDevice, frame_constants), ctx_object, view, 1);
    }
    if (mode < 4) {
        pf_mode[mode].fetch_add(1, std::memory_order_relaxed);
    }
}

/// The final variant's shader for these arguments, or 0 when the engine must run (not built yet, or post filtering off).
u64 PostFilterShader(u64 device, u64 view, u32 mode, u32 second, bool& off) {
    PostInputs in{};
    off = !PostFilterInputs(device, view, second, in);
    return off ? 0 : PostVariantShader(device, in.flags, mode);
}
} // namespace

u64 PS4_SYSV_ABI PostFilterDriver(u64 out, u64 device, u64 ctx_object, u64 view, u64 mode, u64 second, u64, u64) {
    bool off = false;
    const u64 shader = PostFilterShader(device, view, static_cast<u32>(mode), static_cast<u32>(second), off);
    if (VerifyOn("pf")) {
        traced_args = {out, device, ctx_object, view, mode, second, shader, 0};
        NativeCtxTrace::BeginEngine(ctx_object);
        return 0;
    }
    if (off) {
        std::memset(reinterpret_cast<void*>(out), 0, sizeof(PostFilterFences));
        pf_skipped.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    if (shader == 0) {
        pf_engine_variant.fetch_add(1, std::memory_order_relaxed); // the variant is built by the engine's function
        return 0;
    }
    PostFilterBody(out, device, ctx_object, view, static_cast<u32>(mode), static_cast<u32>(second), shader);
    pf_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI PostFilterEnd(GuestHooks::MidContext*) {
    if (NativeCtxTrace::Active()) {
        const auto a = traced_args;
        NativeCtxTrace::Finish("post_filter", [&] {
            if (a[6] != 0) { // variants built on this call are not compared
                u64 scratch[3];
                PostFilterBody(reinterpret_cast<u64>(scratch), a[1], a[2], a[3], static_cast<u32>(a[4]), static_cast<u32>(a[5]), a[6]);
            }
        });
    }
    return 0;
}

namespace {
std::atomic<u64> lv_calls{0}, lv_volumes{0}, lv_skipped{0}, lv_shadowed{0}, lvv_runs{0}, lvv_same{0}, lvv_differ{0};
std::string lvv_first;
std::mutex lvv_mutex;

/// The engine context's state a DrawAuto reads (its value fields; the dirty bytes are left out: the backend clears them at each draw).
struct DrawSnapshot {
    u32 count = 0, start = 0;
    std::vector<u8> state;
    bool operator==(const DrawSnapshot& o) const {
        return count == o.count && start == o.start && state == o.state;
    }
};
DrawSnapshot TakeSnapshot(u64 device, u64 ctx, u32 count, u32 start) {
    static constexpr std::pair<u32, u32> regions[] = {
        {offsetof(GraphicsContext, index_format), offsetof(GraphicsContext, vertex_buffers[1])},
        {offsetof(GraphicsContext, vertex_strides[0]), offsetof(GraphicsContext, vertex_strides[1])},
        {offsetof(GraphicsContext, vertex_offsets[0]), offsetof(GraphicsContext, vertex_offsets[1])},
        {offsetof(GraphicsContext, vertex_constant_buffers[10]), offsetof(GraphicsContext, vertex_constant_buffers[11])},
        {offsetof(GraphicsContext, pixel_constant_buffers[10]), offsetof(GraphicsContext, pixel_constant_buffers[11])},
        {offsetof(GraphicsContext, pixel_shader_views[0]), offsetof(GraphicsContext, pixel_shader_views[12])},
        {offsetof(GraphicsContext, topology), offsetof(GraphicsContext, target_count)},
        {offsetof(GraphicsContext, target_count), offsetof(GraphicsContext, targets_changed)},
        {offsetof(GraphicsContext, depth_view), offsetof(GraphicsContext, depth_view_changed)},
        {offsetof(GraphicsContext, viewport_count), offsetof(GraphicsContext, viewports[1])},
        {offsetof(GraphicsContext, pixel_shader), offsetof(GraphicsContext, changed_shaders)},
        {offsetof(GraphicsContext, rasterizer_state), offsetof(GraphicsContext, rasterizer_state) + sizeof(u64)},
        {offsetof(GraphicsContext, depth_stencil_state), offsetof(GraphicsContext, depth_stencil_changed)},
        {offsetof(GraphicsContext, blend_state), offsetof(GraphicsContext, blend_changed)},
    };
    DrawSnapshot s;
    s.count = count;
    s.start = start;
    for (const auto& [from, to] : regions) {
        s.state.insert(s.state.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    s.state.insert(s.state.end(), reinterpret_cast<const u8*>(device + offsetof(Binding::RenderDevice, light_volume_projector)), reinterpret_cast<const u8*>(device + offsetof(Binding::RenderDevice, light_volume_buffer)));
    return s;
}
thread_local std::vector<DrawSnapshot>* lv_engine_snaps = nullptr;
thread_local std::vector<DrawSnapshot>* lv_our_snaps = nullptr; // set: our dry run (draws are recorded, not made)

/// A 64-bit counted object put into an engine context slot (the engine's own reference dance), its dirty bit raised.
void SetCounted(u64 slot, u64 object, u64 dirty, u8 bit) {
    const u64 old = R<u64>(slot);
    if (old == object) {
        return;
    }
    if (old != 0) {
        if (std::atomic_ref<s64>(*reinterpret_cast<s64*>(old + offsetof(GraphicsObject, references))).fetch_sub(1) == 1) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(old, offsetof(ObjectFunctions, destroy)))(old);
        }
    }
    W<u64>(slot, object);
    if (object != 0) {
        std::atomic_ref<s64>(*reinterpret_cast<s64*>(object + offsetof(GraphicsObject, references))).fetch_add(1);
    }
    W<u8>(dirty, R<u8>(dirty) | bit);
}
/// A light texture's GPU view (the engine takes and drops a reference around the lookup).
u64 LightTextureView(u64 device, u64 texture) {
    if (texture != 0 && R<u32>(texture + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(texture + offsetof(CountedObject, references))).fetch_add(1);
        if (R<u32>(texture + offsetof(CountedObject, references)) != 0xdeadc0deu) {
            ReleaseRef32(texture);
        }
    }
    return GpuTextureView(device, texture);
}

void DrawLightVolumesBody(u64 device, u64 gbuffer, u64 targets, u64 depth, u64 view, u64 depth_view, u32 eye) {
    const u64 list = view + offsetof(RenderView, light_volumes) + sizeof(GameArray) * eye;
    if (R<u32>(list + offsetof(GameArray, count)) == 0) {
        return;
    }
    const auto ctx = [device] { return R<u64>(device + offsetof(Binding::RenderDevice, context)); };
    const auto draw = [&](u32 count, u32 start) {
        if (lv_our_snaps != nullptr) {
            lv_our_snaps->push_back(TakeSnapshot(device, ctx(), count, start));
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(ctx(), count, start);
        }
    };
    const auto output_state = [&](u64 depth_target) {
        const u64 c = ctx();
        std::memset(reinterpret_cast<void*>(c + offsetof(GraphicsContext, target_count)), 0, TargetListSize);
        W<u8>(c + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(c + offsetof(GraphicsContext, depth_view), depth_target);
        W<u8>(c + offsetof(GraphicsContext, depth_view_changed), 1);
    };
    const auto pipeline_state = [&](u64 blend, u64 stencil, u32 stencil_ref, u64 vertex_shader, u32 topology) {
        u64 c = ctx();
        if (R<u64>(c + offsetof(GraphicsContext, rasterizer_state)) != R<u64>(device + offsetof(Binding::RenderDevice, rasterizer_states[1]))) {
            W<u64>(c + offsetof(GraphicsContext, rasterizer_state), R<u64>(device + offsetof(Binding::RenderDevice, rasterizer_states[1])));
            W<u8>(c + offsetof(GraphicsContext, rasterizer_changed), 1);
        }
        c = ctx();
        W<u64>(c + offsetof(GraphicsContext, blend_state), blend);
        std::memcpy(reinterpret_cast<void*>(c + offsetof(GraphicsContext, blend_factors)), reinterpret_cast<const void*>(Global(At::LightVolumeClearColour)), 0x10);
        W<u32>(c + offsetof(GraphicsContext, sample_mask), 0xffffffffu);
        W<u8>(c + offsetof(GraphicsContext, blend_changed), 1);
        c = ctx();
        W<u64>(c + offsetof(GraphicsContext, depth_stencil_state), stencil);
        W<u32>(c + offsetof(GraphicsContext, stencil_reference), stencil_ref);
        W<u8>(c + offsetof(GraphicsContext, depth_stencil_changed), 1);
        c = ctx();
        W<u64>(c + offsetof(GraphicsContext, vertex_buffers[0]), vertex_shader);
        W<u32>(c + offsetof(GraphicsContext, vertex_strides[0]), 0x10);
        W<u32>(c + offsetof(GraphicsContext, vertex_offsets[0]), 0);
        W<u64>(ctx() + offsetof(GraphicsContext, vertex_layout), R<u64>(device + offsetof(Binding::RenderDevice, vertex_layouts[0])));
        c = ctx();
        if (R<u32>(c + offsetof(GraphicsContext, topology)) != topology) {
            W<u32>(c + offsetof(GraphicsContext, topology), topology);
            W<u8>(c + offsetof(GraphicsContext, changed_bits), R<u8>(c + offsetof(GraphicsContext, changed_bits)) | 1);
        }
    };
    std::memset(reinterpret_cast<void*>(ctx() + offsetof(GraphicsContext, pixel_shader_views)), 0, 0x400);
    output_state(0);
    // the stack block the engine keeps per volume (LightVolumeStack from shared_words on): the shadow weights, the pixel inputs 7..9, the light object's two outputs
    alignas(16) u8 frame[sizeof(LightVolumeStack) - offsetof(LightVolumeStack, shared_words)] = {};
    const auto at = [&frame](u32 sp) { return reinterpret_cast<u64>(frame) + (sp - u32{offsetof(LightVolumeStack, shared_words)}); };
    const u64 g0 = R<u64>(gbuffer);
    const u64 inputs[5] = {R<u64>(R<u64>(g0 + offsetof(Binding::TargetSet, textures[0])) + offsetof(RenderTexture, shader_view)), R<u64>(R<u64>(g0 + offsetof(Binding::TargetSet, textures[1])) + offsetof(RenderTexture, shader_view)), R<u64>(R<u64>(g0 + offsetof(Binding::TargetSet, textures[2])) + offsetof(RenderTexture, shader_view)), R<u64>(R<u64>(g0 + offsetof(Binding::TargetSet, textures[3])) + offsetof(RenderTexture, shader_view)),
                           R<u64>(R<u64>(R<u64>(gbuffer + offsetof(TileTargets, target_sets[4])) + offsetof(Binding::TargetSet, textures[0])) + offsetof(RenderTexture, shader_view))};
    {
        const u64 c = ctx(), constants = R<u64>(device + offsetof(Binding::RenderDevice, light_volume_buffer));
        W<u64>(c + offsetof(GraphicsContext, vertex_constant_buffers[10]), constants);
        W<u64>(c + offsetof(GraphicsContext, pixel_constant_buffers[10]), constants);
    }
    const u32 first_vertex = R<u32>(device + offsetof(Binding::RenderDevice, volume_first_vertex) + 4ull * eye);
    const u64 global = Device();
    for (u32 v = 0; v < R<u32>(list + offsetof(GameArray, count)); ++v) {
        const u64 element = R<u64>(list) + sizeof(LightVolume) * static_cast<s32>(v);
        const u64 light = R<u64>(element + offsetof(LightVolume, light));
        std::memset(reinterpret_cast<void*>(at(offsetof(LightVolumeStack, view_output))), 0, sizeof(LightVolumeStack) - offsetof(LightVolumeStack, view_output));
        if (R<u64>(element + offsetof(LightVolume, projector_object)) != 0) {
            const u64 object = R<u64>(element + offsetof(LightVolume, projector_object));
            W<u64>(at(offsetof(LightVolumeStack, shared_words[0])), at(offsetof(LightVolumeStack, shader_output)));
            W<u64>(at(offsetof(LightVolumeStack, shared_words[1])), at(offsetof(LightVolumeStack, view_output)));
            if (reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u32, u32)>(Vcall(object, offsetof(ProjectorFunctions, get_outputs)))(object, at(offsetof(LightVolumeStack, shared_words[0])), 0, 1) < 0) {
                lv_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        // the volume's constants (render device + 0x3650 .. + 0x377f)
        const u64 projector = R<u64>(light + offsetof(Light, shadow_source));
        if (projector != 0) {
            std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_projector)), reinterpret_cast<const void*>(projector + offsetof(LightProjector, matrix)), 0x40);
        } else {
            const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_projector)), identity, sizeof(identity));
        }
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_vectors)), reinterpret_cast<const void*>(element + offsetof(LightVolume, light_matrix[0xc])), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_vectors[1])), reinterpret_cast<const void*>(element + offsetof(LightVolume, shader_value)), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_vectors[2])), reinterpret_cast<const void*>(element + offsetof(LightVolume, direction)), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_vectors[3])), reinterpret_cast<const void*>(element + offsetof(LightVolume, cone_cosine)), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_vectors[4])), reinterpret_cast<const void*>(element + offsetof(LightVolume, faded_colour)), 0x10);
        std::memset(reinterpret_cast<void*>(at(offsetof(LightVolumeStack, shared_words))), 0, 0x10);
        u32 shadowed = 0, slot = 0;
        if ((R<u8>(element) & 2) != 0) {
            for (u32 i = 0; i < R<u32>(global + offsetof(Binding::RenderDevice, shadowed_light_count)); ++i) {
                const u64 shadow_light = R<u64>(global + offsetof(Binding::RenderDevice, shadowed_lights) + sizeof(ShadowedLight) * R<u32>(global + offsetof(Binding::RenderDevice, shadowed_light_ids) + 4ull * i));
                if (light == R<u64>(R<u64>(shadow_light + offsetof(RenderView, lights.data)) + offsetof(ShadowHolder, light))) {
                    if (i <= 0x1f) {
                        W<float>(at(offsetof(LightVolumeStack, shared_words)) + 4ull * i, 1.0f); // past the 4 weights the engine writes on into its next stack slots
                        shadowed = 1;
                        slot = i;
                    }
                    break;
                }
            }
        }
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_shadow_weights)), reinterpret_cast<const void*>(at(offsetof(LightVolumeStack, shared_words))), 0x10);
        W<u32>(device + offsetof(Binding::RenderDevice, light_volume_shadowed), shadowed);
        W<u32>(device + offsetof(Binding::RenderDevice, light_volume_zero), 0);
        W<u32>(device + offsetof(Binding::RenderDevice, light_volume_shadow_slot), slot);
        W<u32>(device + offsetof(Binding::RenderDevice, light_volume_zero_after_slot), 0);
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_rows)), reinterpret_cast<const void*>(light + offsetof(Light, shader_rows)), sizeof(Binding::RenderDevice::light_volume_rows));
        W<u32>(device + offsetof(Binding::RenderDevice, light_volume_words[0]), R<u32>(light + offsetof(Light, shader_words[0])));
        W<u32>(device + offsetof(Binding::RenderDevice, light_volume_words[1]), R<u32>(light + offsetof(Light, shader_words[1])));
        W<u32>(device + offsetof(Binding::RenderDevice, light_volume_words[2]), R<u32>(light + offsetof(Light, shader_words[2])));
        W<u32>(device + offsetof(Binding::RenderDevice, light_volume_zero_after_words), 0);
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_fourth_row)), reinterpret_cast<const void*>(light + offsetof(Light, shader_rows[3])), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_fifth_row)), reinterpret_cast<const void*>(light + offsetof(Light, shader_rows[4])), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + offsetof(Binding::RenderDevice, light_volume_object_output)), reinterpret_cast<const void*>(at(offsetof(LightVolumeStack, shader_output))), sizeof(Binding::RenderDevice::light_volume_object_output));
        Context{ctx()}.UpdateSubresource(R<u64>(device + offsetof(Binding::RenderDevice, light_volume_buffer)), device + offsetof(Binding::RenderDevice, light_volume_projector));
        // pass 1: the volume into the stencil (no colour), 36 vertices of the device's volume vertex range
        {
            const u64 c = ctx();
            W<u32>(c + offsetof(GraphicsContext, viewport_count), 1);
            W<u32>(c + offsetof(GraphicsContext, viewports[0].x), 0);
            W<u32>(c + offsetof(GraphicsContext, viewports[0].y), 0);
            W<float>(c + offsetof(GraphicsContext, viewports[0].width), static_cast<float>(R<u32>(targets + offsetof(Binding::TargetSet, width))));
            W<float>(c + offsetof(GraphicsContext, viewports[0].height), static_cast<float>(R<u32>(targets + offsetof(Binding::TargetSet, height))));
            W<u32>(c + offsetof(GraphicsContext, viewports[0].min_depth), 0);
            W<float>(c + offsetof(GraphicsContext, viewports[0].max_depth), 1.0f);
            W<u8>(c + offsetof(GraphicsContext, viewports_changed), 1);
        }
        output_state(depth);
        pipeline_state(R<u64>(device + offsetof(Binding::RenderDevice, blend_states[7])), R<u64>(device + offsetof(Binding::RenderDevice, depth_stencil_states[12])), 0, R<u64>(device + offsetof(Binding::RenderDevice, light_volume_vertices)), 4);
        SetCounted(ctx() + offsetof(GraphicsContext, vertex_shader), R<u64>(device + offsetof(Binding::RenderDevice, vertex_shaders[VertexShader::light_volume].shader)), ctx() + offsetof(GraphicsContext, changed_shaders), 1);
        {
            const u64 c = ctx(), pixel = R<u64>(c + offsetof(GraphicsContext, pixel_shader));
            if (pixel != 0) {
                if (std::atomic_ref<s64>(*reinterpret_cast<s64*>(pixel + offsetof(GraphicsObject, references))).fetch_sub(1) == 1) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(pixel, offsetof(ObjectFunctions, destroy)))(pixel);
                }
                W<u64>(c + offsetof(GraphicsContext, pixel_shader), 0);
                W<u8>(c + offsetof(GraphicsContext, changed_shaders), R<u8>(c + offsetof(GraphicsContext, changed_shaders)) | 2);
            }
        }
        draw(0x24, first_vertex + 0x24 * v);
        // pass 2: the lit pixels (a fullscreen quad against the stencil)
        {
            const u64 c = ctx();
            W<u32>(c + offsetof(GraphicsContext, target_count), 1);
            W<u64>(c + offsetof(GraphicsContext, target_views[0]), R<u64>(targets + offsetof(Binding::TargetSet, target_views[0])));
            std::memset(reinterpret_cast<void*>(c + offsetof(GraphicsContext, target_views[1])), 0, sizeof(u64) * 7);
            W<u8>(c + offsetof(GraphicsContext, targets_changed), 1);
            W<u64>(c + offsetof(GraphicsContext, depth_view), depth);
            W<u8>(c + offsetof(GraphicsContext, depth_view_changed), 1);
        }
        {
            const u64 c = ctx();
            W<u64>(c + offsetof(GraphicsContext, pixel_shader_views[0]), depth_view);
            std::memcpy(reinterpret_cast<void*>(c + offsetof(GraphicsContext, pixel_shader_views[1])), inputs, sizeof(inputs));
            W<u64>(c + offsetof(GraphicsContext, pixel_shader_views[8]), R<u64>(at(offsetof(LightVolumeStack, pixel_inputs[2]))));
            std::memcpy(reinterpret_cast<void*>(c + offsetof(GraphicsContext, pixel_shader_views[6])), reinterpret_cast<const void*>(at(offsetof(LightVolumeStack, pixel_inputs))), 0x10);
        }
        pipeline_state(R<u64>(device + offsetof(Binding::RenderDevice, blend_states[5])), R<u64>(device + offsetof(Binding::RenderDevice, depth_stencil_states[13])), 1, R<u64>(device + offsetof(Binding::RenderDevice, quad_vertex_buffer)), 5);
        const u32 flags = R<u32>(element);
        u32 variant = 0x3a;
        if ((flags & 0x1000) == 0) {
            const u32 shadow_bit = (flags >> 7) & 2;
            if (eye == 1) {
                variant = (flags & 0x80) != 0 ? (shadow_bit | 0x3d) : ((flags & 0x40) != 0 ? (shadow_bit | 0x3c) : 0x3b);
            } else {
                variant = (flags & 0x80) != 0 ? (shadow_bit + 0x37) : ((flags & 0x40) != 0 ? (shadow_bit + 0x36) : 0x35);
            }
        }
        SetCounted(ctx() + offsetof(GraphicsContext, vertex_shader), R<u64>(device + offsetof(Binding::RenderDevice, vertex_shaders[VertexShader::light_volume_quad].shader)), ctx() + offsetof(GraphicsContext, changed_shaders), 1);
        SetCounted(ctx() + offsetof(GraphicsContext, pixel_shader), R<u64>(device + offsetof(Binding::RenderDevice, pixel_shaders) + sizeof(ShaderSlot) * variant), ctx() + offsetof(GraphicsContext, changed_shaders), 2);
        // the light's textures (+ 0x378, then + 0x380 [1..3])
        const u32 count = R<u32>(light + offsetof(Light, texture_count));
        u64 textures[4] = {};
        for (u32 k = 0; k < 4 && k < count; ++k) {
            u64 texture = 0;
            if (k == 0) {
                texture = R<u64>(light + offsetof(Light, first_texture));
            } else if (R<s32>(light + offsetof(Light, texture_count)) > static_cast<s32>(k)) {
                texture = R<u64>(R<u64>(light + offsetof(Light, textures)) + 8ull * k);
            }
            textures[k] = LightTextureView(device, texture);
        }
        {
            const u64 c = ctx();
            std::memcpy(reinterpret_cast<void*>(c + offsetof(GraphicsContext, pixel_shader_views[6])), textures, sizeof(textures));
            std::memcpy(reinterpret_cast<void*>(c + offsetof(GraphicsContext, pixel_shader_views[10])), reinterpret_cast<const void*>(at(offsetof(LightVolumeStack, view_output[1]))), 0x10);
        }
        draw(4, 0);
        std::memset(reinterpret_cast<void*>(ctx() + offsetof(GraphicsContext, pixel_shader_views)), 0, 0x400);
        lv_volumes.fetch_add(1, std::memory_order_relaxed);
        if (shadowed != 0) {
            lv_shadowed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    {
        const u64 c = ctx();
        std::memset(reinterpret_cast<void*>(c + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(u64) * 9);
    }
}
} // namespace

u64 PS4_SYSV_ABI DrawLightVolumes(u64 device, u64 gbuffer, u64 targets, u64 depth, u64 view, u64 depth_view, u64, u64 caller_rsp) {
    const u32 eye = R<u32>(caller_rsp);
    if (VerifyOn("lv")) {
        traced_args = {device, gbuffer, targets, depth, view, depth_view, eye, 0};
        lv_engine_snaps = new std::vector<DrawSnapshot>;
        NativeCtxTrace::BeginEngine(R<u64>(device + offsetof(Binding::RenderDevice, context)));
        return 0;
    }
    DrawLightVolumesBody(device, gbuffer, targets, depth, view, depth_view, eye);
    lv_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI DrawLightVolumesSnap1(GuestHooks::MidContext* c) {
    // the engine's first DrawAuto of a volume: r13 = the context, r15d = the volume, [sp + 0x80] = the first vertex
    if (lv_engine_snaps != nullptr) {
        lv_engine_snaps->push_back(TakeSnapshot(c->r12, c->r13, 0x24, R<u32>(c->rsp + offsetof(LightVolumeStack, first_vertex)) + 0x24 * static_cast<u32>(c->r15)));
    }
    return 0;
}
u64 PS4_SYSV_ABI DrawLightVolumesSnap2(GuestHooks::MidContext* c) {
    // the engine's second DrawAuto: r12 = the render device
    if (lv_engine_snaps != nullptr) {
        lv_engine_snaps->push_back(TakeSnapshot(c->r12, R<u64>(c->r12 + offsetof(Binding::RenderDevice, context)), 4, 0));
    }
    return 0;
}
u64 PS4_SYSV_ABI DrawLightVolumesEnd(GuestHooks::MidContext*) {
    if (lv_engine_snaps == nullptr) {
        return 0;
    }
    std::vector<DrawSnapshot> ours;
    lv_our_snaps = &ours;
    const auto a = traced_args;
    NativeCtxTrace::Finish("light_volumes", [&] { DrawLightVolumesBody(a[0], a[1], a[2], a[3], a[4], a[5], static_cast<u32>(a[6])); });
    lv_our_snaps = nullptr;
    const bool same = ours == *lv_engine_snaps;
    {
        std::lock_guard lock{lvv_mutex};
        if (!same && lvv_first.empty()) {
            std::string s = "draws engine " + std::to_string(lv_engine_snaps->size()) + " / ours " + std::to_string(ours.size());
            for (size_t k = 0; k < std::min(ours.size(), lv_engine_snaps->size()); ++k) {
                const auto& e = (*lv_engine_snaps)[k];
                const auto& o = ours[k];
                if (!(e == o)) {
                    s += "; draw " + std::to_string(k) + " count " + std::to_string(e.count) + "/" + std::to_string(o.count) + " start " + std::to_string(e.start) + "/" +
                         std::to_string(o.start);
                    for (size_t b = 0; b < std::min(e.state.size(), o.state.size()); ++b) {
                        if (e.state[b] != o.state[b]) {
                            s += " state byte " + std::to_string(b);
                            break;
                        }
                    }
                    break;
                }
            }
            lvv_first = s;
        }
    }
    lvv_runs.fetch_add(1, std::memory_order_relaxed);
    (same ? lvv_same : lvv_differ).fetch_add(1, std::memory_order_relaxed);
    delete lv_engine_snaps;
    lv_engine_snaps = nullptr;
    return 0;
}

namespace {

// Engine render API descriptors. Texture creation and view publication stay on the
// existing API so the Vulkan backend sees the same resource and lifetime events.
struct SetupTextureDesc {
    u32 width;
    u32 height;
    u32 mip_levels;
    u32 array_size;
    u32 format;
    u32 sample_count;
    u32 sample_quality;
    u32 usage;
    u32 bind_flags;
    u32 cpu_access;
    u32 misc_flags;
};
static_assert(sizeof(SetupTextureDesc) == 0x2c);
constexpr u32 Texture2DView = 4;
constexpr u32 PostProcessBindings = 0xa8;
constexpr u32 BloomBindings = 0x88;
constexpr u32 BloomMipLevels = 5;
constexpr u64 SetupHandled = 1ull << 63;

struct SetupCounters {
    std::atomic<u64> calls{0};
    std::atomic<u64> textures{0};
    std::atomic<u64> srvs{0};
    std::atomic<u64> uavs{0};
    std::atomic<u64> rtvs{0};
    std::atomic<u64> failures{0};
};
SetupCounters post_setup, bloom_setup;

struct SetupInput {
    std::mutex mutex;
    u64 calls = 0;
    u32 width = 0;
    u32 height = 0;
    u32 option = 0;

    void Observe(u32 new_width, u32 new_height, u32 new_option) {
        std::lock_guard lock{mutex};
        width = new_width;
        height = new_height;
        option = new_option;
        ++calls;
    }

    nlohmann::json Report(std::string_view option_name = {}) {
        std::lock_guard lock{mutex};
        nlohmann::json report = {{"calls", calls}, {"width", width}, {"height", height}};
        if (!option_name.empty()) {
            report[std::string{option_name}] = option;
        }
        return report;
    }
};
SetupInput post_input, bloom_input, smaa_input, tile_setup_input;

bool RecordSetupResult(s32 result, u64 slot, std::atomic<u64>& count, SetupCounters& stats, std::string_view part,
                       std::string_view resource) {
    if (result >= 0 && R<u64>(slot) != 0) {
        count.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    stats.failures.fetch_add(1, std::memory_order_relaxed);
    LOG_ERROR(Core, "A10 {}: failed to create {} (result {:#x})", part, resource, static_cast<u32>(result));
    return false;
}

bool CreateSetupTexture(u64 slot, const SetupTextureDesc& desc, SetupCounters& stats, std::string_view part) {
    const u64 js_device = R<u64>(Device() + offsetof(Binding::RenderDevice, graphics_device));
    using Create = s32(PS4_SYSV_ABI*)(u64, const SetupTextureDesc*, u64, u64);
    const s32 result = reinterpret_cast<Create>(Global(At::CreateTexture2D))(js_device, &desc, 0, slot);
    return RecordSetupResult(result, slot, stats.textures, stats, part, "texture");
}

void CreateSetupView(u64 entry, u64 texture, const u32* desc, u64 slot, std::atomic<u64>& count, SetupCounters& stats,
                     std::string_view part, std::string_view resource) {
    using Create = s32(PS4_SYSV_ABI*)(u64, const u32*, u64);
    const s32 result = reinterpret_cast<Create>(Global(entry))(texture, desc, slot);
    RecordSetupResult(result, slot, count, stats, part, resource);
}

void CreateSetupSrv(u64 texture, u32 format, u32 mip_levels, u64 slot, SetupCounters& stats, std::string_view part) {
    const std::array<u32, 6> desc{format, Texture2DView, 0, mip_levels, 0, 0};
    CreateSetupView(At::CreateShaderView, texture, desc.data(), slot, stats.srvs, stats, part, "SRV");
}

void CreateSetupUav(u64 texture, u32 format, u32 mip, u64 slot, SetupCounters& stats, std::string_view part) {
    const std::array<u32, 5> desc{format, Texture2DView, mip, 0, 0};
    CreateSetupView(At::CreateOutputView, texture, desc.data(), slot, stats.uavs, stats, part, "UAV");
}

u64 PS4_SYSV_ABI PostProcessSetup(u64 bundle, u64 width, u64 height, u64 format, u64, u64, u64, u64) {
    constexpr std::string_view part = "postprocess";
    post_input.Observe(static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(format));
    post_setup.calls.fetch_add(1, std::memory_order_relaxed);
    const u32 dxgi_format = static_cast<u32>(format);
    W<u32>(bundle, dxgi_format);
    const SetupTextureDesc desc{static_cast<u32>(width), static_cast<u32>(height), 1, 1, dxgi_format, 1, 0, 0,
                                PostProcessBindings, 0, 0};
    if (CreateSetupTexture(bundle + offsetof(PostTarget, texture), desc, post_setup, part)) {
        const u64 texture = R<u64>(bundle + offsetof(PostTarget, texture));
        CreateSetupSrv(texture, dxgi_format, 1, bundle + offsetof(PostTarget, shader_view), post_setup, part);
        CreateSetupUav(texture, dxgi_format, 0, bundle + offsetof(PostTarget, write_view), post_setup, part);
        CreateSetupView(At::CreateTargetView, texture, nullptr, bundle + offsetof(PostTarget, target_view), post_setup.rtvs, post_setup, part, "RTV");
    }
    return SetupHandled;
}

u64 PS4_SYSV_ABI BloomSetup(u64 bundle, u64 width, u64 height, u64 format, u64, u64, u64, u64) {
    constexpr std::string_view part = "bloom";
    bloom_input.Observe(static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(format));
    bloom_setup.calls.fetch_add(1, std::memory_order_relaxed);
    const u32 dxgi_format = static_cast<u32>(format);
    const SetupTextureDesc desc{static_cast<u32>(width), static_cast<u32>(height), BloomMipLevels, 1, dxgi_format, 1, 0, 0,
                                BloomBindings, 0, 0};
    W<u32>(bundle + offsetof(BloomChain, width), desc.width);
    W<u32>(bundle + offsetof(BloomChain, height), desc.height);
    if (CreateSetupTexture(bundle, desc, bloom_setup, part)) {
        const u64 texture = R<u64>(bundle);
        CreateSetupSrv(texture, dxgi_format, BloomMipLevels, bundle + offsetof(BloomChain, shader_view), bloom_setup, part);
        for (u32 mip = 0; mip < BloomMipLevels; ++mip) {
            CreateSetupUav(texture, dxgi_format, mip, bundle + offsetof(BloomChain, level_write_views) + sizeof(u64) * mip, bloom_setup, part);
        }
    }
    return SetupHandled;
}

// ---- A10 setup, the rest: SMAA SetUpSmaaTargets and tile cull EnvResize -------------------------------------------------------
// Both are sequences of render API calls (texture / view / buffer / state creation, the engine's target wrappers TargetInit / TargetSetInit /
// DepthOwnerInit) on objects with the engine's ABI. Ours
// makes the same calls with the same descriptors in the same order, builds the owner objects with the same vtables and fields, and
// builds SMAA's two render-target views inline as the engine does (not through CreateTargetView, whose backend hook would see them earlier).
// Check: TLG_POST_SETUP_TRACE=1 logs every render API call made inside these setups ("setup-trace" lines, pointers named by the slot
// they came from) (used to compare our calls with the engine's line by line).

/// A render API object's reference dropped (64-bit count at + 8; the last one destroys it through vtable + 0x10).
void JsRelease(u64 o) {
    if (std::atomic_ref<u64>(*reinterpret_cast<u64*>(o + offsetof(GraphicsObject, references))).fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(o, offsetof(ObjectFunctions, destroy)))(o);
    }
}

void ReleaseSlot(u64 slot) {
    if (const u64 object = R<u64>(slot); object != 0) {
        JsRelease(object);
        W<u64>(slot, 0);
    }
}

void CallDestructor(u64 object) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(NativeGuest::Vcall(object, offsetof(ObjectFunctions, destroy_and_free)))(object);
}

void ReleaseTileVolumes(u64 volumes) {
    for (const u64 offset : {offsetof(OcclusionHistory, history[0]), offsetof(OcclusionHistory, history[1]), offsetof(OcclusionHistory, targets)}) {
        if (const u64 object = R<u64>(volumes + offset); object != 0) {
            CallDestructor(object);
            W<u64>(volumes + offset, 0);
        }
    }
    if (const u64 object = R<u64>(volumes + offsetof(OcclusionHistory, constant_buffer)); object != 0) {
        JsRelease(object);
    }
    CallA(At::Delete, volumes);
}

void ReleaseTileBuffers(u64 buffers) {
    // Setup gives the last tile grid buffer both a view to read (grid_view) and one to write (grid_write_view).
    // Drop the UAV too, so it cannot keep the old buffer alive across a rebuild.
    for (const u64 offset : {offsetof(TileBuffers, constant_buffer), offsetof(TileBuffers, grid_write_view), offsetof(TileBuffers, grid_view), offsetof(TileBuffers, grid_buffer),
                             offsetof(TileBuffers, counter_write_view), offsetof(TileBuffers, counter_buffer), offsetof(TileBuffers, light_index_buffer),
                             offsetof(TileBuffers, light_index_view), offsetof(TileBuffers, light_index_write_view), offsetof(TileBuffers, list_buffers[0]),
                             offsetof(TileBuffers, list_views[0]), offsetof(TileBuffers, list_write_views[0]), offsetof(TileBuffers, list_buffers[1]),
                             offsetof(TileBuffers, list_views[1]), offsetof(TileBuffers, list_write_views[1]), offsetof(TileBuffers, tile_word_buffer),
                             offsetof(TileBuffers, tile_word_view), offsetof(TileBuffers, tile_word_write_view), offsetof(TileBuffers, constant_buffer)}) {
        ReleaseSlot(buffers + offset);
    }
    CallA(At::Delete, buffers);
}

void ReleaseSmaa(u64 smaa) {
    // Five arrays of four render API objects, released in the owner's order. The cleanup
    // checks them again after the first round of child cleanup, including on partially built owners.
    const auto release_arrays = [smaa](std::initializer_list<u32> targets) {
        for (const u32 target : targets) {
            for (u32 index = 0; index < 4; ++index) {
                ReleaseSlot(smaa + offsetof(PostTargets, post_targets[0].texture) + sizeof(PostTarget) * target + sizeof(u64) * index);
            }
        }
    };
    const auto release_bloom = [smaa](std::initializer_list<u32> chains) {
        for (const u32 chain : chains) {
            CallA(At::ReleaseTargetSet, smaa + offsetof(PostTargets, bloom_chains) + sizeof(BloomChain) * chain);
        }
    };
    release_arrays({4, 3});
    for (const u64 offset : {offsetof(PostTargets, constant_buffer), offsetof(PostTargets, other_exposure.texture), offsetof(PostTargets, other_exposure.staging_copy),
                             offsetof(PostTargets, other_exposure.write_view), offsetof(PostTargets, other_exposure.shader_view), offsetof(PostTargets, exposure.texture),
                             offsetof(PostTargets, exposure.staging_copy), offsetof(PostTargets, exposure.write_view), offsetof(PostTargets, exposure.shader_view)}) {
        ReleaseSlot(smaa + offset);
    }
    release_arrays({2, 1, 0});
    CallA(At::ReleaseOcclusionTargets, smaa + offsetof(PostTargets, occlusion_width)); // Tile/SMAA embedded target bundle.
    release_bloom({0, 1, 2, 3});
    ReleaseSlot(smaa + offsetof(PostTargets, bloom_level_buffer));
    ReleaseSlot(smaa + offsetof(PostTargets, bloom_constant_buffer));
    CallA(At::ReleaseLookupTargets, smaa + offsetof(PostTargets, area_lookup_view)); // Embedded target set.

    release_arrays({4, 3, 2, 1, 0});
    CallA(At::ReleaseOcclusionTargets, smaa + offsetof(PostTargets, occlusion_width));
    ReleaseSlot(smaa + offsetof(PostTargets, fog_constant_buffer));
    release_bloom({0, 1, 2, 3});
    ReleaseSlot(smaa + offsetof(PostTargets, bloom_level_buffer));
    if (R<u64>(smaa + offsetof(PostTargets, bloom_constant_buffer)) != 0) {
        ReleaseSlot(smaa + offsetof(PostTargets, bloom_constant_buffer));
        ReleaseSlot(smaa + offsetof(PostTargets, bloom_level_buffer));
    }
    release_bloom({3, 2, 1, 0});
    CallA(At::ReleaseLookupTargets, smaa + offsetof(PostTargets, area_lookup_view));
    ReleaseSlot(smaa + offsetof(PostTargets, edge_constant_buffer));
    if (const u64 object = R<u64>(smaa + offsetof(PostTargets, constant_buffer)); object != 0) {
        JsRelease(object);
    }
    CallA(At::Delete, smaa);
}

std::atomic<u64> teardown_calls{0}, teardown_populated{0};

u64 ReleaseTileTargets(u64 bundle) {
    const auto slots = R<std::array<u64, 11>>(bundle);
    const bool populated = std::any_of(slots.begin(), slots.end(), [](u64 object) { return object != 0; });
    if (populated) {
        teardown_populated.fetch_add(1, std::memory_order_relaxed);
    }
    teardown_calls.fetch_add(1, std::memory_order_relaxed);
    for (const u64 offset : {offsetof(TileTargets, target_sets[3]), offsetof(TileTargets, target_sets[4]), offsetof(TileTargets, target_sets[1]), offsetof(TileTargets, target_sets[2]),
                             offsetof(TileTargets, target_sets[0]), offsetof(TileTargets, depth_targets[0]), offsetof(TileTargets, depth_targets[1])}) {
        const u64 object = R<u64>(bundle + offset);
        if (object != 0) {
            const u32 refs = R<u32>(object + offsetof(CountedObject, references));
            W<u32>(object + offsetof(CountedObject, references), refs - 1);
            if (static_cast<s32>(refs) <= 1) {
                CallDestructor(object);
            }
            W<u64>(bundle + offset, 0);
        }
    }
    if (const u64 volumes = R<u64>(bundle + offsetof(TileTargets, occlusion_history)); volumes != 0) {
        ReleaseTileVolumes(volumes);
    }
    if (const u64 buffers = R<u64>(bundle + offsetof(TileTargets, tile_buffers)); buffers != 0) {
        ReleaseTileBuffers(buffers);
    }
    if (const u64 smaa = R<u64>(bundle + offsetof(TileTargets, post)); smaa != 0) {
        ReleaseSmaa(smaa);
    }
    CallA(At::DestroyVolumeList, R<u64>(bundle + offsetof(TileTargets, volume_list))); // Shared helper release and allocator bookkeeping.
    std::memset(reinterpret_cast<void*>(bundle + offsetof(TileTargets, tile_buffers)), 0, offsetof(TileTargets, filter_flags) - offsetof(TileTargets, tile_buffers));
    return SetupHandled;
}
s32 Tex2D(const std::array<u32, 11>& desc, u64 init, u64 out) {
    return static_cast<s32>(CallA(At::CreateTexture2D, R<u64>(Device() + offsetof(Binding::RenderDevice, graphics_device)), reinterpret_cast<u64>(desc.data()), init, out));
}
s32 Srv(u64 res, const std::array<u32, 4>& desc, u64 out) {
    return static_cast<s32>(CallA(At::CreateShaderView, res, reinterpret_cast<u64>(desc.data()), out));
}
s32 Uav(u64 res, const std::array<u32, 5>& desc, u64 out) {
    return static_cast<s32>(CallA(At::CreateOutputView, res, reinterpret_cast<u64>(desc.data()), out));
}
void Buffer(u64 js, const std::array<u32, 6>& desc, u64 out) {
    CallA(At::CreateBuffer, js, reinterpret_cast<u64>(desc.data()), u64{0}, out);
}
/// The initial data of an immutable texture: data, row pitch, slice pitch.
struct InitData {
    u64 data;
    u32 pitch, slice;
};
std::array<u32, 8> Const8(u64 address) {
    std::array<u32, 8> v;
    std::memcpy(v.data(), reinterpret_cast<const void*>(Global(address)), sizeof(Float4) * 2);
    return v;
}
std::array<u32, 4> Const4(u64 address) {
    std::array<u32, 4> v;
    std::memcpy(v.data(), reinterpret_cast<const void*>(Global(address)), 16);
    return v;
}
/// SMAA's immutable lookup textures (160x560 / 64x16 2D, 90 / 128 texel 1D) with initial data from the image: the temporary texture
/// reference is dropped once its view exists.
void LookupTexture2D(u64 desc_at, u64 data_at, u32 pitch, u32 slice, u64 srv_at, u64 srv_out) {
    const std::array<u32, 8> c = Const8(desc_at);
    const std::array<u32, 11> desc{c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], 8, 0, 0};
    const InitData init{Global(data_at), pitch, slice};
    u64 tex = 0;
    Tex2D(desc, reinterpret_cast<u64>(&init), reinterpret_cast<u64>(&tex));
    Srv(tex, Const4(srv_at), srv_out);
    JsRelease(tex);
}
void LookupTexture1D(u32 width, u64 data_at, u32 pitch, u64 srv_out) {
    std::array<u32, 8> desc = Const8(At::LookupLineDescription);
    desc[0] = width;
    const InitData init{Global(data_at), pitch, pitch};
    u64 tex = 0;
    CallA(At::CreateTexture1D, R<u64>(Device() + offsetof(Binding::RenderDevice, graphics_device)), reinterpret_cast<u64>(desc.data()), reinterpret_cast<u64>(&init),
          reinterpret_cast<u64>(&tex));
    Srv(tex, Const4(At::LookupLineView), srv_out);
    JsRelease(tex);
}
/// SMAA's render-target wrapper (0x68 bytes, vtable CloudObjectFunctions): the target (TargetInit) and its render-target view built in place as
/// the engine's SMAA setup does (vtables GraphicsViewBaseFunctions -> GraphicsObjectFunctions -> SampledViewFunctions, the next view id, the live-view count, then ViewDescriptionInit).
u64 SmaaTargetWrapper() {
    const u64 o = CallA(At::OperatorNew, u64{sizeof(RenderTexture)});
    CallA(At::LightBufferConstruct, o);
    std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, cleared_words)), 0, 0x10);
    W<u64>(o + offsetof(RenderTexture, height), 0);
    std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, texture)), 0, offsetof(RenderTexture, target_view) - offsetof(RenderTexture, texture));
    W<u64>(o, Global(At::CloudObjectFunctions));
    W<u64>(o + offsetof(RenderTexture, target_view), 0);
    return o;
}
void SmaaTarget(u64 wrapper, u32 w, u32 h, u32 format) {
    CallA(At::TargetInit, wrapper, u64{w}, u64{h}, u64{0}, u64{1}, u64{0x28}, u64{format}, u64{format}, u64{0}, u64{1}, u64{1}, u64{0}, u64{0});
    const u64 tex = R<u64>(wrapper + offsetof(RenderTexture, texture));
    const u64 v = CallA(At::OperatorNew, u64{sizeof(GraphicsView)});
    W<u64>(v, Global(At::GraphicsViewBaseFunctions));
    W<u64>(v + offsetof(GraphicsView, references), 1);
    W<u32>(v + offsetof(GraphicsView, kind), 0x16);
    W<u64>(v + offsetof(GraphicsView, id), std::atomic_ref<u64>(*reinterpret_cast<u64*>(Global(At::GraphicsObjectIds))).fetch_add(1));
    W<u64>(v, Global(At::GraphicsObjectFunctions));
    W<u64>(v + offsetof(GraphicsView, owner_link), 0);
    W<u64>(v + offsetof(GraphicsView, unset_word), 0xffffffff00000000ull);
    const u64 holder = R<u64>(Global(At::GraphicsLibraryDevice));
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(holder + offsetof(GraphicsDevice, live_views))).fetch_add(1);
    std::memset(reinterpret_cast<void*>(v + offsetof(GraphicsView, texture)), 0, 0x10);
    W<u64>(v, Global(At::SampledViewFunctions));
    W<u64>(v + offsetof(GraphicsView, texture), tex);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(tex + offsetof(GraphicsTexture, references))).fetch_add(1);
    W<u64>(v + offsetof(GraphicsView, format), (u64{4} << 32) | format);
    W<u32>(v + offsetof(GraphicsView, first_layer), 0);
    W<u64>(v + offsetof(GraphicsView, more_format), 0); // the engine leaves 8 stack bytes here (unused words of the view description)
    CallA(At::ViewDescriptionInit, v);
    W<u64>(wrapper + offsetof(RenderTexture, target_view), v);
}
/// a 16x16 texture (format 0x29, shader resource + unordered access) with its views, and a CPU-readable staging copy.
void ExposureTextures(u64 b) {
    const std::array<u32, 8> c = Const8(At::ExposureDescription);
    std::array<u32, 11> desc{c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], 0x88, 0, 0};
    Tex2D(desc, 0, b);
    desc[7] = 3;
    desc[8] = 0;
    desc[9] = 0x20000;
    Tex2D(desc, 0, b + offsetof(ExposureSet, staging_copy));
    Srv(R<u64>(b), Const4(At::ExposureView), b + offsetof(ExposureSet, shader_view));
    Uav(R<u64>(b), {0x29, 4, 0, 0, 0}, b + offsetof(ExposureSet, write_view));
}
/// SetUpSmaaTargets: SMAA's resources for a w x h frame: the area / search lookup textures, two render targets at the display size (format by
/// the device's +0x18a51), constants, the blend state and three depth-stencil states, four bloom chains at half size, two constant buffers,
/// the SSAO block (+0x300: constants, cleared fields, SetUpOcclusionHistory, two 1D lookups), five post-process targets (+0x1500's format 0x1c without
/// +0x18a51), the two exposure texture sets, last a constant buffer at +0x40.
void SmaaSetupOurs(u64 s, u32 w, u32 h) {
    const u64 dev = Device();
    W<u32>(s + offsetof(PostTargets, full_width), w);
    W<u32>(s + offsetof(PostTargets, full_height), h);
    const u32 format = R<u8>(dev + offsetof(Binding::RenderDevice, rebuild_wanted)) != 0 ? 0xa : 0x1a;
    const u32 disp = R<u32>(Global(At::DisplaySize));
    const u32 dw = (disp & 0xffff) << (R<u16>(Global(At::DoubleWidth)) != 0 ? 1 : 0), dh = disp >> 16;
    W<u32>(s + offsetof(PostTargets, edge_width), dw);
    W<u32>(s + offsetof(PostTargets, edge_height), dh);
    LookupTexture2D(At::AreaLookupDescription, At::AreaLookupTexels, 0x140, 0x2bc00, At::AreaLookupView, s + offsetof(PostTargets, area_lookup_view));
    LookupTexture2D(At::SearchLookupDescription, At::SearchLookupTexels, 0x40, 0x400, At::SearchLookupView, s + offsetof(PostTargets, search_lookup_view));
    W<u64>(s + offsetof(PostTargets, edge_targets[0]), SmaaTargetWrapper());
    W<u64>(s + offsetof(PostTargets, edge_targets[1]), SmaaTargetWrapper());
    const u32 target_format = R<u8>(Device() + offsetof(Binding::RenderDevice, hdr_output)) != 0 ? 0x1a : 0x57;
    SmaaTarget(R<u64>(s + offsetof(PostTargets, edge_targets[0])), dw, dh, target_format);
    SmaaTarget(R<u64>(s + offsetof(PostTargets, edge_targets[1])), dw, dh, target_format);
    W<u32>(s + offsetof(PostTargets, edge_target_index), 0);
    const u64 js = R<u64>(Device() + offsetof(Binding::RenderDevice, graphics_device));
    const std::array<u32, 4> cb32 = Const4(At::SmaaLargeConstantsDescription), cb16 = Const4(At::SmaaSmallConstantsDescription);
    Buffer(js, {cb32[0], cb32[1], cb32[2], cb32[3], 0, 0}, s + offsetof(PostTargets, edge_constant_buffer));
    {
        // blend: alpha-to-coverage and independent blend off, eight targets with blending off, the factors from SmaaViewDescription, mask 0xf
        alignas(16) u8 blend[offsetof(BlendState, targets) + sizeof(BlendState::targets) - sizeof(GraphicsStateHeader)] = {};
        const std::array<u32, 4> f = Const4(At::SmaaViewDescription);
        for (u32 k = 0; k < 8; ++k) {
            const u64 e = offsetof(BlendState, targets) - sizeof(GraphicsStateHeader) + sizeof(BlendState::Target) * k;
            std::memcpy(blend + e + offsetof(BlendState::Target, source), f.data(), 16);
            blend[e + offsetof(BlendState::Target, write_mask)] = 0xf;
        }
        CallA(At::CreateBlend, reinterpret_cast<u64>(blend), s + offsetof(PostTargets, edge_blend_state));
    }
    {
        // the description of a depth-stencil state is the state without its header
        const auto part = [](u64 field) { return field - sizeof(GraphicsStateHeader); };
        alignas(16) u8 ds[sizeof(DepthStencilState) - sizeof(GraphicsStateHeader)] = {};
        CallA(At::CreateDepthStencil, reinterpret_cast<u64>(ds), s + offsetof(PostTargets, depth_stencil_states));
        ds[part(offsetof(DepthStencilState, stencil_test))] = 1;
        ds[part(offsetof(DepthStencilState, stencil_read_mask))] = 0xff;
        ds[part(offsetof(DepthStencilState, stencil_write_mask))] = 0xff;
        std::memcpy(ds + part(offsetof(DepthStencilState, front)), reinterpret_cast<const void*>(Global(At::SmaaTargetDescriptionFirst)), sizeof(DepthStencilState::front) + sizeof(DepthStencilState::back));
        CallA(At::CreateDepthStencil, reinterpret_cast<u64>(ds), s + offsetof(PostTargets, depth_stencil_states[1]));
        std::memcpy(ds + part(offsetof(DepthStencilState, front)), reinterpret_cast<const void*>(Global(At::SmaaTargetDescriptionSecond)), sizeof(DepthStencilState::front) + sizeof(DepthStencilState::back));
        CallA(At::CreateDepthStencil, reinterpret_cast<u64>(ds), s + offsetof(PostTargets, depth_stencil_states[2]));
    }
    const u64 js2 = R<u64>(Device() + offsetof(Binding::RenderDevice, graphics_device));
    W<u32>(s + offsetof(PostTargets, width), w);
    W<u32>(s + offsetof(PostTargets, height), h);
    Buffer(js2, {cb16[0], cb16[1], cb16[2], cb16[3], 0, 0}, s + offsetof(PostTargets, bloom_level_buffer));
    Buffer(js2, {cb16[0], cb16[1], cb16[2], cb16[3], 0, 0}, s + offsetof(PostTargets, bloom_constant_buffer));
    for (const u32 off : {offsetof(PostTargets, bloom_chains[0]), offsetof(PostTargets, bloom_chains[1]), offsetof(PostTargets, bloom_chains[2]), offsetof(PostTargets, bloom_chains[3])}) {
        CallA(At::SetUpTargetSet, s + off, u64{w >> 1}, u64{h >> 1}, u64{format});
    }
    const std::array<u32, 4> cbs = Const4(At::SmaaLastConstantsDescription);
    const u64 js3 = R<u64>(Device() + offsetof(Binding::RenderDevice, graphics_device));
    W<u32>(s + offsetof(PostTargets, occlusion_width), w);
    W<u32>(s + offsetof(PostTargets, occlusion_height), h >> (h > 0x438 ? 1 : 0));
    Buffer(js3, {cbs[0], cbs[1], cbs[2], cbs[3], 0, 0}, s + offsetof(PostTargets, fog_constant_buffer));
    std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, fog_textures)), 0, 0x40);
    W<u64>(s + offsetof(PostTargets, lookup_views[1]), 0);
    CallA(At::SetUpOcclusionHistory, s + offsetof(PostTargets, occlusion_width), u64{0});
    LookupTexture1D(0x5a, At::PostLookupNumbersFirst, 0x2d0, s + offsetof(PostTargets, lookup_views));
    LookupTexture1D(0x80, At::PostLookupNumbersSecond, 0x400, s + offsetof(PostTargets, lookup_views[1]));
    CallA(At::SetUpPostTargetSet, s + offsetof(PostTargets, post_targets), u64{w}, u64{h}, u64{format});
    CallA(At::SetUpPostTargetSet, s + offsetof(PostTargets, post_targets[1]), u64{w}, u64{h}, u64{format});
    W<u32>(s + offsetof(PostTargets, history_index), 0);
    CallA(At::SetUpPostTargetSet, s + offsetof(PostTargets, post_targets[2]), u64{w}, u64{h}, u64{R<u8>(Device() + offsetof(Binding::RenderDevice, hdr_output)) != 0 ? format : 0x1cu});
    CallA(At::SetUpPostTargetSet, s + offsetof(PostTargets, post_targets[3]), u64{w}, u64{h}, u64{format});
    CallA(At::SetUpPostTargetSet, s + offsetof(PostTargets, post_targets[4]), u64{w}, u64{h}, u64{format});
    ExposureTextures(s);
    ExposureTextures(s + offsetof(PostTargets, other_exposure));
    Buffer(R<u64>(Device() + offsetof(Binding::RenderDevice, graphics_device)), {cb16[0], cb16[1], cb16[2], cb16[3], 0, 0}, s + offsetof(PostTargets, constant_buffer));
}
/// The tile-cull target set wrapper (0x90 bytes, vtable TargetSetFunctions) made through TargetSetInit (formats, count, size, clear, flags).
void TargetSet(u64 slot, u64 formats, u32 count, u32 w, u32 h, u32 clear, u32 flags) {
    const u64 o = CallA(At::OperatorNew, u64{sizeof(Binding::TargetSet)});
    CallA(At::LightBufferConstruct, o);
    W<u64>(o, Global(At::TargetSetFunctions));
    std::memset(reinterpret_cast<void*>(o + offsetof(Binding::TargetSet, textures)), 0, offsetof(Binding::TargetSet, height) + sizeof(u32) - offsetof(Binding::TargetSet, textures));
    W<u64>(slot, o);
    CallA(At::TargetSetInit, o, formats, u64{count}, u64{w}, u64{h}, u64{clear}, u64{flags});
}
/// A structured buffer (size, the descriptor words from TileBufferDescriptionSecond or `c`, last word) with a buffer view and an unordered view of
/// `elements` elements of `format`.
void TileBuffer(u64 js, u32 bytes, const std::array<u32, 4>& c, u32 last, u64 out, u32 format, u32 elements, u64 srv, u64 uav) {
    Buffer(js, {bytes, c[0], c[1], c[2], c[3], last}, out);
    Srv(R<u64>(out), {format, 1, 0, elements}, srv);
    Uav(R<u64>(out), {format, 1, 0, elements, 0}, uav);
}
/// EnvResize: the tile-cull resources for a w x h frame (bundle t, flags): the old ones released first (ReleasePostTargets), two
/// depth owners (+0x28 / +0x30), four target sets (+0 / +8 / +0x18 / +0x20, +0x18 depth-like when flags bit 8 of +0x59), with flag 2 the
/// per-tile light lists (32-pixel tiles: four buffers with their views, the counters, the 8-pixel tile grid), the helper at +0x40, the
/// 128x72x128 volume pair (+0x50, two 3D targets from one cleared 9 MB block, sized by SetUpVolumeList), with flag 4 the SMAA child (+0x48,
/// SetUpSmaaTargets) and its target set (+0x10).
void TileSetupOurs(u64 t, u32 w, u32 h, u32 flags) {
    CallA(At::ReleasePostTargets, t);
    W<u32>(t + offsetof(TileTargets, setup_flags), flags);
    const bool alt = R<u8>(Device() + offsetof(Binding::RenderDevice, rebuild_wanted)) != 0;
    for (const u32 off : {offsetof(TileTargets, depth_targets[0]), offsetof(TileTargets, depth_targets[1])}) {
        const u64 o = CallA(At::OperatorNew, u64{sizeof(RenderTexture)});
        CallA(At::LightBufferConstruct, o);
        W<u64>(o, Global(At::TileLightBufferFunctions));
        std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, texture)), 0, offsetof(RenderTexture, target_view) - offsetof(RenderTexture, texture));
        std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, cleared_words)), 0, offsetof(RenderTexture, texture) - offsetof(RenderTexture, cleared_words));
        W<u64>(o + offsetof(RenderTexture, target_view), 0);
        W<u64>(t + off, o);
        CallA(At::DepthOwnerInit, o, u64{w}, u64{h});
    }
    const u32 format = alt ? 0xa : 0x1a;
    alignas(16) u32 formats[4] = {0x18, format, 0x1c, 0x1c};
    const u64 f = reinterpret_cast<u64>(formats);
    TargetSet(t, f, 4, w, h, 0, 0x20);
    formats[0] = format;
    TargetSet(t + offsetof(TileTargets, target_sets[1]), f, 1, w, h, 0, 0xa0);
    if ((R<u8>(t + offsetof(TileTargets, setup_flags[1])) & 1) == 0) {
        formats[0] = format;
        TargetSet(t + offsetof(TileTargets, target_sets[3]), f, 1, w, h, 0, 0x20);
    } else {
        TargetSet(t + offsetof(TileTargets, target_sets[3]), Global(At::TileSetFormatsFirst), 1, w, h, 0xffff, 0x20);
    }
    TargetSet(t + offsetof(TileTargets, target_sets[4]), Global(At::TileSetFormatsSecond), 1, w, h, 0, 0x20);
    if ((R<u8>(t + offsetof(TileTargets, setup_flags)) & 2) != 0) {
        const u64 b = CallA(At::OperatorNew, u64{sizeof(TileBuffers)});
        std::memset(reinterpret_cast<void*>(b), 0, offsetof(TileBuffers, constant_buffer) + sizeof(u64));
        W<u64>(t + offsetof(TileTargets, tile_buffers), b);
        const u64 js = R<u64>(Device() + offsetof(Binding::RenderDevice, graphics_device));
        const std::array<u32, 4> c120 = Const4(At::TileBufferDescriptionFirst), c130 = Const4(At::TileBufferDescriptionSecond), c140 = Const4(At::TileBufferDescriptionThird),
                                 c150 = Const4(At::TileBufferDescriptionFourth), c160 = Const4(At::TileBufferDescriptionFifth);
        Buffer(js, {c120[0], c120[1], c120[2], c120[3], 0, 0}, b + offsetof(TileBuffers, constant_buffer));
        const u32 tx = (w + 0x1f) >> 5, ty = (h + 0x1f) >> 5, tiles = tx * ty;
        TileBuffer(js, tiles * 0x80, c130, 0, b + offsetof(TileBuffers, light_index_buffer), 0x39, tiles * 0x40, b + offsetof(TileBuffers, light_index_view), b + offsetof(TileBuffers, light_index_write_view));
        TileBuffer(js, tiles * 0x20, c130, 0, b + offsetof(TileBuffers, list_buffers), 0x39, tiles * 0x10, b + offsetof(TileBuffers, list_views), b + offsetof(TileBuffers, list_write_views));
        TileBuffer(js, tiles * 0x10, c130, 0, b + offsetof(TileBuffers, list_buffers[1]), 0x39, tiles * 8, b + offsetof(TileBuffers, list_views[1]), b + offsetof(TileBuffers, list_write_views[1]));
        TileBuffer(js, tiles * 8, c130, 0, b + offsetof(TileBuffers, tile_word_buffer), 0x11, tiles, b + offsetof(TileBuffers, tile_word_view), b + offsetof(TileBuffers, tile_word_write_view));
        Buffer(js, {c140[0], c140[1], c140[2], c140[3], 0x30, 0xc}, b + offsetof(TileBuffers, counter_buffer));
        Uav(R<u64>(b + offsetof(TileBuffers, counter_buffer)), {c150[0], c150[1], c150[2], c150[3], 1}, b + offsetof(TileBuffers, counter_write_view));
        Buffer(js, {tiles * 0x80, c160[0], c160[1], c160[2], c160[3], 4}, b + offsetof(TileBuffers, grid_buffer));
        Srv(R<u64>(b + offsetof(TileBuffers, grid_buffer)), {0, 1, 0, tiles * 0x20}, b + offsetof(TileBuffers, grid_view));
        Uav(R<u64>(b + offsetof(TileBuffers, grid_buffer)), {0, 1, 0, tiles * 0x20, 0}, b + offsetof(TileBuffers, grid_write_view));
        const u32 gx = (w + 7) >> 3;
        W<u32>(b, tx);
        W<u32>(b + offsetof(TileBuffers, tiles_y), ty);
        W<u32>(b + offsetof(TileBuffers, grid_width), gx);
        W<u32>(b + offsetof(TileBuffers, grid_cells), ((h + 7) >> 3) * gx);
        W<u32>(b + offsetof(TileBuffers, dispatch_groups), (tx + 0x3f) >> 6);
    }
    W<u64>(t + offsetof(TileTargets, volume_list), CallA(At::VolumeListConstruct));
    const u64 v = CallA(At::OperatorNew, u64{sizeof(OcclusionHistory)});
    std::memset(reinterpret_cast<void*>(v + offsetof(OcclusionHistory, is_clean)), 0, offsetof(OcclusionHistory, constant_buffer) + sizeof(u64) - offsetof(OcclusionHistory, is_clean));
    W<u64>(t + offsetof(TileTargets, occlusion_history), v);
    // The fog's cells across the view, 128 x 72 as the game has them at every resolution; the setting fog_detail below 100 halves both. The program takes the numbers from its
    // constants (0x01eeaff0 below); the 128 steps in depth are fixed in it
    const bool half_fog = TlgSettings::Get().fog_detail.load(std::memory_order_relaxed) < 100;
    W<u32>(v, half_fog ? 0x40 : 0x80);
    W<u32>(v + offsetof(OcclusionHistory, height), half_fog ? 0x24 : 0x48);
    W<u32>(v + offsetof(OcclusionHistory, depth), 0x80);
    const u32 disp = R<u32>(Global(At::DisplaySize));
    const u64 block = CallA(At::NewArray, OcclusionHistoryBytes);
    std::memset(reinterpret_cast<void*>(block), 0, OcclusionHistoryBytes);
    for (const u32 off : {offsetof(OcclusionHistory, history[0]), offsetof(OcclusionHistory, history[1])}) {
        const u64 o = CallA(At::OperatorNew, u64{offsetof(RenderTexture, target_view)});
        CallA(At::LightBufferConstruct, o);
        const u64 size = R<u64>(v);
        const u32 depth = R<u32>(v + offsetof(OcclusionHistory, depth));
        W<u64>(o, Global(At::OcclusionHistoryFunctions));
        std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, cleared_words)), 0, 0x10);
        W<u64>(o + offsetof(RenderTexture, height), 0);
        std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, texture)), 0, offsetof(RenderTexture, target_view) - offsetof(RenderTexture, texture));
        CallA(At::TargetInit, o, size & 0xffffffffu, size >> 32, u64{depth}, u64{1}, u64{0x80}, u64{0xa}, u64{0}, block, u64{1}, u64{1}, u64{0}, u64{0});
        W<u64>(v + off, o);
    }
    CallA(At::DeleteArray, block);
    CallA(At::SetUpVolumeList, v, u64{(disp >> 1) & 0x7fff}, u64{disp >> 17});
    if ((R<u8>(t + offsetof(TileTargets, setup_flags)) & 4) != 0) {
        const u64 s = CallA(At::OperatorNew, u64{sizeof(PostTargets)});
        std::memset(reinterpret_cast<void*>(s), 0, sizeof(Float4) * 2);
        W<u32>(s + offsetof(PostTargets, exposure.exposure), 0x3f800000);
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, cleared_words)), 0, 0x10);
        W<u64>(s + offsetof(PostTargets, constant_buffer), 0);
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, other_exposure)), 0, sizeof(Float4) * 2);
        W<u32>(s + offsetof(PostTargets, other_exposure.exposure), 0x3f800000);
        W<u32>(s + offsetof(PostTargets, edge_target_index), 0);
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, edge_constants)), 0, sizeof(Float4) * 2);
        W<u64>(s + offsetof(PostTargets, edge_constant_buffer), 0);
        W<u64>(s + offsetof(PostTargets, edge_blend_state), 0);
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, area_lookup_view)), 0, 0x10);
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, bloom_level_width)), 0, 0x10);
        W<u64>(s + offsetof(PostTargets, bloom_level_buffer), 0);
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, bloom_constants)), 0, 0x10);
        W<u64>(s + offsetof(PostTargets, bloom_constant_buffer), 0);
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, fog_constants)), 0, sizeof(PostTargets::fog_constants) + sizeof(PostTargets::fog_constant_buffer));
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, fog_textures)), 0, 0x40);
        W<u64>(s + offsetof(PostTargets, lookup_views[1]), 0);
        for (u32 k = 0; k < 5; ++k) {
            std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, post_targets[0].texture) + sizeof(PostTarget) * k), 0, offsetof(PostTarget, target_view) + sizeof(u64) - offsetof(PostTarget, texture));
        }
        std::memset(reinterpret_cast<void*>(s + offsetof(PostTargets, edge_width)), 0, offsetof(PostTargets, height) + sizeof(u32) - offsetof(PostTargets, edge_width));
        W<u64>(t + offsetof(TileTargets, post), s);
        CallA(At::SetUpSmaaTargets, s, u64{w}, u64{h});
        formats[0] = format;
        TargetSet(t + offsetof(TileTargets, target_sets[2]), f, 1, w, h, 0, 0xa0);
    }
}

// ---- the setup trace (TLG_POST_SETUP_TRACE=1) ----
struct TraceCall {
    std::string text;
    std::vector<u64> pointers; ///< raw pointer arguments, named at the end
    u64 out = 0;               ///< the slot the call writes its object into (0: none)
};
thread_local std::vector<TraceCall>* t_trace = nullptr;
std::atomic<u64> trace_runs{0}, trace_calls{0};
bool TraceOn() {
    static const bool on = Core::Diag::On("TLG_POST_SETUP_TRACE", false, Core::Diag::Off::NotOne);
    return on;
}
std::string Hex(u64 p, u32 n) {
    std::string s;
    for (u32 i = 0; i < n; ++i) {
        s += fmt::format("{:02x}", R<u8>(p + i));
    }
    return s;
}
/// One traced call: its name, the plain words, descriptor bytes as hex, pointer arguments as placeholders "@k".
void Trace(std::string_view name, std::initializer_list<u64> pointers, std::string text, u64 out = 0) {
    if (t_trace == nullptr) {
        return;
    }
    TraceCall c{fmt::format("{} {}", name, text), std::vector<u64>(pointers), out};
    t_trace->push_back(std::move(c));
    trace_calls.fetch_add(1, std::memory_order_relaxed);
}
u64 PS4_SYSV_ABI TraceTex2D(u64, u64 desc, u64 init, u64 out, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("tex2d", {init != 0 ? R<u64>(init) : 0, out}, fmt::format("desc {} init {} out @1", Hex(desc, 0x2c), init != 0 ? "@0 " + Hex(init + offsetof(InitData, pitch), 8) : "none"), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceTex1D(u64, u64 desc, u64 init, u64 out, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("tex1d", {init != 0 ? R<u64>(init) : 0, out}, fmt::format("desc {} init {} out @1", Hex(desc, 0x1c), init != 0 ? "@0 " + Hex(init + offsetof(InitData, pitch), 8) : "none"), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceSrv(u64 res, u64 desc, u64 out, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("srv", {res, out}, fmt::format("res @0 desc {} out @1", Hex(desc, 0x10)), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceUav(u64 res, u64 desc, u64 out, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("uav", {res, out}, fmt::format("res @0 desc {} out @1", Hex(desc, R<u32>(desc + offsetof(ViewDescription, dimension)) == 4 ? 12 : 0x14)), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceViewInit(u64 view, u64, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("viewinit", {R<u64>(view + offsetof(GraphicsView, texture)), R<u64>(view), R<u64>(view + offsetof(GraphicsView, references))},
              fmt::format("res @0 vt @1 refs {} kind {:x} desc {} +0x20 {:x} +0x28 {:x}", R<u64>(view + offsetof(GraphicsView, references)), R<u32>(view + offsetof(GraphicsView, kind)),
                          Hex(view + offsetof(GraphicsView, format), 12), R<u64>(view + offsetof(GraphicsView, owner_link)), R<u64>(view + offsetof(GraphicsView, unset_word))));
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceBuffer(u64, u64 desc, u64 init, u64 out, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("buffer", {out}, fmt::format("desc {} init {:x} out @0", Hex(desc, 0x18), init), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceBlend(u64 desc, u64 out, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        std::string d = Hex(desc, 2);
        for (u32 k = 0; k < 8; ++k) {
            const u64 e = desc + offsetof(BlendRequest, targets) + sizeof(BlendState::Target) * k;
            d += " " + Hex(e, 1) + "." + Hex(e + offsetof(BlendState::Target, source), 0x18) + "." + Hex(e + offsetof(BlendState::Target, write_mask), 1);
        }
        Trace("blend", {out}, fmt::format("desc {} out @0", d), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceDepthStencil(u64 desc, u64 out, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("depthstencil", {out}, fmt::format("desc {} out @0", Hex(desc, 0x30)), out);
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceTargetInit(u64 o, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64, u64 rsp) {
    if (t_trace != nullptr) {
        Trace("target", {o, NativeDraw::StackArgument<u64>(rsp, 2)},
              fmt::format("obj @0 vt {:x} {} {} {} {} {:x} | {:x} {:x} data @1 {:x} {:x} {:x} {:x}", R<u64>(o) - NativeDraw::ImageBase(), static_cast<u32>(a1),
                          static_cast<u32>(a2), static_cast<u32>(a3), static_cast<u32>(a4), static_cast<u32>(a5), R<u32>(rsp), NativeDraw::StackArgument<u32>(rsp, 1),
                          NativeDraw::StackArgument<u32>(rsp, 3), NativeDraw::StackArgument<u32>(rsp, 4), NativeDraw::StackArgument<u64>(rsp, 5), NativeDraw::StackArgument<u32>(rsp, 6)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceTargetSet(u64 o, u64 formats, u64 count, u64 w, u64 h, u64 clear, u64, u64 rsp) {
    if (t_trace != nullptr) {
        Trace("targetset", {o}, fmt::format("obj @0 vt {:x} formats {} count {} {}x{} clear {:x} flags {:x}", R<u64>(o) - NativeDraw::ImageBase(),
                                            Hex(formats, 4 * static_cast<u32>(count)), static_cast<u32>(count), static_cast<u32>(w),
                                            static_cast<u32>(h), static_cast<u32>(clear), R<u32>(rsp)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceDepthOwner(u64 o, u64 w, u64 h, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("depthowner", {o}, fmt::format("obj @0 vt {:x} {}x{}", R<u64>(o) - NativeDraw::ImageBase(), static_cast<u32>(w), static_cast<u32>(h)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TileTeardown(u64 t, u64, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("release", {t}, "bundle @0");
    }
    return ReleaseTileTargets(t);
}
u64 PS4_SYSV_ABI TraceVolumeSize(u64 o, u64 a, u64 b, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("volumesize", {o}, fmt::format("obj @0 {} {} | {}", static_cast<u32>(a), static_cast<u32>(b), Hex(o, 0x50)));
    }
    return 0;
}
u64 PS4_SYSV_ABI TraceSsao(u64 o, u64 a, u64, u64, u64, u64, u64, u64) {
    if (t_trace != nullptr) {
        Trace("ssao", {o}, fmt::format("obj @0 {} | {}", static_cast<u32>(a), Hex(o, 0x10)));
    }
    return 0;
}
/// The trace's pointers named: an object reached from the root's slots (labels by path), a slot inside one, an object some earlier call
/// wrote into its slot, an image address, a stack address.
void TraceFlush(u64 root, std::string_view what) {
    std::vector<TraceCall>& calls = *t_trace;
    struct Obj {
        u64 base, size;
        std::string label;
    };
    std::vector<Obj> objs{{root, what == "tile" ? sizeof(TileTargets) : sizeof(PostTargets), std::string{what}}};
    const auto add = [&](u64 p, u64 size, std::string label) {
        if (p > 0x10000 && (p >> 47) == 0) {
            objs.push_back({p, size, std::move(label)});
        }
    };
    if (what == "tile") {
        for (u32 off = 0; off < offsetof(TileTargets, setup_flags); off += 8) {
            add(R<u64>(root + off), off == offsetof(TileTargets, tile_buffers)        ? sizeof(TileBuffers)
                                 : off == offsetof(TileTargets, post)              ? sizeof(PostTargets)
                                 : off == offsetof(TileTargets, occlusion_history) ? sizeof(OcclusionHistory)
                                                                                   : sizeof(Binding::TargetSet), fmt::format("tile+{:x}", off));
        }
        if (const u64 v = R<u64>(root + offsetof(TileTargets, occlusion_history)); v != 0) {
            add(R<u64>(v + offsetof(OcclusionHistory, history[0])), offsetof(RenderTexture, target_view), "tile+50+18");
            add(R<u64>(v + offsetof(OcclusionHistory, history[1])), offsetof(RenderTexture, target_view), "tile+50+20");
        }
    }
    const u64 smaa = what == "tile" ? R<u64>(root + offsetof(TileTargets, post)) : root;
    if (smaa != 0) {
        for (const u32 off : {u32{offsetof(PostTargets, edge_targets[0])}, u32{offsetof(PostTargets, edge_targets[1])}}) {
            const u64 wr = R<u64>(smaa + off);
            add(wr, sizeof(RenderTexture), fmt::format("smaa+{:x}", off));
            if (wr != 0) {
                add(R<u64>(wr + offsetof(RenderTexture, target_view)), sizeof(GraphicsView), fmt::format("smaa+{:x}+60", off));
            }
        }
    }
    u8 here = 0;
    const u64 stack = reinterpret_cast<u64>(&here);
    const auto name = [&](u64 p, size_t at) -> std::string {
        if (p == 0) {
            return "0";
        }
        for (const Obj& o : objs) {
            if (p >= o.base && p < o.base + o.size) {
                return fmt::format("[{}+{:x}]", o.label, p - o.base);
            }
        }
        for (size_t k = 0; k < at; ++k) {
            if (calls[k].out != 0 && R<u64>(calls[k].out) == p) {
                return fmt::format("obj#{}", k);
            }
        }
        if (Binding::IsInGame(p)) {
            return fmt::format("G{:x}", Binding::GameAddressOf(p));
        }
        if (p - stack + 0x100000 < 0x200000) {
            return "stack";
        }
        return "heap";
    };
    for (size_t k = 0; k < calls.size(); ++k) {
        std::string line = calls[k].text;
        for (size_t i = calls[k].pointers.size(); i-- > 0;) {
            const std::string token = fmt::format("@{}", i);
            for (size_t pos = line.find(token); pos != std::string::npos; pos = line.find(token, pos + 1)) {
                line.replace(pos, token.size(), name(calls[k].pointers[i], k));
            }
        }
        LOG_WARNING(Core, "setup-trace {} {}: {}", what, k, line);
    }
    for (const Obj& o : objs) {
        LOG_WARNING(Core, "setup-trace {} object {} size {:x}: vt {}", what, o.label, o.size, name(R<u64>(o.base), calls.size()));
    }
}
/// Runs a setup (ours or the engine's) with the trace on when asked; nested setups (SMAA inside tile cull) join the outer trace.
template <class F>
void Traced(u64 root, std::string_view what, F&& run) {
    if (!TraceOn()) {
        run();
        return;
    }
    std::vector<TraceCall> local;
    const bool outer = t_trace == nullptr;
    if (outer) {
        t_trace = &local;
    }
    run();
    if (outer) {
        trace_runs.fetch_add(1, std::memory_order_relaxed);
        TraceFlush(root, what);
        t_trace = nullptr;
    }
}
SetupCounters smaa_setup, tile_setup;

u64 PS4_SYSV_ABI SmaaSetup(u64 s, u64 w, u64 h, u64, u64, u64, u64, u64) {
    smaa_input.Observe(static_cast<u32>(w), static_cast<u32>(h), 0);
    // start-up builds twice (1080p, then 4K); a third build is a size change during play
    if (static std::atomic<u32> builds{0}; builds.fetch_add(1, std::memory_order_relaxed) >= 2) {
        TLG_C_PATH("a10_smaa_rebuild", "rebuilt at {}x{} after {} presents", w, h, Core::DebugServer::PresentCount());
    }
    smaa_setup.calls.fetch_add(1, std::memory_order_relaxed);
    Traced(s, "smaa", [&] { SmaaSetupOurs(s, static_cast<u32>(w), static_cast<u32>(h)); });
    return SetupHandled;
}
u64 PS4_SYSV_ABI TileSetup(u64 t, u64 w, u64 h, u64 flags, u64, u64, u64, u64) {
    tile_setup_input.Observe(static_cast<u32>(w), static_cast<u32>(h), static_cast<u32>(flags));
    // start-up builds twice (1080p, then 4K); a third build is a size change during play
    if (static std::atomic<u32> builds{0}; builds.fetch_add(1, std::memory_order_relaxed) >= 2) {
        TLG_C_PATH("a10_tile_rebuild", "rebuilt at {}x{} after {} presents", w, h, Core::DebugServer::PresentCount());
    }
    tile_setup.calls.fetch_add(1, std::memory_order_relaxed);
    Traced(t, "tile", [&] { TileSetupOurs(t, static_cast<u32>(w), static_cast<u32>(h), static_cast<u32>(flags)); });
    return SetupHandled;
}

nlohmann::json SetupReport(const SetupCounters& stats) {
    return {{"calls", stats.calls.load()}, {"fallback_calls", 0},
            {"textures", stats.textures.load()}, {"srvs", stats.srvs.load()}, {"uavs", stats.uavs.load()},
            {"rtvs", stats.rtvs.load()}, {"failures", stats.failures.load()}};
}

} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "postprocess_setup") {
        return reinterpret_cast<u64>(&PostProcessSetup);
    }
    if (n == "bloom_setup") {
        return reinterpret_cast<u64>(&BloomSetup);
    }
    if (n == "smaa_setup") {
        return reinterpret_cast<u64>(&SmaaSetup);
    }
    if (n == "tile_setup") {
        return reinterpret_cast<u64>(&TileSetup);
    }
    if (n == "tile_teardown") {
        return reinterpret_cast<u64>(&TileTeardown);
    }
    if (n == "setup_trace_tex2d") {
        return reinterpret_cast<u64>(&TraceTex2D);
    }
    if (n == "setup_trace_tex1d") {
        return reinterpret_cast<u64>(&TraceTex1D);
    }
    if (n == "setup_trace_srv") {
        return reinterpret_cast<u64>(&TraceSrv);
    }
    if (n == "setup_trace_uav") {
        return reinterpret_cast<u64>(&TraceUav);
    }
    if (n == "setup_trace_viewinit") {
        return reinterpret_cast<u64>(&TraceViewInit);
    }
    if (n == "setup_trace_buffer") {
        return reinterpret_cast<u64>(&TraceBuffer);
    }
    if (n == "setup_trace_blend") {
        return reinterpret_cast<u64>(&TraceBlend);
    }
    if (n == "setup_trace_depthstencil") {
        return reinterpret_cast<u64>(&TraceDepthStencil);
    }
    if (n == "setup_trace_target") {
        return reinterpret_cast<u64>(&TraceTargetInit);
    }
    if (n == "setup_trace_targetset") {
        return reinterpret_cast<u64>(&TraceTargetSet);
    }
    if (n == "setup_trace_depthowner") {
        return reinterpret_cast<u64>(&TraceDepthOwner);
    }
    if (n == "setup_trace_volumesize") {
        return reinterpret_cast<u64>(&TraceVolumeSize);
    }
    if (n == "setup_trace_ssao") {
        return reinterpret_cast<u64>(&TraceSsao);
    }
    if (n == "post_tile_cull") {
        return reinterpret_cast<u64>(&TileLightCull);
    }
    if (n == "post_tile_cull_end") {
        return reinterpret_cast<u64>(&TileLightCullEnd);
    }
    if (n == "post_volume_list") {
        return reinterpret_cast<u64>(&VolumeListPass);
    }
    if (n == "post_volume_list_verify") {
        return reinterpret_cast<u64>(&VolumeListVerify);
    }
    if (n == "post_filter") {
        return reinterpret_cast<u64>(&PostFilterDriver);
    }
    if (n == "post_filter_end") {
        return reinterpret_cast<u64>(&PostFilterEnd);
    }
    if (n == "post_light_volumes") {
        return reinterpret_cast<u64>(&DrawLightVolumes);
    }
    if (n == "post_light_volumes_snap1") {
        return reinterpret_cast<u64>(&DrawLightVolumesSnap1);
    }
    if (n == "post_light_volumes_snap2") {
        return reinterpret_cast<u64>(&DrawLightVolumesSnap2);
    }
    if (n == "post_light_volumes_end") {
        return reinterpret_cast<u64>(&DrawLightVolumesEnd);
    }
    if (n == "post_shadow_views") {
        return reinterpret_cast<u64>(&ShadowViewPass);
    }
    if (n == "post_shadow_views_verify") {
        return reinterpret_cast<u64>(&ShadowViewVerify);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", true},
            {"setup", {{"postprocess", SetupReport(post_setup)}, {"bloom", SetupReport(bloom_setup)}, {"smaa", SetupReport(smaa_setup)},
                       {"tile_cull", SetupReport(tile_setup)}, {"trace", {{"runs", trace_runs.load()}, {"calls", trace_calls.load()}}},
                       {"teardown", {{"calls", teardown_calls.load()}, {"fallback_calls", 0},
                                     {"populated_calls", teardown_populated.load()}}},
                       {"inputs", {{"postprocess", post_input.Report("format")}, {"bloom", bloom_input.Report("format")},
                                   {"smaa", smaa_input.Report()}, {"tile_cull", tile_setup_input.Report("flags")}}}}},
            {"trace", NativeCtxTrace::Report()},
            {"tile_cull", {{"calls", cull_calls.load()}}},
            {"shadow_views", {{"calls", sv_calls.load()}, {"points", sv_points.load()}, {"views", sv_views.load()}, {"singular", sv_singular.load()},
                              {"map_failed", sv_map_failed.load()}}},
            {"volume_list", {{"calls", vl_calls.load()}, {"rows", vl_rows.load()}, {"dispatches", vl_dispatches.load()}, {"added", vl_added.load()},
                             {"removed", vl_removed.load()}}},
            {"volume_list_verify", {{"calls", vlv_calls.load()}, {"words_differ", vlv_words_differ.load()}}},
            {"post_filter", {{"calls", pf_calls.load()}, {"engine_variant", pf_engine_variant.load()}, {"off", pf_skipped.load()},
                             {"modes", {pf_mode[0].load(), pf_mode[1].load(), pf_mode[2].load(), pf_mode[3].load()}}, {"exposure", pf_exposure.load()},
                             {"bloom", pf_bloom.load()}, {"lens", pf_lens.load()}}},
            {"light_volumes", {{"calls", lv_calls.load()}, {"volumes", lv_volumes.load()}, {"skipped", lv_skipped.load()}, {"shadowed", lv_shadowed.load()}}},
            {"light_volumes_verify", {{"runs", lvv_runs.load()}, {"same", lvv_same.load()}, {"differ", lvv_differ.load()}, {"first", [] {
                                          std::lock_guard lock{lvv_mutex};
                                          return lvv_first;
                                      }()}}},
            {"shadow_views_verify", {{"calls", svv_calls.load()}, {"views", svv_views.load()}, {"words_differ", svv_words_differ.load()}}}};
}

} // namespace Core::NativePostEffects
