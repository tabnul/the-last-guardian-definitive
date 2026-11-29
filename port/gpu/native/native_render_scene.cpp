// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A6b: see native_render_scene.h. Each section is written from the engine.db line notes of RenderDev_RenderScene, the saved decompile of the engine
// read (tools/ghidra_work/decomp, for understanding) and the disassembly of the section's boundaries.
//
// Full rewrite (owner 2026-11-29), stage by stage in the engine's order; each stage is a mid hook from its start to the next stage, so every stage runs and is checked
// on its own while the engine's code still does the rest. A stage writes what the code after it reads (registers, and the stack slots found with the eboot disassembly
// and tools/ghidra_work slot analysis). When every stage is ours the chain becomes one function.
//
// S1, the cascade shadow maps (line notes L301-594; view + 0xa49 cascades, their depth targets render device + 0x41b8[i], their views view + 0x7a8[i]).
// Pass 1, per cascade: cascades 0 and 1 are cleared (depth 1.0 from 0x024f151c, or 0 when view + 0xa10 is 0); cascade 2 is skipped when it has no static cache
// (view + 0xa1c == 0), else it gets the cached static shadow (view + 0xa28 texture, the engine's fullscreen depth copy 0x01c6ca70) when the cache is valid (view + 0xa14)
// or is cleared; cascade 3 (only with view + 0xa20 set): with the cache mode (view + 0xa18) its cached texture (view + 0xa30) is copied in when there is one (and the
// cascade then needs no redraw), else it is cleared; cascades 4+ are cleared. Every cleared cascade gets its bit for the depth decompress at the end.
// Pass 2, per cascade that is drawn (0 unless view + 0x9d0 < 0, 0 / 1 only with view + 0xa10, 2 only when it was not filled from its cache, 3 only while view + 0xa20,
// 4+ always): depth-stencil / blend (factors 0x02523930, mask -1) / rasterizer states of the shadow pass, a square viewport of the shadow size (render device + 0x4118),
// no colour targets, its depth target; when its view has draws (+ 0x480): the view constants (0x01c90e20 into render device + 0x2910, LOD value view + 0x360) and its
// Z pass (pass record: list view + 0x478, kind i + 5, `static` = the cache flag of that cascade, view + 0xa08, mode 3).
// Then the cleared cascades are decompressed. At the hook r13 = the render device, r14 = the view; the code after reads only r13 / r14.
//
// S2, the scene setup (L595-790). scene = view + 0x448, env = scene + 0x2b0 (its flags + 0x2e8, feature bits + 0x2e4). The main view's default environment texture set
// (RenderDev_GetDefaultEnvTexture of the view's render object view + 0x290) is fetched and the previous frame's environment depth (render device + 0x3a8 -> + 0x30) is
// cleared (depth 1.0, stencil 0x80, both). The view constants and the jitter / random table (0x01c92420) go into render device + 0x2910. The shader feature mask is built
// from the env bits (bits 0, 1, 3 kept; bit 4 -> 0x20, bit 5 -> 0x40; bit 6 -> 0x10; bit 7 -> 4; bits 8-10 -> 0x80-0x200) and a sun-shadow flag (mask bit 0x40: env + 0x2e0
// == 1). On a camera cut (FrameData + 0x31ea8) the env texture holder's + 0x108 is cleared. The 10 global constant buffers are bound on the compute stage (context virtual
// + 0x28). The view's sun / sky rows (view + 0x370 .. 0x3af) and counts (+ 0x2b8 probes, + 0x2d0 lights, + 0x2e8, + 0x300, + 0x3d0) are kept for the later stages; the
// render device takes the probe / light / item counts (+ 0x18 / + 0x1c / + 0x24). The four projector texture slots (render device + 0x4120) are reset to the resource
// system's default (engine core + 0x38 -> + 0x30, reference counted; an old texture whose last reference goes is destroyed when the thread may, else handed to the
// deferred delete). What the code after reads: r11 = the view, r13 = the render device, and the stack slots listed in Out (offsets from rsp).
//
// A6b-a, the object id buffers (line notes L2011-2451). When the view has any of its six instance features on (view + 0x510 / 0x528 / 0x540 / 0x558 / 0x570 / 0x588)
// and the engine core's object system exists (0x069a1b40 + 0xf0 -> [0]), its item list (system + 0x20, 0x50 bytes an item, count + 0x40; the number of items the GPU
// lists are sized for at + 0x28; lock + 0x50) fills three write-discard buffers of the render device for the GPU:
//   + 0x8880: per item a uint4 of the ids of its up to 4 objects at item + 0x08 / 0x10 / 0x18 / 0x20,
//   + 0x8888: the same for the objects at item + 0x28 / 0x30 / 0x38 / 0x40,
//   + 0x8890: per item one uint, the id of the object at item + 0x48.
// An object counts in the first two when it is active (+ 0x24 bit 0), not hidden (+ 0x240 bit 0 clear), placed (+ 0x21c != 0), larger than the engine's epsilon
// (+ 0x258 float > the constant at 0x024f1528) and has a slot (+ 0x3a8 >= 0); its id is slot + 1 (16 bits), written in order, the rest of the uint4 0. The third takes
// active objects with + 0x2d4 >= 0 (id + 0x2d4 + 1). Each buffer: the item count is read under the lock, the lock let go for the Map (context virtual + 0x98, size
// count * 16 or * 4), taken again while the ids are written, then the buffer is closed (virtual + 0xc8). At the hook r13 = the render device, rbx = the view;
// after: r13 = the render device, rcx = rbx = the view.

