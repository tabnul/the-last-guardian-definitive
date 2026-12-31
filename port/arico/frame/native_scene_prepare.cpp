// SPDX-License-Identifier: GPL-2.0-or-later
// See native_scene_prepare.h. Written from the engine's code.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "base/log.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/allocator.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/light.h"
#include "arico/binding/overlay.h"
#include "arico/binding/scene.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/frame/native_scene_prepare.h"
#include "arico/diag/picks.h"

namespace Core::NativeScenePrepare {
using namespace Core::Binding;
using namespace Core::NativeGuest;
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
    return Listed("TLG_SCENE_PREPARE_VERIFY", name);
}

std::atomic<u64> prepare_runs{0}, gather_runs{0};
std::atomic<u64> geometry_checks{0}, geometry_diffs{0}, gather_checks{0}, gather_diffs{0}, overlay_layers{0}, overlay_vertices{0};
std::mutex diff_mutex;
std::string first_diff;
void NoteDiff(const std::string& s) {
    std::lock_guard lock{diff_mutex};
    if (first_diff.empty()) {
        first_diff = s;
    }
}

// ----- the engine's memory and reference helpers -----
u64 Allocator(u32 index) {
    return R<u64>(Global(At::Allocators) + 8ull * index);
}
/// The allocator that owns a block (its header 0x10 before: low byte 10 = a table allocator, index in the high half); 0 otherwise.
u64 OwnerOf(u64 block) {
    const u32 h = BlockWord(block);
    return (h & 0xff) == 10 ? Allocator(h >> 16) : 0;
}
/// An engine block given back: to its table allocator (virtual + 0x30), else marked and freed.
void FreeBlock(u64 block) {
    const u32 h = BlockWord(block);
    if ((h & 0xff) == 10) {
        if (const u64 a = Allocator(h >> 16); a != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(Vcall(a, offsetof(AllocatorFunctions, free)))(a, block, 1);
            return;
        }
    }
    W<u8>(BlockHeader(block), static_cast<u8>(h) | 0x80);
    CallA(At::Free, BlockHeader(block));
}
u64 AllocNew(u64 a, u32 size, u32 align) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, size, align, 1);
}
u64 AllocResize(u64 a, u64 block, u32 size, u32 align) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, block, size, align, 1);
}
void AddRef(u64 o) {
    if (o != 0 && R<u32>(o + offsetof(CountedObject, references)) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(o + offsetof(CountedObject, references))).fetch_add(1);
    }
}
/// A counted pointer slot set the engine's way: swapped in atomically, the new one referenced, the old one released.
void SetCounted(u64 slot, u64 value) {
    const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(value);
    if (value == old) {
        return;
    }
    AddRef(value);
    Release(old);
}
/// A counted-pointer array emptied and its capacity set to `n` (grown or shrunk in place by its allocator, or made by + 0x10's).
void ArrayResize(u64 a, u32 n) {
    ArrayReleaseAll(a);
    if (R<u32>(a + offsetof(GameArray, capacity)) == n) {
        return;
    }
    W<u32>(a + offsetof(GameArray, capacity), n);
    const u64 data = R<u64>(a);
    W<u64>(a, data == 0 ? AllocNew(Allocator(R<u32>(a + offsetof(GameArray, allocator))), n << 3, 8) : AllocResize(Allocator(AllocatorIndexOf(data)), data, n << 3, 8));
}
/// The guest thread's allocator index (0 without an allocator).
u32 ThreadAllocator() {
    const u64 b = R<u64>(ThreadAllocatorPlace());
    return b != 0 ? R<u32>(b + offsetof(HeapAllocator, table_index)) : 0;
}

