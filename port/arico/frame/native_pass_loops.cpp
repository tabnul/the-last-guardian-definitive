// SPDX-License-Identifier: GPL-2.0-or-later
// See native_pass_loops.h. Each pass is written from its disassembly. The engine's state writes go into the device context's
// fields as the engine does (render targets + 0x4484.., viewport + 0x44e8.., rasterizer + 0x46c8, depth-stencil + 0x46e0, blend + 0x46f0, topology + 0x4480,
// shaders + 0x4690 / + 0x4698 with their reference counts, SRV table + 0x980), the draws through the engine's draw functions (the backend's hooks).

#include <algorithm>
#include <array>
#include <cmath>
#include <immintrin.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "base/log.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/target_request.h"
#include "arico/binding/batch.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/forward_block.h"
#include "arico/binding/fur.h"
#include "arico/binding/game_array.h"
#include "arico/binding/volume_material.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/light.h"
#include "arico/binding/material.h"
#include "arico/binding/render_device.h"
#include "arico/binding/render_targets.h"
#include "arico/binding/render_texture.h"
#include "arico/binding/render_view.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/shader_tables.h"
#include "arico/binding/texture.h"
#include "arico/binding/tile_targets.h"
#include "arico/binding/view_environment.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/diag/native_ctx_trace.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/object_functions.h"
#include "arico/frame/native_pass_loops.h"
#include "arico/frame/native_scene_cull.h"

namespace Core::NativePassLoops {
using namespace Core::NativeGuest;
using namespace Core::Binding;
namespace {

constexpr u64 Handled = 1ull << 63;

bool Listed(Core::Diag::Name env, const char* name) {
    const char* v = Core::Diag::Raw(env);
    if (v == nullptr) {
        return false;
    }
    const std::string list = std::string(",") + v + ",";
    return list.find(std::string(",") + name + ",") != std::string::npos;
}
bool Verify(const char* name) {
    return Listed("TLG_PASS_LOOPS_VERIFY", name);
}

// ----- the check -----
struct Snap {
    u32 kind = 0;
    u64 a1 = 0, a2 = 0, a3 = 0;
    std::vector<u8> state;
    bool operator==(const Snap& o) const {
        return kind == o.kind && a1 == o.a1 && a2 == o.a2 && a3 == o.a3 && state == o.state;
    }
};
/// The context state a draw uses (the dirty bytes left out: the backend's draw clears them in the engine's run, not in our dry one).
constexpr std::pair<u32, u32> SnapRegions[] = {
    {offsetof(GraphicsContext, index_buffer), offsetof(GraphicsContext, vertex_buffers[2])},
    {offsetof(GraphicsContext, vertex_strides[0]), offsetof(GraphicsContext, vertex_strides[1])},
    {offsetof(GraphicsContext, vertex_offsets[0]), offsetof(GraphicsContext, vertex_offsets[1])},
    {offsetof(GraphicsContext, vertex_constant_buffers[2]), offsetof(GraphicsContext, vertex_constant_buffers[3])},
    {offsetof(GraphicsContext, vertex_constant_buffers[10]), offsetof(GraphicsContext, vertex_constant_buffers[11])},
    {offsetof(GraphicsContext, vertex_constant_buffers[12]), offsetof(GraphicsContext, vertex_constant_buffers[14])},
    {offsetof(GraphicsContext, pixel_constant_buffers[0]), offsetof(GraphicsContext, pixel_constant_buffers[1])},
    {offsetof(GraphicsContext, pixel_constant_buffers[2]), offsetof(GraphicsContext, pixel_constant_buffers[3])},
    {offsetof(GraphicsContext, pixel_constant_buffers[10]), offsetof(GraphicsContext, pixel_constant_buffers[11])},
    {offsetof(GraphicsContext, pixel_constant_buffers[12]), offsetof(GraphicsContext, pixel_constant_buffers[14])},
    {offsetof(GraphicsContext, vertex_shader_views[0]), offsetof(GraphicsContext, vertex_shader_views[1])},
    {offsetof(GraphicsContext, pixel_shader_views[0]), offsetof(GraphicsContext, pixel_shader_views[40])},
    {offsetof(GraphicsContext, pixel_shader_views[70]), offsetof(GraphicsContext, pixel_shader_views[72])},
    {offsetof(GraphicsContext, topology), offsetof(GraphicsContext, target_count)},
    {offsetof(GraphicsContext, target_count), offsetof(GraphicsContext, targets_changed)},
    {offsetof(GraphicsContext, depth_view), offsetof(GraphicsContext, depth_view_changed)},
    {offsetof(GraphicsContext, viewport_count), offsetof(GraphicsContext, viewports[1])},
    {offsetof(GraphicsContext, pixel_shader), offsetof(GraphicsContext, changed_shaders)},
    {offsetof(GraphicsContext, depth_state_bits), offsetof(GraphicsContext, depth_state_bits) + sizeof(u32)},
    {offsetof(GraphicsContext, rasterizer_state), offsetof(GraphicsContext, rasterizer_state) + sizeof(u64)},
    {offsetof(GraphicsContext, depth_stencil_state), offsetof(GraphicsContext, depth_stencil_changed)},
    {offsetof(GraphicsContext, blend_state), offsetof(GraphicsContext, blend_changed)},
};
/// The context state saved and put back around our dry run (dirty bytes included).
constexpr std::pair<u32, u32> SaveRegions[] = {
    {offsetof(GraphicsContext, index_buffer), offsetof(GraphicsContext, vertex_buffers[2])},
    {offsetof(GraphicsContext, vertex_strides[0]), offsetof(GraphicsContext, vertex_strides[2])},
    {offsetof(GraphicsContext, vertex_offsets[0]), offsetof(GraphicsContext, vertex_offsets[2])},
    {offsetof(GraphicsContext, vertex_constant_buffers[2]), offsetof(GraphicsContext, vertex_constant_buffers[4])},
    {offsetof(GraphicsContext, vertex_constant_buffers[10]), offsetof(GraphicsContext, vertex_constant_buffers[14])},
    {offsetof(GraphicsContext, pixel_constant_buffers[0]), offsetof(GraphicsContext, pixel_constant_buffers[2])},
    {offsetof(GraphicsContext, pixel_constant_buffers[2]), offsetof(GraphicsContext, pixel_constant_buffers[4])},
    {offsetof(GraphicsContext, pixel_constant_buffers[10]), offsetof(GraphicsContext, pixel_constant_buffers[14])},
    {offsetof(GraphicsContext, vertex_shader_views[0]), offsetof(GraphicsContext, pixel_shader_views[128])},
    {offsetof(GraphicsContext, index_base), offsetof(GraphicsContext, blend_changed) + sizeof(u32)},
    {offsetof(GraphicsContext, inline_constants[0]) - sizeof(u64), offsetof(GraphicsContext, inline_constants[2]) - sizeof(u64)},
};
Snap TakeSnap(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    Snap s{kind, a1, a2, a3, {}};
    for (const auto& [from, to] : SnapRegions) {
        s.state.insert(s.state.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    return s;
}
std::vector<u8> SaveState(u64 ctx) {
    std::vector<u8> v;
    for (const auto& [from, to] : SaveRegions) {
        v.insert(v.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    return v;
}
void JsRelease(u64 o);
/// The shader slots hold a counted reference (64-bit count at + 8). Putting a saved state back moves the references with it: the new
/// object referenced now, the old one released (now, or into `deferred` when it must live until the check is over: the engine's end state
/// is put back after our dry run).
constexpr u32 CountedSlots[] = {offsetof(GraphicsContext, pixel_shader), offsetof(GraphicsContext, vertex_shader)};
void LoadState(u64 ctx, const std::vector<u8>& v, std::vector<u64>* deferred) {
    u64 old[std::size(CountedSlots)];
    for (size_t i = 0; i < std::size(CountedSlots); ++i) {
        old[i] = R<u64>(ctx + CountedSlots[i]);
    }
    size_t at = 0;
    for (const auto& [from, to] : SaveRegions) {
        std::memcpy(reinterpret_cast<void*>(ctx + from), v.data() + at, to - from);
        at += to - from;
    }
    for (size_t i = 0; i < std::size(CountedSlots); ++i) {
        const u64 now = R<u64>(ctx + CountedSlots[i]);
        if (now == old[i]) {
            continue;
        }
        if (now != 0) {
            std::atomic_ref<u64>(*reinterpret_cast<u64*>(now + offsetof(GraphicsObject, references))).fetch_add(1);
        }
        if (old[i] != 0) {
            if (deferred != nullptr) {
                deferred->push_back(old[i]);
            } else {
                JsRelease(old[i]);
            }
        }
    }
}
thread_local std::vector<Snap>* engine_snaps = nullptr;
thread_local std::vector<Snap>* dry_snaps = nullptr; ///< set: our dry run (draws recorded, reference counts left alone)

struct Counter {
    std::atomic<u64> runs{0}, verify_runs{0}, verify_diffs{0};
};
std::mutex counters_mutex;
std::vector<std::pair<std::string, Counter*>> counters;
std::string first_diff;
Counter& CounterOf(const char* name) {
    std::lock_guard lock{counters_mutex};
    for (auto& [n, c] : counters) {
        if (n == name) {
            return *c;
        }
    }
    counters.emplace_back(name, new Counter);
    return *counters.back().second;
}

using Guest9 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64);
/// A call hook's work: ours (handled), or the check (the engine's function first, then ours dry, compared).
template <class Body>
u64 Run(const char* name, const char* hook, u64 ctx, const std::array<u64, 9>& a, Body body) {
    Counter& counter = CounterOf(name);
    if (Verify(name) && engine_recording == false && dry_snaps == nullptr && !NativeCtxTrace::Active()) {
        static thread_local std::string current;
        if (const u64 original = GuestHooks::OriginalEntry(hook); original != 0) {
            counter.verify_runs.fetch_add(1, std::memory_order_relaxed);
            const std::vector<u8> start = SaveState(ctx);
            std::vector<Snap> engine;
            engine_snaps = &engine;
            engine_recording = true;
            NativeCtxTrace::BeginEngine(ctx);
            const u64 result = reinterpret_cast<Guest9>(original)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
            engine_recording = false;
            engine_snaps = nullptr;
            const std::vector<u8> end = SaveState(ctx);
            std::vector<u64> deferred;
            LoadState(ctx, start, &deferred);
            std::vector<Snap> ours;
            dry_snaps = &ours;
            engine_recording = true; // engine functions inside a pass draw too: their draws are recorded and dropped (EngineDraw)
            const bool calls_same = NativeCtxTrace::Finish(name, [&] { body(); });
            engine_recording = false;
            dry_snaps = nullptr;
            const std::vector<u8> our_end = SaveState(ctx);
            LoadState(ctx, end, nullptr);
            for (const u64 o : deferred) {
                JsRelease(o);
            }
            if (!(ours == engine) || !calls_same) {
                counter.verify_diffs.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard lock{counters_mutex};
                if (first_diff.empty()) {
                    size_t i = 0;
                    while (i < ours.size() && i < engine.size() && ours[i] == engine[i]) {
                        ++i;
                    }
                    first_diff = std::string(name) + ": draws engine " + std::to_string(engine.size()) + " / ours " + std::to_string(ours.size()) +
                                 ", first different draw " + std::to_string(i) + (calls_same ? "" : ", context calls differ");
                    if (i < ours.size() && i < engine.size()) {
                        for (size_t b = 0; b < ours[i].state.size(); ++b) {
                            if (ours[i].state[b] != engine[i].state[b]) {
                                first_diff += ", state byte " + std::to_string(b);
                                break;
                            }
                        }
                    }
                }
            }
            (void)our_end;
            return Handled | result;
        }
    }
    body();
    counter.runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}

// ----- the context's state, the engine's way -----
/// A Js object reference (64-bit count at + 8; the last one destroys it, virtual + 0x10).
void JsRelease(u64 o) {
    if (std::atomic_ref<u64>(*reinterpret_cast<u64*>(o + offsetof(GraphicsObject, references))).fetch_sub(1) == 1) {
        VcallVoid(o, offsetof(ObjectFunctions, destroy));
    }
}
/// A counted object put into a context slot (the old one released, the new one referenced) and its dirty bit raised; nothing when it is
/// already there. Our dry run counts too (engine functions inside a pass do; LoadState moves the references when the state is put back).
void SetCounted(u64 slot, u64 object, u64 dirty, u8 bit) {
    const u64 old = R<u64>(slot);
    if (old == object) {
        return;
    }
    if (old != 0) {
        JsRelease(old);
    }
    W<u64>(slot, object);
    if (object != 0) {
        std::atomic_ref<u64>(*reinterpret_cast<u64*>(object + offsetof(GraphicsObject, references))).fetch_add(1);
    }
    W<u8>(dirty, R<u8>(dirty) | bit);
}
void VertexShader(u64 ctx, u64 shader) {
    SetCounted(ctx + offsetof(GraphicsContext, vertex_shader), shader, ctx + offsetof(GraphicsContext, changed_shaders), 1);
}
void PixelShader(u64 ctx, u64 shader) {
    SetCounted(ctx + offsetof(GraphicsContext, pixel_shader), shader, ctx + offsetof(GraphicsContext, changed_shaders), 2);
}
/// Render targets: `count` slots from + 0x4488 (the first one `first`, the rest cleared), depth view + 0x44d0.
void Targets(u64 ctx, u32 count, u64 first, u64 depth) {
    W<u32>(ctx + offsetof(GraphicsContext, target_count), count);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), 0, 0x40);
    W<u64>(ctx + offsetof(GraphicsContext, target_views[0]), first);
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), depth);
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
}
void Viewport(u64 ctx, u32 w, u32 h) {
    W<u32>(ctx + offsetof(GraphicsContext, viewport_count), 1);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].x), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].y), 0);
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].width), static_cast<float>(static_cast<s64>(w)));
    W<float>(ctx + offsetof(GraphicsContext, viewports[0].height), static_cast<float>(static_cast<s64>(h)));
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].min_depth), 0);
    W<u32>(ctx + offsetof(GraphicsContext, viewports[0].max_depth), 0x3f800000u);
    W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
}
void Rasterizer(u64 ctx, u64 state) {
    if (R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != state) {
        W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), state);
        W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
    }
}
void Blend(u64 ctx, u64 state, u64 factors_global, u32 mask = 0xffffffffu) {
    W<u64>(ctx + offsetof(GraphicsContext, blend_state), state);
    std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, blend_factors)), reinterpret_cast<const void*>(Global(factors_global)), 0x10);
    W<u32>(ctx + offsetof(GraphicsContext, sample_mask), mask);
    W<u8>(ctx + offsetof(GraphicsContext, blend_changed), 1);
}
void DepthStencil(u64 ctx, u64 state, u32 stencil_ref) {
    W<u64>(ctx + offsetof(GraphicsContext, depth_stencil_state), state);
    W<u32>(ctx + offsetof(GraphicsContext, stencil_reference), stencil_ref);
    W<u8>(ctx + offsetof(GraphicsContext, depth_stencil_changed), 1);
}
void Topology(u64 ctx, u32 topology) {
    if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != topology) {
        W<u32>(ctx + offsetof(GraphicsContext, topology), topology);
        W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
    }
}
void DrawAuto(u64 ctx, u32 count, u32 start) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(At::DrawVertices))(ctx, count, start);
}
void ClearSrvs(u64 ctx) {
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(GraphicsContext::pixel_shader_views));
}