#include <intrin.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_render_scene.h"

namespace Core::NativeRenderScene {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_RENDER_SCENE"); return e != nullptr && e[0] == '1'; }();
    return on;
}

struct SpinLock {
    std::atomic_ref<u32> word;
    explicit SpinLock(u64 address) : word(*reinterpret_cast<u32*>(address)) {}
    void Take() {
        for (u32 expected = 0; !word.compare_exchange_weak(expected, 1); expected = 0) {
            std::this_thread::yield();
        }
    }
    void Give() {
        u32 held = 1;
        word.compare_exchange_strong(held, 0);
    }
};

using MapFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64);
using UnmapFn = void(PS4_SYSV_ABI*)(u64, u64, u32);

constexpr u64 EngineCore = 0x069a1b40, Epsilon = 0x024f1528, ObjectIdBuffersEnd = 0x01c5d2a4;

std::atomic<u64> ids_frames{0}, ids_items{0}, ids_map_failed{0};
extern "C" uint32_t runtime_thread_tcb_offset(void);

/// The guest thread's TCB (the engine reads it as fs:[0]; the port keeps it in a TEB TLS slot, src/runtime_thread.c).
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

/// An engine object with a 32-bit reference count at + 8 (0xdeadc0de once destroyed): the engine's release.
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(R<u64>(R<u64>(object) + 0x10))(object);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01cd54c0))(object); // the engine's deferred delete
    }
}

std::atomic<u64> s2_frames{0};
constexpr u64 SceneSetupEnd = 0x01c5a1d0, DefaultEnvTexture = 0x01c58e50, JitterTable = 0x01c92420;
std::atomic<u64> s1_frames{0}, s1_clears{0}, s1_static_copies{0}, s1_zpasses{0};

constexpr u64 CascadeShadowsEnd = 0x01c59cbd, ShadowClearDepth = 0x024f151c, ShadowBlendFactors = 0x02523930;
constexpr u64 ClearDepthStencil = 0x024860c0, StaticDepthCopy = 0x01c6ca70, GetGpuTexture = 0x01c59060, ViewConstants = 0x01c90e20, DrawZPass = 0x01c74a00,
              DecompressDepth = 0x0247c680;
using ClearDepthFn = void(PS4_SYSV_ABI*)(u64, u64, u32, u32, float);
using StaticCopyFn = void(PS4_SYSV_ABI*)(u64, u32, u64, u64);
using Call2 = u64(PS4_SYSV_ABI*)(u64, u64);
using ViewConstantsFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u32, float);