// ----- A1b: the 2D overlay geometry -----
// A vertex: x, y, 0, colour, u, v.
struct Vertex {
    u32 x, y, z, colour, u, v;
};
static_assert(sizeof(Vertex) == 0x18);
u32 Bits(float f) {
    u32 b;
    std::memcpy(&b, &f, 4);
    return b;
}
float F(u32 b) {
    float f;
    std::memcpy(&f, &b, 4);
    return f;
}
/// One corner of a shape's ring: position, texture coordinates, the edge tangent (scaled by the corner's weight) and whether it curves.
struct Corner {
    float x, y, u, v, tx, ty;
    bool curved;
};
/// A layer's shapes (0x90 each: centre + 8 ring points, uv rectangle, colour, curved flag + 0x64, corner weights + 0x6c), quads (0x40:
/// 4 points, uv rectangle, colour) and triangles (0x3c: 3 points with uv and colour each) as triangle lists. Returns the vertex index after.
u32 LayerGeometry(u64 layer, Vertex* out, u32 at) {
    const u32 shapes = R<u32>(layer + offsetof(OverlayLayer, shapes.count)), quads = R<u32>(layer + offsetof(OverlayLayer, quads.count)), triangles = R<u32>(layer + offsetof(OverlayLayer, triangles.count));
    for (u32 s = 0; s < shapes; ++s) {
        const u64 S = R<u64>(layer) + sizeof(OverlayShape) * s;
        const float u0 = R<float>(S + offsetof(OverlayShape, first_texel.u)), v0 = R<float>(S + offsetof(OverlayShape, first_texel.v)), u1 = R<float>(S + offsetof(OverlayShape, last_texel.u)), v1 = R<float>(S + offsetof(OverlayShape, last_texel.v));
        const u32 colour = R<u32>(S + offsetof(OverlayShape, colour));
        const float uc = (u1 - u0) * 0.5f + u0;
        const float vc = (v1 - v0) * 0.5f + v0;
        const float px = R<float>(S), py = R<float>(S + offsetof(OverlayShape, centre.y));
        const float ring_u[8] = {u0, u0, uc, u1, u1, u1, uc, u0};
        const float ring_v[8] = {vc, v0, v0, v0, vc, v1, v1, v1};
        Corner c[9];
        const bool curved_shape = R<u8>(S + offsetof(OverlayShape, curved)) != 0;
        for (u32 k = 0; k < 8; ++k) {
            c[k].x = R<float>(S + offsetof(OverlayShape, ring[0].x) + 8 * k);
            c[k].y = R<float>(S + offsetof(OverlayShape, ring[0].y) + 8 * k);
            c[k].u = ring_u[k];
            c[k].v = ring_v[k];
            c[k].tx = c[k].ty = 0.0f;
            c[k].curved = false;
            if (curved_shape) {
                const float w = R<float>(S + offsetof(OverlayShape, corner_weights[0]) + 4 * k);
                const float dx = c[k].x - px;
                const float dy = c[k].y - py;
                const float l2 = dy * dy + dx * dx;
                const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(l2)));
                float n = (r * r * l2 + -3.0f) * r * -0.5f;
                float tx = F(Bits(dy * n) ^ 0x80000000u);
                float ty = n * dx;
                c[k].curved = 1.0f < w;
                if (c[k].curved) {
                    tx = w * tx;
                    ty = ty * w;
                }
                c[k].tx = tx;
                c[k].ty = ty;
            }
        }
        c[8] = c[0];
        const auto put = [&](float x, float y, float u, float v) { out[at++] = Vertex{Bits(x), Bits(y), 0, colour, Bits(u), Bits(v)}; };
        for (u32 k = 0; k < 8; ++k) {
            const Corner& a = c[k];
            const Corner& b = c[k + 1];
            if (!a.curved && !b.curved) {
                put(px, py, uc, vc);
                put(a.x, a.y, a.u, a.v);
                put(b.x, b.y, b.u, b.v);
                continue;
            }
            // the edge as a cubic between the two corners (their tangents), cut at 1/4, 1/2, 3/4: a fan of 4 triangles
            const float h0 = b.tx + a.tx + (a.x - b.x) + (a.x - b.x);
            const float h1 = (a.tx * -2.0f - b.tx) + (b.x - a.x) * 3.0f;
            const float g0 = b.ty + a.ty + (a.y - b.y) + (a.y - b.y);
            const float g1 = (a.ty * -2.0f - b.ty) + (b.y - a.y) * 3.0f;
            const float dv = b.v - a.v;
            const float du = b.u - a.u;
            const float q1x = a.tx * 0.25f + a.x + h1 * 0.0625f + h0 * 0.015625f;
            const float q1y = a.ty * 0.25f + a.y + g1 * 0.0625f + g0 * 0.015625f;
            const float q1u = 0.25f * du + a.u;
            const float q1v = 0.25f * dv + a.v;
            const float q2x = h0 * 0.125f + (a.tx * 0.5f + a.x + h1 * 0.25f);
            const float q2y = g0 * 0.125f + (a.ty * 0.5f + a.y + g1 * 0.25f);
            const float q3x = a.tx * 0.75f + a.x + 0.5625f * h1 + 0.421875f * h0;
            const float q3v = dv * 0.75f + a.v;
            const float q3y = a.ty * 0.75f + a.y + g1 * 0.5625f + 0.421875f * g0;
            const float q3u = du * 0.75f + a.u;
            const float q2u = du * 0.5f + a.u;
            const float q2v = dv * 0.5f + a.v;
            put(px, py, uc, vc);
            put(a.x, a.y, a.u, a.v);
            put(q1x, q1y, q1u, q1v);
            put(px, py, uc, vc);
            put(q1x, q1y, q1u, q1v);
            put(q2x, q2y, q2u, q2v);
            put(px, py, uc, vc);
            put(q2x, q2y, q2u, q2v);
            put(q3x, q3y, q3u, q3v);
            put(px, py, uc, vc);
            put(q3x, q3y, q3u, q3v);
            put(b.x, b.y, b.u, b.v);
        }
    }
    for (u32 q = 0; q < quads; ++q) {
        const u64 Q = R<u64>(layer + offsetof(OverlayLayer, quads.data)) + sizeof(OverlayQuad) * q;
        const u32 ua = R<u32>(Q + offsetof(OverlayQuad, first_texel.u)), va = R<u32>(Q + offsetof(OverlayQuad, first_texel.v)), ub = R<u32>(Q + offsetof(OverlayQuad, last_texel.u)), vb = R<u32>(Q + offsetof(OverlayQuad, last_texel.v)), colour = R<u32>(Q + offsetof(OverlayQuad, colour));
        const auto put = [&](u32 p, u32 u, u32 v) { out[at++] = Vertex{R<u32>(Q + sizeof(OverlayPoint) * p), R<u32>(Q + sizeof(OverlayPoint) * p + offsetof(OverlayPoint, y)), 0, colour, u, v}; };
        put(0, ua, va);
        put(1, ub, va);
        put(2, ub, vb);
        put(0, ua, va);
        put(2, ub, vb);
        put(3, ua, vb);
    }
    for (u32 t = 0; t < triangles; ++t) {
        const u64 T = R<u64>(layer + offsetof(OverlayLayer, triangles.data)) + sizeof(OverlayTriangle) * t;
        for (u32 p = 0; p < 3; ++p) {
            out[at++] = Vertex{R<u32>(T + sizeof(OverlayPoint) * p), R<u32>(T + sizeof(OverlayPoint) * p + offsetof(OverlayPoint, y)), 0, R<u32>(T + offsetof(OverlayTriangle, colours[0]) + 4 * p), R<u32>(T + offsetof(OverlayTriangle, texels[0].u) + 8 * p), R<u32>(T + offsetof(OverlayTriangle, texels[0].v) + 8 * p)};
        }
    }
    return at;
}
/// A layer's draw record (0x40: texture refs + 0 / + 8 from the layer's + 0x48 / + 0x50, rectangles + 0x10 / + 0x20, the texture table
/// handle + 0x30, + 0x34, first vertex + 0x38, triangle count + 0x3a) as plain values (the references are set by the caller).
void RecordValues(u64 layer, u8* record, u32 first, u32 end) {
    std::memset(record, 0, sizeof(OverlayRecord));
    std::memcpy(record, reinterpret_cast<const void*>(layer + offsetof(OverlayLayer, textures)), 8);
    std::memcpy(record + offsetof(OverlayRecord, textures[1]), reinterpret_cast<const void*>(layer + offsetof(OverlayLayer, textures[1])), 8);
    std::memcpy(record + offsetof(OverlayRecord, rectangles), reinterpret_cast<const void*>(layer + offsetof(OverlayLayer, rectangles)), sizeof(OverlayLayer::rectangles));
    std::memcpy(record + offsetof(OverlayRecord, texture_handle), reinterpret_cast<const void*>(layer + offsetof(OverlayLayer, texture_handle)), 8);
    const u16 f = static_cast<u16>(first), n = static_cast<u16>((end - static_cast<u16>(first)) / 3);
    std::memcpy(record + offsetof(OverlayRecord, first_vertex), &f, 2);
    std::memcpy(record + offsetof(OverlayRecord, triangle_count), &n, 2);
}
/// The texture table handle in a record (a count per handle in the engine's table NameReferences, 32 bytes apart; the last one frees it).
void SetTextureHandle(u64 slot, u32 handle) {
    if (R<u32>(slot) == handle) {
        return;
    }
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::NameReferences) + sizeof(NameEntry) * handle)).fetch_add(1);
    if (const u32 old = R<u32>(slot); old != 0) {
        if (std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::NameReferences) + sizeof(NameEntry) * old)).fetch_sub(1) == 1) {
            CallA(At::NameFree, u64{R<u32>(slot)});
        }
        W<u32>(slot, 0);
    }
    W<u32>(slot, handle);
}
void ResetBuffer(u64 b) {
    if (b != 0 && R<u32>(b + offsetof(GpuBufferObject, kind)) - 1u < 2u) {
        W<u32>(b + offsetof(GpuBufferObject, used_count), 0);
        W<u8>(b + offsetof(GpuBufferObject, state_bits), R<u8>(b + offsetof(GpuBufferObject, state_bits)) | 2);
    }
}
/// The overlay batch of this frame side (App + 0x78 [side]): its buffers reset, the draw records sized to the layer count, the vertices
/// built into the overlay vertex buffer (room for the most each layer can make), then the layers emptied (EmptyOverlayLayer) and the counts cleared.
void OverlayBatch(u64 batch) {
    if (R<u32>(batch + offsetof(Binding::OverlayBatch, quad_count)) != 0 || R<u32>(batch + offsetof(Binding::OverlayBatch, shape_count)) != 0 || R<u32>(batch + offsetof(Binding::OverlayBatch, triangle_count)) != 0) {
        const u64 buffers = R<u64>(batch + offsetof(Binding::OverlayBatch, buffers));
        ResetBuffer(R<u64>(buffers + offsetof(GpuBuffers, vertex_object)));
        ResetBuffer(R<u64>(buffers + offsetof(GpuBuffers, index_object)));
        ResetBuffer(R<u64>(buffers + offsetof(GpuBuffers, other_object)));
        const u32 layers = R<u32>(batch + offsetof(Binding::OverlayBatch, layers.count));
        for (u32 i = 0; i < R<u32>(batch + offsetof(Binding::OverlayBatch, records.count)); ++i) {
            CallA(At::DropOverlayRecord, R<u64>(batch + offsetof(Binding::OverlayBatch, records.data)) + u64{i} * sizeof(OverlayRecord));
        }
        W<u32>(batch + offsetof(Binding::OverlayBatch, records.count), 0);
        if (R<u32>(batch + offsetof(Binding::OverlayBatch, records.capacity)) != layers) {
            W<u32>(batch + offsetof(Binding::OverlayBatch, records.capacity), layers);
            const u64 records = R<u64>(batch + offsetof(Binding::OverlayBatch, records.data));
            W<u64>(batch + offsetof(Binding::OverlayBatch, records.data), records == 0 ? AllocNew(Allocator(R<u32>(batch + offsetof(Binding::OverlayBatch, records.allocator))), layers * u32{sizeof(OverlayRecord)}, 0x10)
                                              : AllocResize(OwnerOf(records), records, layers * u32{sizeof(OverlayRecord)}, 0x10));
        }
        if (layers != 0) {
            W<u32>(batch + offsetof(Binding::OverlayBatch, records.count), layers);
            for (u32 i = 0; i < R<u32>(batch + offsetof(Binding::OverlayBatch, records.count)); ++i) {
                std::memset(reinterpret_cast<void*>(R<u64>(batch + offsetof(Binding::OverlayBatch, records.data)) + u64{i} * sizeof(OverlayRecord)), 0, sizeof(OverlayRecord));
            }
        }
        const u64 vb = R<u64>(buffers + offsetof(GpuBuffers, vertex_object));
        const u32 need = R<u32>(batch + offsetof(Binding::OverlayBatch, triangle_count)) * 3 + R<u32>(batch + offsetof(Binding::OverlayBatch, shape_count)) * 0x60 + R<u32>(batch + offsetof(Binding::OverlayBatch, quad_count)) * 6;
        const u32 stride = R<u32>(vb + offsetof(GpuBufferObject, stride));
        const u32 room = R<u32>(vb + offsetof(GpuBufferObject, memory_size)) / stride;
        u64 out = 0;
        if (R<u32>(vb + offsetof(GpuBufferObject, used_count)) + need > room) {
            if (R<u32>(vb + offsetof(GpuBufferObject, kind)) == 2) {
                CallA(At::GrowVertexRing, vb + offsetof(GpuBufferObject, memory), u64{(room + need) * stride});
                TLG_C_PATH("a1bc_overlay_vb_growth", "overlay vertex ring grown to {:#x} bytes", (room + need) * stride);
                if (const u64 old = R<u64>(vb + offsetof(GpuBufferObject, buffer)); old != 0) {
                    if (const u64 owner = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, graphics)); owner != 0) {
                        CallA(At::ReleaseResource, owner, old);
                    }
                }
                W<u64>(vb + offsetof(GpuBufferObject, buffer), 0);
                out = u64{R<u32>(vb + offsetof(GpuBufferObject, stride)) * R<u32>(vb + offsetof(GpuBufferObject, used_count))} + R<u64>(vb + offsetof(GpuBufferObject, memory));
                W<u32>(vb + offsetof(GpuBufferObject, used_count), R<u32>(vb + offsetof(GpuBufferObject, used_count)) + need);
            }
        } else {
            out = u64{R<u32>(vb + offsetof(GpuBufferObject, used_count)) * stride} + R<u64>(vb + offsetof(GpuBufferObject, memory));
            W<u32>(vb + offsetof(GpuBufferObject, used_count), R<u32>(vb + offsetof(GpuBufferObject, used_count)) + need);
        }
        u32 at = 0;
        for (u32 i = 0; i < layers; ++i) {
            const u64 layer = R<u64>(batch) + sizeof(OverlayLayer) * i;
            const u64 record = R<u64>(batch + offsetof(Binding::OverlayBatch, records.data)) + u64{i} * sizeof(OverlayRecord);
            W<u16>(record + offsetof(OverlayRecord, first_vertex), static_cast<u16>(at));
            SetCounted(record, R<u64>(layer + offsetof(OverlayLayer, textures[0])));
            SetCounted(record + offsetof(OverlayRecord, textures[1]), R<u64>(layer + offsetof(OverlayLayer, textures[1])));
            std::memcpy(reinterpret_cast<void*>(record + offsetof(OverlayRecord, rectangles)), reinterpret_cast<const void*>(layer + offsetof(OverlayLayer, rectangles)), sizeof(OverlayRecord::rectangles));
            SetTextureHandle(record + offsetof(OverlayRecord, texture_handle), R<u32>(layer + offsetof(OverlayLayer, texture_handle)));
            W<u32>(record + offsetof(OverlayRecord, copied_word), R<u32>(layer + offsetof(OverlayLayer, copied_word)));
            at = LayerGeometry(layer, reinterpret_cast<Vertex*>(out), at);
            W<u16>(record + offsetof(OverlayRecord, triangle_count), static_cast<u16>((at - R<u16>(record + offsetof(OverlayRecord, first_vertex))) / 3));
        }
        overlay_layers.fetch_add(layers, std::memory_order_relaxed);
        overlay_vertices.fetch_add(at, std::memory_order_relaxed);
    }
    for (u32 i = 0; i < R<u32>(batch + offsetof(Binding::OverlayBatch, layers.count)); ++i) {
        CallA(At::EmptyOverlayLayer, R<u64>(batch) + sizeof(OverlayLayer) * i);
    }
    W<u32>(batch + offsetof(Binding::OverlayBatch, layers.count), 0);
    std::memset(reinterpret_cast<void*>(batch + offsetof(Binding::OverlayBatch, emptied_value)), 0, 0x10);
    W<u32>(batch + offsetof(Binding::OverlayBatch, triangle_count), 0);
}
/// The scene's per-frame reference list (+ 0x1d8, count + 0x1e0) when a frame is out (App + 0x68 [App + 0x8c]): emptied, or with
/// App + 0xe8 -> + 0x6c bit 8 only its empty slots dropped (the last one moved into each).
void SceneRefs(u64 scene) {
    const u64 app = R<u64>(Global(At::App));
    if (R<u64>(app + offsetof(GameApp, frame_records[0]) + 8ull * R<u32>(app + offsetof(GameApp, frame_index))) == 0) {
        return;
    }
    if ((R<u8>(R<u64>(app + offsetof(GameApp, config)) + offsetof(GameConfig, flags)) & 8) == 0) {
        ArrayReleaseAll(scene + offsetof(Scene, lists.batch_items));
        return;
    }
    u32 n = R<u32>(scene + offsetof(Scene, lists.batch_items.count));
    if (n == 0) {
        return;
    }
    TLG_C_PATH("a1bc_ref_compaction", "reference list compaction ({} entries)", n);
    u32 i = 0;
    do {
        while (R<u64>(R<u64>(scene + offsetof(Scene, lists.batch_items.data)) + 8ull * static_cast<s32>(i)) == 0) {
            const u64 data = R<u64>(scene + offsetof(Scene, lists.batch_items.data));
            if (i < n - 1) {
                SetCounted(data + 8ull * i, R<u64>(data + 8ull * (n - 1)));
            }
            const u64 last_slot = R<u64>(scene + offsetof(Scene, lists.batch_items.data)) + 8ull * (R<u32>(scene + offsetof(Scene, lists.batch_items.count)) - 1);
            if (const u64 o = R<u64>(last_slot); o != 0) {
                W<u64>(last_slot, 0);
                Release(o);
            }
            n = R<u32>(scene + offsetof(Scene, lists.batch_items.count)) - 1;
            W<u32>(scene + offsetof(Scene, lists.batch_items.count), n);
            if (n <= i) {
                return;
            }
        }
        ++i;
    } while (i < n);
}
/// A1b: the scene's per-frame preparation.
void PrepareScene(u64 scene) {
    const float frame_time = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    if (const u64 x = R<u64>(scene + offsetof(Scene, ripples)); x != 0) {
        CallA(At::StepRipples, x);
    }
    // the live objects of DecalGroupClass with + 0x24 bit 0 told the frame time (virtual + 0x50)
    struct alignas(8) List {
        u64 data;
        u32 count, capacity, allocator, zero;
    } list{0, 0, 0, ThreadAllocator(), 0};
    const u32 n = static_cast<u32>(CallA(At::LiveObjectsOfClass, R<u64>(Global(At::DecalGroupClass)), reinterpret_cast<u64>(&list)));
    for (u32 i = 0; i < n; ++i) {
        const u64 o = R<u64>(list.data + 8ull * static_cast<s32>(i));
        if ((R<u8>(o + offsetof(NodeObject, tick_bits)) & 1) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, offsetof(DecalGroupFunctions, step)))(o, frame_time);
        }
    }
    if (list.data != 0) {
        FreeBlock(list.data);
    }
    CallA(At::ClearInstanceGroups, scene + offsetof(Scene, lists.second_instance_groups.data));
    const u64 app = R<u64>(Global(At::App));
    const u32 side = 1 - R<u32>(app + offsetof(GameApp, overlay_index));
    W<u32>(app + offsetof(GameApp, overlay_index), side);
    OverlayBatch(R<u64>(app + offsetof(GameApp, overlay_batches[0]) + 8ull * side));
    SceneRefs(scene);
}