// ----- the passes -----
/// SunShadowMask: the sun's cascade shadow mask (when the view has cascades, + 0x334): target = the mask (its + 0x50 view), depth `depth`,
/// rasterizer + 0x3bf0, blend + 0x3ca8 [8 + the atlas count] with the factors SunShadowBlendFactor, depth-stencil + 0x3c68 (ref 0x80), the cascade
/// constants (+ 0x4018 as constant buffer 0x10) and the sampler + 0x3d68, strip, vertex shader + 0x7b8, pixel shader 0x33 / 0x34 (view
/// + 0xa24), SRVs = the depth view and the cascade shadow texture + 0x41b0, 4 vertices.
void SunShadowMask(u64 rd, u64 mask, u64 depth, u64 depth_view, u64 view) {
    if (R<u32>(view + offsetof(RenderView, sun.on)) == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    const u32 atlas = R<u32>(rd + offsetof(RenderDevice, shadowed_light_count));
    Targets(ctx, 1, R<u64>(mask + offsetof(TargetSet, target_views[0])), depth);
    Rasterizer(ctx, R<u64>(rd + offsetof(RenderDevice, rasterizer_states[0])));
    Blend(ctx, R<u64>(rd + offsetof(RenderDevice, blend_states) + 8ull * (atlas + 8)), At::SunShadowBlendFactor);
    DepthStencil(ctx, R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[11])), 0x80);
    W<u64>(ctx + offsetof(GraphicsContext, vertex_buffers[0]), R<u64>(rd + offsetof(RenderDevice, quad_vertex_buffer)));
    W<u32>(ctx + offsetof(GraphicsContext, vertex_strides[0]), 0x10);
    W<u32>(ctx + offsetof(GraphicsContext, vertex_offsets[0]), 0);
    W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[0])));
    Topology(ctx, 5);
    VertexShader(ctx, R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::light_mask].shader)));
    PixelShader(ctx, R<u64>(rd + offsetof(RenderDevice, pixel_shaders) + sizeof(ShaderSlot) * (R<u32>(view + offsetof(RenderView, cascades.cascade_blend_wanted)) != 0 ? 0x34ull : 0x33ull)));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[0]), depth_view);
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[1]), R<u64>(rd + offsetof(RenderDevice, cascade_shadow_view)));
    DrawAuto(ctx, 4, 0);
    ClearSrvs(ctx);
}
/// DownsampleDepth: a full-screen triangle into `target` (no depth) at w x h: rasterizer + 0x3bf8, blend + 0x3ca8 (DepthDownsampleBlendFactor),
/// depth-stencil + 0x3c20, vertex shader + 0x838, pixel shader + 0xe38, SRV `source`, no sampler, strip, 3 vertices.
void DownsampleDepth(u64 rd, u64 target, u64 source, u32 w, u32 h) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u32>(ctx + offsetof(GraphicsContext, target_count), 1);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), 0, 0x40);
    W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, depth_view), target);
    W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
    Viewport(ctx, w, h);
    Rasterizer(ctx, R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
    Blend(ctx, R<u64>(rd + offsetof(RenderDevice, blend_states[0])), At::DepthDownsampleBlendFactor);
    DepthStencil(ctx, R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[2])), 0);
    VertexShader(ctx, R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::fullscreen].shader)));
    PixelShader(ctx, R<u64>(rd + offsetof(RenderDevice, pixel_shaders[85].shader)));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[0]), source);
    W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), 0);
    Topology(ctx, 5);
    DrawAuto(ctx, 3, 0);
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[0]), 0);
}
/// FullScreenPass: a full-screen triangle with pixel shader `shader` (+ 0x8e8 + 0x10 * shader) and up to four SRVs; the state set before.
void FullscreenTri(u64 rd, u32 shader, u64 s0, u64 s1, u64 s2, u64 s3) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    VertexShader(ctx, R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::fullscreen].shader)));
    PixelShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, pixel_shaders) + u64{shader} * sizeof(ShaderSlot)));
    const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(c + offsetof(GraphicsContext, pixel_shader_views[0]), s0);
    W<u64>(c + offsetof(GraphicsContext, pixel_shader_views[1]), s1);
    W<u64>(c + offsetof(GraphicsContext, pixel_shader_views[2]), s2);
    W<u64>(c + offsetof(GraphicsContext, pixel_shader_views[3]), s3);
    DrawAuto(R<u64>(rd + offsetof(RenderDevice, context)), 3, 0);
    ClearSrvs(R<u64>(rd + offsetof(RenderDevice, context)));
}
/// CopyToDisplayTarget: a debug quad of texture `srv`: constants (+ 0x4590: the DebugQuadConstants block, (0, `level`, 0, 0), the 4x4 `matrix`, the rect)
/// sent to the constant buffer + 0x4610 (bound to slots + 0x290 / + 0x310 for the draw, then + 0x2db0 again), vertex shader + 0x6f8,
/// pixel shader + 0xaf8, strip, 4 vertices.
void DebugTargetQuad(u64 rd, u64 srv, u64 matrix, u64 rect, u32 level) {
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    VertexShader(ctx, R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::debug_quad].shader)));
    PixelShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[33].shader)));
    Topology(R<u64>(rd + offsetof(RenderDevice, context)), 5);
    const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(c + offsetof(GraphicsContext, pixel_shader_views[0]), srv);
    std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, quad_constants)), reinterpret_cast<const void*>(Global(At::DebugQuadConstants)), sizeof(RenderDevice::quad_constants));
    W<u32>(rd + offsetof(RenderDevice, debug_quad_first_zero), 0);
    W<float>(rd + offsetof(RenderDevice, debug_quad_level), static_cast<float>(static_cast<s32>(level)));
    W<u32>(rd + offsetof(RenderDevice, debug_quad_zeros[0]), 0);
    W<u32>(rd + offsetof(RenderDevice, debug_quad_zeros[1]), 0);
    std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, debug_quad_matrix)), reinterpret_cast<const void*>(matrix), 0x40);
    std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, debug_quad_rect)), reinterpret_cast<const void*>(rect), 0x10);
    const u64 c2 = R<u64>(rd + offsetof(RenderDevice, context));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(c2, offsetof(ContextFunctions, update_buffer)))(c2, R<u64>(rd + offsetof(RenderDevice, quad_constant_buffer)), 0, 0, rd + offsetof(RenderDevice, quad_constants), 0, 0);
    const u64 cb = R<u64>(rd + offsetof(RenderDevice, quad_constant_buffer));
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_constant_buffers[2]), cb);
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_constant_buffers[2]), cb);
    DrawAuto(R<u64>(rd + offsetof(RenderDevice, context)), 4, 0);
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[0]), 0);
    const u64 c3 = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(c3 + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
    W<u64>(c3 + offsetof(GraphicsContext, pixel_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
}
/// MakeSpareTarget: the render device's spare target (+ 0x4070 texture, + 0x4078 target view, + 0x4080 shader view, size + 0x4068) made
/// again when the size changes: texture desc {w, h, the SpareTargetDescriptionTail block, 0x10000}, view descs from the device's defaults / SpareTargetDescriptionHead.
void SpareTarget(u64 rd, u32 w, u32 h) {
    if (const u64 tex = R<u64>(rd + offsetof(RenderDevice, spare_target_texture)); tex != 0) {
        if (R<u32>(rd + offsetof(RenderDevice, spare_target_width)) == w && R<u32>(rd + offsetof(RenderDevice, spare_target_height)) == h) {
            return;
        }
        JsRelease(tex);
        W<u64>(rd + offsetof(RenderDevice, spare_target_texture), 0);
        if (const u64 srv = R<u64>(rd + offsetof(RenderDevice, scene_copy_view)); srv != 0) {
            JsRelease(srv);
            W<u64>(rd + offsetof(RenderDevice, scene_copy_view), 0);
        }
        if (const u64 rtv = R<u64>(rd + offsetof(RenderDevice, scene_copy_target)); rtv != 0) {
            JsRelease(rtv);
            W<u64>(rd + offsetof(RenderDevice, scene_copy_target), 0);
        }
    }
    W<u32>(rd + offsetof(RenderDevice, spare_target_width), w);
    W<u32>(rd + offsetof(RenderDevice, spare_target_height), h);
    alignas(16) u8 desc[sizeof(TargetRequest)] = {};
    W<u32>(reinterpret_cast<u64>(desc), w);
    W<u32>(reinterpret_cast<u64>(desc) + offsetof(TargetRequest, height), h);
    std::memcpy(desc + offsetof(TargetRequest, kind_words), reinterpret_cast<const void*>(Global(At::SpareTargetDescriptionTail)), sizeof(TargetRequest::kind_words));
    W<u32>(reinterpret_cast<u64>(desc) + offsetof(TargetRequest, bind_bits), 0x10000);
    if (static_cast<s32>(CallA(At::CreateTexture2D, R<u64>(rd + offsetof(RenderDevice, graphics_device)), reinterpret_cast<u64>(desc), u64{0}, rd + offsetof(RenderDevice, spare_target_texture))) < 0) {
        LOG_ERROR(Render, "A5b: the spare target texture was not made ({}x{})", w, h);
    }
    if (static_cast<s32>(CallA(At::CreateTargetView, R<u64>(rd + offsetof(RenderDevice, spare_target_texture)), u64{0}, rd + offsetof(RenderDevice, scene_copy_target))) < 0) {
        LOG_ERROR(Render, "A5b: the spare target view was not made");
    }
    alignas(16) u8 srv_desc[0x10];
    std::memcpy(srv_desc, reinterpret_cast<const void*>(Global(At::SpareTargetDescriptionHead)), 0x10);
    if (static_cast<s32>(CallA(At::CreateShaderView, R<u64>(rd + offsetof(RenderDevice, spare_target_texture)), reinterpret_cast<u64>(srv_desc), rd + offsetof(RenderDevice, scene_copy_view))) < 0) {
        LOG_ERROR(Render, "A5b: the spare target shader view was not made");
    }
}
/// CopyLightingToSpareTarget: the lighting set's fallback copy: the spare target at `set`'s size (+ 0x2c / + 0x30), full-screen triangle into it
/// (rasterizer + 0x3bf8, blend + 0x3ca8 (LightingFallbackBlendFactor), depth-stencil + 0x3c18, 4 targets with the spare view first, no depth), vertex
/// shader + 0x838, pixel shader + 0xdf8 (set + 0x3c == 1) or + 0xe88, the set's + 0x48 view as SRV, + 0x46a8 bits 16-21 = 8 for the draw.
void LightingFallback(u64 rd, u64 set) {
    const u32 w = R<u32>(set + offsetof(RenderTexture, width)), h = R<u32>(set + offsetof(RenderTexture, height));
    CallA(At::MakeSpareTarget, rd, u64{w}, u64{h});
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    Rasterizer(ctx, R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
    Blend(ctx, R<u64>(rd + offsetof(RenderDevice, blend_states[0])), At::LightingFallbackBlendFactor);
    DepthStencil(ctx, R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[1])), 0);
    W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), 0);
    Topology(ctx, 5);
    Targets(ctx, 4, R<u64>(rd + offsetof(RenderDevice, scene_copy_target)), 0);
    Viewport(ctx, w, h);
    VertexShader(ctx, R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::fullscreen].shader)));
    PixelShader(ctx, R<u64>(R<u32>(set + offsetof(RenderTexture, samples)) == 1 ? rd + offsetof(RenderDevice, pixel_shaders[81]) : rd + offsetof(RenderDevice, pixel_shaders[90])));
    W<u32>(ctx + offsetof(GraphicsContext, depth_state_bits), (R<u32>(ctx + offsetof(GraphicsContext, depth_state_bits)) & 0xffc0ffffu) | 0x80000u);
    W<u8>(ctx + offsetof(GraphicsContext, depth_state_changed), 1);
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[0]), R<u64>(set + offsetof(RenderTexture, shader_view)));
    DrawAuto(ctx, 3, 0);
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[0]), 0);
    W<u32>(ctx + offsetof(GraphicsContext, depth_state_bits), R<u32>(ctx + offsetof(GraphicsContext, depth_state_bits)) & 0xffc0ffffu);
    W<u8>(ctx + offsetof(GraphicsContext, depth_state_changed), 1);
}