/// The render device's shadow pass states and a full square viewport of the shadow map size, no colour targets, `depth` as the depth target.
void ShadowPassTarget(u64 rd, u64 depth) {
    u64 ctx = R<u64>(rd + 0x2d8);
    if (R<u64>(ctx + 0x46c8) != R<u64>(rd + 0x3bf0)) {
        W<u64>(ctx + 0x46c8, R<u64>(rd + 0x3bf0));
        W<u8>(ctx + 0x46d8, 1);
        ctx = R<u64>(rd + 0x2d8);
    }
    W<u64>(ctx + 0x46f0, R<u64>(rd + 0x3ce0));
    std::memcpy(reinterpret_cast<void*>(ctx + 0x46f8), reinterpret_cast<const void*>(Global(ShadowBlendFactors)), 0x10);
    W<u32>(ctx + 0x4708, 0xffffffffu);
    W<u8>(ctx + 0x470c, 1);
    ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x46e0, R<u64>(rd + 0x3c10));
    W<u32>(ctx + 0x46e8, 0);
    W<u8>(ctx + 0x46ec, 1);
    const float size = static_cast<float>(R<u32>(rd + 0x4118));
    ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x44e8, 1);
    W<u32>(ctx + 0x44ec, 0);
    W<u32>(ctx + 0x44f0, 0);
    W<float>(ctx + 0x44f4, size);
    W<float>(ctx + 0x44f8, size);
    W<u32>(ctx + 0x44fc, 0);
    W<u32>(ctx + 0x4500, 0x3f800000);
    W<u8>(ctx + 0x466c, 1);
    ctx = R<u64>(rd + 0x2d8);
    std::memset(reinterpret_cast<void*>(ctx + 0x44a4), 0, 0x20);
    std::memset(reinterpret_cast<void*>(ctx + 0x4484), 0, 0x20);
    W<u32>(ctx + 0x44c4, 0);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, depth);
    W<u8>(ctx + 0x44d8, 1);
}

bool CountsInGroup(u64 object, float epsilon) {
    return object != 0 && (R<u8>(object + 0x24) & 1) != 0 && (R<u8>(object + 0x240) & 1) == 0 && R<u32>(object + 0x21c) != 0 &&
           epsilon < R<float>(object + 0x258) && R<s32>(object + 0x3a8) >= 0;
}

/// One of the three id buffers: `kind` 0 / 1 the uint4 groups (objects at item + 8 + 0x20 * kind ...), 2 the single ids.
void FillIdBuffer(u64 rd, u64 sp, u64 system, SpinLock& lock, u32 kind, float epsilon) {
    lock.Take();
    const u32 sized = R<u32>(system + 0x28);
    lock.Give();
    const u32 bytes = kind == 2 ? sized << 2 : sized << 4;
    if (bytes == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + 0x2d8), vtable = R<u64>(ctx);
    const u64 buffer = R<u64>(rd + 0x8880 + 8ull * kind);
    if (reinterpret_cast<MapFn>(R<u64>(vtable + 0x98))(ctx, buffer, 0, 4, 0, bytes, sp + 0x820) < 0) {
        ids_map_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 out = R<u64>(sp + 0x820);
    lock.Take();
    const u64 items = R<u64>(system + 0x20);
    u32 count = 0;
    for (; count < R<u32>(system + 0x40); ++count) {
        const u64 item = items + 0x50ull * count;
        if (kind == 2) {
            const u64 object = R<u64>(item + 0x48);
            W<u32>(out + 4ull * count, 0);
            if (object != 0 && (R<u8>(object + 0x24) & 1) != 0 && R<s32>(object + 0x2d4) >= 0) {
                W<u32>(out + 4ull * count, (R<u32>(object + 0x2d4) + 1) & 0xffff);
            }
            continue;
        }
        const u64 group = out + 0x10ull * count;
        std::memset(reinterpret_cast<void*>(group), 0, 0x10);
        u32 n = 0;
        for (u32 slot = 0; slot < 4; ++slot) {
            const u64 object = R<u64>(item + 8 + 0x20ull * kind + 8ull * slot);
            if (CountsInGroup(object, epsilon)) {
                W<u32>(group + 4ull * n, (R<u32>(object + 0x3a8) + 1) & 0xffff);
                ++n;
            }
        }
    }
    lock.Give();
    reinterpret_cast<UnmapFn>(R<u64>(vtable + 0xc8))(ctx, buffer, 0);
    ids_items.fetch_add(count, std::memory_order_relaxed);
}

} // namespace