// ----- A1c: the scene's object lists -----
/// every list of the scene's list block (scene + 0x70) emptied; the locked one (+ 0x1c8) under its lock, the counted pointer
/// + 0x1f8 dropped, + 0x2a8 = 0.
void ClearLists(u64 l) {
    for (u32 k = 0; k < 13; ++k) {
        ArrayReleaseAll(l + offsetof(SceneLists, view_lists) + sizeof(GameArray) * k);
    }
    for (const u32 at : {u32{offsetof(SceneLists, lights)}, u32{offsetof(SceneLists, second_instance_groups)}, u32{offsetof(SceneLists, skinned_objects)}, u32{offsetof(SceneLists, skin_job_objects)}}) {
        ArrayReleaseAll(l + at);
    }
    ArrayLock(l + offsetof(SceneLists, skin_setup_objects));
    ArrayReleaseAll(l + offsetof(SceneLists, skin_setup_objects));
    ArrayUnlock(l + offsetof(SceneLists, skin_setup_objects));
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(l + offsetof(SceneLists, gathered_word))).exchange(0));
    for (const u32 at : {u32{offsetof(SceneLists, batch_items)}, u32{offsetof(SceneLists, instance_groups)}, u32{offsetof(SceneLists, custom_objects)}, u32{offsetof(SceneLists, decal_groups)}, u32{offsetof(SceneLists, probe_objects)}, u32{offsetof(SceneLists, second_probe_objects)}, u32{offsetof(SceneLists, item_objects)}, u32{offsetof(SceneLists, volumes)}, u32{offsetof(SceneLists, custom_items)}, u32{offsetof(SceneLists, light_probes)}}) {
        ArrayReleaseAll(l + at);
    }
    W<u32>(l + offsetof(SceneLists, camera_cut), 0);
}
void VisitInto(u64 class_global, u64 filter, u64 list) {
    CallA(At::VisitAll, R<u64>(Global(class_global)), Global(filter), list);
}
u32 ClassCount(u64 class_global) {
    return R<u32>(R<u64>(Global(class_global)) + offsetof(ClassRecord, live_objects));
}
/// A1c: under the scene lock (+ 0): the 13 view-list counts kept (KeptViewListCounts..), every list emptied, the gather lists
/// sized to their class counts (and the 13 view lists to the kept counts), the classes visited into them with the engine's filters,
/// the pending objects (SelectedObjects) added, the selected objects of + 0x70 (+ 0x23c == 1, + 0x238 bit 1, not + 0x240 bit 0, + 0x21c)
/// taken out, sorted (CompareLights) and the first 4 put back; the objects of + 0x2d0 with + 0x240 == 0 synced (SyncObject).
void GatherScene(u64 s) {
    {
        std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(s));
        u32 tries = 0;
        for (;;) {
            u32 expected = 0;
            if (lock.compare_exchange_strong(expected, 1)) {
                break;
            }
            Backoff(tries);
        }
    }
    for (u32 k = 0; k < 13; ++k) {
        W<u32>(Global(At::KeptViewListCounts) + 4 * k, R<u32>(s + offsetof(Scene, lists.view_lists[0].count) + sizeof(GameArray) * k));
    }
    ClearLists(s + offsetof(Scene, lists));
    ArrayResize(s + offsetof(Scene, lists.lights), ClassCount(At::LightClass));
    ArrayResize(s + offsetof(Scene, lists.decal_groups), ClassCount(At::DecalGroupClass));
    ArrayResize(s + offsetof(Scene, lists.probe_objects), ClassCount(At::SceneSecondGatheredClass));
    ArrayResize(s + offsetof(Scene, lists.light_probes), ClassCount(At::LightProbeClass));
    for (u32 k = 0; k < 13; ++k) {
        ArrayResize(s + offsetof(Scene, lists.view_lists) + sizeof(GameArray) * k, R<u32>(Global(At::KeptViewListCounts) + 4 * k));
    }
    VisitInto(At::LightClass, At::KeepLight, s + offsetof(Scene, lists.lights));
    VisitInto(At::DecalGroupClass, At::KeepDecalGroup, s + offsetof(Scene, lists.decal_groups));
    VisitInto(At::SceneSecondGatheredClass, At::KeepSecondGathered, s + offsetof(Scene, lists.probe_objects));
    VisitInto(At::SceneFirstGatheredClass, At::KeepFirstGathered, s + offsetof(Scene, lists.custom_objects));
    VisitInto(At::SceneVolumeClass, At::KeepVolume, s + offsetof(Scene, lists.volumes));
    VisitInto(At::SceneThirdGatheredClass, At::KeepThirdGathered, s + offsetof(Scene, lists.item_objects));
    CallA(At::BeforeSelectedObjects);
    for (u64 j = 0; j < R<u32>(Global(At::SelectedObjectCount)); ++j) {
        if (static_cast<u32>(CallA(At::KeepSelectedObject, R<u64>(R<u64>(Global(At::SelectedObjects)) + 8 * j), s + offsetof(Scene, lists))) == 0) {
            break;
        }
    }
    {
        u32 one = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::SelectionLock))).compare_exchange_strong(one, 0);
    }
    ArrayLock(s + offsetof(Scene, lists.skin_setup_objects));
    VisitInto(At::SkinnedClass, At::KeepSkinned, s + offsetof(Scene, lists));
    ArrayUnlock(s + offsetof(Scene, lists.skin_setup_objects));
    VisitInto(At::DrawItemClass, At::KeepDrawItem, s + offsetof(Scene, lists));
    VisitInto(At::LightProbeClass, At::KeepLightProbe, s + offsetof(Scene, lists.light_probes));
    VisitInto(At::SceneFourthGatheredClass, At::KeepFourthGathered, s + offsetof(Scene, lists.custom_items));
    // the selected objects
    const u32 alloc = ThreadAllocator();
    u64 base = AllocNew(Allocator(alloc), 0x40, 8);
    u32 capacity = 8, taken = 0;
    for (s32 i = static_cast<s32>(R<u32>(s + offsetof(Scene, lists.lights.count))) - 1; i >= 0; --i) {
        u64 o = R<u64>(R<u64>(s + offsetof(Scene, lists.lights.data)) + 8ll * i);
        if (!(R<u32>(o + offsetof(Light, light_kind)) == 1 && (R<u8>(o + offsetof(Light, shadow_flags)) & 2) != 0 && (R<u8>(o + offsetof(Light, light_flags)) & 1) == 0 && R<u32>(o + offsetof(Light, has_drawable)) != 0)) {
            continue;
        }
        const u32 next = taken + 1;
        if (capacity < next) {
            capacity = std::min((next >> 1) + 1, 0x80000u) + next;
            if (capacity > 0x1ffffffeu) {
                capacity = 0x1fffffff;
            }
            base = base == 0 ? AllocNew(Allocator(alloc), capacity * 8, 8) : AllocResize(OwnerOf(base), base, capacity * 8, 8);
            o = R<u64>(R<u64>(s + offsetof(Scene, lists.lights.data)) + 8ll * i);
        }
        W<u64>(base + 8ull * taken, o);
        AddRef(o);
        taken = next;
        const u32 count = R<u32>(s + offsetof(Scene, lists.lights.count));
        if (static_cast<u32>(i) < count - 1) {
            const u64 data = R<u64>(s + offsetof(Scene, lists.lights.data));
            SetCounted(data + 8ull * static_cast<u32>(i), R<u64>(data + 8ull * (count - 1)));
        }
        const u64 last_slot = R<u64>(s + offsetof(Scene, lists.lights.data)) + 8ull * (R<u32>(s + offsetof(Scene, lists.lights.count)) - 1);
        if (const u64 last = R<u64>(last_slot); last != 0) {
            W<u64>(last_slot, 0);
            Release(last);
        }
        W<u32>(s + offsetof(Scene, lists.lights.count), R<u32>(s + offsetof(Scene, lists.lights.count)) - 1);
    }
    if (taken != 0) {
        CallA(At::Sort, base, u64{taken}, u64{8}, Global(At::CompareLights));
        const u32 keep = std::min(taken, 4u);
        for (u32 j = 0; j < keep; ++j) {
            CallA(At::PutLightBack, s + offsetof(Scene, lists.lights), base + 8ull * j);
        }
        for (u32 j = 0; j < taken; ++j) {
            if (const u64 o = R<u64>(base + 8ull * j); o != 0) {
                W<u64>(base + 8ull * j, 0);
                Release(o);
            }
        }
    }
    if (base != 0) {
        FreeBlock(base);
    }
    for (u32 i = 0; i < R<u32>(s + offsetof(Scene, lists.volumes.count)); ++i) {
        const u64 o = R<u64>(R<u64>(s + offsetof(Scene, lists.volumes.data)) + 8ll * static_cast<s32>(i));
        if (R<u32>(o + offsetof(Light, light_flags)) == 0) {
            CallA(At::SyncObject, o);
        }
    }
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(s)).compare_exchange_strong(held, 0);
}