// ----- part 2: the primitive list passes and the sky -----
void DrawIndexed(u64 ctx, u32 count, u32 start, u32 base, u32 flag) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32)>(Global(At::DrawIndexed))(ctx, count, start, base, flag);
}
/// The vertex count of a part: (primitives, kind) -> triangles x 3, strip + 2, lines x 2, points; other kinds 0.
u32 PartVertices(u32 primitives, u8 kind) {
    switch (kind) {
    case 0:
        return primitives * 3;
    case 1:
        return primitives + 2;
    case 2:
        return primitives * 2;
    case 3:
        return primitives;
    default:
        return 0;
    }
}
/// A primitive item's geometry source (item + 0x20) bound when it differs from the last one: its render holder (+ 0x38, made on first
/// use: 0x28 bytes, vtable BufferHolderFunctions, SetBufferHolder, then its streams MakeBufferHolder) -> the vertex buffer (+ 0x48 -> + 0x38) as constant
/// buffer 0x10 (+ 0x70, size + 0x170) and the index buffer (+ 0x50 -> + 0x38 -> + 0x20, or none) at + 0x58 with format 0x39 (+ 0x60).
/// Returns false when the holder has no vertex buffer (the item is skipped, the last source kept).
bool BindSource(u64 rd, u64 src) {
    u64 holder = R<u64>(src + offsetof(MeshBuffer, holder));
    if (holder == 0) {
        holder = CallA(At::OperatorNew, u64{sizeof(MeshBufferHolder)});
        CallA(At::LightBufferConstruct, holder);
        W<u64>(holder, Global(At::BufferHolderFunctions));
        W<u64>(holder + offsetof(MeshBufferHolder, buffers), 0);
        CallA(At::SetBufferHolder, holder, src);
        W<u64>(src + offsetof(MeshBuffer, holder), holder);
        CallA(At::MakeBufferHolder, holder, R<u64>(rd + offsetof(RenderDevice, context)), src, u64{0});
    }
    const u64 streams = R<u64>(holder + offsetof(MeshBufferHolder, buffers));
    const u64 vb = R<u64>(R<u64>(streams + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
    if (vb == 0) {
        return false;
    }
    const u64 ib_holder = R<u64>(streams + offsetof(GpuBuffers, index_object));
    const u64 ib = ib_holder != 0 ? R<u64>(ib_holder + offsetof(GpuBufferObject, buffer)) : 0;
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(ctx + offsetof(GraphicsContext, vertex_buffers[0]), R<u64>(vb + offsetof(GpuBuffer, buffer)));
    W<u32>(ctx + offsetof(GraphicsContext, vertex_strides[0]), R<u32>(vb + offsetof(GpuBuffer, stride)));
    W<u32>(ctx + offsetof(GraphicsContext, vertex_offsets[0]), 0);
    W<u64>(ctx + offsetof(GraphicsContext, index_buffer), ib != 0 ? R<u64>(ib + offsetof(GpuBuffer, buffer)) : 0);
    W<u64>(ctx + offsetof(GraphicsContext, index_format), 0x39);
    return true;
}
/// A colour constant from bytes b0..b3 at `rgba` and `scale`: (b2 s k, b1 s k, b0 s k, b3 k), k = the 1/255 at `k_global`, into render
/// device + 0x2d10 and sent to the constant buffer + 0x2db0.
void ColourConstant(u64 rd, u64 rgba, float scale, u64 k_global) {
    const float k = R<float>(Global(k_global));
    const float ks = k * scale;
    const float f[4] = {ks * static_cast<float>(R<u8>(Binding::ItemAt<u8>(rgba, 2))), ks * static_cast<float>(R<u8>(Binding::ItemAt<u8>(rgba, 1))), ks * static_cast<float>(R<u8>(rgba)),
                        k * static_cast<float>(R<u8>(Binding::ItemAt<u8>(rgba, 3)))};
    std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, colour_constant)), f, 16);
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)), 0, 0, rd + offsetof(RenderDevice, colour_constant), 0, 0);
}
/// One part drawn: topology from PartTopologies [kind], indexed (the source has an index buffer: count, start, base = item + 0x60, 1) or auto.
void DrawPart(u64 rd, u64 part, u64 item, u64 src) {
    const u8 kind = R<u8>(part + offsetof(InstanceRecord, primitive_kind));
    Topology(R<u64>(rd + offsetof(RenderDevice, context)), R<u32>(Global(At::PartTopologies) + 4ull * kind));
    const u32 n = PartVertices(R<u32>(part + offsetof(InstanceRecord, primitive_count)), kind);
    if (R<u64>(src + offsetof(MeshBuffer, index_buffer)) != 0) {
        DrawIndexed(R<u64>(rd + offsetof(RenderDevice, context)), n, R<u32>(part + offsetof(InstanceRecord, first_index)), R<u32>(item + offsetof(BatchHead, base_vertex)), 1);
    } else {
        DrawAuto(R<u64>(rd + offsetof(RenderDevice, context)), n, R<u32>(part + offsetof(InstanceRecord, first_index)));
    }
}
/// DrawPassSlot: a view's primitive list `kind` (view + 0x478 + 0x18 * kind, count + 8) with the shadow slot shaders (vertex + 0x428, pixel
/// + 0x938, sampler + 0x3d90): items without a draw callback (+ 0x38) by geometry source; per part its material (+ 0x18) picks blend
/// (ShadowSlotBlendStates [+ 0x158], factors ShadowSlotBlendFactor) and pixel shader (kind 5: + 0x958, 4: + 0x948, else + 0x938), its resources
/// (DecalTextures) and its colour constants (+ 0x98 bytes, + 0x9c scale).
void ShadowSlotPass(u64 rd, u64 view, s32 kind) {
    VertexShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::shadow_slot].shader)));
    PixelShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[5].shader)));
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[5])));
    const u64 list = view + offsetof(RenderView, draw_lists[DrawList::main]) + sizeof(GameArray) * static_cast<s64>(kind);
    u32 blend = 0x18;
    u64 prev = 0;
    for (u32 i = 0; i < R<u32>(list + offsetof(GameArray, count)); ++i) {
        const u64 item = R<u64>(R<u64>(list) + 8ull * static_cast<s32>(i));
        if (R<u64>(item + offsetof(BatchHead, shared_node)) != 0) {
            continue;
        }
        const u64 src = R<u64>(item + offsetof(BatchHead, mesh_buffer));
        if (src != prev) {
            if (src == 0 || !BindSource(rd, src)) {
                continue;
            }
            prev = src;
        }
        if (prev == 0) {
            continue;
        }
        CallA(At::BindDrawItem, R<u64>(rd + offsetof(RenderDevice, context)), item);
        for (u32 p = 0; p < R<u16>(item + offsetof(BatchHead, part_count)); ++p) {
            const u64 part = R<u64>(item + offsetof(BatchHead, parts)) + sizeof(InstanceRecord) * p;
            const u64 material = R<u64>(part + offsetof(InstanceRecord, material));
            const s64 mk = R<s32>(material + offsetof(Material, blend_kind));
            u32 b = 0;
            u64 ps = R<u64>(rd + offsetof(RenderDevice, pixel_shaders[5].shader));
            if (static_cast<u64>(mk) < 6) {
                b = R<u32>(Global(At::ShadowSlotBlendStates) + 4ull * static_cast<u64>(mk));
                ps = mk == 5 ? R<u64>(rd + offsetof(RenderDevice, pixel_shaders[7].shader)) : mk == 4 ? R<u64>(rd + offsetof(RenderDevice, pixel_shaders[6].shader)) : R<u64>(rd + offsetof(RenderDevice, pixel_shaders[5].shader));
            }
            PixelShader(R<u64>(rd + offsetof(RenderDevice, context)), ps);
            if (b != blend) {
                blend = b;
                Blend(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, blend_states) + 8ull * b), At::ShadowSlotBlendFactor);
            }
            CallA(At::DecalTextures, R<u64>(rd + offsetof(RenderDevice, context)), material);
            ColourConstant(rd, material + offsetof(Material, colour), R<float>(material + offsetof(Material, colour_scale)), At::DefaultColourScale);
            DrawPart(rd, part, item, prev);
        }
    }
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[0]), 0);
}
/// DrawPassList: a view's primitive list `kind` drawn with the state set before; flag bit 0: per part colour constants (part bytes + 0,
/// scale + 4; constant slots + 0x290 / + 0x310 = + 0x2db0), bit 1: per part texture (part + 8 through RenderDataOf, its + 0x48 view as SRV;
/// a part without one is not drawn).
void IndexedAutoPasses(u64 rd, u64 view, s32 kind, u32 flags) {
    TLG_C_PATH("a5b_indexed_auto", "indexed / auto list pass kind {:#x} flags {}", kind, flags);
    const u64 list = view + offsetof(RenderView, draw_lists[DrawList::main]) + sizeof(GameArray) * static_cast<s64>(kind);
    if (R<u32>(list + offsetof(GameArray, count)) != 0) {
        u64 prev = 0;
        for (u32 i = 0; i < R<u32>(list + offsetof(GameArray, count)); ++i) {
            const u64 item = R<u64>(R<u64>(list) + 8ull * static_cast<s32>(i));
            if (R<u64>(item + offsetof(BatchHead, shared_node)) != 0) {
                continue;
            }
            const u64 src = R<u64>(item + offsetof(BatchHead, mesh_buffer));
            if (src != prev) {
                if (src == 0 || !BindSource(rd, src)) {
                    continue;
                }
            }
            prev = 0;
            if (src == 0) {
                continue;
            }
            CallA(At::BindDrawItem, R<u64>(rd + offsetof(RenderDevice, context)), item);
            prev = src;
            for (u32 p = 0; p < R<u16>(item + offsetof(BatchHead, part_count)); ++p) {
                const u64 part = R<u64>(item + offsetof(BatchHead, parts)) + sizeof(InstanceRecord) * p;
                if ((flags & 1) != 0) {
                    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
                    W<u64>(ctx + offsetof(GraphicsContext, vertex_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
                    W<u64>(ctx + offsetof(GraphicsContext, pixel_constant_buffers[2]), R<u64>(rd + offsetof(RenderDevice, colour_constant_buffer)));
                    ColourConstant(rd, part, R<float>(part + offsetof(InstanceRecord, colour_scale)), At::DefaultInstanceColourScale);
                }
                if ((flags & 2) != 0) {
                    const u64 tex = R<u64>(part + offsetof(InstanceRecord, texture));
                    if (tex == 0) {
                        continue;
                    }
                    const u64 gpu = CallA(At::RenderDataOf, rd, tex);
                    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[0]), gpu != 0 ? R<u64>(gpu + offsetof(GpuTexture, shader_view)) : 0);
                }
                DrawPart(rd, part, item, src);
            }
        }
    }
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[0]), 0);
}
/// DrawSkyClouds: the sky / cloud target: the cloud resource (name TextGameAssetsLandscapeSkyboxCloud, requested once through the resource system with the callback
/// CloudResourceLoaded into render device + 0x4040; the class default of name TextGameAssetsLandscapeSkyboxCloudGbuf kept at + 0x4048), then, once the resource is loaded
/// (+ 0x16 bit 1), the target + 0x4050 made again at w x h with `samples` when it differs (format 0x1a; view kind 6 for more than one
/// sample, else 4) and cleared to 0.
void SkyboxCloud(u64 rd, u32 w, u32 h, u32 samples) {
    if (R<u64>(rd + offsetof(RenderDevice, cloud_dome)) == 0) {
        const u64 core = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager));
        StaticName(At::CloudDomeName, At::CloudDomeNameReady, At::TextGameAssetsLandscapeSkyboxCloud, 0x22);
        W<u32>(core + offsetof(ResourceManager, still_loading), 1);
        CallA(At::QueueResourceLoad, R<u64>(core + offsetof(ResourceManager, loader)), Global(At::CloudDomeNameReady), Global(At::CloudResourceLoaded), rd + offsetof(RenderDevice, cloud_resource), u64{0}, u64{0});
        const u64 text = Global(At::TextGameAssetsLandscapeSkyboxCloudGbuf);
        u32 name = static_cast<u32>(CallA(At::NameId, text, CallA(At::NameHash, text) & 0xffffffffu, u64{0x27}, u64{1}));
        const u32 held = name;
        const u64 o = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(At::CloudDomeClassRecord)), reinterpret_cast<u64>(&name), u64{0});
        SwapRef(rd + offsetof(RenderDevice, cloud_dome), o);
        NameUnref(held);
    }
    const u64 res = R<u64>(rd + offsetof(RenderDevice, cloud_resource));
    if (res == 0 || (R<u8>(res + offsetof(CountedObject, state_bits)) & 2) == 0) {
        return;
    }
    if (const u64 t = R<u64>(rd + offsetof(RenderDevice, cloud_target)); t != 0) {
        if (R<u32>(t + offsetof(RenderTexture, width)) == w && R<u32>(t + offsetof(RenderTexture, height)) == h && R<u32>(t + offsetof(RenderTexture, samples)) == samples) {
            return;
        }
        const s32 refs = R<s32>(t + offsetof(RenderTexture, references));
        W<s32>(t + offsetof(RenderTexture, references), refs - 1);
        if (refs <= 1) {
            VcallVoid(t, offsetof(ObjectFunctions, destroy_and_free));
        }
        W<u64>(rd + offsetof(RenderDevice, cloud_target), 0);
    }
    const u64 o = CallA(At::OperatorNew, u64{sizeof(RenderTexture)});
    CallA(At::LightBufferConstruct, o);
    std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, cleared_words)), 0, 0x10);
    W<u64>(o + offsetof(RenderTexture, height), 0);
    std::memset(reinterpret_cast<void*>(o + offsetof(RenderTexture, texture)), 0, offsetof(RenderTexture, target_view) - offsetof(RenderTexture, texture));
    W<u64>(o, Global(At::CloudObjectFunctions));
    W<u64>(o + offsetof(RenderTexture, target_view), 0);
    W<u64>(rd + offsetof(RenderDevice, cloud_target), o);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64)>(Global(At::TargetInit))(
        o, w, h, 0, 1, 0x28, 0x1a, 0x1a, 0, samples, 1, 0, 0);
    const u64 tex = R<u64>(o + offsetof(RenderTexture, texture));
    const u64 v = CallA(At::OperatorNew, u64{sizeof(GraphicsView)});
    W<u64>(v, Global(At::GraphicsViewBaseFunctions));
    W<u64>(v + offsetof(GraphicsView, references), 1);
    W<u32>(v + offsetof(GraphicsView, kind), 0x16);
    W<u64>(v + offsetof(GraphicsView, id), std::atomic_ref<u64>(*reinterpret_cast<u64*>(Global(At::GraphicsObjectIds))).fetch_add(1));
    W<u64>(v, Global(At::GraphicsObjectFunctions));
    W<u64>(v + offsetof(GraphicsView, owner_link), 0);
    W<u64>(v + offsetof(GraphicsView, unset_word), 0xffffffff00000000ull);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(R<u64>(Global(At::GraphicsLibraryDevice)) + offsetof(GraphicsDevice, live_views))).fetch_add(1);
    std::memset(reinterpret_cast<void*>(v + offsetof(GraphicsView, texture)), 0, 0x10);
    W<u64>(v, Global(At::SampledViewFunctions));
    W<u64>(v + offsetof(GraphicsView, texture), tex);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(tex + offsetof(GraphicsTexture, references))).fetch_add(1);
    W<u32>(v + offsetof(GraphicsView, format), 0x1a);
    W<u32>(v + offsetof(GraphicsView, dimension), samples > 1 ? 6 : 4);
    W<u32>(v + offsetof(GraphicsView, first_layer), 0);
    W<u64>(v + offsetof(GraphicsView, more_format), 0); // the engine leaves 8 bytes of its stack here (unused words of the view description)
    CallA(At::ViewDescriptionInit, v);
    W<u64>(o + offsetof(RenderTexture, target_view), v);
    alignas(16) const u8 zero[16] = {};
    CallA(At::ClearRtv, R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(R<u64>(rd + offsetof(RenderDevice, cloud_target)) + offsetof(RenderTexture, target_view)), reinterpret_cast<u64>(zero));
}