u64 PS4_SYSV_ABI CascadeShadows(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r14, sp = c->rsp;
    const u32 cascades = R<u8>(view + 0xa49);
    if (cascades != 0) {
        const bool cache2_valid = R<u32>(view + 0xa14) != 0, cache_mode = R<u32>(view + 0xa18) != 0;
        bool cascade3 = R<u32>(view + 0xa20) != 0;
        bool draw2 = R<u32>(view + 0xa1c) != 0; // cascade 2 has a static cache and was not filled from it
        const float lod = R<float>(view + 0x360);
        const float one = R<float>(Global(ShadowClearDepth));
        const bool near_on = R<u32>(view + 0xa10) != 0;
        u32 cleared = 0;
        const auto depth_target = [&](u32 i) { return R<u64>(rd + 0x41b8 + 8ull * i); };
        const auto clear = [&](u32 i, float depth) {
            reinterpret_cast<ClearDepthFn>(Global(ClearDepthStencil))(R<u64>(rd + 0x2d8), depth_target(i), 1, 0, depth);
            cleared |= 1u << i;
            s1_clears.fetch_add(1, std::memory_order_relaxed);
        };
        const auto copy_static = [&](u32 i, u64 texture) {
            const u64 gpu = reinterpret_cast<Call2>(Global(GetGpuTexture))(rd, texture);
            reinterpret_cast<StaticCopyFn>(Global(StaticDepthCopy))(R<u64>(rd + 0x2d8), R<u32>(rd + 0x4118), depth_target(i), gpu != 0 ? R<u64>(gpu + 0x48) : 0);
            s1_static_copies.fetch_add(1, std::memory_order_relaxed);
        };
        for (u32 i = 0; i < cascades; ++i) {
            if (i < 2) {
                clear(i, near_on ? one : 0.0f);
            } else if (i == 2) {
                if (!draw2) {
                    continue;
                }
                const u64 cached = R<u64>(view + 0xa28);
                if (!cache2_valid || cached == 0) {
                    clear(2, one);
                } else {
                    copy_static(2, cached);
                    draw2 = false;
                }
            } else if (i == 3) {
                if (!cascade3) {
                    continue;
                }
                const u64 cached = R<u64>(view + 0xa30);
                if (cache_mode && cached != 0) {
                    copy_static(3, cached);
                    cascade3 = false;
                } else {
                    clear(3, one);
                }
            } else {
                clear(i, one);
            }
        }
        for (u32 i = 0; i < cascades; ++i) {
            bool cached_flag = false;
            if (i == 0) {
                if (0.0f > R<float>(view + 0x9d0) || !near_on) {
                    continue;
                }
            } else if (i == 1) {
                if (!near_on) {
                    continue;
                }
            } else if (i == 2) {
                if (!draw2) {
                    continue;
                }
                cached_flag = cache2_valid;
            } else if (i == 3) {
                if (!cascade3) {
                    continue;
                }
                cached_flag = cache_mode;
            }
            const u64 cascade_view = R<u64>(view + 0x7a8 + 8ull * i);
            ShadowPassTarget(rd, depth_target(i));
            if (R<u32>(cascade_view + 0x480) == 0) {
                continue;
            }
            reinterpret_cast<ViewConstantsFn>(Global(ViewConstants))(rd + 0x2910, R<u64>(rd + 0x2d8), cascade_view, 0, lod);
            const u64 pass = sp + 0x860;
            W<u64>(pass + 0x00, cascade_view + 0x478);
            W<u32>(pass + 0x08, i + 5);
            W<u8>(pass + 0x0c, cached_flag ? 1 : 0);
            W<u8>(pass + 0x0d, 0);
            W<u32>(pass + 0x10, 0);
            W<u8>(pass + 0x14, 0);
            W<u32>(pass + 0x18, R<u32>(view + 0xa08));
            W<u8>(pass + 0x1c, 0);
            W<u8>(pass + 0x1d, 0);
            W<u32>(pass + 0x20, 3);
            W<u64>(pass + 0x28, 0);
            reinterpret_cast<Call2>(Global(DrawZPass))(rd, pass);
            s1_zpasses.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 i = 0; i < cascades; ++i) {
            if ((cleared >> i & 1) != 0) {
                reinterpret_cast<Call2>(Global(DecompressDepth))(R<u64>(rd + 0x2d8), R<u64>(depth_target(i) + 0x30));
            }
        }
    }
    c->r13 = rd;
    c->r14 = view;
    s1_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(CascadeShadowsEnd);
}