// ----- the checks -----
/// A1b check: the engine's function runs; before it, our geometry of the same batch is built into a scratch copy and compared with the
/// vertices and records the engine wrote.
void PrepareChecked(u64 scene, u64 original) {
    const u64 app = R<u64>(Global(At::App));
    const u64 batch = R<u64>(app + offsetof(GameApp, overlay_batches[0]) + 8ull * (1 - R<u32>(app + offsetof(GameApp, overlay_index))));
    const bool content = R<u32>(batch + offsetof(Binding::OverlayBatch, quad_count)) != 0 || R<u32>(batch + offsetof(Binding::OverlayBatch, shape_count)) != 0 || R<u32>(batch + offsetof(Binding::OverlayBatch, triangle_count)) != 0;
    std::vector<Vertex> vertices;
    std::vector<u8> records;
    u32 start = 0;
    u64 vb = 0;
    if (content) {
        vb = R<u64>(R<u64>(batch + offsetof(Binding::OverlayBatch, buffers)) + offsetof(GpuBuffers, vertex_object));
        start = R<u32>(vb + offsetof(GpuBufferObject, kind)) - 1u < 2u ? 0 : R<u32>(vb + offsetof(GpuBufferObject, used_count));
        const u32 need = R<u32>(batch + offsetof(Binding::OverlayBatch, triangle_count)) * 3 + R<u32>(batch + offsetof(Binding::OverlayBatch, shape_count)) * 0x60 + R<u32>(batch + offsetof(Binding::OverlayBatch, quad_count)) * 6;
        vertices.assign(need, Vertex{});
        const u32 layers = R<u32>(batch + offsetof(Binding::OverlayBatch, layers.count));
        records.assign(sizeof(OverlayRecord) * layers, 0);
        u32 at = 0;
        for (u32 i = 0; i < layers; ++i) {
            const u64 layer = R<u64>(batch) + sizeof(OverlayLayer) * i;
            const u32 first = at;
            at = LayerGeometry(layer, vertices.data(), at);
            RecordValues(layer, records.data() + sizeof(OverlayRecord) * i, first, at);
        }
        vertices.resize(at);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(original)(scene);
    if (!content) {
        return;
    }
    geometry_checks.fetch_add(1, std::memory_order_relaxed);
    const u64 out = R<u64>(vb + offsetof(GpuBufferObject, memory)) + u64{R<u32>(vb + offsetof(GpuBufferObject, stride))} * start;
    const u64 engine_records = R<u64>(batch + offsetof(Binding::OverlayBatch, records.data));
    bool same = std::memcmp(vertices.data(), reinterpret_cast<const void*>(out), vertices.size() * sizeof(Vertex)) == 0;
    std::string what;
    if (!same) {
        for (size_t v = 0; v < vertices.size(); ++v) {
            if (std::memcmp(&vertices[v], reinterpret_cast<const void*>(out + v * sizeof(Vertex)), sizeof(Vertex)) != 0) {
                what = "geometry: vertex " + std::to_string(v) + " of " + std::to_string(vertices.size());
                break;
            }
        }
    }
    if (std::memcmp(records.data(), reinterpret_cast<const void*>(engine_records), records.size()) != 0) {
        same = false;
        if (what.empty()) {
            what = "geometry: records";
        }
    }
    if (!same) {
        geometry_diffs.fetch_add(1, std::memory_order_relaxed);
        NoteDiff(what);
    }
}
/// The gather's results: every list of the scene (count and pointers), + 0x268, + 0x318; one entry per list (named by its offset).
std::vector<std::pair<u32, std::vector<u64>>> GatherSnapshot(u64 s) {
    std::vector<std::pair<u32, std::vector<u64>>> v;
    const auto list = [&](u32 at) {
        std::vector<u64> l{R<u32>(s + at + offsetof(GameArray, count))};
        for (u32 i = 0; i < R<u32>(s + at + offsetof(GameArray, count)); ++i) {
            l.push_back(R<u64>(R<u64>(s + at) + 8ull * i));
        }
        v.emplace_back(at, std::move(l));
    };
    list(offsetof(Scene, lists.lights));
    for (u32 k = 0; k < 13; ++k) {
        list(u32{offsetof(Scene, lists.view_lists)} + u32{sizeof(GameArray)} * k);
    }
    for (const u32 at : {u32{offsetof(Scene, lists.instance_groups)}, u32{offsetof(Scene, lists.second_instance_groups)}, u32{offsetof(Scene, lists.skinned_objects)}, u32{offsetof(Scene, lists.skin_job_objects)}, u32{offsetof(Scene, lists.skin_setup_objects)}, u32{offsetof(Scene, lists.custom_objects)}, u32{offsetof(Scene, lists.decal_groups)}, u32{offsetof(Scene, lists.probe_objects)}, u32{offsetof(Scene, lists.second_probe_objects)}, u32{offsetof(Scene, lists.item_objects)}, u32{offsetof(Scene, lists.volumes)}, u32{offsetof(Scene, lists.custom_items)}, u32{offsetof(Scene, lists.light_probes)}}) {
        list(at);
    }
    v.emplace_back(offsetof(Scene, lists.gathered_word), std::vector<u64>{R<u64>(s + offsetof(Scene, lists.gathered_word))});
    v.emplace_back(offsetof(Scene, lists.camera_cut), std::vector<u64>{R<u32>(s + offsetof(Scene, lists.camera_cut))});
    return v;
}
std::atomic<u64> gather_diff_lists[offsetof(Scene, views) / 8];
std::atomic<u64> gather_concurrent{0}, gather_appended{0}, gather_same_set{0}, gather_tail{0};
/// A1c check: the engine's gather, then ours again in the same frame (it empties and fills the same lists); the results compared. The 13
/// kept counts are checked against the counts before the engine's run (ours, running second, keeps the emptied lists' 0), then the
/// engine's are put back.
void GatherChecked(u64 s, u64 original) {
    u32 before[13], kept[13];
    for (u32 k = 0; k < 13; ++k) {
        before[k] = R<u32>(s + offsetof(Scene, lists.view_lists[0].count) + sizeof(GameArray) * k);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(original)(s);
    const auto engine = GatherSnapshot(s);
    for (u32 k = 0; k < 13; ++k) {
        kept[k] = R<u32>(Global(At::KeptViewListCounts) + 4 * k);
    }
    GatherScene(s);
    const auto ours = GatherSnapshot(s);
    for (u32 k = 0; k < 13; ++k) {
        W<u32>(Global(At::KeptViewListCounts) + 4 * k, kept[k]);
    }
    gather_checks.fetch_add(1, std::memory_order_relaxed);
    bool differs = false;
    if (std::memcmp(before, kept, sizeof(kept)) != 0) {
        differs = true;
        NoteDiff("gather: kept counts");
    }
    for (size_t i = 0; i < engine.size(); ++i) {
        if (engine[i].second != ours[i].second) {
            const u32 at = engine[i].first;
            // lists the gather only empties are filled by other jobs meanwhile (the cull jobs: view lists, + 0x208): not ours to compare
            const bool filled_here = at == offsetof(Scene, lists.lights) || at == 0x250 || at == offsetof(Scene, lists.decal_groups) || at == 0x288 || at == 0x2b8 || at == offsetof(Scene, lists.volumes) || at == 0x2e8 ||
                                     at == offsetof(Scene, lists.light_probes) || at == 0x268 || at == 0x318;
            if (!filled_here) {
                gather_concurrent.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const auto& e = engine[i].second;
            const auto& o = ours[i].second;
            const size_t m = std::min(e.size(), o.size());
            size_t p = 1;
            while (p < m && e[p] == o[p]) {
                ++p;
            }
            if (p == m) {
                gather_appended.fetch_add(1, std::memory_order_relaxed); // one is the other plus entries at the end: an append between runs
            }
            if (e.size() == o.size()) {
                std::vector<u64> se(e.begin() + 1, e.end()), so(o.begin() + 1, o.end());
                std::sort(se.begin(), se.end());
                std::sort(so.begin(), so.end());
                if (se == so) {
                    gather_same_set.fetch_add(1, std::memory_order_relaxed); // the same objects, another order
                }
                if (p + 4 >= e.size()) {
                    gather_tail.fetch_add(1, std::memory_order_relaxed); // the first difference among the last 4 (the sorted ones put back)
                }
            }
            differs = true;
            gather_diff_lists[engine[i].first / 8].fetch_add(1, std::memory_order_relaxed);
            NoteDiff("gather: list + " + std::to_string(engine[i].first) + " count engine " + std::to_string(engine[i].second[0]) + " / ours " +
                     std::to_string(ours[i].second[0]));
        }
    }
    if (differs) {
        gather_diffs.fetch_add(1, std::memory_order_relaxed);
    }
}

// ----- call hooks -----
u64 PS4_SYSV_ABI PrepareSceneHook(u64 scene, u64, u64, u64, u64, u64, u64, u64) {
    if (Verify("geometry")) {
        if (const u64 original = GuestHooks::OriginalEntry("ScenePrepare"); original != 0) {
            PrepareChecked(scene, original);
            return Handled;
        }
    }
    PrepareScene(scene);
    prepare_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI GatherSceneHook(u64 scene, u64, u64, u64, u64, u64, u64, u64) {
    if (Verify("gather")) {
        if (const u64 original = GuestHooks::OriginalEntry("SceneGather"); original != 0) {
            GatherChecked(scene, original);
            gather_runs.fetch_add(1, std::memory_order_relaxed);
            return Handled;
        }
    }
    GatherScene(scene);
    gather_runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}

} // namespace

u64 FindHandler(const char* name) {
    const std::string n = name;
    if (n == "scene_prepare") {
        return reinterpret_cast<u64>(&PrepareSceneHook);
    }
    if (n == "scene_gather") {
        return reinterpret_cast<u64>(&GatherSceneHook);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out;
    out["legacy"] = false;
    out["prepare"] = {{"ours", prepare_runs.load()}, {"engine", 0}};
    out["gather"] = {{"ours", gather_runs.load()}, {"engine", 0}};
    out["overlay"] = {{"layers", overlay_layers.load()}, {"vertices", overlay_vertices.load()}};
    out["verify"] = {{"geometry", {geometry_checks.load(), geometry_diffs.load()}}, {"gather", {gather_checks.load(), gather_diffs.load()}}};
    for (u32 i = 0; i < 0x320 / 8; ++i) {
        if (const u64 n = gather_diff_lists[i].load(); n != 0) {
            out["gather_diff_lists"][std::to_string(i * 8)] = n;
        }
    }
    out["gather_concurrent"] = gather_concurrent.load();
    out["gather_appended"] = gather_appended.load();
    out["gather_same_set"] = gather_same_set.load();
    out["gather_tail"] = gather_tail.load();
    std::lock_guard lock{diff_mutex};
    out["first_diff"] = first_diff;
    return out;
}

} // namespace Core::NativeScenePrepare