// ----- part 3: the shadowed light mask -----
/// The light mask constants (render device + 0x2dc0 .. + 0x2e0c): the light's projection (light + 0x90) inverted (identity when its
/// determinant is within 1e-5 of 0) times the view's two matrices (view + 0x210, + 0x250) and the light's rows + 0xd0 .. + 0x10c, the atlas
/// size and its inverse, the light's + 8 / + 4 words. Generated from our trace of the engine's code (float order kept, no FMA).
void LightMaskConstants(u64 rd, u64 light, u64 view) {
    const float t3 = (R<float>(light + offsetof(ShadowHolder, projection[7])) * R<float>(light + offsetof(ShadowHolder, projection[2]))) - (R<float>(light + offsetof(ShadowHolder, projection[6])) * R<float>(light + offsetof(ShadowHolder, projection[3])));
    const float t6 = (R<float>(light + offsetof(ShadowHolder, projection[11])) * R<float>(light + offsetof(ShadowHolder, projection[2]))) - (R<float>(light + offsetof(ShadowHolder, projection[10])) * R<float>(light + offsetof(ShadowHolder, projection[3])));
    const float t10 = (R<float>(light + offsetof(ShadowHolder, projection[15])) * R<float>(light + offsetof(ShadowHolder, projection[2]))) - (R<float>(light + offsetof(ShadowHolder, projection[14])) * R<float>(light + offsetof(ShadowHolder, projection[3])));
    const float t12 = (R<float>(light + offsetof(ShadowHolder, projection[11])) * R<float>(light + offsetof(ShadowHolder, projection[6]))) - (R<float>(light + offsetof(ShadowHolder, projection[10])) * R<float>(light + offsetof(ShadowHolder, projection[7])));
    const float t15 = (R<float>(light + offsetof(ShadowHolder, projection[15])) * R<float>(light + offsetof(ShadowHolder, projection[6]))) - (R<float>(light + offsetof(ShadowHolder, projection[14])) * R<float>(light + offsetof(ShadowHolder, projection[7])));
    const float t18 = (R<float>(light + offsetof(ShadowHolder, projection[15])) * R<float>(light + offsetof(ShadowHolder, projection[10]))) - (R<float>(light + offsetof(ShadowHolder, projection[14])) * R<float>(light + offsetof(ShadowHolder, projection[11])));
    const float t35 = (R<float>(light + offsetof(ShadowHolder, projection[1])) * t12) + ((R<float>(light + offsetof(ShadowHolder, projection[9])) * t3) - (R<float>(light + offsetof(ShadowHolder, projection[5])) * t6));
    const float t36 = (R<float>(light + offsetof(ShadowHolder, projection[1])) * t15) + ((R<float>(light + offsetof(ShadowHolder, projection[13])) * t3) - (R<float>(light + offsetof(ShadowHolder, projection[5])) * t10));
    const float t37 = (R<float>(light + offsetof(ShadowHolder, projection[1])) * t18) + ((R<float>(light + offsetof(ShadowHolder, projection[13])) * t6) - (R<float>(light + offsetof(ShadowHolder, projection[9])) * t10));
    const float t38 = (R<float>(light + offsetof(ShadowHolder, projection[13])) * t12) + ((R<float>(light + offsetof(ShadowHolder, projection[5])) * t18) - (R<float>(light + offsetof(ShadowHolder, projection[9])) * t15));
    const float t47 = (t36 * R<float>(light + offsetof(ShadowHolder, projection[8]))) + (t38 * R<float>(light + offsetof(ShadowHolder, projection[0])));
    const float t48 = (t37 * R<float>(light + offsetof(ShadowHolder, projection[4]))) + (t35 * R<float>(light + offsetof(ShadowHolder, projection[12])));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t56 = (R<float>(light + offsetof(ShadowHolder, projection[5])) * R<float>(light + offsetof(ShadowHolder, projection[0]))) - (R<float>(light + offsetof(ShadowHolder, projection[1])) * R<float>(light + offsetof(ShadowHolder, projection[4])));
    const float t59 = (R<float>(light + offsetof(ShadowHolder, projection[9])) * R<float>(light + offsetof(ShadowHolder, projection[0]))) - (R<float>(light + offsetof(ShadowHolder, projection[8])) * R<float>(light + offsetof(ShadowHolder, projection[1])));
    const float t61 = (R<float>(light + offsetof(ShadowHolder, projection[13])) * R<float>(light + offsetof(ShadowHolder, projection[0]))) - (R<float>(light + offsetof(ShadowHolder, projection[12])) * R<float>(light + offsetof(ShadowHolder, projection[1])));
    const float t65 = (R<float>(light + offsetof(ShadowHolder, projection[4])) * R<float>(light + offsetof(ShadowHolder, projection[9]))) - (R<float>(light + offsetof(ShadowHolder, projection[8])) * R<float>(light + offsetof(ShadowHolder, projection[5])));
    const float t67 = (R<float>(light + offsetof(ShadowHolder, projection[4])) * R<float>(light + offsetof(ShadowHolder, projection[13]))) - (R<float>(light + offsetof(ShadowHolder, projection[12])) * R<float>(light + offsetof(ShadowHolder, projection[5])));
    const float t70 = (R<float>(light + offsetof(ShadowHolder, projection[8])) * R<float>(light + offsetof(ShadowHolder, projection[13]))) - (R<float>(light + offsetof(ShadowHolder, projection[12])) * R<float>(light + offsetof(ShadowHolder, projection[9])));
    const float t71 = 1.0f / t51;
    const float t72 = -t71;
    const float t76 = t35 * t72;
    const float t77 = t36 * t71;
    const float t78 = t37 * t72;
    const float t79 = t38 * t71;
    const float t101 = t71 * (((R<float>(light + offsetof(ShadowHolder, projection[0])) * t12) - (R<float>(light + offsetof(ShadowHolder, projection[4])) * t6)) + (R<float>(light + offsetof(ShadowHolder, projection[8])) * t3));
    const float t102 = t72 * (((R<float>(light + offsetof(ShadowHolder, projection[0])) * t15) - (R<float>(light + offsetof(ShadowHolder, projection[4])) * t10)) + (R<float>(light + offsetof(ShadowHolder, projection[12])) * t3));
    const float t103 = t71 * (((R<float>(light + offsetof(ShadowHolder, projection[0])) * t18) - (R<float>(light + offsetof(ShadowHolder, projection[8])) * t10)) + (R<float>(light + offsetof(ShadowHolder, projection[12])) * t6));
    const float t104 = t72 * (((R<float>(light + offsetof(ShadowHolder, projection[4])) * t18) - (R<float>(light + offsetof(ShadowHolder, projection[8])) * t15)) + (R<float>(light + offsetof(ShadowHolder, projection[12])) * t12));
    const float t109 = ((t70 * R<float>(light + offsetof(ShadowHolder, projection[7]))) + (t65 * R<float>(light + offsetof(ShadowHolder, projection[15])))) - (t67 * R<float>(light + offsetof(ShadowHolder, projection[11])));
    const float t114 = (t61 * R<float>(light + offsetof(ShadowHolder, projection[11]))) - ((t70 * R<float>(light + offsetof(ShadowHolder, projection[3]))) + (t59 * R<float>(light + offsetof(ShadowHolder, projection[15]))));
    const float t119 = ((t67 * R<float>(light + offsetof(ShadowHolder, projection[3]))) + (t56 * R<float>(light + offsetof(ShadowHolder, projection[15])))) - (t61 * R<float>(light + offsetof(ShadowHolder, projection[7])));
    const float t129 = (t67 * R<float>(light + offsetof(ShadowHolder, projection[10]))) - ((t70 * R<float>(light + offsetof(ShadowHolder, projection[6]))) + (t65 * R<float>(light + offsetof(ShadowHolder, projection[14]))));
    const float t134 = ((t70 * R<float>(light + offsetof(ShadowHolder, projection[2]))) + (t59 * R<float>(light + offsetof(ShadowHolder, projection[14])))) - (t61 * R<float>(light + offsetof(ShadowHolder, projection[10])));
    const float t148 = ((t65 * R<float>(light + offsetof(ShadowHolder, projection[2]))) + (t56 * R<float>(light + offsetof(ShadowHolder, projection[10])))) - (t59 * R<float>(light + offsetof(ShadowHolder, projection[6])));
    const float t156 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t76 : 0.0f);
    const float t157 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t77 : 0.0f);
    const float t158 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t78 : 0.0f);
    const float t159 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t79 : 1.0f);
    const float t161 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t148) : 1.0f);
    const float t162 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (((t59 * R<float>(light + offsetof(ShadowHolder, projection[7]))) - ((t65 * R<float>(light + offsetof(ShadowHolder, projection[3]))) + (t56 * R<float>(light + offsetof(ShadowHolder, projection[11]))))) * t71) : 0.f);
    const float t163 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t119) : 1.0f);
    const float t164 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t114) : 0.f);
    const float t165 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t109) : 0.f);
    const float t167 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t101 : 0.0f);
    const float t168 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t102 : 0.0f);
    const float t169 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t103 : 1.0f);
    const float t170 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t104 : 0.0f);
    const float t172 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t134) : 0.f);
    const float t173 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (((t61 * R<float>(light + offsetof(ShadowHolder, projection[6]))) - ((t67 * R<float>(light + offsetof(ShadowHolder, projection[2]))) + (t56 * R<float>(light + offsetof(ShadowHolder, projection[14]))))) * t71) : 0.f);
    const float t176 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t129 * t71) : 0.f);
    const float t238 = ((R<float>(view + offsetof(RenderView, camera_matrix[1])) * t170) + (R<float>(view + offsetof(RenderView, camera_matrix[0])) * t159)) + ((R<float>(view + offsetof(RenderView, camera_matrix[2])) * t165) + (R<float>(view + offsetof(RenderView, camera_matrix[3])) * t176));
    const float t239 = ((R<float>(view + offsetof(RenderView, camera_matrix[1])) * t169) + (R<float>(view + offsetof(RenderView, camera_matrix[0])) * t158)) + ((R<float>(view + offsetof(RenderView, camera_matrix[2])) * t164) + (R<float>(view + offsetof(RenderView, camera_matrix[3])) * t172));
    const float t240 = ((R<float>(view + offsetof(RenderView, camera_matrix[1])) * t168) + (R<float>(view + offsetof(RenderView, camera_matrix[0])) * t157)) + ((R<float>(view + offsetof(RenderView, camera_matrix[2])) * t163) + (R<float>(view + offsetof(RenderView, camera_matrix[3])) * t173));
    const float t241 = ((R<float>(view + offsetof(RenderView, camera_matrix[1])) * t167) + (R<float>(view + offsetof(RenderView, camera_matrix[0])) * t156)) + ((R<float>(view + offsetof(RenderView, camera_matrix[2])) * t162) + (R<float>(view + offsetof(RenderView, camera_matrix[3])) * t161));
    const float t242 = ((R<float>(view + offsetof(RenderView, camera_matrix[5])) * t170) + (R<float>(view + offsetof(RenderView, camera_matrix[4])) * t159)) + ((R<float>(view + offsetof(RenderView, camera_matrix[6])) * t165) + (R<float>(view + offsetof(RenderView, camera_matrix[7])) * t176));
    const float t243 = ((R<float>(view + offsetof(RenderView, camera_matrix[5])) * t169) + (R<float>(view + offsetof(RenderView, camera_matrix[4])) * t158)) + ((R<float>(view + offsetof(RenderView, camera_matrix[6])) * t164) + (R<float>(view + offsetof(RenderView, camera_matrix[7])) * t172));
    const float t244 = ((R<float>(view + offsetof(RenderView, camera_matrix[5])) * t168) + (R<float>(view + offsetof(RenderView, camera_matrix[4])) * t157)) + ((R<float>(view + offsetof(RenderView, camera_matrix[6])) * t163) + (R<float>(view + offsetof(RenderView, camera_matrix[7])) * t173));
    const float t245 = ((R<float>(view + offsetof(RenderView, camera_matrix[5])) * t167) + (R<float>(view + offsetof(RenderView, camera_matrix[4])) * t156)) + ((R<float>(view + offsetof(RenderView, camera_matrix[6])) * t162) + (R<float>(view + offsetof(RenderView, camera_matrix[7])) * t161));
    const float t294 = ((R<float>(view + offsetof(RenderView, camera_matrix[9])) * t170) + (R<float>(view + offsetof(RenderView, camera_matrix[8])) * t159)) + ((R<float>(view + offsetof(RenderView, camera_matrix[0xa])) * t165) + (R<float>(view + offsetof(RenderView, camera_matrix[0xb])) * t176));
    const float t295 = ((R<float>(view + offsetof(RenderView, camera_matrix[9])) * t169) + (R<float>(view + offsetof(RenderView, camera_matrix[8])) * t158)) + ((R<float>(view + offsetof(RenderView, camera_matrix[0xa])) * t164) + (R<float>(view + offsetof(RenderView, camera_matrix[0xb])) * t172));
    const float t296 = ((R<float>(view + offsetof(RenderView, camera_matrix[9])) * t168) + (R<float>(view + offsetof(RenderView, camera_matrix[8])) * t157)) + ((R<float>(view + offsetof(RenderView, camera_matrix[0xa])) * t163) + (R<float>(view + offsetof(RenderView, camera_matrix[0xb])) * t173));
    const float t297 = ((R<float>(view + offsetof(RenderView, camera_matrix[9])) * t167) + (R<float>(view + offsetof(RenderView, camera_matrix[8])) * t156)) + ((R<float>(view + offsetof(RenderView, camera_matrix[0xa])) * t162) + (R<float>(view + offsetof(RenderView, camera_matrix[0xb])) * t161));
    const float t298 = ((R<float>(view + offsetof(RenderView, camera_matrix[0xd])) * t170) + (R<float>(view + offsetof(RenderView, camera_matrix[0xc])) * t159)) + ((R<float>(view + offsetof(RenderView, camera_matrix[0xe])) * t165) + (R<float>(view + offsetof(RenderView, camera_matrix[0xf])) * t176));
    const float t299 = ((R<float>(view + offsetof(RenderView, camera_matrix[0xd])) * t169) + (R<float>(view + offsetof(RenderView, camera_matrix[0xc])) * t158)) + ((R<float>(view + offsetof(RenderView, camera_matrix[0xe])) * t164) + (R<float>(view + offsetof(RenderView, camera_matrix[0xf])) * t172));
    const float t300 = ((R<float>(view + offsetof(RenderView, camera_matrix[0xd])) * t168) + (R<float>(view + offsetof(RenderView, camera_matrix[0xc])) * t157)) + ((R<float>(view + offsetof(RenderView, camera_matrix[0xe])) * t163) + (R<float>(view + offsetof(RenderView, camera_matrix[0xf])) * t173));
    const float t301 = ((R<float>(view + offsetof(RenderView, camera_matrix[0xd])) * t167) + (R<float>(view + offsetof(RenderView, camera_matrix[0xc])) * t156)) + ((R<float>(view + offsetof(RenderView, camera_matrix[0xe])) * t162) + (R<float>(view + offsetof(RenderView, camera_matrix[0xf])) * t161));
    const float t350 = ((t242 * R<float>(view + offsetof(RenderView, inverse_projection[1]))) + (t238 * R<float>(view + offsetof(RenderView, inverse_projection[0])))) + ((t294 * R<float>(view + offsetof(RenderView, inverse_projection[2]))) + (t298 * R<float>(view + offsetof(RenderView, inverse_projection[3]))));
    const float t351 = ((t243 * R<float>(view + offsetof(RenderView, inverse_projection[1]))) + (t239 * R<float>(view + offsetof(RenderView, inverse_projection[0])))) + ((t295 * R<float>(view + offsetof(RenderView, inverse_projection[2]))) + (t299 * R<float>(view + offsetof(RenderView, inverse_projection[3]))));
    const float t352 = ((t244 * R<float>(view + offsetof(RenderView, inverse_projection[1]))) + (t240 * R<float>(view + offsetof(RenderView, inverse_projection[0])))) + ((t296 * R<float>(view + offsetof(RenderView, inverse_projection[2]))) + (t300 * R<float>(view + offsetof(RenderView, inverse_projection[3]))));
    const float t353 = ((t241 * R<float>(view + offsetof(RenderView, inverse_projection[0]))) + (t301 * R<float>(view + offsetof(RenderView, inverse_projection[3])))) + ((t245 * R<float>(view + offsetof(RenderView, inverse_projection[1]))) + (t297 * R<float>(view + offsetof(RenderView, inverse_projection[2]))));
    const float t354 = ((t242 * R<float>(view + offsetof(RenderView, inverse_projection[5]))) + (t238 * R<float>(view + offsetof(RenderView, inverse_projection[4])))) + ((t294 * R<float>(view + offsetof(RenderView, inverse_projection[6]))) + (t298 * R<float>(view + offsetof(RenderView, inverse_projection[7]))));
    const float t355 = ((t243 * R<float>(view + offsetof(RenderView, inverse_projection[5]))) + (t239 * R<float>(view + offsetof(RenderView, inverse_projection[4])))) + ((t295 * R<float>(view + offsetof(RenderView, inverse_projection[6]))) + (t299 * R<float>(view + offsetof(RenderView, inverse_projection[7]))));
    const float t356 = ((t244 * R<float>(view + offsetof(RenderView, inverse_projection[5]))) + (t240 * R<float>(view + offsetof(RenderView, inverse_projection[4])))) + ((t296 * R<float>(view + offsetof(RenderView, inverse_projection[6]))) + (t300 * R<float>(view + offsetof(RenderView, inverse_projection[7]))));
    const float t357 = ((t245 * R<float>(view + offsetof(RenderView, inverse_projection[5]))) + (t241 * R<float>(view + offsetof(RenderView, inverse_projection[4])))) + ((t297 * R<float>(view + offsetof(RenderView, inverse_projection[6]))) + (t301 * R<float>(view + offsetof(RenderView, inverse_projection[7]))));
    const float t406 = ((R<float>(view + offsetof(RenderView, inverse_projection[8])) * t238) + (R<float>(view + offsetof(RenderView, inverse_projection[0xa])) * t294)) + ((R<float>(view + offsetof(RenderView, inverse_projection[9])) * t242) + (R<float>(view + offsetof(RenderView, inverse_projection[0xb])) * t298));
    const float t407 = ((R<float>(view + offsetof(RenderView, inverse_projection[8])) * t239) + (R<float>(view + offsetof(RenderView, inverse_projection[0xa])) * t295)) + ((R<float>(view + offsetof(RenderView, inverse_projection[9])) * t243) + (R<float>(view + offsetof(RenderView, inverse_projection[0xb])) * t299));
    const float t408 = ((R<float>(view + offsetof(RenderView, inverse_projection[8])) * t240) + (R<float>(view + offsetof(RenderView, inverse_projection[0xa])) * t296)) + ((R<float>(view + offsetof(RenderView, inverse_projection[9])) * t244) + (R<float>(view + offsetof(RenderView, inverse_projection[0xb])) * t300));
    const float t409 = ((R<float>(view + offsetof(RenderView, inverse_projection[8])) * t241) + (R<float>(view + offsetof(RenderView, inverse_projection[0xa])) * t297)) + ((R<float>(view + offsetof(RenderView, inverse_projection[9])) * t245) + (R<float>(view + offsetof(RenderView, inverse_projection[0xb])) * t301));
    const float t410 = ((R<float>(view + offsetof(RenderView, inverse_projection[0xc])) * t238) + (R<float>(view + offsetof(RenderView, inverse_projection[0xe])) * t294)) + ((R<float>(view + offsetof(RenderView, inverse_projection[0xd])) * t242) + (R<float>(view + offsetof(RenderView, inverse_projection[0xf])) * t298));
    const float t411 = ((R<float>(view + offsetof(RenderView, inverse_projection[0xc])) * t239) + (R<float>(view + offsetof(RenderView, inverse_projection[0xe])) * t295)) + ((R<float>(view + offsetof(RenderView, inverse_projection[0xd])) * t243) + (R<float>(view + offsetof(RenderView, inverse_projection[0xf])) * t299));
    const float t412 = ((R<float>(view + offsetof(RenderView, inverse_projection[0xc])) * t240) + (R<float>(view + offsetof(RenderView, inverse_projection[0xe])) * t296)) + ((R<float>(view + offsetof(RenderView, inverse_projection[0xd])) * t244) + (R<float>(view + offsetof(RenderView, inverse_projection[0xf])) * t300));
    const float t413 = ((R<float>(view + offsetof(RenderView, inverse_projection[0xc])) * t241) + (R<float>(view + offsetof(RenderView, inverse_projection[0xe])) * t297)) + ((R<float>(view + offsetof(RenderView, inverse_projection[0xd])) * t245) + (R<float>(view + offsetof(RenderView, inverse_projection[0xf])) * t301));
    const float t430 = (R<float>(light + offsetof(ShadowHolder, matrix[4])) * t351) + (R<float>(light + offsetof(ShadowHolder, matrix[0])) * t350);
    const float t431 = (R<float>(light + offsetof(ShadowHolder, matrix[5])) * t351) + (R<float>(light + offsetof(ShadowHolder, matrix[1])) * t350);
    const float t432 = (R<float>(light + offsetof(ShadowHolder, matrix[6])) * t351) + (R<float>(light + offsetof(ShadowHolder, matrix[2])) * t350);
    const float t433 = (R<float>(light + offsetof(ShadowHolder, matrix[7])) * t351) + (R<float>(light + offsetof(ShadowHolder, matrix[3])) * t350);
    const float t434 = (R<float>(light + offsetof(ShadowHolder, matrix[4])) * t355) + (R<float>(light + offsetof(ShadowHolder, matrix[0])) * t354);
    const float t435 = (R<float>(light + offsetof(ShadowHolder, matrix[5])) * t355) + (R<float>(light + offsetof(ShadowHolder, matrix[1])) * t354);
    const float t436 = (R<float>(light + offsetof(ShadowHolder, matrix[6])) * t355) + (R<float>(light + offsetof(ShadowHolder, matrix[2])) * t354);
    const float t437 = (R<float>(light + offsetof(ShadowHolder, matrix[7])) * t355) + (R<float>(light + offsetof(ShadowHolder, matrix[3])) * t354);
    const float t438 = R<float>(light + offsetof(ShadowHolder, matrix[8])) * t352;
    const float t439 = R<float>(light + offsetof(ShadowHolder, matrix[9])) * t352;
    const float t440 = R<float>(light + offsetof(ShadowHolder, matrix[10])) * t352;
    const float t441 = R<float>(light + offsetof(ShadowHolder, matrix[11])) * t352;
    const float t442 = R<float>(light + offsetof(ShadowHolder, matrix[8])) * t356;
    const float t443 = R<float>(light + offsetof(ShadowHolder, matrix[9])) * t356;
    const float t444 = R<float>(light + offsetof(ShadowHolder, matrix[10])) * t356;
    const float t445 = R<float>(light + offsetof(ShadowHolder, matrix[11])) * t356;
    const float t462 = ((R<float>(light + offsetof(ShadowHolder, matrix[12])) * t353) + t438) + t430;
    const float t463 = ((R<float>(light + offsetof(ShadowHolder, matrix[13])) * t353) + t439) + t431;
    const float t464 = ((R<float>(light + offsetof(ShadowHolder, matrix[14])) * t353) + t440) + t432;
    const float t465 = ((R<float>(light + offsetof(ShadowHolder, matrix[15])) * t353) + t441) + t433;
    const float t466 = ((R<float>(light + offsetof(ShadowHolder, matrix[12])) * t357) + t442) + t434;
    const float t467 = ((R<float>(light + offsetof(ShadowHolder, matrix[13])) * t357) + t443) + t435;
    const float t468 = ((R<float>(light + offsetof(ShadowHolder, matrix[14])) * t357) + t444) + t436;
    const float t469 = ((R<float>(light + offsetof(ShadowHolder, matrix[15])) * t357) + t445) + t437;
    const float t518 = ((t407 * R<float>(light + offsetof(ShadowHolder, matrix[4]))) + (t406 * R<float>(light + offsetof(ShadowHolder, matrix[0])))) + ((t408 * R<float>(light + offsetof(ShadowHolder, matrix[8]))) + (t409 * R<float>(light + offsetof(ShadowHolder, matrix[12]))));
    const float t519 = ((t407 * R<float>(light + offsetof(ShadowHolder, matrix[5]))) + (t406 * R<float>(light + offsetof(ShadowHolder, matrix[1])))) + ((t408 * R<float>(light + offsetof(ShadowHolder, matrix[9]))) + (t409 * R<float>(light + offsetof(ShadowHolder, matrix[13]))));
    const float t520 = ((t407 * R<float>(light + offsetof(ShadowHolder, matrix[6]))) + (t406 * R<float>(light + offsetof(ShadowHolder, matrix[2])))) + ((t408 * R<float>(light + offsetof(ShadowHolder, matrix[10]))) + (t409 * R<float>(light + offsetof(ShadowHolder, matrix[14]))));
    const float t521 = ((t407 * R<float>(light + offsetof(ShadowHolder, matrix[7]))) + (t406 * R<float>(light + offsetof(ShadowHolder, matrix[3])))) + ((t408 * R<float>(light + offsetof(ShadowHolder, matrix[11]))) + (t409 * R<float>(light + offsetof(ShadowHolder, matrix[15]))));
    const float t522 = ((t410 * R<float>(light + offsetof(ShadowHolder, matrix[0]))) + (t413 * R<float>(light + offsetof(ShadowHolder, matrix[12])))) + ((t411 * R<float>(light + offsetof(ShadowHolder, matrix[4]))) + (t412 * R<float>(light + offsetof(ShadowHolder, matrix[8]))));
    const float t523 = ((t410 * R<float>(light + offsetof(ShadowHolder, matrix[1]))) + (t413 * R<float>(light + offsetof(ShadowHolder, matrix[13])))) + ((t411 * R<float>(light + offsetof(ShadowHolder, matrix[5]))) + (t412 * R<float>(light + offsetof(ShadowHolder, matrix[9]))));
    const float t524 = ((t410 * R<float>(light + offsetof(ShadowHolder, matrix[2]))) + (t413 * R<float>(light + offsetof(ShadowHolder, matrix[14])))) + ((t411 * R<float>(light + offsetof(ShadowHolder, matrix[6]))) + (t412 * R<float>(light + offsetof(ShadowHolder, matrix[10]))));
    const float t525 = ((t410 * R<float>(light + offsetof(ShadowHolder, matrix[3]))) + (t413 * R<float>(light + offsetof(ShadowHolder, matrix[15])))) + ((t411 * R<float>(light + offsetof(ShadowHolder, matrix[7]))) + (t412 * R<float>(light + offsetof(ShadowHolder, matrix[11]))));
    const u32 filter_size = Core::NativeSceneCull::ShadowFilterSize(R<u32>(rd + offsetof(RenderDevice, small_targets[1].shadow_map_size)));
    const float t526 = 1.0f / static_cast<float>(static_cast<s64>(filter_size));
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[0]), t462);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[1]), t463);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[2]), t464);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[3]), t465);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[4]), t466);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[5]), t467);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[6]), t468);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[7]), t469);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[8]), t518);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[9]), t519);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[10]), t520);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[11]), t521);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[12]), t522);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[13]), t523);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[14]), t524);
    W<float>(rd + offsetof(RenderDevice, light_mask_matrix[15]), t525);
    W<float>(rd + offsetof(RenderDevice, light_mask_filter_size), static_cast<float>(static_cast<s64>(filter_size)));
    W<float>(rd + offsetof(RenderDevice, light_mask_inverse_filter_size), t526);
    W<u32>(rd + offsetof(RenderDevice, light_mask_words[0]), R<u32>(light + offsetof(ShadowHolder, mask_words[1])));
    W<u32>(rd + offsetof(RenderDevice, light_mask_words[1]), R<u32>(light + offsetof(ShadowHolder, mask_words[0])));
}
/// SunShadowMaskFiltered: a shadowed spot light's mask into `mask` (its + 0x50 view, viewport + 0x84 x + 0x88) over `depth` for atlas slot `slot`
/// (render device + 0x41f0 + 0x10 * slot: the light view (+ 0x2c8 = the light), its first vertex + 0xc, its atlas index + 8). Unless
/// `from_volume`, the light's volume is first drawn into the depth's stencil (no colour target, rasterizer + 0x3bf8, blend + 0x3ce0,
/// depth-stencil + 0x3c70, the volume constants + 0x3ff8, triangles, vertex shader + 0x7a8, no pixel shader, 0x24 vertices). Then the
/// constants, and the mask: blend + 0x3ca8 [8 + slot] (ShadowedMaskBlendFactor), depth-stencil + 0x3c48 (stencil 8) with `from_volume` else + 0x3c78
/// (stencil 1), cascade constants + 0x4018, sampler + 0x3d68, strip, vertex shader + 0x7b8, pixel shader + 0xbf8, SRVs = the depth view
/// and the atlas texture + 0x4188 [index], 4 vertices.
void ShadowedLightMask(u64 rd, u64 view, u64 mask, u64 depth, u64 depth_view, u32 slot, u32 from_volume) {
    const u64 entry = rd + offsetof(RenderDevice, shadowed_lights) + u64{slot} * sizeof(ShadowedLight);
    const u64 light = R<u64>(R<u64>(entry) + offsetof(RenderView, lights.data));
    Viewport(R<u64>(rd + offsetof(RenderDevice, context)), R<u32>(mask + offsetof(TargetSet, width)), R<u32>(mask + offsetof(TargetSet, height)));
    if (from_volume == 0) {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_count)), 0, TargetListSize);
        W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(ctx + offsetof(GraphicsContext, depth_view), depth);
        W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        Rasterizer(ctx, R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
        Blend(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, blend_states[7])), At::ShadowedMaskBlendFactor);
        DepthStencil(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[12])), 0);
        const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
        W<u64>(c + offsetof(GraphicsContext, vertex_buffers[0]), R<u64>(rd + offsetof(RenderDevice, light_volume_vertices)));
        W<u32>(c + offsetof(GraphicsContext, vertex_strides[0]), 0x10);
        W<u32>(c + offsetof(GraphicsContext, vertex_offsets[0]), 0);
        W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[0])));
        Topology(R<u64>(rd + offsetof(RenderDevice, context)), 4);
        VertexShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::light_volume].shader)));
        PixelShader(R<u64>(rd + offsetof(RenderDevice, context)), 0);
        DrawAuto(R<u64>(rd + offsetof(RenderDevice, context)), 0x24, R<u32>(entry + offsetof(ShadowedLight, first_vertex)));
    }
    LightMaskConstants(rd, light, view);
    {
        const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(c, offsetof(ContextFunctions, update_buffer)))(c, R<u64>(rd + offsetof(RenderDevice, light_mask_buffer)), 0, 0, rd + offsetof(RenderDevice, light_mask_matrix), 0, 0);
    }
    Targets(R<u64>(rd + offsetof(RenderDevice, context)), 1, R<u64>(mask + offsetof(TargetSet, target_views[0])), depth);
    Rasterizer(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
    Blend(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, blend_states) + 8ull * (slot + 8)), At::ShadowedMaskBlendFactor);
    if (from_volume != 0) {
        DepthStencil(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[7])), 8);
    } else {
        DepthStencil(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[13])), 1);
    }
    {
        const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
        W<u64>(c + offsetof(GraphicsContext, vertex_buffers[0]), R<u64>(rd + offsetof(RenderDevice, quad_vertex_buffer)));
        W<u32>(c + offsetof(GraphicsContext, vertex_strides[0]), 0x10);
        W<u32>(c + offsetof(GraphicsContext, vertex_offsets[0]), 0);
    }
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[0])));
    Topology(R<u64>(rd + offsetof(RenderDevice, context)), 5);
    VertexShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::light_mask].shader)));
    PixelShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, pixel_shaders[49].shader)));
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[0]), depth_view);
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[1]), R<u64>(rd + offsetof(RenderDevice, shadow_views) + 8ull * R<u32>(entry + offsetof(ShadowedLight, atlas_slot))));
    DrawAuto(R<u64>(rd + offsetof(RenderDevice, context)), 4, 0);
    ClearSrvs(R<u64>(rd + offsetof(RenderDevice, context)));
}