u64 PS4_SYSV_ABI SceneSetup(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r13, view = c->r14, sp = c->rsp;
    const u64 scene = R<u64>(view + 0x448), env = R<u64>(scene + 0x2b0);
    W<u64>(sp + 0x3c0, view);
    W<u64>(sp + 0x68, R<u64>(view + 0x290));
    W<u64>(sp + 0x88, scene);
    W<u64>(sp + 0x58, R<u64>(scene + 0x248));
    const u32 env_flag = R<u32>(env + 0x2e8) & 1;
    const u64 env_texture = reinterpret_cast<Call2>(Global(DefaultEnvTexture))(rd, R<u64>(view + 0x290));
    W<u64>(sp + 0xb8, R<u64>(env_texture + 8));
    W<u64>(sp + 0xa0, R<u64>(env_texture));
    reinterpret_cast<ClearDepthFn>(Global(ClearDepthStencil))(R<u64>(rd + 0x2d8), R<u64>(R<u64>(rd + 0x3a8) + 0x30), 3, 0x80, R<float>(Global(ShadowClearDepth)));
    const u32 bits = R<u32>(env + 0x2e4);
    W<u64>(sp + 0xa8, bits);
    const u32 sun_value = (bits & 4) != 0 ? R<u32>(env + 0x230) : 0;
    const u32 forced = R<u32>(rd + 0x128) == 0 ? sun_value : 0;
    W<u64>(sp + 0xc0, env);
    W<u32>(sp + 0xb4, env_flag);
    W<u32>(sp + 0x7c, 0);
    W<u64>(sp + 0x70, rd + 0x2910);
    W<u32>(sp + 0x94, env_flag == 0 ? forced : 4);
    const u64 ctx = R<u64>(rd + 0x2d8);
    reinterpret_cast<ViewConstantsFn>(Global(ViewConstants))(rd + 0x2910, ctx, view, 0, 0.0f);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(JitterTable))(rd + 0x2910, ctx, view, 1);
    const u32 doubled = bits * 2;
    u32 mask = ((bits & 0xb) | (doubled & 0x20) | (doubled & 0x40)) + ((bits >> 2) & 0x10) + ((bits & 0x80) != 0 ? 4 : 0);
    const u32 features = ((bits >> 1) & 0x380) | mask;
    W<u64>(sp + 0x520, Global(0x01c905e0)); // the shader variant key {callback, features, 1} the lighting / TAA passes hand to the variant cache 0x01c8ffd0
    W<u32>(sp + 0x528, features);
    W<u32>(sp + 0x52c, 1);
    if ((mask & 0x40) != 0) {
        W<u32>(sp + 0x7c, R<u32>(env + 0x2e0) == 1 ? 1 : 0);
    }
    W<u32>(sp + 0x4c, features);
    if (R<u32>(R<u64>(sp + 0xc8) + 0x31ea8) != 0) {
        W<u64>(R<u64>(env_texture + 0x48) + 0x108, 0);
    }
    u64 buffers[10] = {R<u64>(rd + 0x2bc0), R<u64>(rd + 0x2d00), R<u64>(rd + 0x2db0), 0, R<u64>(rd + 0x2e10), R<u64>(rd + 0x3170),
                       R<u64>(rd + 0x3240), R<u64>(rd + 0x34b0), R<u64>(rd + 0x3500), R<u64>(rd + 0x3640)};
    std::memcpy(reinterpret_cast<void*>(sp + 0x7c0), buffers, sizeof(buffers));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u64)>(R<u64>(R<u64>(R<u64>(rd + 0x2d8)) + 0x28))(R<u64>(rd + 0x2d8), 0, 10, sp + 0x7c0);
    std::memset(reinterpret_cast<void*>(sp + 0x7c0), 0, 0x40);
    W<u64>(sp + 0xd0, env_texture);
    std::memcpy(reinterpret_cast<void*>(sp + 0x828), reinterpret_cast<const void*>(R<u64>(scene + 0x2c8) + 0x40), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + 0x500), reinterpret_cast<const void*>(view + 0x370), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + 0x840), reinterpret_cast<const void*>(view + 0x380), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + 0x570), reinterpret_cast<const void*>(view + 0x390), 0x10);
    std::memcpy(reinterpret_cast<void*>(sp + 0x560), reinterpret_cast<const void*>(view + 0x3a0), 0x10);
    W<u64>(sp + 0x168, R<u32>(view + 0x2e8));
    W<u64>(sp + 0x188, R<u32>(view + 0x2d0));
    W<u64>(sp + 0x158, R<u32>(view + 0x300));
    const u32 probes = R<u32>(view + 0x2b8);
    W<u32>(rd + 0x18, probes);
    W<u32>(rd + 0x1c, R<u32>(view + 0x2d0));
    W<u32>(sp + 0x164, probes);
    W<u32>(rd + 0x24, R<u32>(view + 0x3d0));
    W<u32>(rd + 0x4140, 0);
    const u64 fallback = R<u64>(R<u64>(R<u64>(Global(EngineCore)) + 0x38) + 0x30);
    for (u32 i = 0; i < 4; ++i) {
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(rd + 0x4120 + 8ull * i)).exchange(fallback);
        if (old == fallback) {
            continue;
        }
        if (fallback != 0 && R<u32>(fallback + 8) != 0xdeadc0deu) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(fallback + 8)).fetch_add(1);
        }
        ReleaseRef32(old);
    }
    c->r11 = view;
    c->r13 = rd;
    s2_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(SceneSetupEnd);
}