// ----- part 4: the forward constants and the transparent / fur list pass -----
u64 GpuTexView(u64 rd, u64 texture) {
    if (texture == 0) {
        return 0;
    }
    const u64 o = CallA(At::RenderDataOf, rd, texture);
    return o != 0 ? R<u64>(o + offsetof(GpuTexture, shader_view)) : 0;
}
void ClearTarget(u64 rd, u64 rtv) {
    if (dry_snaps != nullptr) {
        return; // our dry run: the engine's run cleared it already
    }
    alignas(16) u8 colour[16];
    std::memcpy(colour, reinterpret_cast<const void*>(Global(At::ClearTargetColour)), 16);
    CallA(At::ClearRtv, R<u64>(rd + offsetof(RenderDevice, context)), rtv, reinterpret_cast<u64>(colour));
}
void ClearDepth(u64 rd, u64 dsv) {
    if (dry_snaps != nullptr) {
        return;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u32, float)>(Global(At::ClearDepthStencil))(R<u64>(rd + offsetof(RenderDevice, context)), dsv, 2, 0, 0.0f);
}
/// ForwardPassStart: a forward pass's frame constants: the environment textures (BindEnvironmentTextures), the light / shadow SRVs (+ 0xa80 .. + 0xab0; the
/// set picked by `mode` == 2), a 0x340-byte constant block from the frame ring (render device + 0x2910 .. + 0x2bc0, the light mask block
/// + 0x2dc0, the descriptors of the view object's two textures + 0x240 / + 0x248) bound to both inline constant slots (+ 0x13070 / + 0x13048),
/// the two textures as SRVs + 0xa28 / + 0xa30, + 0xbb0 = 0, + 0xbb8 = render device + 0x87c0.
void ForwardConstants(u64 rd, u64 lights, u64 view, u32 mode) {
    CallA(At::BindEnvironmentTextures, rd, R<u64>(rd + offsetof(RenderDevice, context)), u64{0}, view);
    const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
    const u64 cs = mode == 2 ? 1 : 0;
    const u64 shadow = R<u64>(lights + offsetof(TileTargets, tile_buffers));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[32]), R<u64>(R<u64>(R<u64>(lights + offsetof(TileTargets, target_sets[4])) + offsetof(TargetSet, textures[0])) + offsetof(RenderTexture, shader_view)));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[33]), R<u64>(rd + offsetof(RenderDevice, light_buffer_view)));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[34]), R<u64>(rd + offsetof(RenderDevice, other_light_buffer_view)));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[35]), R<u64>(shadow + offsetof(TileBuffers, light_index_view)));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[36]), R<u64>(rd + offsetof(RenderDevice, caster_lists[0].view) + 8 * (cs * 5)));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[37]), R<u64>(rd + offsetof(RenderDevice, item_buffer_views) + 8 * cs));
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[38]), R<u64>(shadow + offsetof(TileBuffers, list_views) + 8 * cs));
    const u64 object = R<u64>(view + offsetof(RenderView, environment));
    const u64 t0 = R<u64>(object + offsetof(ViewEnvironment, textures[0])), t1 = R<u64>(object + offsetof(ViewEnvironment, textures[1]));
    const u64 v0 = GpuTexView(rd, t0), v1 = GpuTexView(rd, t1);
    const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
    const u64 block = CallA(At::AllocateFrameMemory, R<u64>(R<u64>(Global(At::GraphicsLibraryDevice)) + offsetof(GraphicsDevice, frame_memory)), u64{sizeof(ForwardBlock)}, u64{4});
    std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(rd + offsetof(RenderDevice, frame_constants)), sizeof(ForwardBlock::frame_constants));
    std::memcpy(reinterpret_cast<void*>(block + offsetof(ForwardBlock, light_mask)), reinterpret_cast<const void*>(rd + offsetof(RenderDevice, light_mask_matrix)), sizeof(ForwardBlock::light_mask));
    if (v0 != 0) {
        std::memcpy(reinterpret_cast<void*>(block + offsetof(ForwardBlock, texture_descriptors)), reinterpret_cast<const void*>(v0 + offsetof(ShaderView, descriptor)), sizeof(ForwardBlock::texture_descriptors));
    } else {
        std::memset(reinterpret_cast<void*>(block + offsetof(ForwardBlock, texture_descriptors)), 0, sizeof(ForwardBlock::texture_descriptors));
    }
    if (v1 != 0) {
        std::memcpy(reinterpret_cast<void*>(block + offsetof(ForwardBlock, other_texture_descriptors)), reinterpret_cast<const void*>(v1 + offsetof(ShaderView, descriptor)), sizeof(ForwardBlock::other_texture_descriptors));
    } else {
        std::memset(reinterpret_cast<void*>(block + offsetof(ForwardBlock, other_texture_descriptors)), 0, sizeof(ForwardBlock::other_texture_descriptors));
    }
    if (R<u32>(c + offsetof(GraphicsContext, inline_constants[1].count)) <= 1) {
        W<u32>(c + offsetof(GraphicsContext, inline_constants[1].count), 2);
    }
    W<u64>(c + offsetof(GraphicsContext, inline_constants[1].block), block);
    if (R<u32>(c + offsetof(GraphicsContext, inline_constants[0].count)) <= 1) {
        W<u32>(c + offsetof(GraphicsContext, inline_constants[0].count), 2);
    }
    W<u64>(c + offsetof(GraphicsContext, inline_constants[0].block), block);
    const u64 s0 = GpuTexView(rd, t0), s1 = GpuTexView(rd, t1);
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[21]), s0);
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views[22]), s1);
    const u64 c2 = R<u64>(rd + offsetof(RenderDevice, context));
    W<u64>(c2 + offsetof(GraphicsContext, pixel_shader_views[70]), 0);
    W<u64>(c2 + offsetof(GraphicsContext, pixel_shader_views[71]), R<u64>(rd + offsetof(RenderDevice, forward_view)));
}
/// The batch drawer DrawLightBatch (A5's decal generator takes it): device, lights, two depth views, view, flags, list kind, w, h.
void Batch(u64 rd, u64 lights, u64 a, u64 b, u64 view, u32 flags, u32 kind, u32 w, u32 h) {
    CallA(At::DrawLightBatch, rd, lights, R<u64>(R<u64>(a + offsetof(DepthTarget, texture)) + offsetof(GpuTexture, shader_view)), R<u64>(R<u64>(b + offsetof(DepthTarget, texture)) + offsetof(GpuTexture, shader_view)), view, u64{flags}, u64{kind}, u64{w}, u64{h});
}
/// One render target + depth, the engine's way (count 1, the rest cleared).
void Target1(u64 rd, u64 rtv, u64 depth) {
    Targets(R<u64>(rd + offsetof(RenderDevice, context)), 1, rtv, depth);
}
/// The fur shells of the view's fur list (view + 0x598, count + 0x5a0) into the low-resolution target set up by the caller: per item its
/// geometry (no index buffer, else skipped) and per part with layers (+ 0x14) and fur data (+ 0x18) its textures, per layer the fur
/// state (SetFurLayer) into two constant blocks (+ 0x38f0 -> + 0x3980, + 0x3990 -> + 0x3b80), a stencil volume and the shell.
void FurShells(u64 rd, u64 lights, u64 view, u64 target_set, float scale) {
    const u64 E0 = R<u64>(lights);
    const u64 s118 = R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_shader_view)), s110 = R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, texture)) + offsetof(GpuTexture, shader_view));
    const u64 s108 = R<u64>(R<u64>(E0 + offsetof(TargetSet, textures[0])) + offsetof(RenderTexture, shader_view)), s100 = R<u64>(R<u64>(E0 + offsetof(TargetSet, textures[1])) + offsetof(RenderTexture, shader_view)), sf8 = R<u64>(R<u64>(E0 + offsetof(TargetSet, textures[2])) + offsetof(RenderTexture, shader_view)),
              sf0 = R<u64>(R<u64>(E0 + offsetof(TargetSet, textures[3])) + offsetof(RenderTexture, shader_view)), se8 = R<u64>(R<u64>(R<u64>(lights + offsetof(TileTargets, target_sets[4])) + offsetof(TargetSet, textures[0])) + offsetof(RenderTexture, shader_view)), se0 = R<u64>(rd + offsetof(RenderDevice, cascade_shadow_view)),
              sd8 = R<u64>(R<u64>(R<u64>(lights + offsetof(TileTargets, volume_list)) + offsetof(VolumeListTarget, texture)) + offsetof(GpuTexture, shader_view));
    const u64 obj = R<u64>(view + offsetof(RenderView, environment));
    const u64 s130 = GpuTexView(rd, R<u64>(R<u64>(obj + offsetof(ViewEnvironment, settings)) + offsetof(EnvironmentSettings, other_textures[0])));
    const u64 s128 = GpuTexView(rd, R<u64>(R<u64>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, settings)) + offsetof(EnvironmentSettings, other_textures[1])));
    u64 atlas[4];
    std::memcpy(atlas, reinterpret_cast<const void*>(rd + offsetof(RenderDevice, shadow_views)), sizeof(RenderDevice::shadow_views));
    u64 s120 = 0;
    if (const u64 l = R<u64>(lights + offsetof(TileTargets, occlusion_history)); l != 0) {
        s120 = R<u64>(R<u64>(l + offsetof(OcclusionHistory, history) + 8ull * R<u32>(l + offsetof(OcclusionHistory, history_index))) + offsetof(GpuTexture, shader_view));
    }
    const u64 cam = R<u64>(view + offsetof(RenderView, camera));
    const u64 s98 = R<u64>(rd + offsetof(RenderDevice, light_buffer_view)), s90 = R<u64>(rd + offsetof(RenderDevice, other_light_buffer_view));
    u8 s80[16];
    std::memcpy(s80, reinterpret_cast<const void*>(rd + offsetof(RenderDevice, volume_views[0])), 16);
    {
        const float n = R<float>(cam + offsetof(ViewCamera, near_plane)), f = R<float>(cam + offsetof(ViewCamera, far_plane));
        const float Tw = static_cast<float>(static_cast<s64>(R<u32>(target_set + offsetof(TargetSet, width))));
        const float Th = static_cast<float>(static_cast<s64>(R<u32>(target_set + offsetof(TargetSet, height))));
        for (u32 r = 0; r < 3; ++r) {
            W<u64>(rd + offsetof(RenderDevice, volume_camera_rows) + sizeof(Float4) * r, R<u64>(cam + offsetof(ViewCamera, world_matrix[0]) + sizeof(Float4) * r));
            W<u32>(rd + offsetof(RenderDevice, volume_camera_rows[0].z) + sizeof(Float4) * r, R<u32>(cam + offsetof(ViewCamera, world_matrix[2]) + sizeof(Float4) * r));
            W<u32>(rd + offsetof(RenderDevice, volume_camera_rows[0].w) + sizeof(Float4) * r, 0x3f800000u);
        }
        W<float>(rd + offsetof(RenderDevice, volume_near_plane), n);
        W<float>(rd + offsetof(RenderDevice, volume_far_plane), f);
        W<float>(rd + offsetof(RenderDevice, volume_inverse_near), R<float>(Global(At::Number1_23)) / n);
        W<float>(rd + offsetof(RenderDevice, volume_depth_scale), (n - f) / (f * n));
        std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, volume_view_matrix)), reinterpret_cast<const void*>(view + offsetof(RenderView, camera_matrix)), 0x40);
        const float k588 = R<float>(Global(At::Number0_5_11)), k58c = R<float>(Global(At::Number2_3));
        W<float>(rd + offsetof(RenderDevice, fur_half_target_size[0]), Tw * k588);
        W<float>(rd + offsetof(RenderDevice, fur_half_target_size[1]), Th * k588);
        W<float>(rd + offsetof(RenderDevice, fur_inverse_target_size[0]), k58c / Tw);
        W<float>(rd + offsetof(RenderDevice, fur_inverse_target_size[1]), k58c / Th);
    }
    // (the engine holds a reference on the camera over these reads; nothing in between can drop it)
    {
        const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
        W<u64>(c + offsetof(GraphicsContext, vertex_constant_buffers[12]), R<u64>(rd + offsetof(RenderDevice, fur_layer_buffer)));
        W<u64>(c + offsetof(GraphicsContext, vertex_constant_buffers[13]), R<u64>(rd + offsetof(RenderDevice, volume_constant_buffer)));
        W<u64>(c + offsetof(GraphicsContext, pixel_constant_buffers[12]), R<u64>(rd + offsetof(RenderDevice, fur_layer_buffer)));
        W<u64>(c + offsetof(GraphicsContext, pixel_constant_buffers[13]), R<u64>(rd + offsetof(RenderDevice, volume_constant_buffer)));
    }
    CallA(At::ForwardPassStart, rd, lights, view, u64{0});
    const u64 s78 = GpuTexView(rd, R<u64>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, textures[0])));
    const u64 s70 = GpuTexView(rd, R<u64>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, textures[1])));
    Viewport(R<u64>(rd + offsetof(RenderDevice, context)), R<u32>(target_set + offsetof(TargetSet, width)) >> 1, R<u32>(target_set + offsetof(TargetSet, height)) >> 1);
    ClearDepth(rd, R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_view)));
    u32 blend_bits = 1;
    u64 prev = 0;
    const auto sin1 = [](float x) { return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(At::LibQuarterSine))(x, 1, 0); };
    for (u32 i = 0; i < R<u32>(view + offsetof(RenderView, draw_lists[DrawList::fur].count)); ++i) {
        const u64 item = R<u64>(R<u64>(view + offsetof(RenderView, draw_lists[DrawList::fur].data)) + 8ull * static_cast<s32>(i));
        const u64 src = R<u64>(item + offsetof(BatchHead, mesh_buffer));
        if (src != prev) {
            if (src == 0) {
                continue;
            }
            u64 holder = R<u64>(src + offsetof(MeshBuffer, holder));
            if (holder == 0) {
                holder = CallA(At::OperatorNew, u64{sizeof(MeshBufferHolder)});
                CallA(At::LightBufferConstruct, holder);
                W<u64>(holder, Global(At::BufferHolderFunctions));
                W<u64>(holder + offsetof(MeshBufferHolder, buffers), 0);
                CallA(At::SetBufferHolder, holder, src);
                W<u64>(src + offsetof(MeshBuffer, holder), holder);
                CallA(At::MakeBufferHolder, holder, R<u64>(rd + offsetof(RenderDevice, context)), src, u64{0});
            }
            const u64 streams = R<u64>(holder + offsetof(MeshBufferHolder, buffers));
            if (R<u64>(streams + offsetof(GpuBuffers, index_object)) != 0) {
                continue;
            }
            W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_shader_views[0]), R<u64>(R<u64>(R<u64>(streams + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view)));
            prev = R<u64>(item + offsetof(BatchHead, mesh_buffer));
        }
        for (u32 p = 0; p < R<u16>(item + offsetof(BatchHead, part_count)); ++p) {
            const u64 part = R<u64>(item + offsetof(BatchHead, parts)) + sizeof(InstanceRecord) * p;
            if (R<u32>(part + offsetof(InstanceRecord, primitive_count)) == 0) {
                continue;
            }
            const u64 fur = R<u64>(part + offsetof(InstanceRecord, material));
            if (fur == 0) {
                continue;
            }
            const u64 view1 = GpuTexView(rd, R<u64>(R<u64>(fur + offsetof(VolumeMaterial, other_textures)) + 8 * static_cast<s64>(static_cast<s32>(p))));
            const u64 tex2 = R<u64>(R<u64>(fur + offsetof(VolumeMaterial, textures)) + 8 * static_cast<s64>(static_cast<s32>(p)));
            const u64 view2 = GpuTexView(rd, tex2);
            {
                const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
                const u64 srvs[24] = {s118, s108, s100, sf8, sf0, se8, se0, sd8, s130, s128, atlas[0], atlas[1], atlas[2], atlas[3],
                                      s120, s98,  s90,  0,   0,   s78, s70, view1, view2, s110};
                std::memcpy(reinterpret_cast<void*>(c + offsetof(GraphicsContext, pixel_shader_views)), srvs, sizeof(srvs));
                std::memcpy(reinterpret_cast<void*>(c + offsetof(GraphicsContext, pixel_shader_views[17])), s80, 16);
            }
            const u64 lod = R<u64>(tex2 + offsetof(Texture, loaded_level));
            const u32 tw = lod != 0 ? R<u32>(lod + offsetof(TextureLevel, width)) : R<u32>(tex2 + offsetof(Texture, width));
            const u32 th = lod != 0 ? R<u32>(lod + offsetof(TextureLevel, height)) : R<u32>(tex2 + offsetof(Texture, height));
            const u32 layers = R<u32>(part + offsetof(InstanceRecord, primitive_count));
            if (layers == 0) {
                continue;
            }
            const float fw = static_cast<float>(static_cast<s64>(tw)), fh = static_cast<float>(static_cast<s64>(th));
            for (u32 j = 0; j != layers; ++j) {
                alignas(32) u8 state[0x230];
                const u64 st = reinterpret_cast<u64>(state);
                CallA(At::SetFurLayer, st, fur + offsetof(VolumeMaterial, layer_state));
                std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, fur_layer_matrix)), state + offsetof(FurState, matrix), 0x40);
                std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, fur_layer_row[0])), state + offsetof(FurState, row), 0x10);
                W<u32>(rd + offsetof(RenderDevice, fur_layer_words[0]), R<u32>(st + offsetof(FurState, first_layer_word)));
                W<u32>(rd + offsetof(RenderDevice, fur_layer_words[1]), R<u32>(st + offsetof(FurState, second_layer_word)));
                W<u64>(rd + offsetof(RenderDevice, fur_layer_zero), 0);
                const float s = R<float>(st + offsetof(FurState, wave_length)) * R<float>(Global(At::Number0_00872665));
                W<u32>(rd + offsetof(RenderDevice, fur_layer_position[0]), R<u32>(st + offsetof(FurState, position_x)));
                W<u32>(rd + offsetof(RenderDevice, fur_layer_position[1]), R<u32>(st + offsetof(FurState, position_y)));
                W<u32>(rd + offsetof(RenderDevice, fur_layer_position[2]), R<u32>(st + offsetof(FurState, position_z)));
                W<u32>(rd + offsetof(RenderDevice, fur_layer_position[3]), 0x3f800000u);
                const float a = sin1(s * R<float>(st + offsetof(FurState, wave_scale)));
                const float b = sin1(s);
                const float d = a - b;
                const float inv = (d == 0.0f || std::isnan(d)) ? R<float>(Global(At::Number1E08)) : R<float>(Global(At::Number1_23)) / d;
                W<float>(rd + offsetof(RenderDevice, fur_wave_start), b);
                W<float>(rd + offsetof(RenderDevice, fur_wave_inverse_length), inv);
                W<u32>(rd + offsetof(RenderDevice, fur_shape_word), R<u32>(st + offsetof(FurState, shape_word)));
                const float g = R<float>(st + offsetof(FurState, strength));
                W<float>(rd + offsetof(RenderDevice, fur_layer_strength), g == 0.0f ? R<float>(Global(At::Number1EMinus05_18)) : g);
                for (u32 k = 0; k < 4; ++k) {
                    W<u32>(rd + offsetof(RenderDevice, fur_layer_index) + 4 * k, j);
                }
                {
                    const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(c, offsetof(ContextFunctions, update_buffer)))(c, R<u64>(rd + offsetof(RenderDevice, fur_layer_buffer)), 0, 0, rd + offsetof(RenderDevice, fur_layer_matrix), 0, 0);
                }
                std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, volume_colour[0])), reinterpret_cast<const void*>(fur + offsetof(VolumeMaterial, colour[0])), 0x10);
                W<float>(rd + offsetof(RenderDevice, volume_slice_count), static_cast<float>(R<s32>(fur + offsetof(VolumeMaterial, slice_count))));
                W<float>(rd + offsetof(RenderDevice, volume_texture_width), fw);
                W<float>(rd + offsetof(RenderDevice, volume_texture_height), fh);
                W<u32>(rd + offsetof(RenderDevice, volume_zero), 0);
                const u32 grid = R<u32>(R<u32>(fur + offsetof(VolumeMaterial, other_count_used)) != 0 ? fur + offsetof(VolumeMaterial, other_vertex_count) : fur + offsetof(VolumeMaterial, vertex_count));
                const float fa4 = R<float>(fur + offsetof(VolumeMaterial, radius));
                W<u32>(rd + offsetof(RenderDevice, particle_step_number), R<u32>(fur + offsetof(VolumeMaterial, shape_word)));
                W<float>(rd + offsetof(RenderDevice, particle_alive_count), static_cast<float>(static_cast<s64>(grid)));
                W<float>(rd + offsetof(RenderDevice, particle_radius_squared), fa4 * fa4);
                W<u32>(rd + offsetof(RenderDevice, particle_seed), R<u32>(fur + offsetof(VolumeMaterial, shadow_word)));
                std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, particle_values[0])), reinterpret_cast<const void*>(fur + offsetof(VolumeMaterial, light_row[0])), 0x10);
                W<u32>(rd + offsetof(RenderDevice, particle_words[0]), R<u32>(fur + offsetof(VolumeMaterial, shadow_words[0])));
                W<u32>(rd + offsetof(RenderDevice, particle_words[1]), R<u32>(fur + offsetof(VolumeMaterial, shadow_words[1])));
                W<u64>(rd + offsetof(RenderDevice, particle_zero), 0);
                std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, particle_matrix[0])), reinterpret_cast<const void*>(fur + offsetof(VolumeMaterial, matrix[0])), 0x40);
                const u64 o2 = R<u64>(R<u64>(view + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, settings));
                const u32 first = R<u32>(part + offsetof(InstanceRecord, first_index));
                W<u32>(rd + offsetof(RenderDevice, volume_colour_words[0]), R<u32>(fur + offsetof(VolumeMaterial, more_colour_words[2])));
                W<u32>(rd + offsetof(RenderDevice, volume_colour_words[1]), R<u32>(fur + offsetof(VolumeMaterial, colour_words)));
                W<u32>(rd + offsetof(RenderDevice, volume_colour_words[2]), R<u32>(fur + offsetof(VolumeMaterial, more_colour_words[0])));
                W<u32>(rd + offsetof(RenderDevice, volume_colour_words[3]), R<u32>(fur + offsetof(VolumeMaterial, more_colour_words[1])));
                const s32 cnt = R<u64>(fur + offsetof(VolumeMaterial, noise_holder)) != 0 ? R<s32>(R<u64>(fur + offsetof(VolumeMaterial, noise_holder)) + offsetof(Binding::VolumeNoiseHolder, value)) : 0;
                W<u64>(rd + offsetof(RenderDevice, volume_noise_pair[0]), R<u64>(fur + offsetof(VolumeMaterial, noise_words)));
                W<float>(rd + offsetof(RenderDevice, volume_noise_value), static_cast<float>(cnt));
                W<u32>(rd + offsetof(RenderDevice, volume_density_word), R<u32>(fur + offsetof(VolumeMaterial, density_word)));
                W<u32>(rd + offsetof(RenderDevice, volume_noise_words[0]), R<u32>(o2 + offsetof(EnvironmentSettings, volume_noise_words[0])));
                W<u32>(rd + offsetof(RenderDevice, volume_noise_words[1]), R<u32>(o2 + offsetof(EnvironmentSettings, volume_noise_words[1])));
                W<u32>(rd + offsetof(RenderDevice, volume_noise_words[2]), R<u32>(o2 + offsetof(EnvironmentSettings, volume_noise_words[2])));
                W<u32>(rd + offsetof(RenderDevice, volume_step_word), R<u32>(fur + offsetof(VolumeMaterial, step_word)));
                W<u32>(rd + offsetof(RenderDevice, volume_fade_words[0]), R<u32>(fur + offsetof(VolumeMaterial, fade_words[0])));
                W<u32>(rd + offsetof(RenderDevice, volume_fade_words[1]), R<u32>(fur + offsetof(VolumeMaterial, fade_words[1])));
                W<u32>(rd + offsetof(RenderDevice, volume_fade_words[2]), R<u32>(fur + offsetof(VolumeMaterial, fade_words[2])));
                W<float>(rd + offsetof(RenderDevice, volume_part_start_number), static_cast<float>(static_cast<s64>(first)));
                W<u64>(rd + offsetof(RenderDevice, particle_scroll_words[0]), R<u64>(fur + offsetof(VolumeMaterial, scroll_words[0])));
                W<u64>(rd + offsetof(RenderDevice, particle_other_scroll_words[0]), R<u64>(fur + offsetof(VolumeMaterial, other_scroll_words[0])));
                W<float>(rd + offsetof(RenderDevice, particle_scaled_values[0]), scale * R<float>(fur + offsetof(VolumeMaterial, scaled_values[0])));
                W<float>(rd + offsetof(RenderDevice, particle_scaled_values[1]), scale * R<float>(fur + offsetof(VolumeMaterial, scaled_values[1])));
                W<u32>(rd + offsetof(RenderDevice, particle_end_words[0]), R<u32>(fur + offsetof(VolumeMaterial, end_words[1])));
                W<u32>(rd + offsetof(RenderDevice, particle_end_words[1]), R<u32>(fur + offsetof(VolumeMaterial, end_words[0])));
                for (u32 k = 0; k < 3; ++k) {
                    W<u32>(rd + offsetof(RenderDevice, particle_light_words[0]) + 4 * k, R<u32>(fur + offsetof(VolumeMaterial, light_words[0]) + 4 * k));
                    W<u32>(rd + offsetof(RenderDevice, particle_second_light_words[0]) + 4 * k, R<u32>(fur + offsetof(VolumeMaterial, second_light_words[0]) + 4 * k));
                }
                W<u32>(rd + offsetof(RenderDevice, particle_light_words[3]), 0);
                W<u32>(rd + offsetof(RenderDevice, particle_second_light_words[3]), 0);
                std::memcpy(reinterpret_cast<void*>(rd + offsetof(RenderDevice, particle_second_matrix[0])), reinterpret_cast<const void*>(fur + offsetof(VolumeMaterial, second_matrix[0])), 0x40);
                W<u32>(rd + offsetof(RenderDevice, volume_count), first);
                W<u32>(rd + offsetof(RenderDevice, particle_live_count), 0);
                W<u32>(rd + offsetof(RenderDevice, particle_group_word), 0);
                W<u32>(rd + offsetof(RenderDevice, particle_zero_at_end), 0);
                {
                    const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(c, offsetof(ContextFunctions, update_buffer)))(c, R<u64>(rd + offsetof(RenderDevice, volume_constant_buffer)), 0, 0, rd + VolumeConstantsStart, 0, 0);
                }
                // the shell's stencil volume
                Rasterizer(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
                Blend(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, blend_states[7])), At::FurShellBlendFactor);
                DepthStencil(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[12])), 0);
                W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), 0);
                Topology(R<u64>(rd + offsetof(RenderDevice, context)), 4);
                VertexShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, vertex_shaders[VertexShader::fur_volume].shader)));
                PixelShader(R<u64>(rd + offsetof(RenderDevice, context)), 0);
                DrawAuto(R<u64>(rd + offsetof(RenderDevice, context)), 0x24, 0);
                // the shell
                Rasterizer(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
                Blend(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, blend_states[17])), At::FurShellBlendFactor);
                const u8 bits = R<u8>(part + offsetof(InstanceRecord, blend_bits));
                if (bits != blend_bits) {
                    const u64 state_at = (bits & 1) != 0 ? offsetof(RenderDevice, blend_states[17]) : (bits & 2) != 0 ? offsetof(RenderDevice, blend_states[18]) : (bits & 4) != 0 ? offsetof(RenderDevice, blend_states[19]) : offsetof(RenderDevice, blend_states[20]);
                    Blend(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + state_at), At::FurShellBlendFactor);
                    blend_bits = R<u8>(part + offsetof(InstanceRecord, blend_bits));
                }
                DepthStencil(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[14])), 1);
                {
                    const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
                    W<u64>(c + offsetof(GraphicsContext, vertex_buffers[0]), R<u64>(rd + offsetof(RenderDevice, quad_vertex_buffer)));
                    W<u32>(c + offsetof(GraphicsContext, vertex_strides[0]), 0x10);
                    W<u32>(c + offsetof(GraphicsContext, vertex_offsets[0]), 0);
                }
                W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[0])));
                Topology(R<u64>(rd + offsetof(RenderDevice, context)), 5);
                u32 none = 0;
                const u64 variant = CallA(At::FindShaderVariant, rd + offsetof(RenderDevice, shader_variants), fur, u64{0}, u64{0}, u64{0}, reinterpret_cast<u64>(&none), u64{0});
                if (variant != 0) {
                    VertexShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(variant + offsetof(ShaderVariant, vertex_shader)));
                    PixelShader(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(variant + offsetof(ShaderVariant, pixel_shader)));
                    DrawAuto(R<u64>(rd + offsetof(RenderDevice, context)), 4, 0);
                }
            }
        }
    }
    std::memset(reinterpret_cast<void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(u64) * 24);
}
/// TransparentList: a view's transparent lists in three parts (kinds k, k + 1, k + 2 with k = 6, or 9 for the second call): the full-resolution
/// list into the target set's targets; the low-resolution list (and, with fur on the second call, the fur shells) into render device + 0x40a0
/// at + 0x4090; the half-resolution list into + 0x40e8 at + 0x40d8; then both composed into the set's first target (FullScreenPass shaders 0x70
/// / 0x53). Depth for the small targets is downsampled first (DownsampleDepth) unless `keep_depth`.
void TransparentListPass(u64 rd, u64 set, u64 lights, u64 env_a, u64 env_b, u64 view, u32 flags, u32 second, u32 keep_depth) {
    const u32 sel = second != 0 ? 1 : 0;
    const u32 k_full = sel * 3 + 7, k_low = sel * 3 + 6, k_half = sel * 3 + 8;
    bool fur = R<u32>(view + offsetof(RenderView, draw_lists[DrawList::fur].count)) != 0 && second != 0;
    const auto count = [view](u32 k) { return R<u32>(view + offsetof(RenderView, draw_lists[DrawList::main].count) + sizeof(GameArray) * k); };
    const u32 n_half = count(k_half), n_low = count(k_low);
    if (count(k_full) != 0) {
        const u32 targets = std::min(R<u32>(set + offsetof(TargetSet, count)), 8u);
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(ctx + offsetof(GraphicsContext, target_count), targets);
        std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views)), reinterpret_cast<const void*>(set + offsetof(TargetSet, target_views)), 8ull * targets);
        if (targets < 8) {
            std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, target_views) + 8ull * targets), 0, 8ull * (8 - targets));
        }
        W<u8>(ctx + offsetof(GraphicsContext, targets_changed), 1);
        W<u64>(ctx + offsetof(GraphicsContext, depth_view), R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view)));
        W<u8>(ctx + offsetof(GraphicsContext, depth_view_changed), 1);
        Batch(rd, lights, env_a, env_b, view, flags, k_full, R<u32>(set + offsetof(TargetSet, width)), R<u32>(set + offsetof(TargetSet, height)));
    }
    if (!((n_half != 0 || n_low != 0) || fur)) {
        return;
    }
    u32 saved_count = std::min(R<u32>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, viewport_count)), 1u);
    alignas(8) float saved[6] = {};
    s64 w = 0, h = 0;
    if (saved_count != 0) {
        std::memcpy(saved, reinterpret_cast<const void*>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, viewports)), sizeof(ViewportRect));
        w = _mm_cvttss_si64(_mm_set_ss(saved[2]));
        h = _mm_cvttss_si64(_mm_set_ss(saved[3]));
    }
    CallA(At::SetShadowArea, rd, static_cast<u64>(w), static_cast<u64>(h));
    const u64 src = second != 0 ? env_b : env_a;
    const u64 src_depth = R<u64>(R<u64>(src + offsetof(DepthTarget, texture)) + offsetof(GpuTexture, shader_view));
    if (keep_depth == 0) {
        const u64 low = R<u64>(rd + offsetof(RenderDevice, small_targets[0].width));
        CallA(At::DownsampleDepth, rd, R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_write_view)), src_depth, low & 0xffffffffu, low >> 32);
        if (n_half != 0) {
            const u64 half = R<u64>(rd + offsetof(RenderDevice, small_targets[1].width));
            CallA(At::DownsampleDepth, rd, R<u64>(rd + offsetof(RenderDevice, small_targets[1].depth_write_view)), R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_shader_view)), half & 0xffffffffu, half >> 32);
        }
    }
    if (fur) {
        const float scale = (flags & 2) != 0 ? R<float>(Global(At::Number1_23)) : 0.0f;
        const u32 kinds[2] = {k_low, k_half};
        for (u32 level = 0; level < 2; ++level) {
            const u64 at = rd + sizeof(SmallTarget) * level;
            ClearTarget(rd, R<u64>(at + offsetof(RenderDevice, small_targets[0].target_view)));
            const u64 rtv = R<u64>(at + offsetof(RenderDevice, small_targets[0].target_view));
            Target1(rd, rtv, R<u64>(at + offsetof(RenderDevice, small_targets[0].depth_view)));
            Viewport(R<u64>(rd + offsetof(RenderDevice, context)), R<u32>(at + offsetof(RenderDevice, small_targets[0].width)), R<u32>(at + offsetof(RenderDevice, small_targets[0].height)));
            Batch(rd, lights, env_a, env_b, view, flags, kinds[level], R<u32>(at + offsetof(RenderDevice, small_targets[0].width)), R<u32>(at + offsetof(RenderDevice, small_targets[0].height)));
            if (level == 0) {
                Target1(rd, rtv, R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_view)));
                FurShells(rd, lights, view, set, scale);
            }
        }
    } else {
        if (count(k_low) != 0) {
            ClearTarget(rd, R<u64>(rd + offsetof(RenderDevice, small_targets[0].target_view)));
            Target1(rd, R<u64>(rd + offsetof(RenderDevice, small_targets[0].target_view)), R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_view)));
            const u64 size = R<u64>(rd + offsetof(RenderDevice, small_targets[0].width));
            Viewport(R<u64>(rd + offsetof(RenderDevice, context)), static_cast<u32>(size), static_cast<u32>(size >> 32));
            Batch(rd, lights, env_a, env_b, view, flags, k_low, static_cast<u32>(size), static_cast<u32>(size >> 32));
        }
        ClearTarget(rd, R<u64>(rd + offsetof(RenderDevice, small_targets[1].target_view)));
        Target1(rd, R<u64>(rd + offsetof(RenderDevice, small_targets[1].target_view)), R<u64>(rd + offsetof(RenderDevice, small_targets[1].depth_view)));
        const u64 size = R<u64>(rd + offsetof(RenderDevice, small_targets[1].width));
        Viewport(R<u64>(rd + offsetof(RenderDevice, context)), static_cast<u32>(size), static_cast<u32>(size >> 32));
        Batch(rd, lights, env_a, env_b, view, flags, k_half, static_cast<u32>(size), static_cast<u32>(size >> 32));
    }
    {
        const u64 ctx = R<u64>(rd + offsetof(RenderDevice, context));
        W<u32>(ctx + offsetof(GraphicsContext, viewport_count), saved_count);
        if (saved_count != 0) {
            std::memcpy(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, viewports)), saved, sizeof(ViewportRect) * saved_count);
        }
        W<u8>(ctx + offsetof(GraphicsContext, viewports_changed), 1);
    }
    Blend(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, blend_states[21])), At::FurShellBlendFactor);
    Rasterizer(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
    DepthStencil(R<u64>(rd + offsetof(RenderDevice, context)), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[1])), 0);
    Target1(rd, R<u64>(set + offsetof(TargetSet, target_views[0])), R<u64>(R<u64>(rd + offsetof(RenderDevice, depth_copy)) + offsetof(DepthTarget, depth_view)));
    {
        const u64 c = R<u64>(rd + offsetof(RenderDevice, context));
        W<u64>(c + offsetof(GraphicsContext, vertex_buffers[0]), R<u64>(rd + offsetof(RenderDevice, quad_vertex_buffer)));
        W<u32>(c + offsetof(GraphicsContext, vertex_strides[0]), 0x10);
        W<u32>(c + offsetof(GraphicsContext, vertex_offsets[0]), 0);
    }
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, vertex_layout), R<u64>(rd + offsetof(RenderDevice, vertex_layouts[0])));
    W<u64>(R<u64>(rd + offsetof(RenderDevice, context)) + offsetof(GraphicsContext, pixel_constant_buffers[0]), R<u64>(rd + offsetof(RenderDevice, frame_constant_buffer)));
    fur = fur || n_low != 0;
    if (fur) {
        CallA(At::FullScreenPass, rd, u64{0x70}, R<u64>(rd + offsetof(RenderDevice, small_targets[0].shader_view)), R<u64>(rd + offsetof(RenderDevice, small_targets[0].depth_shader_view)), src_depth, u64{0});
    }
    if (n_half != 0) {
        CallA(At::FullScreenPass, rd, u64{0x53}, R<u64>(rd + offsetof(RenderDevice, small_targets[1].shader_view)), u64{0}, u64{0}, u64{0});
    }
}