u64 PS4_SYSV_ABI ObjectIdBuffers(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r13, view = c->rbx, sp = c->rsp;
    bool features = false;
    for (const u32 offset : {0x510u, 0x528u, 0x540u, 0x558u, 0x570u, 0x588u}) {
        features |= R<u32>(view + offset) != 0;
    }
    const u64 system = features ? R<u64>(R<u64>(R<u64>(Global(EngineCore)) + 0xf0)) : 0;
    if (system != 0) {
        W<u64>(sp + 0x3c8, rd);
        W<u64>(sp + 0x380, system);
        SpinLock lock{system + 0x50};
        const float epsilon = R<float>(Global(Epsilon));
        for (u32 kind = 0; kind < 3; ++kind) {
            FillIdBuffer(rd, sp, system, lock, kind, epsilon);
        }
        ids_frames.fetch_add(1, std::memory_order_relaxed);
    }
    c->r13 = rd;
    c->rcx = c->rbx = view;
    return Global(ObjectIdBuffersEnd);
}

nlohmann::json Report() {
    return {{"legacy", LegacyOn()},
            {"s2_scene_setup", {{"frames", s2_frames.load()}}},
            {"s1_cascade_shadows", {{"frames", s1_frames.load()}, {"clears", s1_clears.load()}, {"static_copies", s1_static_copies.load()}, {"z_passes", s1_zpasses.load()}}},
            {"a6b_a_object_ids", {{"frames", ids_frames.load()}, {"items", ids_items.load()}, {"map_failed", ids_map_failed.load()}}}};
}

} // namespace Core::NativeRenderScene