// ----- call hooks -----
u64 Ctx(u64 rd) {
    return R<u64>(rd + offsetof(RenderDevice, context));
}
u64 PS4_SYSV_ABI SunShadowMaskHook(u64 rd, u64 mask, u64 depth, u64 depth_view, u64 view, u64 a5, u64, u64) {
    return Run("sun_mask", "PassSunShadowMask", Ctx(rd), {rd, mask, depth, depth_view, view, a5, 0, 0, 0},
               [&] { SunShadowMask(rd, mask, depth, depth_view, view); });
}
u64 PS4_SYSV_ABI DownsampleDepthHook(u64 rd, u64 target, u64 source, u64 w, u64 h, u64 a5, u64, u64) {
    return Run("downsample", "PassDownsampleDepth", Ctx(rd), {rd, target, source, w, h, a5, 0, 0, 0},
               [&] { DownsampleDepth(rd, target, source, static_cast<u32>(w), static_cast<u32>(h)); });
}
u64 PS4_SYSV_ABI FullscreenTriHook(u64 rd, u64 shader, u64 s0, u64 s1, u64 s2, u64 s3, u64, u64) {
    return Run("fullscreen", "PassFullscreenTri", Ctx(rd), {rd, shader, s0, s1, s2, s3, 0, 0, 0},
               [&] { FullscreenTri(rd, static_cast<u32>(shader), s0, s1, s2, s3); });
}
u64 PS4_SYSV_ABI DebugTargetQuadHook(u64 rd, u64 srv, u64 matrix, u64 rect, u64 level, u64 a5, u64, u64) {
    return Run("debug_quad", "PassDebugTargetQuad", Ctx(rd), {rd, srv, matrix, rect, level, a5, 0, 0, 0},
               [&] { DebugTargetQuad(rd, srv, matrix, rect, static_cast<u32>(level)); });
}
u64 PS4_SYSV_ABI SpareTargetHook(u64 rd, u64 w, u64 h, u64, u64, u64, u64, u64) {
    // device creation only (no context state): ours always, also under a verify of its caller
    SpareTarget(rd, static_cast<u32>(w), static_cast<u32>(h));
    CounterOf("spare_target").runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI LightingFallbackHook(u64 rd, u64 set, u64 a2, u64 a3, u64 a4, u64 a5, u64, u64) {
    return Run("lighting_fallback", "PassLightingFallback", Ctx(rd), {rd, set, a2, a3, a4, a5, 0, 0, 0}, [&] { LightingFallback(rd, set); });
}

u64 PS4_SYSV_ABI ShadowSlotPassHook(u64 rd, u64 view, u64 kind, u64 a3, u64 a4, u64 a5, u64, u64) {
    return Run("shadow_slot", "PassShadowSlot", Ctx(rd), {rd, view, kind, a3, a4, a5, 0, 0, 0}, [&] { ShadowSlotPass(rd, view, static_cast<s32>(kind)); });
}
u64 PS4_SYSV_ABI IndexedAutoHook(u64 rd, u64 view, u64 kind, u64 flags, u64 a4, u64 a5, u64, u64) {
    return Run("indexed_auto", "PassIndexedAuto", Ctx(rd), {rd, view, kind, flags, a4, a5, 0, 0, 0},
               [&] { IndexedAutoPasses(rd, view, static_cast<s32>(kind), static_cast<u32>(flags)); });
}
u64 PS4_SYSV_ABI SkyboxCloudHook(u64 rd, u64 w, u64 h, u64 samples, u64, u64, u64, u64) {
    // resources and one clear only: ours always (the clear is a context call, the same in either run)
    SkyboxCloud(rd, static_cast<u32>(w), static_cast<u32>(h), static_cast<u32>(samples));
    CounterOf("skybox").runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI ShadowedLightMaskHook(u64 rd, u64 view, u64 mask, u64 depth, u64 depth_view, u64 slot, u64, u64 caller_rsp) {
    const u64 from_volume = R<u32>(caller_rsp);
    return Run("light_mask", "PassShadowedLightMask", Ctx(rd), {rd, view, mask, depth, depth_view, slot, from_volume, 0, 0},
               [&] { ShadowedLightMask(rd, view, mask, depth, depth_view, static_cast<u32>(slot), static_cast<u32>(from_volume)); });
}
u64 PS4_SYSV_ABI ForwardConstantsHook(u64 rd, u64 lights, u64 view, u64 mode, u64, u64, u64, u64) {
    return Run("forward_constants", "PassForwardConstants", Ctx(rd), {rd, lights, view, mode, 0, 0, 0, 0, 0},
               [&] { ForwardConstants(rd, lights, view, static_cast<u32>(mode)); });
}
u64 PS4_SYSV_ABI TransparentListHook(u64 rd, u64 set, u64 lights, u64 env_a, u64 env_b, u64 view, u64, u64 caller_rsp) {
    const u32 flags = NativeDraw::StackArgument<u32>(caller_rsp, 0), second = NativeDraw::StackArgument<u32>(caller_rsp, 1), keep_depth = NativeDraw::StackArgument<u32>(caller_rsp, 2);
    return Run("transparent", "PassTransparentList", Ctx(rd), {rd, set, lights, env_a, env_b, view, flags, second, keep_depth},
               [&] { TransparentListPass(rd, set, lights, env_a, env_b, view, flags, second, keep_depth); });
}
} // namespace

bool EngineDraw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (dry_snaps != nullptr) {
        dry_snaps->push_back(TakeSnap(ctx, kind, a1, a2, a3));
        return true; // our dry run: recorded, not drawn
    }
    if (engine_snaps != nullptr) {
        engine_snaps->push_back(TakeSnap(ctx, kind, a1, a2, a3));
    }
    return false;
}

u64 FindHandler(const char* name) {
    const std::string n = name;
    if (n == "pass_sun_mask") {
        return reinterpret_cast<u64>(&SunShadowMaskHook);
    }
    if (n == "pass_downsample") {
        return reinterpret_cast<u64>(&DownsampleDepthHook);
    }
    if (n == "pass_fullscreen") {
        return reinterpret_cast<u64>(&FullscreenTriHook);
    }
    if (n == "pass_debug_quad") {
        return reinterpret_cast<u64>(&DebugTargetQuadHook);
    }
    if (n == "pass_spare_target") {
        return reinterpret_cast<u64>(&SpareTargetHook);
    }
    if (n == "pass_lighting_fallback") {
        return reinterpret_cast<u64>(&LightingFallbackHook);
    }
    if (n == "pass_shadow_slot") {
        return reinterpret_cast<u64>(&ShadowSlotPassHook);
    }
    if (n == "pass_indexed_auto") {
        return reinterpret_cast<u64>(&IndexedAutoHook);
    }
    if (n == "pass_skybox") {
        return reinterpret_cast<u64>(&SkyboxCloudHook);
    }
    if (n == "pass_light_mask") {
        return reinterpret_cast<u64>(&ShadowedLightMaskHook);
    }
    if (n == "pass_forward_constants") {
        return reinterpret_cast<u64>(&ForwardConstantsHook);
    }
    if (n == "pass_transparent") {
        return reinterpret_cast<u64>(&TransparentListHook);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out;
    std::lock_guard lock{counters_mutex};
    out["legacy"] = false;
    for (const auto& [n, c] : counters) {
        out[n] = {{"ours", c->runs.load()}, {"engine", 0}, {"verify", {c->verify_runs.load(), c->verify_diffs.load()}}};
    }
    out["first_diff"] = first_diff;
    return out;
}

} // namespace Core::NativePassLoops
