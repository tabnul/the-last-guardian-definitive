// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <optional>
#include <array>
#include <set>
#include <bitset>
#include <immintrin.h>
#include <thread>
#include <bit>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <tuple>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <nlohmann/json.hpp>
#include <fmt/format.h>
#include <string>
#ifdef _WIN32
#include <windows.h>
#endif
#ifdef TLG_PORT
#include "tlg_game_sema.h"
#include "tlg_toggles.h" // sigjmp_buf, tlg_setjmp, runtime_fault_recover
#endif
#include "native/picks.h"
#include "native/slot_blocks.h"
#include "native/trims.h"
#include "native/native_linux.h" // Linux side of the Windows calls (empty on Windows)
#include "native/shadps4/core/guest_heap.h"
#include "native/native_primitive.h"
#include "native/native_log.h"
#include "native/native_systems.h"
#include "native/native_config.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "native/native_debug_server.h"
#include "native/native_tsharp_watch.h"
#include "core/emulator_settings.h"
#include "native/native_hooks.h"
#include "core/libraries/kernel/process.h"
#include "native/native_timeline.h"
#include "native/native_vkb_stream.h"
#include "native/native_test_delay.h"
#include "native/native_content.h"
#include "native/native_device.h"
#include "native/native_c_path.h"
#include "native/native_image_desc.h"
#include "native/native_view_table.h"
#include "native/native_draw.h"
#include "native/native_hook_diff.h"
#include "native/native_flight.h"
#include "native/native_invariant.h"
#include "native/native_job_gen.h"
#include "native/native_render_frame.h"
#include "native/native_pass_loops.h"
#include "native/native_scene_prepare.h"
#include "native/native_a18_phantom.h"
#include "native/native_physics.h"
#include "native/native_physics_delay.h"
#include "native/native_physics_trico.h"
#include "native/native_render_scene.h"
#include "native/native_frame_start.h"
#include "native/native_begin_recording.h"
#include "native/native_post_effects.h"
#include "native/native_readbacks.h"
#include "native/native_animation.h"
#include "native/native_scripts.h"
#include "native/native_ai.h"
#include "native/native_frame.h"
#include "native/native_scene_prep.h"
#include "native/new_engine/engine.h"
#include "native/new_engine/workers.h"
#include "native/native_memory.h"
#include "native/native_loading.h"
#include "native/native_sound.h"
#include "native/native_world.h"
#include "native/native_game_time.h"
#include "native/native_lua_dump.h"
#include "native/native_site_gen.h"
#include "native/native_raycast_cpu.h"
#include "native/native_registry.h"
#include "native/native_resources.h"
#include "native/native_target_desc.h"
#include "native/native_texture_version.h"
#include "native/native_sync.h"
#include "native/native_vkb.h"
#include "native/native_vkb_compute.h"
#include "native/native_vkb_graphics.h"
#include "native/native_vkb_work_census.h"
#include "native/native_vkb_side_census.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_aa.h"
#include "native/native_zpass_gen.h"
#include "native/native_draw.h"
#include "native/native_draw_tag.h"
#include "native/native_sync.h"
#include "native/native_extent.h"
#include "native/shadps4/video_core/amdgpu/regs.h"
#include "native/shadps4/video_core/readback_stats.h"
#include "native/native_draw_tag.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_fixed_state.h"
#include "native/native_untracked_ring.h"
#include "core/memory.h"
#include "core/address_space.h"

/// pointer trace census (debug, 2026-11-19): the call site of this thread's in-place dynamic-buffer Map whose writes are not taken yet (0: none)
thread_local unsigned long long tlg_ptrtrace_pending_caller = 0;

namespace L6Timers {
/// Track L step L6 cost check (`TLG_L6_TIMERS=1`, counters only): wall time of the hook's parts on the thread that runs them
inline bool On() noexcept {
    static const bool on = [] {
        const char* e = std::getenv("TLG_L6_TIMERS");
        return e != nullptr && e[0] == '1';
    }();
    return on;
}
struct Scope {
    std::atomic<u64>* ns;
    std::atomic<u64>* n;
    std::chrono::steady_clock::time_point t0;
    Scope(std::atomic<u64>& ns_, std::atomic<u64>& n_) noexcept : ns(On() ? &ns_ : nullptr), n(&n_) {
        if (ns) {
            t0 = std::chrono::steady_clock::now();
        }
    }
    ~Scope() {
        if (ns) {
            ns->fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
            n->fetch_add(1, std::memory_order_relaxed);
        }
    }
};
}

namespace Core::NativeDraw {

namespace {

// ---- reading the engine's objects -----------------------------------------------------------------------------
// Offsets: documents/tlg/spike/js_ctx_state.h (JsCtx / JsObj). Everything here reads guest memory directly; the
// context and the objects it points to are guest heap memory owned by the game.
template <typename T>
inline T Rd(u64 base, u64 offset) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(base + offset), sizeof(T));
    return value;
}

thread_local bool guard_active;
thread_local bool bad_object_seen;
inline u64 Obj(u64 pointer) {
    if (pointer != 0 && !(IsHeapPointer(pointer) && (pointer & 7) == 0)) {
        bad_object_seen = true;
        return 0;
    }
    return pointer;
}

/// Runs a record builder with a guard: the engine's objects are read without knowing which entries are valid, and a stale
/// entry that looks like a pointer must not take the game down. A fault ends the build (no record, the packet path).
using GuardedThunk = u64 (*)(void*);
#if defined(TLG_PORT)
// tlg-native: the port's exception handler does not give a fault inside its own module to a structured handler: it resumes the thread at the
// recovery point of runtime_fault_recover (the same mechanism the port's draw preparation used for speculative guest memory reads).
__declspec(noinline) u64 RunGuarded(GuardedThunk thunk, void* argument, bool* faulted) {
    guard_active = true;
    sigjmp_buf recovery;
    volatile u64 result = 0;
    if (tlg_setjmp(recovery) == 0) {
        runtime_fault_recover = &recovery;
        result = thunk(argument);
        runtime_fault_recover = nullptr;
    } else {
        *faulted = true; // the handler cleared runtime_fault_recover
    }
    guard_active = false;
    return result;
}
#elif defined(_WIN32)
__declspec(noinline) u64 RunGuarded(GuardedThunk thunk, void* argument, bool* faulted) {
    guard_active = true;
    u64 result = 0;
    __try {
        result = thunk(argument);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *faulted = true;
    }
    guard_active = false;
    return result;
}
#else
u64 RunGuarded(GuardedThunk thunk, void* argument, bool*) {
    return thunk(argument);
}
#endif
std::atomic<u64> guarded_faults{};
template <typename F>
u64 Guarded(F&& body) {
    bool faulted = false;
    const u64 result = RunGuarded([](void* argument) -> u64 { return (*static_cast<F*>(argument))(); }, &body, &faulted);
    if (faulted) {
        if (guarded_faults.fetch_add(1) < 8) {
            TLG_LOG(CP, Warn, "native record builder: an engine object held a stale pointer, the draw takes the packet path");
        }
        return 0;
    }
    return result;
}

namespace Ctx {
constexpr u64 CurrentIndexBuffer = 0x58;
constexpr u64 InputLayout = 0x68;
constexpr u64 VertexBufferSlots = 0x70;
constexpr u64 VertexStrides = 0x170;
constexpr u64 VertexOffsets = 0x1f0;
constexpr u64 Topology = 0x4480;
constexpr u64 RenderTargetCount = 0x4484;
constexpr u64 RenderTargets = 0x4488;
constexpr u64 DepthStencilView = 0x44d0;
constexpr u64 Viewport = 0x44ec;
constexpr u64 PixelShader = 0x4690;
constexpr u64 VertexShader = 0x4698;
constexpr u64 RasterizerState = 0x46c8;
constexpr u64 DepthStencilState = 0x46e0;
constexpr u64 StencilRef = 0x46e8;
constexpr u64 BlendState = 0x46f0;
constexpr u64 BlendFactor = 0x46f8;
constexpr u64 InstanceCount = 0x4724;
constexpr u64 ConstantBufferTable(u64 s) { return 0x280 + s * 0x80; }
constexpr u64 ShaderResourceTable(u64 s) { return 0x580 + s * 0x400; }
constexpr u64 SamplerTable(u64 s) { return 0x1d80 + s * 0x80; }
} // namespace Ctx

namespace VkbShader {
// The stage block starts at shader + 0x30; its used-slot masks are at +0xb0 (constant buffers), +0xb4 (samplers),
// +0xc0/+0xc8 (shader resources, 128 bits).
constexpr u64 CbMask = 0x30 + 0xb0;
constexpr u64 SamplerMask = 0x30 + 0xb4;
constexpr u64 SrvMaskLo = 0x30 + 0xc0;
constexpr u64 SrvMaskHi = 0x30 + 0xc8;
} // namespace VkbShader

namespace Layout {
constexpr u64 ElementCount = 0x430;
constexpr u64 Elements = 0x38;
constexpr u64 ElementStride = 0x20;
} // namespace Layout

// ---- hashing -----------------------------------------------------------------------------------------------------
struct Hasher {
    u64 h = 0xcbf29ce484222325ull;
    void Add(u64 v) {
        h ^= v;
        h *= 0x100000001b3ull;
        h ^= h >> 29;
    }
};

enum Group : u32 {
    Shaders,
    InputObjects, // layout, index buffer, topology
    Targets,      // render target views, depth view
    States,       // blend, rasterizer, depth-stencil, viewport, factors
    ConstantBuffers,
    ShaderResources,
    Samplers,
    VertexBuffers, // vertex buffer objects, strides, offsets of the slots the layout reads
    Args,          // draw arguments
    NumGroups,
};
constexpr const char* GroupNames[NumGroups] = {"shaders",         "layout_ib_topology", "targets",
                                               "fixed_function",  "constant_buffers",   "shader_resources",
                                               "samplers",        "vertex_buffers",     "draw_args"};

struct Signature {
    std::array<u64, NumGroups> group{};
    u64 pipeline_key = 0; ///< vertex shader, pixel shader, layout, topology (not the index buffer)
    bool valid = false;
};

void HashSlots(Hasher& h, u64 ctx, u64 table, u64 mask_lo, u64 mask_hi) {
    for (u32 slot = 0; slot < 128; ++slot) {
        const u64 bit = slot < 64 ? (mask_lo >> slot) & 1 : (mask_hi >> (slot - 64)) & 1;
        if (bit) {
            h.Add(Rd<u64>(ctx, table + slot * 8));
        }
    }
}

/// Native registry (shadow mode): the engine objects the context holds for this draw. Guarded by the caller.
void ObserveContext(u64 ctx, NativeRegistry::DrawResources* draw) {
    using NativeRegistry::Kind;
    // The descriptor the shader sees, from the object (the same bytes the record builder copies): a buffer's V# at +0x60, a buffer view's V# at +0x78 (shader
    // resource) / +0x74 (unordered access), a texture view's T# at +0x58 / +0x54. The engine can point a buffer object's V# at memory that is not its own.
    const auto add_vsharp = [&](u64 address) {
        if (draw == nullptr) {
            return;
        }
        const u32 d0 = Rd<u32>(address, 0), d1 = Rd<u32>(address, 4), d2 = Rd<u32>(address, 8);
        const u64 stride = (d1 >> 16) & 0x3fff;
        const u64 begin = u64{d0} | (u64{d1 & 0xfff} << 32);
        const u64 bytes = stride != 0 ? stride * d2 : d2;
        if (begin > 0x1000000000ull && begin < 0x2000000000ull && bytes != 0 && bytes <= (1ull << 31)) {
            draw->AddBuffer(begin, begin + bytes);
        }
    };
    const auto add_tsharp = [&](u64 address) {
        if (draw == nullptr) {
            return;
        }
        const u32 d0 = Rd<u32>(address, 0), d1 = Rd<u32>(address, 4);
        const u64 start = (u64{d0} | (u64{d1 & 0xff} << 32)) << 8;
        if (start > 0x1000000000ull && start < 0x2000000000ull) {
            draw->AddImage(start);
        }
    };
    const auto buffer = [&](u64 object) {
        NativeRegistry::Observe(object, Kind::Buffer);
        if (draw != nullptr && object != 0) {
            NativeRegistry::CollectResource(*draw, object);
            add_vsharp(object + 0x60);
        }
    };
    const auto view = [&](u64 object, Kind kind) {
        // The per-primitive binding (FUN_01c92f30) stores the resource objects themselves in the shader resource tables, the engine's own passes store views:
        // the class tag at +0x18 tells (19 / 20 / 21: texture 2D / 3D / buffer, 22 to 25: views).
        if (object == 0) {
            return;
        }
        const u32 tag = Rd<u32>(object, 0x18);
        if (tag == 18 || tag == 19 || tag == 20 || tag == 21) {
            const Kind own = tag == 21 ? Kind::Buffer : tag == 19 ? Kind::Texture2D : tag == 20 ? Kind::Texture3D : Kind::Texture1D;
            NativeRegistry::Observe(object, own);
            if (draw != nullptr) {
                NativeRegistry::CollectResource(*draw, object);
                if (tag == 21) {
                    add_vsharp(object + 0x60);
                }
            }
            return;
        }
        NativeRegistry::Observe(object, kind);
        if (draw != nullptr) {
            NativeRegistry::CollectResource(*draw, Obj(Rd<u64>(object, 0x30)));
            const u32 view_kind = Rd<u32>(object, 0x44);
            const bool is_buffer = view_kind == 1 || view_kind == 0xb;
            if (kind == Kind::UnorderedAccessView) {
                is_buffer ? add_vsharp(object + 0x74) : add_tsharp(object + 0x54);
            } else if (kind == Kind::ShaderResourceView) {
                is_buffer ? add_vsharp(object + 0x78) : add_tsharp(object + 0x58);
            }
        }
    };
    const auto Observe = [&](u64 object, Kind kind) {
        if (kind == Kind::Buffer) {
            buffer(object);
        } else if (kind == Kind::ShaderResourceView || kind == Kind::RenderTargetView || kind == Kind::DepthStencilView || kind == Kind::UnorderedAccessView) {
            view(object, kind);
        } else {
            NativeRegistry::Observe(object, kind);
        }
    };
    const u64 vs = Rd<u64>(ctx, Ctx::VertexShader);
    const u64 ps = Rd<u64>(ctx, Ctx::PixelShader);
    if (draw != nullptr && vs != 0 && ps != 0) {
        const u64 vs_gnm = Rd<u64>(vs, 0x120), ps_gnm = Rd<u64>(ps, 0x120);
        draw->vs_object_entries = vs_gnm != 0 ? Rd<u8>(vs_gnm, 3) : 0xffff;
        draw->ps_object_entries = ps_gnm != 0 ? Rd<u8>(ps_gnm, 3) : 0xffff;
        draw->vs_object_pgm = static_cast<u32>(Rd<u64>(vs, 0x30 + 0x38));
    }
    if (draw != nullptr) {
        draw->special = (vs != 0 && Rd<u64>(vs, 0x420) != 0 ? 1u : 0u) | (Rd<u64>(ctx, 0x4680) != 0 ? 2u : 0u) | (Rd<u64>(ctx, 0x4688) != 0 ? 4u : 0u) | (Rd<u32>(ctx, 0x130c8) == 0x200 ? 8u : 0u);
    }
    {
        // user shader resource tables (PrepareDraw: vertex shader flag +0xd6, size +0xd8, table ctx + 0x13068, capacity ctx + 0x13088 * 2; pixel shader flag +0x106,
        // size +0x108, table ctx + 0x13040, capacity ctx + 0x13060 * 2): a probe of the first draws with such a shader
        static std::atomic<u32> probes{0};
        // (both flags sit in the stage block at shader + 0x30: + 0xd6 / + 0xd8, so the pixel shader's + 0x106 / + 0x108; PrepareDraw 02488580 lines 231, 1464)
        if (vs != 0 && ps != 0 && probes.load(std::memory_order_relaxed) < 6 && (Rd<u8>(vs, 0x106) != 0 || Rd<u8>(ps, 0x106) != 0) && probes.fetch_add(1) < 6) {
            std::string text = fmt::format("vs {:#x} srt_flag {} srt_dwords {} cap {} | ps {:#x} srt_flag {} srt_dwords {} cap {} | ctx table 0x13040:", vs, Rd<u8>(vs, 0x106),
                                           Rd<u32>(vs, 0x108), Rd<u32>(ctx, 0x13088) * 2, ps, Rd<u8>(ps, 0x106), Rd<u32>(ps, 0x108), Rd<u32>(ctx, 0x13060) * 2);
            for (u32 i = 0; i < 48; ++i) {
                text += fmt::format(" {:x}", Rd<u32>(ctx, 0x13040 + i * 4));
            }
            NativeRegistry::NoteDebug(text);
        }
    }
    {
        // the shaders' input usage tables (GNM shader header at shader + 0x120: count at +3, entries of 4 bytes from +0x3c: usage type, API slot, start register, flags):
        // the engine's own description of how the user data registers map to resources. Once per shader.
        static std::mutex mutex;
        static std::unordered_set<u64> seen;
        std::scoped_lock lock{mutex};
        for (const u64 shader : {vs, ps}) {
            if (shader != 0 && seen.size() < 400 && seen.insert(shader).second && shader == vs && Rd<u8>(Rd<u64>(shader, 0x120), 3) >= 5) {
                const u64 gnm = Rd<u64>(shader, 0x120);
                std::string text = fmt::format("{} {:#x} id {} variant420 {:#x} gnm {:#x} usage table:", shader == vs ? "vs" : "ps", shader, Rd<u64>(shader, 0x10), Rd<u64>(shader, 0x420), gnm);
                for (u32 k = 0; gnm != 0 && k < Rd<u8>(gnm, 3) && k < 40; ++k) {
                    const u64 e = gnm + (shader == vs ? 0x28 : 0x3c) + k * 4;
                    text += fmt::format(" <{} s{} r{} f{}>", Rd<u8>(e, 0), Rd<u8>(e, 1), Rd<u8>(e, 2), Rd<u8>(e, 3));
                }
                NativeRegistry::NoteDebug(text);
            }
        }
    }
    Observe(Obj(vs), Kind::VertexShader);
    Observe(Obj(ps), Kind::PixelShader);
    Observe(Obj(Rd<u64>(ctx, Ctx::InputLayout)), Kind::InputLayout);
    Observe(Obj(Rd<u64>(ctx, Ctx::CurrentIndexBuffer)), Kind::Buffer);
    for (u32 slot = 0; slot < 16; ++slot) {
        Observe(Obj(Rd<u64>(ctx, Ctx::VertexBufferSlots + slot * 8)), Kind::Buffer);
    }
    const std::array<u64, 2> shaders{vs, ps};
    for (u64 stage = 0; stage < 2; ++stage) {
        const u64 shader = Obj(shaders[stage]);
        if (!shader) {
            continue;
        }
        // The shader's input usage table is the engine's list of what it takes from the context (immediate resource / sampler / constant buffer slots, and
        // pointers to whole tables): walk it, not only the used-slot masks.
        if (const u64 gnm = Obj(Rd<u64>(shader, 0x120)); gnm != 0) {
            const u32 count = Rd<u8>(gnm, 3);
            const u32 inputs_offset = stage == 0 ? 0x28 : 0x3c;
            for (u32 i = 0; i < count && i < 40; ++i) {
                const u64 e = gnm + inputs_offset + i * 4;
                const u32 type = Rd<u8>(e, 0);
                const u32 slot = Rd<u8>(e, 1);
                switch (type) {
                case 0:
                    Observe(Obj(Rd<u64>(ctx, Ctx::ShaderResourceTable(stage) + slot * 8)), Kind::ShaderResourceView);
                    break;
                case 1:
                    Observe(Obj(Rd<u64>(ctx, Ctx::SamplerTable(stage) + slot * 8)), Kind::SamplerState);
                    break;
                case 2:
                    Observe(Obj(Rd<u64>(ctx, Ctx::ConstantBufferTable(stage) + slot * 8)), Kind::Buffer);
                    break;
                case 19: // pointer to the resource table: every non-empty slot
                    for (u32 s = 0; s < 128; ++s) {
                        Observe(Obj(Rd<u64>(ctx, Ctx::ShaderResourceTable(stage) + s * 8)), Kind::ShaderResourceView);
                    }
                    break;
                case 21:
                    for (u32 s = 0; s < 16; ++s) {
                        Observe(Obj(Rd<u64>(ctx, Ctx::SamplerTable(stage) + s * 8)), Kind::SamplerState);
                    }
                    break;
                case 22:
                    for (u32 s = 0; s < 16; ++s) {
                        Observe(Obj(Rd<u64>(ctx, Ctx::ConstantBufferTable(stage) + s * 8)), Kind::Buffer);
                    }
                    break;
                default:
                    break;
                }
            }
        }
        const u32 cb_mask = Rd<u32>(shader, VkbShader::CbMask) & 0xffff;
        for (u32 slot = 0; slot < 16; ++slot) {
            if ((cb_mask >> slot) & 1) {
                Observe(Obj(Rd<u64>(ctx, Ctx::ConstantBufferTable(stage) + slot * 8)), Kind::Buffer);
            }
        }
        const u64 lo = Rd<u64>(shader, VkbShader::SrvMaskLo);
        const u64 hi = Rd<u64>(shader, VkbShader::SrvMaskHi);
        for (u32 slot = 0; slot < 128; ++slot) {
            if ((slot < 64 ? (lo >> slot) & 1 : (hi >> (slot - 64)) & 1) != 0) {
                Observe(Obj(Rd<u64>(ctx, Ctx::ShaderResourceTable(stage) + slot * 8)), Kind::ShaderResourceView);
            }
        }
        const u32 smp_mask = Rd<u32>(shader, VkbShader::SamplerMask) & 0xffff;
        for (u32 slot = 0; slot < 16; ++slot) {
            if ((smp_mask >> slot) & 1) {
                Observe(Obj(Rd<u64>(ctx, Ctx::SamplerTable(stage) + slot * 8)), Kind::SamplerState);
            }
        }
    }
    const u32 targets = std::min<u32>(Rd<u32>(ctx, Ctx::RenderTargetCount), 7);
    for (u32 i = 0; i < targets; ++i) {
        Observe(Obj(Rd<u64>(ctx, Ctx::RenderTargets + i * 8)), Kind::RenderTargetView);
    }
    Observe(Obj(Rd<u64>(ctx, Ctx::DepthStencilView)), Kind::DepthStencilView);
    Observe(Obj(Rd<u64>(ctx, Ctx::BlendState)), Kind::BlendState);
    Observe(Obj(Rd<u64>(ctx, Ctx::RasterizerState)), Kind::RasterizerState);
    Observe(Obj(Rd<u64>(ctx, Ctx::DepthStencilState)), Kind::DepthStencilState);
    if (draw != nullptr) {
        // The primitive's resource set: the per-primitive binding (FUN_01c92f30) copies up to seven buffer descriptors (V#, 16 bytes: raw ranges of the frame data arena)
        // of the primitive into the render device at +0xe80 and uploads them as the contents of a constant buffer that the shaders read their constants through.
        if (const u64 render_device = NativeRegistry::RenderDevice(); render_device != 0) {
            for (u32 k = 0; k < 7; ++k) {
                add_vsharp(render_device + 0xe80 + k * 16);
            }
        }
    }
    if (draw != nullptr) {
        // diagnostics: every buffer the context holds in a constant buffer slot of any API stage, and the buffer-class objects in the shader resource tables
        for (u32 stage = 0; stage < 6; ++stage) {
            for (u32 slot = 0; slot < 16; ++slot) {
                if (const u64 object = Obj(Rd<u64>(ctx, Ctx::ConstantBufferTable(stage) + slot * 8)); object != 0) {
                    NativeRegistry::CollectOtherBuffer(*draw, object, stage * 16 + slot);
                }
            }
        }
        for (u32 stage = 0; stage < 2; ++stage) {
            for (u32 slot = 0; slot < 128; ++slot) {
                if (const u64 object = Obj(Rd<u64>(ctx, Ctx::ShaderResourceTable(stage) + slot * 8)); object != 0 && Rd<u32>(object, 0x18) == 21) {
                    NativeRegistry::CollectOtherBuffer(*draw, object, 0x100 + stage * 128 + slot);
                }
            }
        }
    }
}

/// Native registry (shadow mode): the compute stage of the device context (shader at +0x4670, API stage 5 tables, views at +0x1980 / +0x2098).
void ObserveComputeContext(u64 ctx) {
    using NativeRegistry::Kind;
    using NativeRegistry::Observe;
    const u64 cs = Obj(Rd<u64>(ctx, 0x4670));
    if (!cs) {
        return;
    }
    Observe(cs, Kind::ComputeShader);
    // the masks sit in the stage block at shader + 0x30 (+ 0xb0 / + 0xc0 / + 0xc8 / + 0xd0 of the block; PrepareDispatch 02479b70 reads + 0xf0, + 0xf8, + 0x100): issue 66
    const u32 cb_mask = Rd<u32>(cs, 0xe0) & 0xffff;
    for (u32 slot = 0; slot < 16; ++slot) {
        if ((cb_mask >> slot) & 1) {
            Observe(Obj(Rd<u64>(ctx, 5 * 0x80 + 0x280 + slot * 8)), Kind::Buffer);
        }
    }
    for (u32 slot = 0; slot < 128; ++slot) {
        if (((Rd<u64>(cs, slot < 64 ? 0xf0 : 0xf8) >> (slot & 63)) & 1) != 0) {
            Observe(Obj(Rd<u64>(ctx, 0x1980 + slot * 8)), Kind::ShaderResourceView);
        }
    }
    for (u32 bits = Rd<u32>(cs, 0x100), slot = 0; bits != 0 && slot < 8; bits >>= 1, ++slot) {
        if ((bits & 1) != 0) {
            Observe(Obj(Rd<u64>(ctx, 0x2098 + slot * 8)), Kind::UnorderedAccessView);
        }
    }
}

/// Native registry (shadow mode): the asynchronous compute context (JsComputeContext): shader at +0x1d10, sampler / constant buffer / shader resource /
/// unordered access tables at +0x2178 / +0x21f8 / +0x1d18 / +0x2118, with the masks in the shader object.
void ObserveAscContext(u64 jcc) {
    using NativeRegistry::Kind;
    using NativeRegistry::Observe;
    const u64 cs = Obj(Rd<u64>(jcc, 0x1d10));
    if (!cs) {
        return;
    }
    Observe(cs, Kind::ComputeShader);
    const auto walk = [&](u64 mask_offset, u64 table, u32 slots, Kind kind) {
        u32 mask = Rd<u32>(cs, mask_offset);
        for (u32 index = 0; mask != 0 && index < slots; mask >>= 1, ++index) {
            if ((mask & 1) != 0) {
                Observe(Obj(Rd<u64>(jcc, table + index * 8)), kind);
            }
        }
    };
    walk(0xe4, 0x2178, 16, Kind::SamplerState);
    walk(0xe0, 0x21f8, 16, Kind::Buffer);
    walk(0xf0, 0x1d18, 32, Kind::ShaderResourceView);
    walk(0x100, 0x2118, 8, Kind::UnorderedAccessView);
}

Signature Compute(u64 ctx, u64 a1, u64 a2, u64 a3, u32 kind) {
    Signature s;
    const u64 vs = Rd<u64>(ctx, Ctx::VertexShader);
    const u64 ps = Rd<u64>(ctx, Ctx::PixelShader);
    const u64 layout = Rd<u64>(ctx, Ctx::InputLayout);
    {
        Hasher h;
        h.Add(vs);
        h.Add(ps);
        s.group[Shaders] = h.h;
    }
    {
        Hasher h;
        h.Add(layout);
        h.Add(Rd<u64>(ctx, Ctx::CurrentIndexBuffer));
        h.Add(Rd<u32>(ctx, Ctx::Topology));
        s.group[InputObjects] = h.h;
    }
    {
        Hasher h;
        const u32 count = Rd<u32>(ctx, Ctx::RenderTargetCount);
        h.Add(count);
        for (u32 i = 0; i < 7; ++i) {
            h.Add(Rd<u64>(ctx, Ctx::RenderTargets + i * 8));
        }
        h.Add(Rd<u64>(ctx, Ctx::DepthStencilView));
        s.group[Targets] = h.h;
    }
    {
        Hasher h;
        h.Add(Rd<u64>(ctx, Ctx::BlendState));
        h.Add(Rd<u64>(ctx, Ctx::RasterizerState));
        h.Add(Rd<u64>(ctx, Ctx::DepthStencilState));
        h.Add(Rd<u8>(ctx, Ctx::StencilRef));
        h.Add(Rd<u64>(ctx, Ctx::BlendFactor));
        h.Add(Rd<u64>(ctx, Ctx::BlendFactor + 8));
        for (u32 i = 0; i < 6; ++i) {
            h.Add(Rd<u32>(ctx, Ctx::Viewport + i * 4));
        }
        s.group[States] = h.h;
    }
    {
        Hasher cb, srv, smp;
        const std::array<u64, 2> shaders{vs, ps};
        for (u64 stage = 0; stage < 2; ++stage) {
            const u64 shader = shaders[stage];
            if (!shader) {
                continue;
            }
            const u32 cb_mask = Rd<u32>(shader, VkbShader::CbMask) & 0xffff;
            for (u32 slot = 0; slot < 16; ++slot) {
                if ((cb_mask >> slot) & 1) {
                    cb.Add(Obj(Rd<u64>(ctx, Ctx::ConstantBufferTable(stage) + slot * 8)));
                }
            }
            HashSlots(srv, ctx, Ctx::ShaderResourceTable(stage), Rd<u64>(shader, VkbShader::SrvMaskLo),
                      Rd<u64>(shader, VkbShader::SrvMaskHi));
            const u32 smp_mask = Rd<u32>(shader, VkbShader::SamplerMask) & 0xffff;
            for (u32 slot = 0; slot < 16; ++slot) {
                if ((smp_mask >> slot) & 1) {
                    smp.Add(Obj(Rd<u64>(ctx, Ctx::SamplerTable(stage) + slot * 8)));
                }
            }
            cb.Add(0xffff0000 + stage);
            srv.Add(0xffff0000 + stage);
            smp.Add(0xffff0000 + stage);
        }
        s.group[ConstantBuffers] = cb.h;
        s.group[ShaderResources] = srv.h;
        s.group[Samplers] = smp.h;
    }
    {
        Hasher h;
        if (layout) {
            const u32 n = Rd<u32>(layout, Layout::ElementCount);
            for (u32 i = 0; i < n && i < 32; ++i) {
                const u32 slot = Rd<u32>(layout, Layout::Elements + i * Layout::ElementStride + 8);
                if (slot < 16) {
                    h.Add(Rd<u64>(ctx, Ctx::VertexBufferSlots + slot * 8));
                    h.Add(Rd<u32>(ctx, Ctx::VertexStrides + slot * 4));
                    h.Add(Rd<u32>(ctx, Ctx::VertexOffsets + slot * 4));
                }
            }
        }
        s.group[VertexBuffers] = h.h;
    }
    {
        Hasher h;
        h.Add(kind);
        h.Add(a1);
        h.Add(a2);
        h.Add(a3);
        h.Add(Rd<u32>(ctx, Ctx::InstanceCount));
        s.group[Args] = h.h;
    }
    {
        Hasher h;
        h.Add(vs);
        h.Add(ps);
        h.Add(layout);
        h.Add(Rd<u32>(ctx, Ctx::Topology));
        s.pipeline_key = h.h;
    }
    s.valid = true;
    return s;
}

// ---- statistics --------------------------------------------------------------------------------------------------
enum Class : u32 { ZPass, GBuffer, Forward, Other, NumClasses };
constexpr const char* ClassNames[NumClasses] = {"z_prepass", "g_buffer", "forward", "other"};

struct Counters {
    std::atomic<u64> draws{};
    std::array<std::atomic<u64>, NumGroups> changed{};
    std::atomic<u64> state_changed{};     // any of shaders, layout/ib/topology, targets, fixed function
    std::atomic<u64> resources_changed{}; // any of constant buffers, shader resources, samplers, vertex buffers
    std::atomic<u64> nothing_changed{};   // everything but the draw arguments identical to the previous draw
    std::atomic<u64> only_args_and_vb{};  // state and cb/srv/samplers identical, only vertex buffers / args differ
};
std::array<Counters, NumClasses> counters;
std::atomic<VAddr> image_base{0};

/// L1: the flight ring gets the rare record kinds only; kind 3 (copies, uploads, fills, dispatches) comes by the thousand per frame and belongs to the L3 work table.
void FlightRecordMade(u64 seq, u32 kind, u64 caller) {
    if (kind == 3) {
        return;
    }
    const u64 base = image_base.load(std::memory_order_relaxed);
    Core::Flight::Add(Core::Flight::RecordMade, seq, kind, caller >= base ? caller - base + 0x1000000 : 0);
}
std::atomic<u64> last_publish_ns{0};

// Ghidra address ranges of the three passes (documents/tlg/Legacy/native-phase1-results-2026-10-15.md).
Class Classify(u64 ret) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    if (base == 0 || ret < base) {
        return Other;
    }
    const u64 g = ret - base + 0x1000000;
    if (g >= 0x1c74a00 && g < 0x1c76710) {
        return ZPass;
    }
    if (g >= 0x1c76710 && g < 0x1c779a0) {
        return GBuffer;
    }
    if (g >= 0x1c779a0 && g < 0x1c78f00) {
        return Forward;
    }
    return Other;
}

u64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Where the constant buffers (vertex and pixel stage) of sampled z-prepass and G-buffer draws live: 64 MB region of the
// buffer's memory (JsBuffer + 0x30) and size class (D3D11 ByteWidth at +0x180).
struct CbStats {
    std::mutex mutex;
    std::map<u64, u64> region[2]; // [pass] 64 MB region index -> count
    std::array<u64, 6> size_class[2]{};
    u64 total[2]{};
    u64 draws_sampled[2]{};
    std::map<u64, u64> distinct_objects[2]; // object -> count in the window (capped)
};
CbStats cb_stats;
thread_local u32 sample_counter = 0;

void Publish() {
    nlohmann::json out = nlohmann::json::object();
    for (u32 c = 0; c < NumClasses; ++c) {
        auto& k = counters[c];
        const u64 draws = k.draws.exchange(0);
        if (draws == 0) {
            continue;
        }
        nlohmann::json entry = nlohmann::json::object();
        entry["draws"] = draws;
        const auto pct = [&](std::atomic<u64>& counter) {
            return 100.0 * static_cast<double>(counter.exchange(0)) / static_cast<double>(draws);
        };
        std::array<double, NumGroups> p{};
        nlohmann::json changed = nlohmann::json::object();
        for (u32 g = 0; g < NumGroups; ++g) {
            p[g] = pct(k.changed[g]);
            changed[GroupNames[g]] = p[g];
        }
        entry["percent_of_draws_where_this_differs_from_the_previous_draw"] = changed;
        entry["percent_any_state_changed"] = pct(k.state_changed);
        entry["percent_any_resource_changed"] = pct(k.resources_changed);
        entry["percent_only_vertex_buffers_and_args_differ"] = pct(k.only_args_and_vb);
        entry["percent_everything_but_args_identical"] = pct(k.nothing_changed);
        out[ClassNames[c]] = std::move(entry);
        LOG_INFO(Core,
                 "native draw probe {}: {} draws; differs from the previous draw: shaders {:.1f}% layout/ib {:.1f}% "
                 "targets {:.1f}% states {:.1f}% cb {:.1f}% srv {:.1f}% samplers {:.1f}% vb {:.1f}%",
                 ClassNames[c], draws, p[Shaders], p[InputObjects], p[Targets], p[States], p[ConstantBuffers],
                 p[ShaderResources], p[Samplers], p[VertexBuffers]);
    }
    {
        std::scoped_lock lk{cb_stats.mutex};
        nlohmann::json cbs = nlohmann::json::object();
        for (u32 pass = 0; pass < 2; ++pass) {
            nlohmann::json e = nlohmann::json::object();
            e["draws_sampled"] = cb_stats.draws_sampled[pass];
            e["constant_buffer_uses"] = cb_stats.total[pass];
            e["distinct_buffers"] = cb_stats.distinct_objects[pass].size();
            nlohmann::json regions = nlohmann::json::object();
            for (const auto& [region, count] : cb_stats.region[pass]) {
                regions[fmt::format("{:#x}", region << 26)] = count;
            }
            e["by_64mb_region"] = regions;
            e["by_size_le_64_256_1k_4k_64k_more"] = cb_stats.size_class[pass];
            cbs[pass == 0 ? "z_prepass" : "g_buffer"] = std::move(e);
            LOG_INFO(Core,
                     "native draw probe constant buffers {}: sampled draws {}, uses {}, distinct buffers {}, regions {}, "
                     "size classes (<=64,<=256,<=1k,<=4k,<=64k,more) {} {} {} {} {} {}",
                     pass == 0 ? "z_prepass" : "g_buffer", cb_stats.draws_sampled[pass], cb_stats.total[pass],
                     cb_stats.distinct_objects[pass].size(), cb_stats.region[pass].size(),
                     cb_stats.size_class[pass][0], cb_stats.size_class[pass][1], cb_stats.size_class[pass][2],
                     cb_stats.size_class[pass][3], cb_stats.size_class[pass][4], cb_stats.size_class[pass][5]);
            for (const auto& [region, count] : cb_stats.region[pass]) {
                LOG_INFO(Core, "native draw probe constant buffers {}: region {:#x} uses {}",
                         pass == 0 ? "z_prepass" : "g_buffer", region << 26, count);
            }
            cb_stats.region[pass].clear();
            cb_stats.size_class[pass] = {};
            cb_stats.total[pass] = 0;
            cb_stats.draws_sampled[pass] = 0;
            cb_stats.distinct_objects[pass].clear();
        }
        out["constant_buffers"] = std::move(cbs);
    }
    DebugServer::Publish("native_draw_probe", std::move(out));
}

thread_local Signature previous;


void SampleConstantBuffers(u64 ctx, Class cls) {
    if (cls != ZPass && cls != GBuffer) {
        return;
    }
    if ((++sample_counter & 15) != 0) {
        return;
    }
    const u32 pass = cls == ZPass ? 0 : 1;
    const std::array<u64, 2> shaders{Rd<u64>(ctx, Ctx::VertexShader), Rd<u64>(ctx, Ctx::PixelShader)};
    std::scoped_lock lk{cb_stats.mutex};
    cb_stats.draws_sampled[pass]++;
    for (u64 stage = 0; stage < 2; ++stage) {
        const u64 shader = shaders[stage];
        if (!shader) {
            continue;
        }
        const u32 mask = Rd<u32>(shader, VkbShader::CbMask) & 0xffff;
        for (u32 slot = 0; slot < 16; ++slot) {
            if (!((mask >> slot) & 1)) {
                continue;
            }
            const u64 obj = Obj(Rd<u64>(ctx, Ctx::ConstantBufferTable(stage) + slot * 8));
            if (!obj) {
                continue;
            }
            const u64 address = Rd<u64>(obj, 0x30);
            const u32 bytes = Rd<u32>(obj, 0x180);
            cb_stats.total[pass]++;
            cb_stats.region[pass][address >> 26]++;
            const u32 cls_index = bytes <= 64 ? 0 : bytes <= 256 ? 1 : bytes <= 1024 ? 2 : bytes <= 4096 ? 3 : bytes <= 65536 ? 4 : 5;
            cb_stats.size_class[pass][cls_index]++;
            if (cb_stats.distinct_objects[pass].size() < 100000) {
                cb_stats.distinct_objects[pass][obj]++;
            }
        }
    }
}

u64 Probe(u64 ctx, u64 a1, u64 a2, u64 a3, u64 ret, u32 kind) {
    if (ctx == 0) {
        return 0;
    }
    const Class cls = Classify(ret);
    const Signature now = Compute(ctx, a1, a2, a3, kind);
    auto& k = counters[cls];
    k.draws.fetch_add(1, std::memory_order_relaxed);
    if (previous.valid) {
        bool state = false;
        for (u32 g = 0; g < NumGroups; ++g) {
            if (now.group[g] != previous.group[g]) {
                k.changed[g].fetch_add(1, std::memory_order_relaxed);
            }
        }
        for (u32 g : {Shaders, InputObjects, Targets, States}) {
            state |= now.group[g] != previous.group[g];
        }
        bool resources = false;
        for (u32 g : {ConstantBuffers, ShaderResources, Samplers, VertexBuffers}) {
            resources |= now.group[g] != previous.group[g];
        }
        const bool cb_srv_smp = now.group[ConstantBuffers] != previous.group[ConstantBuffers] ||
                                now.group[ShaderResources] != previous.group[ShaderResources] ||
                                now.group[Samplers] != previous.group[Samplers];
        if (state) {
            k.state_changed.fetch_add(1, std::memory_order_relaxed);
        }
        if (resources) {
            k.resources_changed.fetch_add(1, std::memory_order_relaxed);
        }
        if (!state && !cb_srv_smp) {
            k.only_args_and_vb.fetch_add(1, std::memory_order_relaxed);
        }
        if (!state && !resources) {
            k.nothing_changed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    previous = now;
    SampleConstantBuffers(ctx, cls);

    const u64 t = NowNs();
    u64 last = last_publish_ns.load(std::memory_order_relaxed);
    if (t - last > 5'000'000'000ull && last_publish_ns.compare_exchange_strong(last, t)) {
        if (last != 0) {
            Publish();
        }
    }
    return 0;
}

// ---- writing the tag into the game's draw command buffer ------------------------------------------------------------
// The context's command writer is at ctx + 0x47c0: +0x08 end, +0x10 current position, +0x18 function that makes room
// (writer, dwords, argument) -> bool, +0x20 its argument. This mirrors how the game reserves space for its own packets.
template <typename T>
inline void Wr(u64 base, u64 offset, T value) {
    std::memcpy(reinterpret_cast<void*>(base + offset), &value, sizeof(T));
}

bool StripPackets(u64 begin, u64 end);

/// Synchronization packets that connect the GPU to the CPU or to another queue become tags of the same size, in place: a no-op
/// whose second dword is a magic and whose other dwords are the packet's. The command processor rebuilds the packet from the tag
/// (ReadSyncTag) and runs the same code, at the same place of the stream, so the timeline and the fence kinds do not change.
///  - graphics end-of-pipe write, release memory, wait on a memory label, CPU style write of one to four dwords to a label (WRITE_DATA, destination select 2 or 5)
///    and CP DMA (memory to memory): typed sync tags that carry the record the producer built from the engine function's own arguments (F1.2, native_sync);
///  - the occlusion query pair (E5): the PIXEL_PIPE_STAT_DUMP event write (4 dwords: control, result address) becomes EventMagic and is run by the
///    command processor (it names the result block); the PIXEL_PIPE_STAT_CONTROL event write is read by nothing and becomes an inert no-op (InertMagic); the
///    DB_COUNT_CONTROL register write that goes with it keeps its value as QueryMagic (it says whether the query begins or ends).
/// Returns the kind (SyncEop, SyncRelease, SyncWait) or 0 when the packet is not one of them.
constexpr u32 EventMagic = 0x4E445645u;       // "NDVE": a PIXEL_PIPE_STAT_DUMP event write (the Z pass counters of an occlusion query) in place
constexpr u32 QueryMagic = 0x4E445651u;       // "NDVQ": the DB_COUNT_CONTROL write that begins (bit 1 set) or ends the counting of an occlusion query
constexpr u32 InertMagic = 0x4E44564Eu;       // "NDVN": a packet nothing reads (the occlusion query's PIXEL_PIPE_STAT_CONTROL event, the DB_COUNT_CONTROL write)
enum SyncKind : u32 { SyncNone, SyncEop, SyncRelease, SyncWait, SyncWrite, SyncEvent, SyncInert, SyncDma, SyncQuery };

/// `TLG_E5_TAGS=0` leaves the occlusion query packets and the CP DMA packets raw (the stream as it was before E5, 2026-10-30), to check a glitch against it
bool E5TagsOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_E5_TAGS");
        return e == nullptr || *e != '0';
    }();
    return on;
}

u32 ConvertSyncPacket(u64 at) {
    const u32 header = Rd<u32>(at, 0);
    if ((header >> 30) != 3) {
        return SyncNone;
    }
    const u32 opcode = (header >> 8) & 0xff;
    const u32 count = (header >> 16) & 0x3fff;
    using Core::NativeSync::Typed::Convert;
    using Core::NativeSync::Typed::NoteUntyped;
    // the sync packets the game's own functions write (graphics end-of-pipe write, release memory, wait on a label, CPU style write, CP DMA copy) become typed tags
    // when the producer that wrote them left its record (F1.2); a packet without a record stays raw and is counted (it must not happen)
    if (opcode == 0x47 && header == 0xC0044700u) {
        if (Convert(at, Core::NativeSync::Typed::KindEop)) {
            return SyncEop;
        }
        NoteUntyped(Core::NativeSync::Typed::KindEop, at);
        return SyncNone;
    }
    if (opcode == 0x49 && count == 5) {
        if (Convert(at, Core::NativeSync::Typed::KindRelease)) {
            return SyncRelease;
        }
        NoteUntyped(Core::NativeSync::Typed::KindRelease, at);
        return SyncNone;
    }
    if (opcode == 0x3c && count == 5) {
        if (Convert(at, Core::NativeSync::Typed::KindWait)) {
            return SyncWait;
        }
        NoteUntyped(Core::NativeSync::Typed::KindWait, at);
        return SyncNone;
    }
    if (opcode == 0x46 && count == 2 && E5TagsOn()) {
        const u32 control = Rd<u32>(at, 4);
        if (((control >> 8) & 0xf) == 1 && (control & 0x3f) == 0x39) {
            Wr<u32>(at, 4, EventMagic);
            Wr<u32>(at, 0, 0xC0021000u);
            return SyncEvent;
        }
        if (((control >> 8) & 0xf) == 1 && (control & 0x3f) == 0x38) {
            Wr<u32>(at, 4, InertMagic);
            Wr<u32>(at, 0, 0xC0021000u);
            return SyncInert;
        }
    }
    if (opcode == 0x50 && count == 5 && E5TagsOn()) {
        if (Convert(at, Core::NativeSync::Typed::KindDma)) {
            return SyncDma;
        }
        NoteUntyped(Core::NativeSync::Typed::KindDma, at);
        return SyncNone;
    }
    if (opcode == 0x69 && count == 1 && Rd<u32>(at, 4) == 1 && E5TagsOn()) {
        // SET_CONTEXT_REG of context register 1 (DB_COUNT_CONTROL), one value: [header, offset, value] -> a 3 dword no-op that keeps the value
        // (0x11000102 begins the counting of an occlusion query, 0x11000100 ends it)
        Wr<u32>(at, 4, QueryMagic);
        Wr<u32>(at, 0, 0xC0011000u);
        return SyncQuery;
    }
    if (opcode == 0x37 && count >= 3 && count <= 6) {
        if (Convert(at, Core::NativeSync::Typed::KindWrite)) {
            return SyncWrite;
        }
        const u32 destination = (Rd<u32>(at, 4) >> 8) & 0xf;
        if ((Rd<u32>(at, 4) & 0x10000) == 0 && (destination == 2 || destination == 5)) {
            NoteUntyped(Core::NativeSync::Typed::KindWrite, at);
        }
        return SyncNone;
    }
    return SyncNone;
}

void CountSyncConverted(u32 kind, std::atomic<u64>& place) {
    Live().sync_converted[kind].fetch_add(1, std::memory_order_relaxed);
    place.fetch_add(1, std::memory_order_relaxed);
}

/// Synchronization the game writes between its commands that only orders the GPU against itself. The raster thread runs the
/// operations in order and the rasterizer inserts the barriers its resources need, so:
///  - a scratch barrier unit (a label inside the command buffer, an end of shader event that writes 1 to it, a wait for it
///    and a cache acquire; the idiom of FUN_0247e510 and its inlined copies) orders a dispatch against later work and the label
///    is read by nothing else;
///  - a cache acquire is ignored by the command processor;
///  - an event write other than the stream out flush and the Z pass dump is ignored by it.
/// Fences with game visible labels, waits on them, CPU writes and flips stay. Returns the number of packets taken out.
u32 SweepSyncPackets(u64 begin, u64 end) {
    u32 removed = 0;
    const u32 policy_bits = Core::NativeConfig::SdkStrip;
    for (u64 at = begin; at < end;) {
        const u32 header = Rd<u32>(at, 0);
        if ((header >> 30) != 3) {
            break;
        }
        const u32 opcode = (header >> 8) & 0xff;
        const u64 size = (((header >> 16) & 0x3fff) + 2) * 4ull;
        if (at + size > end) {
            break;
        }
        const auto next_at = [&](u64 from) {
            const u32 h = Rd<u32>(from, 0);
            return (h >> 30) == 3 ? from + (((h >> 16) & 0x3fff) + 2) * 4ull : 0ull;
        };
        const auto opcode_at = [&](u64 from) { return (Rd<u32>(from, 0) >> 8) & 0xff; };
        if (opcode == 0x10 && Rd<u32>(at, 4) == 0x68753000u) {
            // label NOP, EOS (0x48), WAIT_REG_MEM (0x3c), ACQUIRE_MEM (0x58)
            const u64 eos = at + size;
            const u64 wait = eos < end ? next_at(eos) : 0;
            const u64 acquire = wait != 0 && wait < end ? next_at(wait) : 0;
            const u64 after = acquire != 0 && acquire < end ? next_at(acquire) : 0;
            if (wait != 0 && acquire != 0 && after != 0 && after <= end && opcode_at(eos) == 0x48 && opcode_at(wait) == 0x3c &&
                opcode_at(acquire) == 0x58) {
                const u64 eos_address = static_cast<u64>(Rd<u32>(eos, 8) & 0xfffffffcu) | static_cast<u64>(Rd<u32>(eos, 12) & 0xff) << 32;
                const u64 wait_address = static_cast<u64>(Rd<u32>(wait, 8) & 0xfffffffcu) | static_cast<u64>(Rd<u32>(wait, 12) & 0xffff) << 32;
                if (eos_address == wait_address && eos_address >= at + 8 && eos_address + 8 <= at + size && Rd<u32>(eos, 16) == 1 &&
                    StripPackets(at, after)) {
                    Live().sync_units_stripped.fetch_add(1, std::memory_order_relaxed);
                    removed += 4;
                    at = after;
                    continue;
                }
            }
        } else if (opcode == 0x47) {
            if ((policy_bits & 2097152) != 0) {
                if (const u32 kind = ConvertSyncPacket(at)) {
                    CountSyncConverted(kind, Live().sync_converted_sweep);
                }
            }
        } else if (opcode == 0x49 || opcode == 0x3c || opcode == 0x37) {
            if ((policy_bits & 2097152) != 0) {
                if (const u32 kind = ConvertSyncPacket(at)) {
                    CountSyncConverted(kind, Live().sync_converted_sweep);
                }
            }
        } else if (opcode == 0x58) {
            if (StripPackets(at, at + size)) {
                Live().sync_acquires_stripped.fetch_add(1, std::memory_order_relaxed);
                ++removed;
            }
        } else if (opcode == 0x46) {
            const u32 control = Rd<u32>(at, 4);
            const u32 type = control & 0x3f;
            const u32 index = (control >> 8) & 0xf;
            if (index == 1 && (type == 0x38 || type == 0x39)) {
                if ((policy_bits & 2097152) != 0) {
                    if (const u32 kind = ConvertSyncPacket(at)) {
                        CountSyncConverted(kind, Live().sync_converted_sweep);
                    }
                }
            } else if (type != 31 && index != 1 && StripPackets(at, at + size)) {
                Live().sync_events_stripped.fetch_add(1, std::memory_order_relaxed);
                ++removed;
            }
        } else if (opcode == 0x69 || opcode == 0x50) {
            if ((policy_bits & 2097152) != 0) {
                if (const u32 kind = ConvertSyncPacket(at)) {
                    CountSyncConverted(kind, Live().sync_converted_sweep);
                }
            }
        }
        at += size;
    }
    return removed;
}

/// `TLG_VKB_STREAM_SWEEP=1` brings back the stream sweep with the new engine on (the behaviour before 2026-11-19). Off by default: with the new engine the game's command buffers
/// are not parsed or run (V1b, gnmdriver PerformSubmit) and every sync producer hands its fence, wait or copy to the new engine itself and leaves no typed record, so the sweep
/// read the game's command list (principle 1) only to find sync packets nothing reads and to report each one as untyped (issue 36, log cause D).
bool StreamSweepOn() {
    static const bool on = [] {
        if (!Core::Vkb::On()) {
            return true;
        }
        const char* e = std::getenv("TLG_VKB_STREAM_SWEEP");
        return e != nullptr && e[0] == '1';
    }();
    return on;
}

bool WriteDwordsAt(u64 writer, const u32* words, u32 count) {
    // the game's own synchronization between the last tag written to this command buffer and this one
    if (StreamSweepOn()) {
        struct Sweep {
            u64 writer{};
            u64 base{};
            u64 last{};
        };
        static thread_local std::array<Sweep, 6> sweeps;
        {
            const u64 cursor = Rd<u64>(writer, 0x10);
            const u64 base = Rd<u64>(writer, 0x0);
            Sweep* entry = nullptr;
            for (auto& s : sweeps) {
                if (s.writer == writer) {
                    entry = &s;
                }
            }
            if (entry == nullptr) {
                entry = &sweeps[(writer >> 4) % sweeps.size()];
                *entry = {writer, base, 0};
            }
            if (entry->base == base && entry->last != 0 && entry->last < cursor && cursor - entry->last < (1u << 16)) {
                SweepSyncPackets(entry->last, cursor);
            }
            entry->base = base;
            entry->last = cursor + count * sizeof(u32);
        }
    }
    u64 cur = Rd<u64>(writer, 0x10);
    const u64 end = Rd<u64>(writer, 0x08);
    if (cur == 0 || cur > end) {
        return false;
    }
    if (((end - cur) >> 2) < count) {
        using MakeRoom = u8(PS4_SYSV_ABI*)(u64 writer, u32 dwords, u64 argument);
        const auto make_room = reinterpret_cast<MakeRoom>(Rd<u64>(writer, 0x18));
        if (!make_room || !make_room(writer, count, Rd<u64>(writer, 0x20))) {
            return false;
        }
        cur = Rd<u64>(writer, 0x10);
    }
    std::memcpy(reinterpret_cast<void*>(cur), words, count * sizeof(u32));
    Wr<u64>(writer, 0x10, cur + count * sizeof(u32));
    return true;
}

bool WriteDwords(u64 ctx, const u32* words, u32 count) {
    return WriteDwordsAt(ctx + 0x47c0, words, count);
}

// ---- the native front end: the register state the game's objects describe -------------------------------------------
// PrepareDraw copies register words that the state objects hold into the command buffer (documents/tlg/spike/
// WP7_prepare_draw_notes.md). This builds the same words, per draw, straight from the objects. In shadow mode they are
// compared with the register file the rasterizer got from the command packets.
constexpr u32 ContextBase = 0xA000;
constexpr u32 UconfigBase = 0xC000;
constexpr u32 ShBase = 0x2C00;
constexpr u32 MaxSynthRegs = 256;

struct SynthReg {
    u32 index; ///< index in the register file (dword offset)
    u32 value;
};

struct StatePackage;
struct NativeRecord {
    std::atomic<u64> seq{0};
    std::array<u64, 2> shader_ids{}; ///< note 179
    u8 ud_skipped{}, ud_would_skip{}; ///< note 179
    u64 hook_pipeline{}; ///< note 183
    u8 hook_plan_state{}; ///< note 183
    std::atomic<void*> hook_plan{nullptr}; ///< note 185: the plan the hook made (owned by the record until the front takes it)
    u64 hook_plan_seq{}, hook_plan_epoch{}; ///< note 185
    u64 hook_inputs_key{}; ///< note 186: the inputs key the hook made (valid with hook_plan_seq)
    std::atomic<u64> hook_plan_pending{0}; ///< note 192: the record number whose plan the planner thread is making (0: none)
    MapUpload map_upload{}; ///< note 173: the Map upload copy of this record (valid when `map_upload.seq` is this record's number)
    u32 count{};
    const StatePackage* package{}; ///< A5.3: the state package the first `package->count` registers are a copy of (valid when `package_for` is this record's number)
    u64 package_for{};
    std::array<u64, MaxGeometryIds> geometry_ids{}; ///< N6.2: engine ids of the vertex and index buffers of the draw
    u32 geometry_id_count{};
    DrawArgs args{}; ///< E1b: the draw's arguments as typed values
    bool other_stage{}; ///< F3.2: a hull, domain or geometry shader is bound
    u64 vs_gnm{}; ///< Gnm shader binaries of the draw (for the shader input dump)
    u64 ps_gnm{};
    u64 dbg_vs{};
    u64 dbg_fetch{};
    u64 dbg_layout{};
    u32 kind{};
    u32 a1{};
    u32 a2{};
    u64 caller{}; ///< Ghidra address of the draw call's return address
    std::array<u32, 8> cb_extent{};
    u32 cb_extent_mask{};
    u32 db_extent{};
    std::array<u64, 18> target_resources{}; ///< E3: engine ids of the resources behind the bound render target views (0..7) and the depth view (8); 0: none
    const Core::NativeTargetDesc::TargetSet* native_targets{}; ///< E7 (TLG_TARGET_DESC_USE): valid when `native_targets_seq` is this record's number
    u64 native_targets_seq{};
    u64 args_addr{};      ///< indirect draws: the argument buffer
    u64 extra_addr{};     ///< copy records: the source address
    u32 vertex_sgpr{};    ///< indirect draws: user data registers that receive the base vertex / start instance
    u32 instance_sgpr{};
    u32 rt_info{};
    u32 flags{}; ///< RecordFlag bits: why this draw cannot run natively
    u32 reason{}; ///< Reason bits of the special pipeline flag (diagnostics, see Reason)
    /// Tables the user data points to (extended user data, descriptor tables): built in `address`, compared by
    /// content with what the register `reg` points to in the packet path's state.
    struct TableCheck {
        u32 reg;
        u32 kind;
        u32 dwords;
        u64 address;
        u32 entry_dwords; ///< size of one table entry (0 = compare the table as a whole)
        std::array<u64, 2> slot_mask; ///< entries the shader reads (bit per slot); the others hold stale data
        u32 hi_flags{};               ///< bits the register after the address carries besides it (buffer descriptor flags)
    };
    u32 check_count{};
    std::array<TableCheck, 8> checks{};
    /// NativeDraw v2: the descriptors put into the user data of the vertex and pixel stage (valid when `bindings_for` is this record's number)
    std::array<RecordBinding, MaxRecordBindings> bindings{};
    u32 binding_count{};
    bool bindings_overflow{};
    bool no_inputs{}; ///< F5: the shaders of a graphics draw list no inputs at all, so its empty binding list is complete
    u64 bindings_for{};
    u64 fill_destination{}; ///< a dispatch of the device's fill shader: the pattern fill it performs
    u32 fill_bytes{};
    u32 fill_dwords{};
    std::array<u32, 4> fill_pattern{};
    u64 copy_destination{}; ///< a dispatch of the device's buffer copy shader (CsCopyBufferDwords): what it copies
    u64 copy_source{};
    u32 copy_bytes{};
    std::array<u64, 2> desc_key{}; ///< draw records: what the specialization of the vertex / pixel stage compares in the descriptors it reads
    bool readback{}; ///< compute records: the image the dispatch writes is a staging resource, returned to guest memory
    u32 dst_usage{~0u}; ///< copy and counter read-back records: Usage of the destination resource (3 staging), ~0u unknown
    const VkbVulkan::FixedState* fixed{}; ///< draw records: the fixed-function state built from the engine's objects (null: from the registers)
    u32 unsupported_inputs{}; ///< input usage types the builder does not know
    u32 unsupported_mask{};   ///< those types, bit per type
    std::array<SynthReg, MaxSynthRegs> regs{};
    u32 grouped{}; ///< the first `grouped` registers are stored by register group; the rest (check pairs) always applies
    std::array<u16, NumRegisterGroups + 1> group_begin{};
    std::array<u64, NumRegisterGroups> group_sig{};
};

/// Why a record is flagged as a special pipeline (diagnostics only).
enum Reason : u32 {
    ReasonVsVariant = 1,        ///< vertex shader has a variant object at +0x420
    ReasonCtx4680 = 2,
    ReasonCtx4688 = 4,
    ReasonDispatchDraw = 8,     ///< ctx + 0x130c8 == 0x200
    ReasonIndirectView = 16,    ///< indirect draw without index buffer view / arguments
    ReasonIndexType = 32,       ///< index type of the context is not the usual one
    ReasonUnsupportedInput = 64,
    ReasonTableOverflow = 128,
    ReasonBadObject = 256,
    ReasonNoFetchObject = 512,
};

enum RecordFlag : u32 {
    NoVertexShader = 1,
    NoFetchObject = 2,
    OddRenderTarget = 4,
    SpecialPipeline = 8,
};

constexpr u32 RecordSlots = 16384;
std::unique_ptr<NativeRecord[]> records;
std::once_flag records_once;
std::atomic<u64> next_seq{1};
std::atomic<u64> consumed_seq{0};


void NoteConsumed(u64 seq) {
    u64 seen = consumed_seq.load(std::memory_order_relaxed);
    while (seq > seen && !consumed_seq.compare_exchange_weak(seen, seq, std::memory_order_relaxed)) {
    }
}

/// Takes the next record number. L5: a record number more than RecordSlots ahead of the newest one the command processor consumed reuses a slot whose record may still be needed.
NativeRecord& Slot(u64 seq);
void RecycleHookPlanImpl(void* plan) noexcept;
void NoteHookPlanImpl(u32 what) noexcept;

u64 TakeSeq() {
    const u64 seq = next_seq.fetch_add(1, std::memory_order_relaxed);
    Slot(seq).hook_plan_pending.store(0, std::memory_order_relaxed); // note 192
    if (void* left = Slot(seq).hook_plan.exchange(nullptr, std::memory_order_acq_rel); left != nullptr) [[unlikely]] {
        RecycleHookPlanImpl(left); // note 185: a plan the front never took (its tag was not executed)
        NoteHookPlanImpl(14);
    }
    const u64 consumed = consumed_seq.load(std::memory_order_relaxed);
    if (seq > consumed + RecordSlots && consumed != 0) [[unlikely]] {
        Core::Invariant::Hit(Core::Invariant::RecordOverwritten, seq, consumed, seq - consumed);
    }
    return seq;
}

bool RecordRingFull(u64 seq) {
    const u64 consumed = consumed_seq.load(std::memory_order_relaxed);
    return seq > consumed && seq - consumed > RecordSlots - 4096;
}

struct DeviceAddresses {
    u64 device{}; ///< JsDevice (global pointer in the eboot)
    u64 topology_table{};
    u64 depth_stencil_table{};
};

DeviceAddresses ResolveDevice() {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    DeviceAddresses d;
    if (base == 0) {
        return d;
    }
    const auto rt = [&](u64 ghidra) { return base + ghidra - 0x1000000; };
    d.device = Rd<u64>(rt(0x6b03558), 0);
    d.topology_table = rt(0x25e0810);
    d.depth_stencil_table = rt(0x25e07e0);
    return d;
}

/// Descriptor tables the user data of a record points to live as long as the record: each record slot owns an arena
/// (the slot is reused only after the record is consumed, and a consumer that finds the slot reused drops the record).
constexpr u32 TableArenaDwords = 4096;
constexpr u32 RecordSlotCount = RecordSlots;
std::unique_ptr<u32[]> table_arena;
std::once_flag table_arena_once;
thread_local u64 table_seq;
thread_local u32 table_used;
thread_local bool table_overflow;

NativeRecord& Slot(u64 seq);

constexpr u64 TableArenaBytes = static_cast<u64>(RecordSlotCount) * TableArenaDwords * sizeof(u32);
constexpr u64 ArenaWindowBase = 0x10000000000ull - TableArenaBytes - 0x10000;

u64 ArenaWindowAddress(const void* pointer) {
    return ArenaWindowBase + (reinterpret_cast<u64>(pointer) - reinterpret_cast<u64>(table_arena.get()));
}

thread_local std::array<u64, 2> synth_desc_key;

/// The descriptor fields a stage specialization compares (kind 1 buffer V#, 2 image T#, 3 sampler S#, 0 no object in the slot), without addresses and sizes:
/// a running key of the stage's descriptors in the order the record builder reads them.
thread_local NativeRegistry::DrawResources* v2_collect = nullptr; ///< the draw whose record is being built (native registry description)
/// The object the last descriptor helper (ResourceDescriptor, ConstBufferDescriptor, SamplerDescriptor) read, for the binding list of the description.
thread_local struct {
    u64 object, resource, id, view_id;
    u32 version; ///< note 164: the engine id's version when the object was read (shadow only)
} last_descriptor_object;

void SetLastDescriptorObject(u64 object, bool sampler = false) {
    last_descriptor_object = {};
    if (object == 0) {
        return;
    }
    u64 resource = object;
    u64 view_id = 0;
    if (!sampler) {
        const u32 tag = Rd<u32>(object, 0x18);
        if (tag >= 22 && tag <= 25) {
            resource = Obj(Rd<u64>(object, 0x30)); // a view: the resource it looks at
            view_id = Rd<u64>(object, 0x10);
        }
    }
    const u64 id = resource != 0 ? Rd<u64>(resource, 0x10) : 0;
    last_descriptor_object = {object, resource, id, view_id, Core::HookDiff::DiffShadow() ? Core::HookDiff::VersionOf(id) : 1u};
}

/// The record whose user data are being built (NativeDraw v2 bindings go into it).
thread_local struct NativeRecord* binding_record = nullptr;

/// N6.2: the engine id of the buffer behind `object` (a buffer or a view of one) goes into the record's geometry list, once.
void AddGeometryId(NativeRecord& record, u64 object) {
    SetLastDescriptorObject(object);
    const u64 id = last_descriptor_object.id;
    if (id == 0 || record.geometry_id_count >= MaxGeometryIds) {
        return;
    }
    for (u32 i = 0; i < record.geometry_id_count; ++i) {
        if (record.geometry_ids[i] == id) {
            return;
        }
    }
    record.geometry_ids[record.geometry_id_count++] = id;
}
/// Note 175 shadow: the buffer binding's address and size from the engine's objects, as CreateShaderResourceView (0x2493620) builds the view's V#, against the copied V#.
void TypedBufferShadow(u64 view, const u32* words, RecordBinding& binding) {
    using Core::HookDiff::NoteTypedBuffer;
    NoteTypedBuffer(0);
    const u32 tag = view != 0 ? Rd<u32>(view, 0x18) : 0;
    const u64 word_address = u64{words[0]} | (u64{words[1]} & 0xfff) << 32;
    const u32 word_stride = (words[1] >> 16) & 0x3fff;
    const u64 word_size = word_stride != 0 ? u64{words[2]} * word_stride : words[2];
    const auto compare = [&](u64 address, u64 size, u32 what) {
        if (size <= 0xffffffffull) {
            binding.typed_address = address; // note 176: the record carries them (the readers take them in TLG_TYPED_BUFFERS=2)
            binding.typed_size = static_cast<u32>(size);
            binding.typed_ok = 1;
        }
        const bool same = address == word_address && size == word_size;
        NoteTypedBuffer(same ? 1 : 2);
        if (!same) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 12) {
                LOG_WARNING(Core, "note 175 ({}): typed buffer {:#x}+{:#x} vs V# {:#x}+{:#x} (stride {} records {})", what == 0 ? "srv" : what == 1 ? "uav" : "constant buffer", address, size,
                            word_address, word_size, word_stride, words[2]);
            }
        }
    };
    if (view != 0 && !(tag >= 22 && tag <= 25) && Rd<u32>(view, 0x60) == words[0]) {
        // a constant buffer: the buffer resource itself, its V# at +0x60 (base and the whole width)
        compare(u64{Rd<u32>(view, 0x60)} | (u64{Rd<u32>(view, 0x64)} & 0xfff) << 32, Rd<u32>(view, 0x180), 2);
        return;
    }
    const u64 resource = tag >= 22 && tag <= 25 ? Obj(Rd<u64>(view, 0x30)) : 0;
    if (resource == 0) {
        NoteTypedBuffer(3);
        return;
    }
    const u32 dim = Rd<u32>(view, 0x44);
    const bool srv = Rd<u32>(view, 0x78) == words[0], uav = !srv && Rd<u32>(view, 0x74) == words[0];
    if ((dim != 1 && dim != 0xb) || !(srv || uav)) {
        NoteTypedBuffer(4);
        return;
    }
    const u64 base = u64{Rd<u32>(resource, 0x60)} | (u64{Rd<u32>(resource, 0x64)} & 0xfff) << 32;
    const u32 first = Rd<u32>(view, 0x48), count = Rd<u32>(view, 0x4c);
    const u32 width = Rd<u32>(resource, 0x180), misc = Rd<u32>(resource, 0x190), structure_stride = Rd<u32>(resource, 0x194);
    u64 address = 0, size = 0;
    bool ok = false;
    if ((misc & 0x40) != 0) { // structured: the structure stride
        const u32 elements = structure_stride != 0 ? width / structure_stride : 0;
        if (first < elements) {
            address = base + u64{first} * structure_stride;
            size = u64{std::min(count, elements - first)} * structure_stride;
            ok = true;
        }
    } else if ((misc & 0x20) != 0) { // raw (byte address): BUFFEREX with the raw flag (a UAV: BUFFER with its raw flag)
        if ((dim == 0xb || uav) && (Rd<u32>(view, 0x50) & 1) != 0 && first < width) {
            address = base + first;
            size = std::min(count, width - first);
            ok = true;
        }
    } else { // typed: the format's element size
        const VAddr image = image_base.load(std::memory_order_relaxed);
        const u32 format = Rd<u32>(image + 0x6b035a0 - 0x1000000, Rd<u32>(view, 0x40) * 4);
        const u32 bits = format & 0xff;
        u32 element = bits < 0x3d ? Rd<u32>(image + 0x25e0620 - 0x1000000, bits * 4) >> 3 : 0;
        if (element == 0) {
            element = structure_stride;
        }
        const u32 elements = element != 0 ? width / element : 0;
        if (first < elements) {
            address = base + u64{first} * element;
            size = u64{std::min(count, elements - first)} * element;
            ok = true;
        }
    }
    if (!ok) {
        NoteTypedBuffer(5);
        return;
    }
    compare(address, size, uav ? 1 : 0);
}

thread_local std::array<u64, MaxRecordBindings> t_bind_obj{}; // note 153 shadow: the object behind each binding of the record being built
thread_local std::array<u64, MaxRecordBindings> t_bind_id{};  // note 164 shadow: its engine id
thread_local std::array<u32, MaxRecordBindings> t_bind_ver{}; // note 164 shadow: that id's version when the object was read
void AddRecordBinding(u32 stage, u32 kind, u32 slot, u32 offset, const u32* words, u32 dwords, u32 table_sgpr = 0xff, u32 entry_dwords = 0, u32 table_base = 0) {
    if (binding_record == nullptr || (stage > 1 && stage != 5)) { // B2: the compute stage (5) names its resources too
        return;
    }
    auto& record = *binding_record;
    if (record.binding_count >= MaxRecordBindings) {
        record.bindings_overflow = true;
        return;
    }
    RecordBinding& binding = record.bindings[record.binding_count++];
    t_bind_obj[record.binding_count - 1] = last_descriptor_object.object;
    t_bind_id[record.binding_count - 1] = last_descriptor_object.id;
    t_bind_ver[record.binding_count - 1] = last_descriptor_object.version;
    binding = {};
    binding.stage = static_cast<u8>(stage);
    binding.kind = static_cast<u8>(kind);
    binding.offset = static_cast<u16>(offset);
    binding.slot = static_cast<u16>(slot);
    binding.dwords = static_cast<u16>(std::min<u32>(dwords, 8));
    binding.table_sgpr = static_cast<u8>(table_sgpr);
    binding.entry_dwords = static_cast<u8>(entry_dwords);
    binding.table_base = static_cast<u16>(table_base);
    binding.id = last_descriptor_object.id;
    binding.view_id = last_descriptor_object.view_id;
    if (kind == 1 && dwords >= 4 && Core::HookDiff::TypedBuffersMode() != 0) [[unlikely]] {
        TypedBufferShadow(last_descriptor_object.object, words, binding); // note 175
    }
    for (u32 i = 0; i < binding.dwords; ++i) {
        binding.words[i] = words[i];
    }
    if (kind == 3 && binding.dwords == 4 && Core::NativeImageDesc::Decides()) {
        // E2: the sampler of the binding is derived from the engine's sampler object (alive here); the words the engine built only verify
        u32 derived[4];
        if (Core::NativeImageDesc::DeriveSampler(last_descriptor_object.object, words, derived)) {
            std::memcpy(binding.words, derived, sizeof(derived));
        }
    }
}

/// Notes 153 and 154: two bindings say the same (every field the binder reads).
bool SameBinding(const RecordBinding& a, const RecordBinding& b) noexcept {
    if (a.stage != b.stage || a.kind != b.kind || a.offset != b.offset || a.slot != b.slot || a.dwords != b.dwords || a.table_sgpr != b.table_sgpr ||
        a.entry_dwords != b.entry_dwords || a.table_base != b.table_base || a.id != b.id || a.view_id != b.view_id) {
        return false;
    }
    for (u32 i = 0; i < a.dwords && i < 8; ++i) {
        if (a.words[i] != b.words[i]) {
            return false;
        }
    }
    return true;
}
thread_local std::array<RecordBinding, MaxRecordBindings> t_prev_bind{};
thread_local std::array<u64, MaxRecordBindings> t_prev_obj{};
thread_local std::array<u64, MaxRecordBindings> t_prev_id{};
thread_local std::array<u32, MaxRecordBindings> t_prev_ver{};
thread_local u32 t_prev_bind_count = 0;
thread_local bool t_prev_bind_valid = false;
/// Note 153 shadow: this draw record's binding list against the previous one built on this guest thread (by slot: the same object, and whether it gave the same binding).
template <typename R>
void HookDiffBindings(const R& rec) {
    const u32 n = std::min<u32>(rec.binding_count, MaxRecordBindings);
    u32 same_obj = 0, same_obj_same = 0, other_obj_same = 0, same_ver = 0, same_ver_other = 0;
    bool all_same = t_prev_bind_valid && n == t_prev_bind_count;
    for (u32 i = 0; i < n; ++i) {
        const bool have = t_prev_bind_valid && i < t_prev_bind_count;
        const bool same = have && SameBinding(rec.bindings[i], t_prev_bind[i]);
        all_same &= same;
        if (have && t_bind_obj[i] == t_prev_obj[i] && t_bind_obj[i] != 0 && rec.bindings[i].stage == t_prev_bind[i].stage && rec.bindings[i].kind == t_prev_bind[i].kind &&
            rec.bindings[i].offset == t_prev_bind[i].offset && rec.bindings[i].slot == t_prev_bind[i].slot) {
            ++same_obj;
            same_obj_same += same ? 1u : 0u;
            if (t_bind_id[i] != 0 && t_bind_id[i] == t_prev_id[i] && t_bind_ver[i] == t_prev_ver[i] && (t_bind_ver[i] & 1) == 0) {
                ++same_ver; // note 164: no Map of the id ran (or was running) between the two reads
                same_ver_other += same ? 0u : 1u;
                if (!same) {
                    const auto& a = rec.bindings[i];
                    const auto& b = t_prev_bind[i];
                    u32 field = 7;
                    if (a.dwords != b.dwords) {
                        field = 5;
                    } else if (a.id != b.id || a.view_id != b.view_id) {
                        field = 6;
                    } else if (a.table_base != b.table_base) {
                        field = 3;
                    } else if (a.table_sgpr != b.table_sgpr || a.entry_dwords != b.entry_dwords) {
                        field = 4;
                    } else {
                        for (u32 w = 0; w < a.dwords && w < 8; ++w) {
                            if (a.words[w] != b.words[w]) {
                                field = w < 2 ? 0u : w < 4 ? 1u : 2u;
                                break;
                            }
                        }
                    }
                    Core::HookDiff::NoteVersionDiffField(field, a.kind);
                }
            }
        } else if (same) {
            ++other_obj_same;
        }
    }
    Core::HookDiff::NoteBindings(n, t_prev_bind_valid && n == t_prev_bind_count, same_obj, same_obj_same, other_obj_same, all_same);
    Core::HookDiff::NoteBindingVersions(same_ver, same_ver_other);
    for (u32 i = 0; i < n; ++i) {
        t_prev_bind[i] = rec.bindings[i];
        t_prev_obj[i] = t_bind_obj[i];
        t_prev_id[i] = t_bind_id[i];
        t_prev_ver[i] = t_bind_ver[i];
    }
    t_prev_bind_count = n;
    t_prev_bind_valid = true;
}

/// Adds the descriptor just built to the draw's binding list (`offset` 0xffff: an entry of a table behind a pointer).
/// RecordBinding::entry_dwords value of the async context's entries: their `offset` is the engine's tagged offset (bit 15: a user data register, else a dword index into the staging table; bit 14 a flag)
constexpr u32 TaggedOffsets = 0xfe;
void NoteBinding(u32 stage, u32 kind, u32 slot, u32 offset, const u32* words, u32 dwords, u32 table_sgpr = 0xff, u32 entry_dwords = 0, u32 table_base = 0) {
    if (last_descriptor_object.object != 0 && (offset != 0xffff || table_sgpr != 0xff)) {
        AddRecordBinding(stage, kind, slot, offset, words, dwords, table_sgpr, entry_dwords, table_base);
    }
    if (v2_collect == nullptr || last_descriptor_object.object == 0) {
        return;
    }
    NativeRegistry::DrawResources::Binding binding{};
    binding.stage = static_cast<u8>(stage);
    binding.kind = static_cast<u8>(kind);
    binding.offset = static_cast<u16>(offset);
    binding.slot = static_cast<u16>(slot);
    binding.dwords = static_cast<u16>(std::min<u32>(dwords, 8));
    binding.object = last_descriptor_object.object;
    binding.resource = last_descriptor_object.resource;
    binding.id = last_descriptor_object.id;
    for (u32 i = 0; i < binding.dwords; ++i) {
        binding.words[i] = words[i];
    }
    v2_collect->AddBinding(binding);
}

void NoteDescriptor(u32 stage, u32 kind, const u32* d) {
    if (v2_collect != nullptr) {
        ++v2_collect->note_calls;
    }
    if (v2_collect != nullptr && d != nullptr) {
        // every descriptor the record builder emits is what a shader of the draw will see: the buffer range of a V#, the image start of a T#
        if (kind == 1) {
            const u64 stride = (d[1] >> 16) & 0x3fff;
            const u64 begin = u64{d[0]} | (u64{d[1] & 0xfff} << 32);
            const u64 bytes = stride != 0 ? stride * d[2] : d[2];
            if (begin > 0x1000000000ull && begin < 0x2000000000ull && bytes != 0 && bytes <= (1ull << 31)) {
                v2_collect->AddBuffer(begin, begin + bytes);
            }
        } else if (kind == 2) {
            const u64 start = (u64{d[0]} | (u64{d[1] & 0xff} << 32)) << 8;
            if (start > 0x1000000000ull && start < 0x2000000000ull) {
                v2_collect->AddImage(start);
            }
        }
    }
    if (stage > 1) {
        return;
    }
    u64 key = kind;
    const auto add = [&key](u64 value) { key = (key ^ value) * 0x100000001b3ull + (key >> 29); };
    switch (kind) {
    case 1:
        add(d[1] >> 16);
        add(d[3]);
        add(d[2] != 0);
        break;
    case 2:
        add((d[1] >> 20) & 0x3ff);
        add(d[3] & 0xfff);
        add(d[3] >> 28);
        add((d[0] | (d[1] & 0xff)) != 0);
        break;
    case 3:
        for (u32 i = 0; i < 4; ++i) {
            add(d[i]);
        }
        break;
    default:
        break;
    }
    synth_desc_key[stage] = (synth_desc_key[stage] ^ key) * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull;
}

void BeginTables(u64 seq) {
    Slot(seq).readback = false;
    Slot(seq).copy_bytes = 0;
    Slot(seq).fill_dwords = 0;
    table_seq = seq;
    table_used = 0;
    table_overflow = false;
    bad_object_seen = false;
}

u32* AllocTable(u32 dwords) {
    std::call_once(table_arena_once, [] {
        table_arena = std::make_unique_for_overwrite<u32[]>(static_cast<size_t>(RecordSlotCount) * TableArenaDwords);
    });
    const u32 size = (dwords + 3) & ~3u;
    if (table_used + size > TableArenaDwords) {
        // does not fit: the record is marked unsupported and its tables go to a scratch buffer nobody reads
        table_overflow = true;
        thread_local std::vector<u32> spill;
        spill.assign(size, 0);
        return spill.data();
    }
    u32* table = table_arena.get() + (table_seq % RecordSlotCount) * TableArenaDwords + table_used;
    table_used += size;
    return table;
}

thread_local bool generator_issuing = false;
std::atomic<u64> tag_phase_ticks[5];
std::atomic<u64> tag_phase_calls;
bool TagCensus() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GEN_CENSUS");
        return e != nullptr && *e != 0 && *e != '0';
    }();
    return on;
}
u64 TagNow() {
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return static_cast<u64>(value.QuadPart);
}
std::atomic<u64> um_ticks[4]; ///< census: ticks in the slot scan, ticks filling the tables, tables built, slots filled
u64 UserDataClock() {
    return generator_issuing && TagCensus() ? TagNow() : 0;
}

// Descriptors of the objects bound in the context's tables (api stage 0 = vertex, 1 = pixel).
/// Writes up to `max_dwords` of the descriptor of shader resource slot `slot`; returns the descriptor size in dwords.
u32 ResourceDescriptor(u64 ctx, u32 stage, u32 slot, u32* out, u32 max_dwords) {
    const u64 view = Obj(Rd<u64>(ctx, Ctx::ShaderResourceTable(stage) + slot * 8));
    u32 size = 0;
    if (view) {
        const u32 kind = Rd<u32>(view, 0x44);
        const bool buffer = kind == 1 || kind == 0xb;
        size = buffer ? 4 : 8;
        const u64 src = view + (buffer ? 0x78 : 0x58);
        for (u32 i = 0; i < size && i < max_dwords; ++i) {
            out[i] = Rd<u32>(src, i * 4);
        }
        NoteDescriptor(stage, buffer ? 1 : 2, out);
        SetLastDescriptorObject(view);
    } else {
        NoteDescriptor(stage, 0, nullptr);
        SetLastDescriptorObject(0);
    }
    for (u32 i = size; i < max_dwords; ++i) {
        out[i] = 0;
    }
    return size;
}

/// Unordered access view `slot` of the compute stage (V# for buffers, T# for textures).
u32 UavDescriptor(u64 ctx, u32 slot, u32* out, u32 max_dwords) {
    const u64 view = slot < 8 ? Rd<u64>(ctx, 0x2098 + slot * 8) : 0;
    u32 size = 0;
    if (view) {
        const bool buffer = Rd<u32>(view, 0x44) == 1;
        size = buffer ? 4 : 8;
        const u64 src = view + (buffer ? 0x74 : 0x54);
        for (u32 i = 0; i < size && i < max_dwords; ++i) {
            out[i] = Rd<u32>(src, i * 4);
        }
        NoteDescriptor(5, buffer ? 1 : 2, out);
        SetLastDescriptorObject(view);
    } else {
        SetLastDescriptorObject(0);
    }
    for (u32 i = size; i < max_dwords; ++i) {
        out[i] = 0;
    }
    return size;
}

void ConstBufferDescriptor(u64 ctx, u32 stage, u32 slot, u32* out) {
    const u64 buffer = Obj(Rd<u64>(ctx, Ctx::ConstantBufferTable(stage) + slot * 8));
    for (u32 i = 0; i < 4; ++i) {
        out[i] = buffer ? Rd<u32>(buffer, 0x60 + i * 4) : 0;
    }
    NoteDescriptor(stage, buffer ? 1 : 0, out);
    SetLastDescriptorObject(buffer);
}

void SamplerDescriptor(u64 ctx, u32 stage, u32 slot, u32* out) {
    const u64 sampler = Obj(Rd<u64>(ctx, Ctx::SamplerTable(stage) + slot * 8));
    for (u32 i = 0; i < 4; ++i) {
        out[i] = sampler ? Rd<u32>(sampler, 0x64 + i * 4) : 0;
    }
    NoteDescriptor(stage, sampler ? 3 : 0, out);
    SetLastDescriptorObject(sampler, true);
}

/// Which dwords of the tables behind user data pointers a shader reads: the scalar loads (`s_load_*`) from the SGPR
/// pair that holds the pointer. The constant update engine writes only these entries of a table.
struct ShaderLoads {
    std::array<std::bitset<256>, 16> loaded; ///< per SGPR (first of the pair): dword offsets read with immediate offsets
    std::bitset<16> dynamic;                 ///< loads with an SGPR offset: anything may be read
};

std::mutex shader_loads_mutex;
std::unordered_map<u64, std::unique_ptr<ShaderLoads>> shader_loads_cache;

const ShaderLoads& ScanShaderLoads(u64 gnm) {
    std::scoped_lock lk{shader_loads_mutex};
    auto& entry = shader_loads_cache[gnm];
    if (entry) {
        return *entry;
    }
    entry = std::make_unique<ShaderLoads>();
    ShaderLoads& loads = *entry;
    const u64 code = static_cast<u64>(Rd<u32>(gnm + 8, 0)) << 8;
    constexpr u32 SignatureWord = 0x5362724f; // "OrbS" of the "OrbShdr" footer after the last instruction
    for (u32 pc = 0; pc < 0x8000;) {
        const u32 w = Rd<u32>(code, pc * 4);
        if (w == SignatureWord) {
            break;
        }
        u32 size = 1;
        if ((w >> 23) == 0x17F || (w >> 23) == 0x17E || (w >> 23) == 0x17D) { // SOPP, SOPC, SOP1
            const bool literal = (w & 0xff) == 255 || ((w >> 23) == 0x17E && ((w >> 8) & 0xff) == 255);
            size += literal;
        } else if ((w >> 28) == 0xB) { // SOPK
        } else if ((w >> 30) == 2) {   // SOP2
            size += (w & 0xff) == 255 || ((w >> 8) & 0xff) == 255;
        } else if ((w >> 27) == 0x18) { // SMRD
            const u32 opcode = (w >> 22) & 0x1f;
            if (opcode <= 4) {
                const u32 sgpr = ((w >> 9) & 0x3f) * 2;
                // an x16 load reads a texture descriptor with its fmask words: only the first 8 dwords are the slot
                const u32 dwords = opcode == 4 ? 8u : 1u << opcode;
                if ((w >> 8) & 1) {
                    for (u32 k = 0; k < dwords && sgpr < 16; ++k) {
                        if ((w & 0xff) + k < 256) {
                            loads.loaded[sgpr].set((w & 0xff) + k);
                        }
                    }
                } else if (sgpr < 16) {
                    loads.dynamic.set(sgpr);
                }
            }
        } else if ((w >> 25) == 0x3F || (w >> 25) == 0x3E) { // VOP1, VOPC
            size += (w & 0x1ff) == 255;
        } else if ((w >> 31) == 0) { // VOP2
            const u32 opcode = (w >> 25) & 0x3f;
            size += (w & 0x1ff) == 255 || opcode == 32 || opcode == 33;
        } else {
            const u32 prefix = w >> 26;
            if (prefix == 0x34 || prefix == 0x36 || prefix == 0x37 || prefix == 0x38 || prefix == 0x3A ||
                prefix == 0x3C || prefix == 0x3E) { // VOP3, DS, FLAT, MUBUF, MTBUF, MIMG, EXP
                size = 2;
            }
        }
        pc += size;
    }
    return loads;
}

/// Slots of a table the game's constant update engine fills for this shader: the engine's own masks in the shader's
/// stage block (shader resources 128 bits at +0xc0/+0xc8, constant buffers +0xb0, samplers +0xb4, RW resources +0xd0).
/// The other slots hold whatever the packet memory had before.
std::array<u64, 2> EngineUsedSlots(u64 block, u32 type) {
    switch (type) {
    case 19:
        return {Rd<u64>(block, 0xc0), Rd<u64>(block, 0xc8)};
    case 22:
        return {Rd<u32>(block, 0xb0) & 0xffffu, 0};
    case 21:
        return {Rd<u32>(block, 0xb4) & 0xffffu, 0};
    default:
        return {Rd<u32>(block, 0xd0) & 0xffu, 0};
    }
}

/// Entries of a table (`entry_dwords` per slot) the shader reads through the pointer in SGPR `sgpr`.
std::array<u64, 2> UsedSlots(const ShaderLoads& loads, u32 sgpr, u32 entry_dwords, u32 slots) {
    std::array<u64, 2> mask{};
    const bool unknown = loads.dynamic.test(sgpr) || loads.loaded[sgpr].none();
    for (u32 s = 0; s < slots && s < 128; ++s) {
        bool used = unknown;
        for (u32 k = 0; k < entry_dwords && !used; ++k) {
            const u32 dword = s * entry_dwords + k;
            used = dword < 256 && loads.loaded[sgpr].test(dword);
        }
        if (used) {
            mask[s >> 6] |= u64(1) << (s & 63);
        }
    }
    return mask;
}

thread_local u32 synth_flags;
thread_local u32 synth_reason;
thread_local u32 inline_instances; ///< instance count the game set before an inlined draw (0 = the draw functions' reset to 1)
thread_local std::array<u32, 8> synth_cb_extent;
thread_local u32 synth_cb_extent_mask;
thread_local u32 synth_db_extent;
thread_local u64 synth_fetch_address;
thread_local u64 synth_vs_gnm;
thread_local u32 synth_rt_info; ///< count | view mask << 8 | empty block mask << 16
thread_local u64 dbg_vs;
thread_local u64 dbg_fetch;

u32 Synthesize(u64 ctx, SynthReg* out, u64* vs_gnm_out, u64* ps_gnm_out);

// ---- note 183: the typed plans' pipelines by (stage key, fixed state), published by the front, read by the hook
std::array<std::atomic<u64>, 65536> g_plan_key{};
std::array<std::atomic<u64>, 65536> g_plan_pipeline{};
std::array<std::atomic<u64>, 16> g_hook_plan_counts{};

u32 HookPlanModeImpl() noexcept {
    static const u32 mode = [] {
        const char* e = std::getenv("TLG_HOOK_PLAN");
        if (e == nullptr || e[0] == 0) {
            return 0u; // note 193: default 0 again since 2026-11-12 (R7: the hook's planning costs the game's thread ~2 ms, the front has room); =1 shadow, =2 the hook plans (note 185)
        }
        return e[0] == '1' || e[0] == '2' ? static_cast<u32>(e[0] - '0') : 0u;
    }();
    return mode;
}

std::atomic<HookPlanner> g_hook_planner{nullptr};
std::atomic<HookPlanRecycler> g_hook_recycler{nullptr};

u64 PlanKey(u64 stage_key, u64 fixed) noexcept {
    const u64 k = (stage_key ^ (fixed * 0x9E3779B97F4A7C15ull)) * 0xC2B2AE3D27D4EB4Full;
    return k != 0 ? k : 1;
}

u64 LookupHookPlan(u64 key) noexcept {
    const u64 h = key >> 48;
    for (u64 i = 0; i < 32; ++i) {
        const u64 at = (h + i) & 65535;
        const u64 cur = g_plan_key[at].load(std::memory_order_acquire);
        if (cur == 0) {
            return 0;
        }
        if (cur == key) {
            return g_plan_pipeline[at].load(std::memory_order_acquire);
        }
    }
    return 0;
}

void NoteHookPlanImpl(u32 what) noexcept {
    if (what < g_hook_plan_counts.size()) {
        g_hook_plan_counts[what].fetch_add(1, std::memory_order_relaxed);
    }
}

void RecycleHookPlanImpl(void* plan) noexcept {
    if (plan == nullptr) {
        return;
    }
    if (const auto recycler = g_hook_recycler.load(std::memory_order_acquire); recycler != nullptr) {
        recycler(plan);
    }
}

// ---- note 179: covered shader objects (published by the planner, read by the hook)
std::array<std::atomic<u64>, 8192> g_covered_id{};
std::array<std::atomic<u64>, 8192> g_covered_gnm{};
std::array<std::atomic<u64>, 6> g_skip_counts{};

u32 SkipUserDataModeImpl() noexcept {
    static const u32 mode = [] {
        const char* e = std::getenv("TLG_SKIP_USER_DATA");
        if (e == nullptr || e[0] == 0) {
            return 2u; // note 180: default 2 since 2026-11-12 (owner play p10play); LEGACY(skip_user_data): =0 the hook writes every stage's descriptor user data, =1 shadow
        }
        return e[0] == '1' || e[0] == '2' ? static_cast<u32>(e[0] - '0') : 0u;
    }();
    return mode;
}

void NoteSkipUserDataImpl(u32 what) noexcept {
    if (what < g_skip_counts.size()) {
        g_skip_counts[what].fetch_add(1, std::memory_order_relaxed);
    }
}

std::array<u64, 6> SkipUserDataCountsImpl() noexcept {
    std::array<u64, 6> out{};
    for (u32 i = 0; i < out.size(); ++i) {
        out[i] = g_skip_counts[i].load(std::memory_order_relaxed);
    }
    return out;
}

void NoteCoveredShaderImpl(u64 id, u64 gnm) noexcept {
    if (id == 0 || gnm == 0) {
        return;
    }
    const u64 h = (id * 0x9E3779B97F4A7C15ull) >> 51;
    for (u64 i = 0; i < 32; ++i) {
        const u64 at = (h + i) & 8191;
        u64 cur = g_covered_id[at].load(std::memory_order_acquire);
        if (cur == id) {
            return;
        }
        if (cur == 0) {
            g_covered_gnm[at].store(gnm, std::memory_order_relaxed);
            if (g_covered_id[at].compare_exchange_strong(cur, id, std::memory_order_acq_rel)) {
                NoteSkipUserDataImpl(0);
                return;
            }
            if (cur == id) {
                return;
            }
        }
    }
}

/// 0 not covered, 1 covered, 2 the id is covered with another Gnm block (refused)
u32 CoveredShader(u64 id, u64 gnm) noexcept {
    if (id == 0 || gnm == 0) {
        return 0;
    }
    const u64 h = (id * 0x9E3779B97F4A7C15ull) >> 51;
    for (u64 i = 0; i < 32; ++i) {
        const u64 at = (h + i) & 8191;
        const u64 cur = g_covered_id[at].load(std::memory_order_acquire);
        if (cur == 0) {
            return 0;
        }
        if (cur == id) {
            return g_covered_gnm[at].load(std::memory_order_relaxed) == gnm ? 1u : 2u;
        }
    }
    return 0;
}

/// User data of one stage (SGPR values the constant update engine would have written): descriptors of the bound
/// objects copied by the shader's input usage table. `sgpr_base` = index of the stage's first user data register.
void SynthesizeUserData(u64 ctx, u32 stage, u64 shader_block, u64 gnm, u64 inputs_offset, u32 sgpr_base, SynthReg* out,
                        u32& n, NativeRecord& record, bool skip = false) {
    if (!gnm) {
        return;
    }
    const u32 count = Rd<u8>(gnm, 3);
    std::array<u32, 16> sgpr{};
    std::array<bool, 16> sgpr_set{};
    std::array<u32, 128> eud{};
    u32 eud_dwords = 0;
    struct PendingPtr {
        u32 sgpr;
        u32 kind;
        u32* table;
        u32 dwords;
        u32 entry;
        std::array<u64, 2> mask;
    };
    std::array<PendingPtr, 8> pending{};
    u32 pending_count = 0;
    bool have_eud_ptr = false;
    u32 eud_ptr_sgpr = 0;
    // note 179: `skip` drops the descriptor words that would go into the SGPRs (the extended user data keeps them: rare, and its table holds other values too)
    const auto put = [&](u32 start, const u32* words, u32 size, bool descriptor = false) {
        for (u32 i = 0; i < size; ++i) {
            const u32 reg = start + i;
            if (reg < 16 && descriptor && skip) {
                continue;
            }
            if (reg < 16) {
                sgpr[reg] = words[i];
                sgpr_set[reg] = true;
            } else if (reg - 16 < eud.size()) {
                eud[reg - 16] = words[i];
                eud_dwords = std::max(eud_dwords, reg - 16 + 1);
            }
        }
    };
    for (u32 i = 0; i < count && i < 40; ++i) {
        const u64 e = gnm + inputs_offset + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot = Rd<u8>(e, 1);
        const u32 start = Rd<u8>(e, 2);
        const u32 flags = Rd<u8>(e, 3);
        std::array<u32, 8> words{};
        switch (type) {
        case 0: { // immediate resource (V# of 4 dwords or T# of 8)
            const u32 size = (flags & 1) ? 8 : 4;
            const u32 got = ResourceDescriptor(ctx, stage, slot, words.data(), size);
            put(start, words.data(), size, true);
            NoteBinding(stage, got == 8 ? 2 : 1, slot, start, words.data(), size);
            break;
        }
        case 1: // immediate sampler
            SamplerDescriptor(ctx, stage, slot, words.data());
            put(start, words.data(), 4, true);
            NoteBinding(stage, 3, slot, start, words.data(), 4);
            break;
        case 2: // immediate constant buffer
            ConstBufferDescriptor(ctx, stage, slot, words.data());
            put(start, words.data(), 4, true);
            NoteBinding(stage, 1, slot, start, words.data(), 4);
            break;
        case 18: // pointer to the fetch shader
            words[0] = static_cast<u32>(synth_fetch_address);
            words[1] = static_cast<u32>(synth_fetch_address >> 32);
            put(start, words.data(), 2);
            if (synth_fetch_address == 0) {
                ++record.unsupported_inputs;
            }
            break;
        case 4: { // immediate RW resource (compute)
            const u32 size = (flags & 1) ? 8 : 4;
            const u32 got = UavDescriptor(ctx, slot, words.data(), size);
            put(start, words.data(), size, true);
            NoteBinding(stage, got == 8 ? 2 : 1, slot, start, words.data(), size);
            break;
        }
        case 26: { // pointer to the global internal resource table (CUE field)
            const u64 table = Rd<u64>(ctx, 0x12f30);
            words[0] = static_cast<u32>(table);
            words[1] = static_cast<u32>(table >> 32);
            put(start, words.data(), 2);
            break;
        }
        case 23: { // pointer to the vertex buffer table: one V# per element of the input layout
            const u64 layout = stage == 0 ? Rd<u64>(ctx, Ctx::InputLayout) : 0;
            const u32 elements = layout ? Rd<u32>(layout, Layout::ElementCount) : 0;
            if (layout == 0 || elements == 0 || elements > 32 || pending_count >= pending.size() || start >= 15) {
                ++record.unsupported_inputs;
                record.unsupported_mask |= 1u << 23;
                break;
            }
            const VAddr image = image_base.load(std::memory_order_relaxed);
            const u64 format_table = image + 0x6b035a0 - 0x1000000;
            const u64 empty_descriptor = image + 0x25380a0 - 0x1000000;
            u32* table = AllocTable(elements * 4);
            for (u32 e = 0; e < elements; ++e) {
                const u64 element = layout + Layout::Elements + e * Layout::ElementStride;
                const u32 vertex_slot = Rd<u32>(element, 8);
                const u64 buffer = Rd<u64>(ctx, Ctx::VertexBufferSlots + vertex_slot * 8);
                u32* v = table + e * 4;
                if (binding_record != nullptr && buffer != 0 && vertex_slot < 32) {
                    AddGeometryId(*binding_record, buffer);
                }
                if (buffer == 0 || vertex_slot >= 32) {
                    for (u32 k = 0; k < 4; ++k) {
                        v[k] = Rd<u32>(empty_descriptor, k * 4);
                    }
                    NoteDescriptor(0, 0, nullptr);
                    continue;
                }
                const u32 stride = Rd<u32>(ctx, Ctx::VertexStrides + vertex_slot * 4);
                const u64 address = u64(Rd<u32>(ctx, Ctx::VertexOffsets + vertex_slot * 4)) + Rd<u32>(element, 12) +
                                    Rd<u64>(buffer, 0x30);
                const u32 format = Rd<u32>(format_table, Rd<u32>(element, 4) * 4);
                u32 extra = 0;
                if ((format & 0x800) < 0x800 && ((format & 0xff) - 1) < 0xe) {
                    const u32 shifted = (format & 0xf) << 15;
                    if ((format & 0xf00) == 0x700) {
                        extra = shifted;
                    }
                    if ((format & 0xfe) != 6) {
                        extra = shifted;
                    }
                }
                v[0] = static_cast<u32>(address);
                v[1] = (stride & 0x3fff) << 16 | static_cast<u32>(address >> 32) & 0xfff;
                v[2] = stride != 0 ? Rd<u32>(buffer, 0x180) / stride : 0;
                v[3] = (format >> 12 & 0xfff) | extra | (format & 0x700) << 4 | 0x20000000;
                NoteDescriptor(0, 1, v);
            }
            const u64 address = reinterpret_cast<u64>(table);
            sgpr[start] = static_cast<u32>(address);
            sgpr[start + 1] = static_cast<u32>(address >> 32);
            sgpr_set[start] = sgpr_set[start + 1] = false;
            pending[pending_count++] = {sgpr_base + start, type, table, elements * 4, 4, {~0ull, ~0ull}};
            break;
        }
        case 27: // pointer to the extended user data
            have_eud_ptr = true;
            eud_ptr_sgpr = start;
            break;
        case 19:   // pointer to the resource table (32 bytes per slot)
        case 25:   // pointer to the RW resource table (compute, 32 bytes per slot)
        case 21:   // pointer to the sampler table (16 bytes per slot)
        case 22: { // pointer to the constant buffer table (16 bytes per slot)
            if (skip) {
                // note 179: the slots the shader reads go into the record's list; no table, no pointer (the front rebuilds them for a path that needs the user data)
                const auto used = EngineUsedSlots(shader_block, type);
                const u32 limit = type == 19 ? 128u : type == 25 ? 8u : 16u;
                std::array<u32, 8> tmp{};
                for (u32 s = 0; s < limit; ++s) {
                    if (((used[s >> 6] >> (s & 63)) & 1) == 0) {
                        continue;
                    }
                    if (type == 19) {
                        const u32 got = ResourceDescriptor(ctx, stage, s, tmp.data(), 8);
                        NoteBinding(stage, got == 8 ? 2 : 1, s, 0xffff, tmp.data(), got, start, 8);
                    } else if (type == 25) {
                        const u32 got = UavDescriptor(ctx, s, tmp.data(), 8);
                        NoteBinding(stage, got == 8 ? 2 : 1, s, 0xffff, tmp.data(), got, start, 8);
                    } else if (type == 22) {
                        ConstBufferDescriptor(ctx, stage, s, tmp.data());
                        NoteBinding(stage, 1, s, 0xffff, tmp.data(), 4, start, 4);
                    } else {
                        SamplerDescriptor(ctx, stage, s, tmp.data());
                        NoteBinding(stage, 3, s, 0xffff, tmp.data(), 4, start, 4);
                    }
                }
                break;
            }
            if (pending_count >= pending.size()) {
                ++record.unsupported_inputs;
                break;
            }
            u32 slots = 0;
            const u64 um_t0 = UserDataClock();
            for (u32 s = 0; s < (type == 19 ? 128u : type == 25 ? 8u : 16u); ++s) {
                const u64 obj = type == 19 ? Obj(Rd<u64>(ctx, Ctx::ShaderResourceTable(stage) + s * 8))
                                : type == 25 ? Obj(Rd<u64>(ctx, 0x2098 + s * 8))
                                : type == 22 ? Obj(Rd<u64>(ctx, Ctx::ConstantBufferTable(stage) + s * 8))
                                             : Obj(Rd<u64>(ctx, Ctx::SamplerTable(stage) + s * 8));
                if (obj) {
                    slots = s + 1;
                }
            }
            slots = std::max(slots, 1u);
            const u64 um_t1 = UserDataClock();
            const u32 entry = type == 19 || type == 25 ? 8 : 4;
            u32* table = AllocTable(slots * entry);
            // N6.1: only the entries the shader reads go into the record's list (the table holds up to 128 slots); an entry the mask misses is not found by a binder, which then keeps the flat user data
            const auto used_slots = EngineUsedSlots(shader_block, type);
            for (u32 s = 0; s < slots; ++s) {
                const u32 in_record = (s < 128 && ((used_slots[s >> 6] >> (s & 63)) & 1) != 0) ? start : 0xffu;
                if (type == 19) {
                    const u32 got = ResourceDescriptor(ctx, stage, s, table + s * 8, 8);
                    NoteBinding(stage, got == 8 ? 2 : 1, s, 0xffff, table + s * 8, got, in_record, 8);
                } else if (type == 25) {
                    const u32 got = UavDescriptor(ctx, s, table + s * 8, 8);
                    NoteBinding(stage, got == 8 ? 2 : 1, s, 0xffff, table + s * 8, got, in_record, 8);
                } else if (type == 22) {
                    ConstBufferDescriptor(ctx, stage, s, table + s * 4);
                    NoteBinding(stage, 1, s, 0xffff, table + s * 4, 4, in_record, 4);
                } else {
                    SamplerDescriptor(ctx, stage, s, table + s * 4);
                    NoteBinding(stage, 3, s, 0xffff, table + s * 4, 4, in_record, 4);
                }
            }
            const u64 um_t2 = UserDataClock();
            if (um_t0 != 0) {
                um_ticks[0].fetch_add(um_t1 - um_t0, std::memory_order_relaxed);
                um_ticks[1].fetch_add(um_t2 - um_t1, std::memory_order_relaxed);
                um_ticks[2].fetch_add(1, std::memory_order_relaxed);
                um_ticks[3].fetch_add(slots, std::memory_order_relaxed);
            }
            const u64 address = reinterpret_cast<u64>(table);
            if (start < 15) {
                sgpr[start] = static_cast<u32>(address);
                sgpr[start + 1] = static_cast<u32>(address >> 32);
                sgpr_set[start] = sgpr_set[start + 1] = false; // compared by content, not by value
                pending[pending_count++] = {sgpr_base + start, type, table, slots * entry, entry,
                                            EngineUsedSlots(shader_block, type)};
            }
            break;
        }
        default:
            ++record.unsupported_inputs;
            record.unsupported_mask |= 1u << (type & 31);
            break;
        }
    }
    if (have_eud_ptr && eud_ptr_sgpr < 15) {
        u32* table = AllocTable(std::max(eud_dwords, 1u));
        for (u32 i = 0; i < eud_dwords; ++i) {
            table[i] = eud[i];
        }
        pending[pending_count++] = {sgpr_base + eud_ptr_sgpr, 27, table, eud_dwords, 0, {}};
    }
    for (u32 r = 0; r < 16; ++r) {
        if (sgpr_set[r]) {
            out[n++] = {sgpr_base + r, sgpr[r]};
        }
    }
    for (u32 p = 0; p < pending_count && record.check_count < record.checks.size(); ++p) {
        record.checks[record.check_count++] = {pending[p].sgpr,
                                               pending[p].kind,
                                               pending[p].dwords,
                                               reinterpret_cast<u64>(pending[p].table),
                                               pending[p].entry,
                                               pending[p].mask};
    }
}

/// V3a (see UserLayout in native_draw.h): the user data the usage table describes, placed as SynthesizeUserData places it (registers, tables behind pointers, the extended user data),
/// with the engine objects' own descriptor words, or with a tag per slot. Compile time only.
void BuildUserLayoutImpl(u64 ctx, u32 stage, u64 shader, u32 inputs_offset, bool tags, UserLayout& out) {
    out = {};
    const u64 gnm = shader ? Rd<u64>(shader, 0x120) : 0;
    if (gnm == 0) {
        return;
    }
    const u64 shader_block = shader + 0x30;
    if (Rd<u8>(shader_block, 0xd6) != 0) {
        // api-contract.md K3 census: a shader with the user SRT flag (block + 0xd6, size in words + 0xd8). PrepareDraw (02488580) then skips its slot tables and hands
        // the CUE (setUserSrtBuffer 024a0a10) the context's SRT words (pixel ctx + 0x13040, vertex + 0x13068: the 0x90-byte table pointer 01c7f020 writes); this
        // builder does not place them. Logged once per shader (bounded) to learn whether the game has any.
        static std::mutex srt_mutex;
        static std::unordered_set<u64> srt_seen;
        std::scoped_lock lock{srt_mutex};
        if (srt_seen.size() < 32 && srt_seen.insert(shader).second) {
            std::string text = fmt::format("K3 SRT shader: stage {} shader {:#x} id {} srt words {} usage:", stage, shader, Rd<u64>(shader, 0x10), Rd<u32>(shader_block, 0xd8));
            for (u32 k = 0; k < Rd<u8>(gnm, 3) && k < 40; ++k) {
                const u64 e = gnm + inputs_offset + k * 4;
                text += fmt::format(" <{} s{} r{} f{}>", Rd<u8>(e, 0), Rd<u8>(e, 1), Rd<u8>(e, 2), Rd<u8>(e, 3));
            }
            TLG_LOG(CP, Warn, "{} ({} SRT shaders so far)", text, srt_seen.size());
        }
    }
    std::array<u32, 128> eud{};
    u32 eud_dwords = 0;
    s32 eud_ptr = -1;
    const auto tag = [](u32 kind, u32 slot, u32* words, u32 size) {
        for (u32 i = 0; i < size; ++i) {
            words[i] = 0x5a000000u | kind << 20 | slot << 8 | (t_number_the_tags ? i : 0u);
        }
    };
    const auto put = [&](u32 start, const u32* words, u32 size) {
        for (u32 i = 0; i < size; ++i) {
            const u32 reg = start + i;
            if (reg < 16) {
                out.sgpr[reg] = words[i];
            } else if (reg - 16 < eud.size()) {
                eud[reg - 16] = words[i];
                eud_dwords = std::max(eud_dwords, reg - 16 + 1);
            }
        }
    };
    const auto put_pointer = [&](u32 start, const u32* table) {
        const u64 address = reinterpret_cast<u64>(table);
        const u32 words[2] = {static_cast<u32>(address), static_cast<u32>(address >> 32)};
        put(start, words, 2);
    };
    const u32 count = Rd<u8>(gnm, 3);
    for (u32 i = 0; i < count && i < 40; ++i) {
        const u64 e = gnm + inputs_offset + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot = Rd<u8>(e, 1);
        const u32 start = Rd<u8>(e, 2);
        const u32 flags = Rd<u8>(e, 3);
        std::array<u32, 8> words{};
        switch (type) {
        case 0: {
            const u32 size = (flags & 1) ? 8 : 4;
            tags ? tag(1, slot, words.data(), size) : (void)ResourceDescriptor(ctx, stage, slot, words.data(), size);
            put(start, words.data(), size);
            break;
        }
        case 1:
            tags ? tag(2, slot, words.data(), 4) : SamplerDescriptor(ctx, stage, slot, words.data());
            put(start, words.data(), 4);
            break;
        case 2:
            tags ? tag(3, slot, words.data(), 4) : ConstBufferDescriptor(ctx, stage, slot, words.data());
            put(start, words.data(), 4);
            break;
        case 4: {
            const u32 size = (flags & 1) ? 8 : 4;
            tags ? tag(4, slot, words.data(), size) : (void)UavDescriptor(ctx, slot, words.data(), size);
            put(start, words.data(), size);
            break;
        }
        case 27:
            eud_ptr = static_cast<s32>(start);
            break;
        case 18: { // the fetch shader (its code, never tagged: the translator reads it)
            const u64 vs = Rd<u64>(ctx, Ctx::VertexShader);
            const u64 fetch = stage == 0 && vs != 0 ? FetchObjectOf(ctx, vs) : 0;
            const u64 address = fetch != 0 ? Rd<u64>(fetch, 0x30) : 0;
            if (address == 0) {
                out.unsupported_types |= 1u << 18;
                break;
            }
            const u32 pointer_words[2] = {static_cast<u32>(address), static_cast<u32>(address >> 32)};
            put(start, pointer_words, 2);
            break;
        }
        case 26: { // the engine's global internal resource table (no shader of the game uses it, note 8)
            const u64 table = Rd<u64>(ctx, 0x12f30);
            const u32 pointer_words[2] = {static_cast<u32>(table), static_cast<u32>(table >> 32)};
            put(start, pointer_words, 2);
            break;
        }
        case 23: { // the vertex buffer table: one V# per element of the input layout (as the engine builds it), or a tag per element
            const u64 layout = stage == 0 ? Rd<u64>(ctx, Ctx::InputLayout) : 0;
            const u32 elements = layout ? Rd<u32>(layout, Layout::ElementCount) : 0;
            if (layout == 0 || elements == 0 || elements > 32) {
                out.unsupported_types |= 1u << 23;
                break;
            }
            auto& table = *out.tables.emplace_back(std::make_unique<std::vector<u32>>(elements * 4, 0u));
            const VAddr image = image_base.load(std::memory_order_relaxed);
            const u64 format_table = image + 0x6b035a0 - 0x1000000;
            const u64 empty_descriptor = image + 0x25380a0 - 0x1000000;
            for (u32 el = 0; el < elements; ++el) {
                u32* v = table.data() + el * 4;
                if (tags) {
                    tag(5, el, v, 4);
                    continue;
                }
                const u64 element = layout + Layout::Elements + el * Layout::ElementStride;
                const u32 vertex_slot = Rd<u32>(element, 8);
                const u64 buffer = vertex_slot < 32 ? Rd<u64>(ctx, Ctx::VertexBufferSlots + vertex_slot * 8) : 0;
                if (buffer == 0) {
                    for (u32 k = 0; k < 4; ++k) {
                        v[k] = Rd<u32>(empty_descriptor, k * 4);
                    }
                    continue;
                }
                const u32 stride = Rd<u32>(ctx, Ctx::VertexStrides + vertex_slot * 4);
                const u64 address = u64(Rd<u32>(ctx, Ctx::VertexOffsets + vertex_slot * 4)) + Rd<u32>(element, 12) + Rd<u64>(buffer, 0x30);
                const u32 format = Rd<u32>(format_table, Rd<u32>(element, 4) * 4);
                u32 extra = 0;
                if ((format & 0x800) < 0x800 && ((format & 0xff) - 1) < 0xe) {
                    const u32 shifted = (format & 0xf) << 15;
                    if ((format & 0xf00) == 0x700) {
                        extra = shifted;
                    }
                    if ((format & 0xfe) != 6) {
                        extra = shifted;
                    }
                }
                v[0] = static_cast<u32>(address);
                v[1] = (stride & 0x3fff) << 16 | static_cast<u32>(address >> 32) & 0xfff;
                v[2] = stride != 0 ? Rd<u32>(buffer, 0x180) / stride : 0;
                v[3] = (format >> 12 & 0xfff) | extra | (format & 0x700) << 4 | 0x20000000;
            }
            put_pointer(start, table.data());
            break;
        }
        case 19:
        case 25:
        case 21:
        case 22: {
            const u32 limit = type == 19 ? 128u : type == 25 ? 8u : 16u;
            const u32 entry = type == 19 || type == 25 ? 8 : 4;
            const u32 kind = type == 19 ? 1 : type == 21 ? 2 : type == 22 ? 3 : 4;
            const auto used = EngineUsedSlots(shader_block, type);
            u32 slots = 1;
            for (u32 s = 0; s < limit; ++s) {
                if (((used[s >> 6] >> (s & 63)) & 1) != 0) {
                    slots = s + 1;
                }
            }
            auto& table = *out.tables.emplace_back(std::make_unique<std::vector<u32>>(slots * entry, 0u));
            for (u32 s = 0; s < slots; ++s) {
                u32* w = table.data() + s * entry;
                if (tags) {
                    tag(kind, s, w, entry);
                } else if (type == 19) {
                    (void)ResourceDescriptor(ctx, stage, s, w, 8);
                } else if (type == 25) {
                    (void)UavDescriptor(ctx, s, w, 8);
                } else if (type == 22) {
                    ConstBufferDescriptor(ctx, stage, s, w);
                } else {
                    SamplerDescriptor(ctx, stage, s, w);
                }
            }
            put_pointer(start, table.data());
            break;
        }
        default:
            out.unsupported_types |= 1u << (type & 31);
            break;
        }
    }
    if (eud_ptr >= 0) {
        auto& table = *out.tables.emplace_back(std::make_unique<std::vector<u32>>(std::max(eud_dwords, 1u), 0u));
        std::copy_n(eud.begin(), eud_dwords, table.begin());
        put_pointer(static_cast<u32>(eud_ptr), table.data());
    }
}

bool ComputeDescriptorWordImpl(u64 ctx, bool async, u32 kind, u32 slot, u32 word, u32& out) {
    if (async && kind == 7) { // the immediate
        out = Rd<u32>(ctx, 0x1944);
        return true;
    }
    if (async && kind == 6) { // the counter range: the context's own, or the counters' place when a view with a counter is bound
        const u64 shader = Rd<u64>(ctx, 0x1d10);
        out = Rd<u32>(ctx, 0x1940);
        for (u32 mask = Rd<u32>(shader, 0x100), index = 0; mask != 0 && index < 8; mask >>= 1, ++index) {
            const u64 view = (mask & 1) != 0 ? Obj(Rd<u64>(ctx, 0x2118 + index * 8)) : 0;
            if (view != 0 && Rd<u32>(view, 0x44) == 1 && (Rd<u8>(view, 0x50) & 2) != 0) {
                out = Rd<u32>(ctx, 0x22f8) << 16 | 0x10;
            }
        }
        return true;
    }
    u64 table = 0;
    u32 limit = 16;
    switch (kind) {
    case 1: table = async ? 0x1d18 : Ctx::ShaderResourceTable(5), limit = async ? 32 : 128; break;
    case 2: table = async ? 0x2178 : Ctx::SamplerTable(5); break;
    case 3: table = async ? 0x21f8 : Ctx::ConstantBufferTable(5); break;
    case 4: table = async ? 0x2118 : 0x2098, limit = 8; break;
    default: return false;
    }
    if (slot >= limit || word >= 8) {
        return false;
    }
    const u64 object = Obj(Rd<u64>(ctx, table + slot * 8));
    if (object == 0) {
        return false;
    }
    if (kind == 2 || kind == 3) {
        out = word < 4 ? Rd<u32>(object, (kind == 2 ? 0x64 : 0x60) + word * 4) : 0;
        return true;
    }
    const u32 type = Rd<u32>(object, 0x44);
    const bool buffer = type == 1 || (kind == 1 && type == 0xb);
    if (buffer && word >= 4) {
        out = 0;
        return true;
    }
    out = Rd<u32>(object, (kind == 1 ? (buffer ? 0x78 : 0x58) : (buffer ? 0x74 : 0x54)) + word * 4);
    if (async && kind == 1 && buffer) { // the engine rewrites two fields of the V# first (BuildAsyncLayoutImpl)
        out = word == 1 ? (out & 0xffff0fffu) | 0xb000u : word == 3 ? (out & 0xc7ffffffu) | 0x18000000u : out;
    }
    return true;
}

/// V3a part 2 (see BuildAsyncLayout in native_draw.h): the async context's user data, placed as MakeAscRecord places it, with the engine objects' descriptors or a tag per slot.
void BuildAsyncLayoutImpl(u64 jcc, bool tags, UserLayout& out) {
    out = {};
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    const u64 cs_obj = Rd<u64>(jcc, 0x1d10);
    if (!valid(cs_obj) || !valid(Rd<u64>(cs_obj, 0x120))) {
        out.unsupported_types |= 1u << 31;
        return;
    }
    const u64 offs = cs_obj + 0x130;
    const u32 table_dwords = Rd<u16>(offs, 0);
    if (table_dwords > 0x600) {
        out.unsupported_types |= 1u << 31;
        return;
    }
    auto& table = *out.tables.emplace_back(std::make_unique<std::vector<u32>>(std::max(table_dwords, 4u), 0u));
    std::memcpy(table.data(), reinterpret_cast<const void*>(jcc + 0x138), table_dwords * sizeof(u32));
    bool ok = true;
    const auto place = [&](u16 offset, const u32* source, u32 dwords) {
        if (offset == 0xffff) {
            return;
        }
        const u32 index = offset & 0x3fff;
        if ((offset & 0x8000) != 0) {
            if (index + dwords > 16) {
                ok = false;
                return;
            }
            std::copy_n(source, dwords, out.sgpr.begin() + index);
        } else if (index + dwords <= table_dwords) {
            std::copy_n(source, dwords, table.begin() + index);
        } else {
            ok = false;
        }
    };
    std::array<u32, 8> words{};
    const auto tag = [&](u32 kind, u32 slot, u32 dwords) {
        for (u32 k = 0; k < dwords; ++k) {
            words[k] = 0x5a000000u | kind << 20 | slot << 8 | (t_number_the_tags ? k : 0u);
        }
    };
    const auto read = [&](u64 address, u32 dwords) {
        for (u32 k = 0; k < dwords; ++k) {
            words[k] = Rd<u32>(address, k * 4);
        }
    };
    for (u32 mask = Rd<u32>(cs_obj, 0xe4), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // samplers
        if ((mask & 1) != 0) {
            const u64 sampler = Rd<u64>(jcc, 0x2178 + index * 8);
            if (!valid(sampler)) {
                ok = false;
                break;
            }
            tags ? tag(2, index, 4) : read(sampler + 0x64, 4);
            place(Rd<u16>(offs, 0x142 + index * 2), words.data(), 4);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, 0xe0), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // constant buffers
        if ((mask & 1) != 0) {
            const u64 buffer = Rd<u64>(jcc, 0x21f8 + index * 8);
            if (!valid(buffer)) {
                ok = false;
                break;
            }
            tags ? tag(3, index, 4) : read(buffer + 0x60, 4);
            place(Rd<u16>(offs, 0x162 + index * 2), words.data(), 4);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, 0xf0), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // shader resource views
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, 0x1d18 + index * 8);
            if (!valid(view)) {
                ok = false;
                break;
            }
            const u32 kind = Rd<u32>(view, 0x44);
            const bool buffer = kind == 0xb || kind == 1;
            if (tags) {
                tag(1, index, buffer ? 4 : 8);
            } else if (buffer) { // the engine rewrites two fields of the V# first
                words[0] = Rd<u32>(view, 0x78);
                words[1] = (Rd<u32>(view, 0x7c) & 0xffff0fffu) | 0xb000u;
                words[2] = Rd<u32>(view, 0x80);
                words[3] = (Rd<u32>(view, 0x84) & 0xc7ffffffu) | 0x18000000u;
            } else {
                read(view + 0x58, 8);
            }
            place(Rd<u16>(offs, 0x22 + index * 2), words.data(), buffer ? 4 : 8);
        }
    }
    u32 counter_range = Rd<u32>(jcc, 0x1940);
    for (u32 mask = Rd<u32>(cs_obj, 0x100), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // unordered access views
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, 0x2118 + index * 8);
            if (!valid(view)) {
                ok = false;
                break;
            }
            const bool buffer = Rd<u32>(view, 0x44) == 1;
            tags ? tag(4, index, buffer ? 4 : 8) : read(view + (buffer ? 0x74 : 0x54), buffer ? 4 : 8);
            place(Rd<u16>(offs, 0x122 + index * 2), words.data(), buffer ? 4 : 8);
            if (buffer && (Rd<u8>(view, 0x50) & 2) != 0 && Rd<u8>(offs, 0xd) != 0xff) {
                counter_range = Rd<u32>(jcc, 0x22f8) << 16 | 0x10;
            }
        }
    }
    const auto pointer = [&](u32 start, u64 address) {
        if (start == 0xff) {
            return;
        }
        if (start + 2 > 16) {
            ok = false;
            return;
        }
        out.sgpr[start] = static_cast<u32>(address);
        out.sgpr[start + 1] = static_cast<u32>(address >> 32);
    };
    const u64 table_address = reinterpret_cast<u64>(table.data());
    pointer(Rd<u8>(offs, 7), table_address);
    static constexpr std::array<u32, 4> table_offsets{0x16, 0x1a, 0x1c, 0x1e};
    for (u32 k = 0; k < 4; ++k) {
        pointer(Rd<u8>(offs, 8 + k), table_address + Rd<u16>(offs, table_offsets[k]) * 4ull);
    }
    pointer(Rd<u8>(offs, 0xc), Rd<u64>(jcc, 0x118)); // the global table
    const bool numbered = tags && t_number_the_tags; // kinds 6 and 7 of the numbered tags (ComputeDescriptorWord)
    if (const u32 start = Rd<u8>(offs, 0xd); start != 0xff) {
        start < 16 ? (void)(out.sgpr[start] = numbered ? 0x5a600000u : counter_range) : (void)(ok = false);
    }
    if (const u32 start = Rd<u8>(offs, 0xe); start != 0xff) {
        start < 16 ? (void)(out.sgpr[start] = numbered ? 0x5a700000u : Rd<u32>(jcc, 0x1944)) : (void)(ok = false);
    }
    if (!ok) {
        out.unsupported_types |= 1u << 31;
    }
}

u32 Synthesize(u64 ctx, SynthReg* out, u64* vs_gnm_out, u64* ps_gnm_out) {
    const DeviceAddresses dev = ResolveDevice();
    if (dev.device == 0) {
        return 0;
    }
    u32 n = 0;
    const auto context_reg = [&](u32 offset, u32 value) { out[n++] = {ContextBase + offset, value}; };
    const auto uconfig_reg = [&](u32 offset, u32 value) { out[n++] = {UconfigBase + offset, value}; };
    const auto sh_reg = [&](u32 offset, u32 value) { out[n++] = {ShBase + offset, value}; };

    // blend state: CB_BLENDi_CONTROL, CB_BLEND_FACTORS..., CB_TARGET_MASK, blend constant
    {
        u64 blend = Rd<u64>(ctx, Ctx::BlendState);
        if (blend == 0) {
            blend = Rd<u64>(dev.device, 0x30280);
        }
        if (blend) {
            for (u32 i = 0; i < 8; ++i) {
                context_reg(0x1e0 + i, Rd<u32>(blend, 0x134 + i * 4) & 0xffff1fff);
            }
            context_reg(0x2dc, Rd<u32>(blend, 0x154));
            u32 mask = Rd<u32>(blend, 0x158);
            if (Rd<u64>(ctx, 0x130e0) != 0) {
                mask |= 0xf0000000u;
            }
            context_reg(0x8e, mask);
        }
        for (u32 i = 0; i < 4; ++i) {
            context_reg(0x105 + i, Rd<u32>(ctx, Ctx::BlendFactor + i * 4));
        }
    }
    // rasterizer state: PA_SU_SC_MODE_CNTL, PA_CL_CLIP_CNTL
    {
        u64 raster = Rd<u64>(ctx, Ctx::RasterizerState);
        if (raster == 0) {
            raster = Rd<u64>(dev.device, 0x30278);
        }
        // PrepareDraw writes the rasterizer registers only while the state is marked dirty, and PA_SU_SC_MODE_CNTL only when
        // its cached copy differs: a register file that holds something else (reset by the frame's default state) keeps it.
        if (raster && Rd<u8>(ctx, 0x46d8) != 0) {
            if (Rd<u32>(ctx, 0x46d0) != Rd<u32>(raster, 0x4c)) {
                context_reg(0x205, Rd<u32>(raster, 0x4c) & 0x393fff);
            }
            context_reg(0x204, Rd<u32>(raster, 0x50) & 0xf7fe03f);
        }
    }
    // depth-stencil state: DB_DEPTH_CONTROL, DB_STENCILREFMASK(_BF), DB_RENDER_CONTROL-like word
    {
        u64 ds = Rd<u64>(ctx, Ctx::DepthStencilState);
        if (ds == 0) {
            ds = Rd<u64>(dev.device, 0x30288);
        }
        if (ds) {
            u32 control = Rd<u32>(ds, 0x60);
            u32 stencil_write_mask = Rd<u8>(ds, 0x66);
            const u64 dsv = Rd<u64>(ctx, Ctx::DepthStencilView);
            if (dsv) {
                const u32 flags = Rd<u32>(dsv, 0x48);
                if (flags & 1) {
                    const u32 index = Rd<u32>(ds, 0x38);
                    control = (control & 0xffffff8bu) | ((Rd<u32>(dev.depth_stencil_table, index * 4) & 7u) << 4);
                }
                if (flags & 2) {
                    stencil_write_mask = 0;
                }
            }
            context_reg(0x200, control & 0xc07007ffu);
            const u32 refmask = (((u32(Rd<u8>(ds, 0x65)) << 8) | (u32(Rd<u8>(ds, 0x67)) << 24)) +
                                 u32(Rd<u8>(ctx, Ctx::StencilRef))) |
                                (stencil_write_mask << 16);
            context_reg(0x10c, refmask);
            context_reg(0x10d, refmask);
            context_reg(0x10b, Rd<u32>(ds, 0x68) & 0xffffff);
        }
    }
    // primitive type (VGT_PRIMITIVE_TYPE)
    {
        const u32 topology = Rd<u32>(ctx, Ctx::Topology);
        const u32 value = topology < 10 ? (Rd<u32>(dev.topology_table, topology * 4) & 0x3f) : 9u;
        uconfig_reg(0x242, value);
    }
    // render targets: CB_COLORi_* (15 registers per target from 0x318; a bound target writes 14 words of the block at
    // view + 0x54, an unbound one clears CB_COLORi_INFO). Target 7 is the object at ctx + 0x130e0.
    {
        const u32 count = Rd<u32>(ctx, Ctx::RenderTargetCount);
        synth_rt_info = count & 0xff;
        for (u32 slot = 0; slot < 7; ++slot) {
            if (const u64 view = Rd<u64>(ctx, Ctx::RenderTargets + slot * 8); view != 0) {
                synth_rt_info |= 1u << (8 + slot);
                if (Rd<u32>(view + 0x54, 0) == 0) {
                    synth_rt_info |= 1u << (16 + slot);
                }
            }
        }
        const auto emit_target = [&](u32 slot, u64 view) {
            const u32 base = 0x318 + 0xf * slot;
            if (view) {
                const u64 block = view + 0x54;
                if (Rd<u32>(block, 0) == 0 && slot < 7) {
                    synth_flags |= OddRenderTarget;
                }
                if (Rd<u32>(block, 0) != 0) {
                    for (u32 k = 0; k < 14; ++k) {
                        context_reg(base + k, Rd<u32>(block, k * 4));
                    }
                    synth_cb_extent[slot] = Rd<u32>(block, 15 * 4);
                    synth_cb_extent_mask |= 1u << slot;
                    return;
                }
            }
            context_reg(base + 4, 0);
        };
        for (u32 slot = 0; slot < 7; ++slot) {
            const u64 view = slot < count ? Rd<u64>(ctx, Ctx::RenderTargets + slot * 8) : 0;
            emit_target(slot, view);
        }
        emit_target(7, Rd<u64>(ctx, 0x130e0));
    }
    // depth target: DB_Z_INFO.. DB_DEPTH_SLICE and friends from the block at view + 0x58; clear values from the resource
    {
        const u64 dsv = Rd<u64>(ctx, Ctx::DepthStencilView);
        synth_db_extent = dsv ? Rd<u32>(dsv + 0x58, 12 * 4) : 0;
        bool valid = false;
        if (dsv) {
            const u64 block = dsv + 0x58;
            valid = Rd<u32>(block, 8) != 0 || Rd<u32>(block, 12) != 0;
            if (valid) {
                for (u32 k = 0; k < 8; ++k) {
                    context_reg(0x10 + k, Rd<u32>(block, k * 4));
                }
                context_reg(0xf, Rd<u32>(block, 11 * 4));
                context_reg(0x2, Rd<u32>(block, 8 * 4));
                context_reg(0x5, Rd<u32>(block, 9 * 4));
                context_reg(0x2af, Rd<u32>(block, 10 * 4));
            }
            if (const u64 resource = Rd<u64>(dsv, 0x30); resource && Rd<u64>(resource, 0x48) != 0) {
                context_reg(0xb, Rd<u32>(resource, 0x158));
                context_reg(0xa, Rd<u8>(resource, 0x15c));
                context_reg(0x2b0, Rd<u32>(resource, 0x178));
                context_reg(0x2b1, Rd<u32>(resource, 0x17c));
            }
        }
        if (!valid) {
            context_reg(0x10, 0);
            context_reg(0x11, 0);
        }
    }
    // viewport (Gnmx setupScreenViewport): scale / offset, z range, screen scissor and guard band
    {
        const float x = Rd<float>(ctx, Ctx::Viewport + 0);
        const float y = Rd<float>(ctx, Ctx::Viewport + 4);
        const float w = Rd<float>(ctx, Ctx::Viewport + 8);
        const float h = Rd<float>(ctx, Ctx::Viewport + 12);
        const float z_near = Rd<float>(ctx, Ctx::Viewport + 16);
        const float z_far = Rd<float>(ctx, Ctx::Viewport + 20);
        const auto to_u32 = [](float f) { return static_cast<u32>(static_cast<s64>(f)); };
        const u32 left = to_u32(x);
        const u32 top = to_u32(y);
        const u32 right = to_u32(x + w);
        const u32 bottom = to_u32(y + h);
        const s32 height = static_cast<s32>(bottom) - static_cast<s32>(top);
        const float x_scale = static_cast<float>(static_cast<s32>(right - left)) * 0.5f;
        const float height_f = static_cast<float>(height);
        const float y_scale = height_f * -0.5f;
        const float x_offset = static_cast<float>(left) + x_scale;
        const float y_offset = static_cast<float>(top) + height_f * 0.5f;
        const auto bits = [](float f) { return std::bit_cast<u32>(f); };
        context_reg(0xb4, 0);
        context_reg(0xb5, 0x3f800000);
        context_reg(0x10f, bits(x_scale));
        context_reg(0x110, bits(x_offset));
        context_reg(0x111, bits(y_scale));
        context_reg(0x112, bits(y_offset));
        context_reg(0x113, bits(z_far - z_near));
        context_reg(0x114, bits(z_near));
        context_reg(0x206, 0x43f);
        context_reg(0xc, (top << 16) | (left & 0xffff));
        context_reg(0xd, (static_cast<u32>(bottom) << 16) | (right & 0xffff));
        const auto grid = [](float offset) {
            const s32 v = static_cast<s32>(std::floor(offset * 0.0625f + 0.5f));
            return v > 0x1fb ? 0x1fcu : (static_cast<u32>(v) & 0xfffffffcu);
        };
        const u32 qx = grid(x_offset);
        const u32 qy = grid(y_offset);
        context_reg(0x8d, ((qy & 0x1fc) << 16) | (qx & 0x1fc));
        const float limit = std::bit_cast<float>(0x46fffffeu);
        const auto guard = [&](float offset, float abs_scale, u32 q) {
            const float q16 = static_cast<float>(static_cast<s32>(q << 4));
            const float t0 = (offset - abs_scale) - q16;
            const float t1 = (limit - abs_scale) - offset;
            const float a = 32768.0f + t0;
            const float b = q16 + t1;
            return (a < b ? a : b) / abs_scale;
        };
        context_reg(0x2fa, bits(guard(y_offset, std::fabs(y_scale), qy)));
        context_reg(0x2fb, 0x3f800000);
        context_reg(0x2fc, bits(guard(x_offset, std::fabs(x_scale), qx)));
        context_reg(0x2fd, 0x3f800000);
    }
    // vertex stage (sceGnmSetVsShader): program address, resource words, outputs, and the fetch shader address in the
    // first two user data registers; the fetch shader object is cached next to the vertex shader's stage block
    {
        const u64 vs = Rd<u64>(ctx, Ctx::VertexShader);
        const u64 gnm = vs ? Rd<u64>(vs, 0x120) : 0;
        *vs_gnm_out = gnm;
        synth_vs_gnm = gnm;
        if (!gnm) {
            synth_flags |= NoVertexShader;
        }
        if (gnm) {
            const u64 regs = gnm + 8;
            // The fetch shader object belongs to the input layout; without a layout the game binds the shader with
            // modifier 0 and no fetch address.
            const bool has_layout = Rd<u64>(ctx, Ctx::InputLayout) != 0;
            const u64 fetch_obj = has_layout ? Rd<u64>(vs + 0x30, 0xe0) : 0;
            if (Rd<u64>(vs, 0x420) != 0 || Rd<u64>(ctx, 0x4680) != 0 || Rd<u64>(ctx, 0x4688) != 0 ||
                Rd<u32>(ctx, 0x130c8) == 0x200) {
                synth_flags |= SpecialPipeline;
                synth_reason |= (Rd<u64>(vs, 0x420) != 0 ? ReasonVsVariant : 0u) | (Rd<u64>(ctx, 0x4680) != 0 ? ReasonCtx4680 : 0u) |
                                (Rd<u64>(ctx, 0x4688) != 0 ? ReasonCtx4688 : 0u) | (Rd<u32>(ctx, 0x130c8) == 0x200 ? ReasonDispatchDraw : 0u);
            }
            dbg_vs = vs;
            dbg_fetch = fetch_obj;
            synth_fetch_address = fetch_obj ? Rd<u64>(fetch_obj, 0x30) : 0;
            const u32 modifier = fetch_obj ? Rd<u32>(fetch_obj, 0x40) : 0;
            const u64 fetch_addr = fetch_obj ? Rd<u64>(fetch_obj, 0x30) : 0;
            const u32 r2 = Rd<u32>(regs, 8);
            bool takes_fetch_shader = false;
            for (u32 k = 0; k < Rd<u8>(gnm, 3) && k < 40; ++k) {
                takes_fetch_shader |= Rd<u8>(gnm + 0x28 + k * 4, 0) == 18;
            }
            // Shaders that take the fetch shader pointer cannot run natively until that object exists (it is created by
            // their first draw).
            if (takes_fetch_shader && fetch_obj == 0) {
                synth_flags |= NoFetchObject;
                synth_reason |= ReasonNoFetchObject;
            }
            // PrepareDraw binds the vertex shader only when (shader, modifier, fetch address) differ from the cached
            // ones, and a bind merges the modifier into the first resource word when it is not zero. A register file
            // that holds something else (a reset by the frame's default state) keeps it.
            const bool bind = Rd<u64>(ctx, 0x4440) != gnm || Rd<u32>(ctx, 0x4448) != modifier ||
                              Rd<u64>(ctx, 0x4450) != fetch_addr;
            if (bind) {
                sh_reg(0x48, Rd<u32>(regs, 0));
                sh_reg(0x49, 0);
                sh_reg(0x4a, modifier != 0 ? (r2 & 0xfcfffc3fu) | modifier : r2);
                sh_reg(0x4b, Rd<u32>(regs, 12));
                context_reg(0x207, Rd<u32>(regs, 24));
                context_reg(0x1b1, Rd<u32>(regs, 16));
                context_reg(0x1c3, Rd<u32>(regs, 20));
            }
            if (fetch_obj && (Rd<u32>(ctx, 0x4710) != Rd<u32>(fetch_obj, 0x48) || Rd<u32>(ctx, 0x4714) != Rd<u32>(fetch_obj, 0x4c))) {
                context_reg(0x2a8, Rd<u32>(fetch_obj, 0x48));
                context_reg(0x2a9, Rd<u32>(fetch_obj, 0x4c));
            }
        }
    }
    // pixel stage (sceGnmSetPsShader350)
    {
        const u64 ps = Rd<u64>(ctx, Ctx::PixelShader);
        const u64 gnm = ps ? Rd<u64>(ps, 0x120) : 0;
        *ps_gnm_out = gnm;
        if (gnm) {
            const u64 regs = gnm + 8;
            sh_reg(8, Rd<u32>(regs, 0));
            sh_reg(9, 0);
            sh_reg(10, Rd<u32>(regs, 8));
            sh_reg(11, Rd<u32>(regs, 12));
            context_reg(0x1c4, Rd<u32>(regs, 16));
            context_reg(0x1c5, Rd<u32>(regs, 20));
            context_reg(0x1b3, Rd<u32>(regs, 24));
            context_reg(0x1b4, Rd<u32>(regs, 28));
            context_reg(0x1b6, Rd<u32>(regs, 32));
            context_reg(0x1b8, Rd<u32>(regs, 36));
            context_reg(0x203, Rd<u32>(regs, 40));
            context_reg(0x8f, Rd<u32>(regs, 44));
            // SPI_PS_INPUT_CNTL_n: the interpolant table that follows the shader's input usage table
            const u64 interpolants = gnm + 0x3c + u64(Rd<u8>(gnm, 3)) * 4;
            // each entry is matched with the vertex shader's output semantics (same rule as the constant update engine)
            const u64 vertex = synth_vs_gnm;
            const u64 vertex_semantics =
                vertex + u64(Rd<u8>(vertex, 3)) * 4 + 0x28 + u64(Rd<u8>(vertex, 0x24)) * 4;
            const u32 vertex_semantic_count = Rd<u8>(vertex, 0x25);
            for (u32 k = 0; vertex != 0 && k < Rd<u8>(gnm, 0x38) && k < 32; ++k) {
                const u32 entry = Rd<u16>(interpolants, k * 2);
                bool found = false;
                u32 offset = 0;
                for (u32 j = 0; j < vertex_semantic_count && !found; ++j) {
                    if (Rd<u8>(vertex_semantics, j * 2) == (entry & 0xff)) {
                        found = true;
                        offset = Rd<u8>(vertex_semantics, j * 2 + 1) & 0x1f;
                    }
                }
                u32 value = 0x20;
                if (found) {
                    value = ((entry >> 7) & 0x20) | offset;
                    value |= (((entry >> 12) | (entry >> 10)) & 1) << 10;
                }
                context_reg(0x191 + k, ((entry >> 8) & 3) << 8 | value);
            }
        } else {
            sh_reg(8, 0);
            sh_reg(9, 0);
            context_reg(0x203, 0);
            context_reg(0x8f, 0xf);
        }
        const bool flag = (ps != 0 && Rd<u8>(ps, 0x107) != 0) || Rd<u8>(ctx, 0x130e8) != 0;
        context_reg(0x293, flag ? 0x6030000u : 0x6020000u);
    }
    return n;
}

// ---- native fixed-function state --------------------------------------------------------------------------------------
// The engine's blend, rasterizer and depth-stencil state objects keep the D3D11-style description they were created
// from (JsBlendState / JsRasterizerState / JsDepthStencilState, description at object + 0x30). The fixed-function state
// of a draw is built from those descriptions in Vulkan terms; nothing of it passes through register bits. States are
// interned by the inputs they were built from: a draw whose objects did not change gets the same pointer.
namespace Fixed {

constexpr std::array<vk::BlendFactor, 19> BlendFactors{
    vk::BlendFactor::eZero,
    vk::BlendFactor::eOne,
    vk::BlendFactor::eSrcColor,
    vk::BlendFactor::eOneMinusSrcColor,
    vk::BlendFactor::eSrcAlpha,
    vk::BlendFactor::eOneMinusSrcAlpha,
    vk::BlendFactor::eDstAlpha,
    vk::BlendFactor::eOneMinusDstAlpha,
    vk::BlendFactor::eDstColor,
    vk::BlendFactor::eOneMinusDstColor,
    vk::BlendFactor::eSrcAlphaSaturate,
    vk::BlendFactor::eConstantColor,
    vk::BlendFactor::eOneMinusConstantColor,
    vk::BlendFactor::eConstantAlpha,
    vk::BlendFactor::eOneMinusConstantAlpha,
    vk::BlendFactor::eSrc1Color,
    vk::BlendFactor::eOneMinusSrc1Color,
    vk::BlendFactor::eSrc1Alpha,
    vk::BlendFactor::eOneMinusSrc1Alpha,
};
constexpr std::array<vk::BlendOp, 5> BlendOps{vk::BlendOp::eAdd, vk::BlendOp::eSubtract, vk::BlendOp::eReverseSubtract,
                                              vk::BlendOp::eMin, vk::BlendOp::eMax};
constexpr std::array<vk::StencilOp, 8> StencilOps{
    vk::StencilOp::eKeep,
    vk::StencilOp::eZero,
    vk::StencilOp::eReplace,
    vk::StencilOp::eIncrementAndClamp,
    vk::StencilOp::eDecrementAndClamp,
    vk::StencilOp::eInvert,
    vk::StencilOp::eIncrementAndWrap,
    vk::StencilOp::eDecrementAndWrap,
};
/// The engine's comparison functions are 1 based (never .. always).
constexpr std::array<vk::CompareOp, 9> CompareOps{
    vk::CompareOp::eNever,        vk::CompareOp::eNever,   vk::CompareOp::eLess,
    vk::CompareOp::eEqual,        vk::CompareOp::eLessOrEqual, vk::CompareOp::eGreater,
    vk::CompareOp::eNotEqual,     vk::CompareOp::eGreaterOrEqual, vk::CompareOp::eAlways,
};

template <typename T, size_t N>
bool Pick(const std::array<T, N>& table, u32 index, T& out, u32 first = 0) {
    if (index < first || index >= N) {
        return false;
    }
    out = table[index];
    return true;
}

constexpr u32 KeyWords = 24;
struct Entry {
    std::array<u64, KeyWords> key{};
    std::unique_ptr<VkbVulkan::FixedState> state;
};
std::mutex mutex;
std::unordered_multimap<u64, std::unique_ptr<Entry>> states;
// note 153 shadow (TLG_HOOK_DIFF=1): the key words of the last Build on this guest thread and of the draw before it
thread_local std::array<u64, KeyWords> t_key{};
thread_local bool t_key_valid = false;
thread_local std::array<u64, KeyWords> t_prev_key{};
thread_local const VkbVulkan::FixedState* t_prev_state = nullptr;
thread_local bool t_prev_valid = false;
/// note 153: the state just built against the previous draw's (same key words: the same state, by construction of the cache)
void ShadowCompare(const VkbVulkan::FixedState* got) {
    if (!t_key_valid || got == nullptr) {
        return;
    }
    const bool same_key = t_prev_valid && t_prev_key == t_key;
    Core::HookDiff::NoteFixed(t_prev_valid, same_key, t_prev_valid && got == t_prev_state);
    t_prev_key = t_key;
    t_prev_state = got;
    t_prev_valid = true;
}

/// The fixed-function state of the draw the context describes, or null when an object is not what the builder knows.
const VkbVulkan::FixedState* Build(u64 ctx, const DeviceAddresses& dev) {
    t_key_valid = false;
    u64 blend = Rd<u64>(ctx, Ctx::BlendState);
    u64 raster = Rd<u64>(ctx, Ctx::RasterizerState);
    u64 ds = Rd<u64>(ctx, Ctx::DepthStencilState);
    if (blend == 0) {
        blend = Rd<u64>(dev.device, 0x30280);
    }
    if (raster == 0) {
        raster = Rd<u64>(dev.device, 0x30278);
    }
    if (ds == 0) {
        ds = Rd<u64>(dev.device, 0x30288);
    }
    if (blend == 0 || raster == 0 || ds == 0 || dev.topology_table == 0) {
        { Live().fixed_null[0].fetch_add(1, std::memory_order_relaxed); return nullptr; }
    }
    const u64 dsv = Rd<u64>(ctx, Ctx::DepthStencilView);
    const u32 dsv_flags = dsv ? Rd<u32>(dsv, 0x48) : 0;
    const u64 dsv_block = dsv ? dsv + 0x58 : 0;
    const u32 topology = Rd<u32>(ctx, Ctx::Topology);
    const u64 ps = Rd<u64>(ctx, Ctx::PixelShader);
    const u64 ps_gnm = ps ? Rd<u64>(ps, 0x120) : 0;
    const u32 ps_mask = ps_gnm ? Rd<u32>(ps_gnm + 8, 44) : 0xfu;
    const bool target7 = Rd<u64>(ctx, 0x130e0) != 0;
    const u32 stencil_ref = Rd<u8>(ctx, Ctx::StencilRef);

    std::array<u64, KeyWords> key{};
    key[0] = blend;
    key[1] = Rd<u64>(blend, 0x10);
    key[2] = raster;
    key[3] = Rd<u64>(raster, 0x10);
    key[4] = ds;
    key[5] = Rd<u64>(ds, 0x10);
    key[6] = stencil_ref | u64(topology) << 8 | u64(target7) << 40 | u64(dsv != 0) << 41;
    key[7] = dsv_flags | u64(ps_mask) << 32;
    key[8] = dsv_block ? Rd<u64>(dsv_block, 0) : 0;
    key[9] = dsv_block ? Rd<u64>(dsv_block, 8) : 0;
    key[10] = dsv_block ? Rd<u32>(dsv_block, 8 * 4) | u64(Rd<u32>(dsv_block, 12 * 4)) << 32 : 0;
    for (u32 i = 0; i < 4; ++i) {
        key[11 + i] = Rd<u32>(ctx, Ctx::BlendFactor + i * 4);
    }
    for (u32 i = 0; i < 6; ++i) {
        key[15 + i] = Rd<u32>(ctx, Ctx::Viewport + i * 4);
    }
    u64 hash = 0xcbf29ce484222325ull;
    for (const u64 word : key) {
        hash = (hash ^ word) * 0x100000001b3ull;
    }
    if (Core::HookDiff::DiffOn()) [[unlikely]] {
        t_key = key;
        t_key_valid = true;
        if (Core::HookDiff::DiffReal() && t_prev_valid && t_prev_state != nullptr && t_prev_key == key) {
            // note 157: the same key words as the previous draw on this thread: the cache's own answer for them (entries are never freed), with no lock and no map
            Core::HookDiff::NoteReused();
            return t_prev_state;
        }
    }
    std::lock_guard lock{mutex};
    for (auto [it, end] = states.equal_range(hash); it != end; ++it) {
        if (it->second->key == key) {
            return it->second->state.get();
        }
    }
    if (states.size() >= 16384) {
        { Live().fixed_null[1].fetch_add(1, std::memory_order_relaxed); return nullptr; }
    }

    VkbVulkan::FixedState s = VkbVulkan::DefaultFixedState();
    // what the driver's default state block sets once and the engine never changes: colour writes on, no logic op,
    // lines one pixel wide
    s.color_enabled = true;
    s.logic_op_enabled = false;
    s.logic_op = vk::LogicOp::eCopy;
    s.line_width = 1.0f;
    // blend: D3D11_BLEND_DESC (alpha to coverage byte at +0x30, independent blend byte at +0x31, then a render target
    // description of 32 bytes per target from +0x34)
    const bool independent = Rd<u8>(blend, 0x31) != 0;
    for (u32 i = 0; i < VkbAmdGpu::NUM_COLOR_BUFFERS; ++i) {
        const u64 rt = blend + 0x34 + u64(independent ? i : 0) * 0x20;
        auto& out = s.blend[i];
        out = {};
        if (Rd<u8>(rt, 0) != 0) {
            out.enable = 1;
            if (!Pick(BlendFactors, Rd<u32>(rt, 4), out.src_color) || !Pick(BlendFactors, Rd<u32>(rt, 8), out.dst_color) ||
                !Pick(BlendOps, Rd<u32>(rt, 12), out.color_op) || !Pick(BlendFactors, Rd<u32>(rt, 16), out.src_alpha) ||
                !Pick(BlendFactors, Rd<u32>(rt, 20), out.dst_alpha) || !Pick(BlendOps, Rd<u32>(rt, 24), out.alpha_op)) {
                { Live().fixed_null[2].fetch_add(1, std::memory_order_relaxed); return nullptr; }
            }
        }
        s.target_write_mask[i] = target7 && i == 7 ? 0xf : static_cast<u8>(Rd<u8>(rt, 0x1c) & 0xf);
        if ((ps_mask >> (i * 4) & 8) == 0) {
            s.alpha_not_exported |= 1u << i;
        } else {
            s.alpha_not_exported &= ~(1u << i);
        }
    }
    for (u32 i = 0; i < 4; ++i) {
        s.blend_constants[i] = Rd<float>(ctx, Ctx::BlendFactor + i * 4);
    }
    if (Core::Vkb::ContractCensusOn()) { // api-contract.md S7 / S10 (debug): per fixed state built
        Core::Vkb::ContractNote(fmt::format("S7 alpha to coverage {}", Rd<u8>(blend, 0x30)));
        Core::Vkb::ContractNote(fmt::format("S10 depth bias {} clamp {} slope {}", Rd<s32>(raster, 0x3c), Rd<float>(raster, 0x40), Rd<float>(raster, 0x44)));
    }
    // rasterizer: D3D11_RASTERIZER_DESC (fill, cull, front counter clockwise, bias values, depth clip)
    {
        const u32 fill = Rd<u32>(raster, 0x30);
        const u32 cull = Rd<u32>(raster, 0x34);
        const bool counter_clockwise = Rd<u8>(raster, 0x38) != 0;
        s.polygon_mode = fill == 2 ? vk::PolygonMode::eLine : vk::PolygonMode::eFill;
        s.front_face = counter_clockwise ? vk::FrontFace::eCounterClockwise : vk::FrontFace::eClockwise;
        s.depth_clip = Rd<u8>(raster, 0x48) != 0;
        // note 41: the depth bias (DepthBias INT, DepthBiasClamp, SlopeScaledDepthBias at +0x3c, +0x40, +0x44): Vulkan's factors have D3D's meaning (a float
        // depth target: the constant in units of 2^(exponent - 23)); without it the shadow maps self-shadow in bands (stripes on the boy and the ground)
        // api-contract.md S10 (2026-11-18): the engine never enables polygon offset (no POLY_OFFSET_*_ENABLE bit in its PA_SU_SC_MODE_CNTL word, no write of
        // PA_SU_POLY_OFFSET_* in the binary): the PS4 draws every rasterizer state without bias. The stripes note 41 fixed with it had another cause (the comparison
        // sampler, S1 / S2, rebuilt from the engine's tables). LEGACY(TLG_LEGACY_DEPTH_BIAS): =1 applies the description's bias fields again.
        static const bool legacy_bias = [] { const char* e = std::getenv("TLG_LEGACY_DEPTH_BIAS"); return e != nullptr && e[0] == '1'; }();
        const s32 bias = legacy_bias ? Rd<s32>(raster, 0x3c) : 0;
        const float bias_clamp = legacy_bias ? Rd<float>(raster, 0x40) : 0.0f, bias_slope = legacy_bias ? Rd<float>(raster, 0x44) : 0.0f;
        s.depth_bias = bias != 0 || bias_slope != 0.0f;
        s.depth_bias_constant = static_cast<float>(bias);
        s.depth_bias_clamp = bias_clamp;
        s.depth_bias_slope = bias_slope;
        const vk::CullModeFlags cull_mode = cull == 2   ? vk::CullModeFlagBits::eFront
                                            : cull == 3 ? vk::CullModeFlagBits::eBack
                                                        : vk::CullModeFlagBits::eNone;
        const u32 prim_code = topology < 10 ? (Rd<u32>(dev.topology_table, topology * 4) & 0x3f) : 9u;
        const auto prim = static_cast<Core::NativePrimitive::Kind>(prim_code);
        if (prim == Core::NativePrimitive::Kind::None) {
            { Live().fixed_null[3].fetch_add(1, std::memory_order_relaxed); return nullptr; }
        }
        VkbVulkan::SetFixedStateTopology(s, prim, cull_mode);
        s.clip_disabled = prim == Core::NativePrimitive::Kind::RectList;
        s.user_clip_plane_mask = 0;
        s.degamma = false;
        s.viewport_empty = false;
    }
    // depth-stencil: D3D11_DEPTH_STENCIL_DESC as dwords (depth enable, write mask, function; stencil enable / read mask /
    // write mask packed in dword 3; front operations and function at 4..7, back at 8..11)
    {
        const u64 d = ds + 0x30;
        s.depth_test = Rd<u32>(d, 0) != 0;
        s.depth_write = (Rd<u32>(d, 4) & 1) != 0;
        if ((dsv_flags & 1) != 0) {
            // a depth view bound for read-only use writes no depth and replaces the comparison with the one the engine
            // keeps for it
            s.depth_write = false;
            const u32 index = Rd<u32>(d, 8);
            if (dev.depth_stencil_table == 0) {
                { Live().fixed_null[4].fetch_add(1, std::memory_order_relaxed); return nullptr; }
            }
            // the 3 bit compare function of the depth state table: 0 never, 1 less, 2 equal, 3 less equal, 4 greater, 5 not equal, 6 greater equal, 7 always (the order of vk::CompareOp)
            s.depth_compare = static_cast<vk::CompareOp>(Rd<u32>(dev.depth_stencil_table, index * 4) & 7);
        } else if (!Pick(CompareOps, Rd<u32>(d, 8), s.depth_compare, s.depth_test ? 1u : 0u)) {
            // a zeroed description (depth test off, function 0) reads as "never", which the disabled test ignores
            { Live().fixed_null[5].fetch_add(1, std::memory_order_relaxed); return nullptr; }
        }
        const u32 stencil = Rd<u32>(d, 12);
        s.stencil_test = (stencil & 1) != 0;
        auto& front = s.stencil_front_ops;
        auto& back = s.stencil_back_ops;
        if (!Pick(StencilOps, Rd<u32>(d, 16), front.fail_op) || !Pick(StencilOps, Rd<u32>(d, 20), front.depth_fail_op) ||
            !Pick(StencilOps, Rd<u32>(d, 24), front.pass_op) || !Pick(CompareOps, Rd<u32>(d, 28), front.compare_op, s.stencil_test ? 1u : 0u) ||
            !Pick(StencilOps, Rd<u32>(d, 32), back.fail_op) || !Pick(StencilOps, Rd<u32>(d, 36), back.depth_fail_op) ||
            !Pick(StencilOps, Rd<u32>(d, 40), back.pass_op) || !Pick(CompareOps, Rd<u32>(d, 44), back.compare_op, s.stencil_test ? 1u : 0u)) {
            { Live().fixed_null[6].fetch_add(1, std::memory_order_relaxed); return nullptr; }
        }
        s.stencil_reference = {stencil_ref, stencil_ref};
        const u32 write_mask = (dsv_flags & 2) != 0 ? 0u : ((stencil >> 16) & 0xff);
        s.stencil_write_mask = {write_mask, write_mask};
        s.stencil_compare_mask = {(stencil >> 8) & 0xff, (stencil >> 8) & 0xff};
        // the targets of the depth view: format bits of its depth / stencil info words and a non-zero base address
        const bool block = dsv_block != 0 && (Rd<u32>(dsv_block, 8 * 4) != 0 || Rd<u32>(dsv_block, 12 * 4) != 0);
        s.depth_target = block && Rd<u32>(dsv_block, 2 * 4) != 0 && (Rd<u32>(dsv_block, 0) & 3) != 0;
        s.stencil_target = block && Rd<u32>(dsv_block, 3 * 4) != 0 && (Rd<u32>(dsv_block, 4) & 1) != 0;
    }
    // viewport (the context's rectangle and depth range) and the scissor the pipeline derives from it
    {
        const float x = Rd<float>(ctx, Ctx::Viewport + 0);
        const float y = Rd<float>(ctx, Ctx::Viewport + 4);
        const float w = Rd<float>(ctx, Ctx::Viewport + 8);
        const float h = Rd<float>(ctx, Ctx::Viewport + 12);
        const float z_near = Rd<float>(ctx, Ctx::Viewport + 16);
        const float z_far = Rd<float>(ctx, Ctx::Viewport + 20);
        const auto to_u32 = [](float f) { return static_cast<u32>(static_cast<s64>(f)); };
        const u32 left = to_u32(x);
        const u32 top = to_u32(y);
        const u32 right = to_u32(x + w);
        const u32 bottom = to_u32(y + h);
        const float height = static_cast<float>(static_cast<s32>(bottom) - static_cast<s32>(top));
        s.viewport_count = 1;
        const float x_scale = static_cast<float>(static_cast<s32>(right - left)) * 0.5f;
        s.transform = {
            .x_offset = static_cast<float>(left) + x_scale,
            .x_scale = x_scale,
            .y_offset = static_cast<float>(top) + height * 0.5f,
            .y_scale = height * -0.5f,
        };
        s.viewports[0] = vk::Viewport{
            .x = static_cast<float>(left),
            .y = static_cast<float>(top) + height,
            .width = static_cast<float>(static_cast<s32>(right - left)),
            .height = -height,
            .minDepth = z_near,
            .maxDepth = z_near + (z_far - z_near),
        };
        VkbAmdGpu::Scissor scissor{};
        scissor.top_left_x = static_cast<s16>(left);
        scissor.top_left_y = static_cast<s16>(top);
        scissor.bottom_right_x = static_cast<s16>(right);
        scissor.bottom_right_y = static_cast<s16>(bottom);
        s.scissors[0] = vk::Rect2D{.offset = {scissor.top_left_x, scissor.top_left_y},
                                   .extent = {scissor.GetWidth(), scissor.GetHeight()}};
    }

    auto entry = std::make_unique<Entry>();
    entry->key = key;
    entry->state = std::make_unique<VkbVulkan::FixedState>(s);
    const VkbVulkan::FixedState* result = entry->state.get();
    states.emplace(hash, std::move(entry));
    return result;
}

} // namespace Fixed

NativeRecord& Slot(u64 seq) {
    std::call_once(records_once, [] { records = std::make_unique<NativeRecord[]>(RecordSlots); });
    return records[seq % RecordSlots];
}

/// The records of draws can be taken apart by register group; the command processor does it when it takes the record (TakeExecDraw: the sort by group and the hash of the
/// values of the groups the render target inputs come from), so the render thread only marks the record.
void GroupRegisters(NativeRecord& slot) {
    slot.grouped = slot.count;
    slot.group_sig.fill(0);
}

/// What the values of each register group come from, in terms of the engine's objects: the command processor applies a group again only when
/// this changes. 0 means no identity (always applied): the user data tables and the draw arguments differ for every draw.
void SignRecord(NativeRecord& slot, const Signature& sig, u64 ctx) {
    if (slot.grouped != slot.count) {
        return;
    }
    const auto sign = [](std::initializer_list<u64> values) {
        Hasher h;
        for (const u64 value : values) {
            h.Add(value);
        }
        return h.h | 1;
    };
    const u64 vs = Rd<u64>(ctx, Ctx::VertexShader);
    const u64 ps = Rd<u64>(ctx, Ctx::PixelShader);
    slot.group_sig[GroupVsProgram] =
        sign({vs, Rd<u64>(ctx, Ctx::InputLayout), Rd<u64>(ctx, 0x4440), Rd<u32>(ctx, 0x4448), Rd<u64>(ctx, 0x4450)});
    slot.group_sig[GroupPsProgram] = sign({ps, sig.group[Targets], sig.group[States]});
    slot.group_sig[GroupInterpolants] = sign({vs, ps});
    slot.group_sig[GroupTargets] = sign({sig.group[Targets]});
    slot.group_sig[GroupOther] = sign({sig.group[States], sig.group[InputObjects], sig.group[Shaders], sig.group[Targets]});
    // note 183: the group identities are complete here
    if (HookPlanModeImpl() == 1 && slot.kind <= 2 && slot.fixed != nullptr) [[unlikely]] {
        // note 183 shadow: the stage key as TakeExecDraw makes it, from the record's group identities and descriptor key, then the published plan of (key, fixed state)
        const std::array<u32, 5> needed{GroupOther, GroupVsProgram, GroupPsProgram, GroupInterpolants, GroupTargets};
        bool known = true;
        Hasher h;
        for (const u32 group : needed) {
            known &= slot.group_sig[group] != 0;
            h.Add(slot.group_sig[group]);
        }
        h.Add(slot.desc_key[0]);
        h.Add(slot.desc_key[1]);
        if (known) {
            g_hook_plan_counts[0].fetch_add(1, std::memory_order_relaxed);
            slot.hook_pipeline = LookupHookPlan(PlanKey(h.h | 1, reinterpret_cast<u64>(slot.fixed)));
            slot.hook_plan_state = slot.hook_pipeline != 0 ? 1 : 2;
            if (slot.hook_pipeline != 0) {
                g_hook_plan_counts[1].fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
}

/// A1: census of the tagged draws by call site.
struct SiteEntry {
    std::atomic<u32> site{0};
    std::atomic<u64> draws{0}, generated{0}, executed{0}, packet_path{0};
    std::atomic<u32> kinds{0};
};
std::array<SiteEntry, 512> site_table;
bool SiteCensusOn() {
    static const bool on = [] {
        const char* a = std::getenv("TLG_SITE_CENSUS");
        const char* b = std::getenv("TLG_GEN_CENSUS");
        return (a != nullptr && *a != 0 && *a != '0') || (b != nullptr && *b != 0 && *b != '0');
    }();
    return on;
}
SiteEntry* SiteFor(u32 site) {
    u32 index = (site * 0x9E3779B1u) >> 23; // 9 bits
    for (u32 probe = 0; probe < site_table.size(); ++probe, index = (index + 1) & 511) {
        SiteEntry& e = site_table[index];
        u32 current = e.site.load(std::memory_order_acquire);
        if (current == site) {
            return &e;
        }
        if (current == 0) {
            u32 expected = 0;
            if (e.site.compare_exchange_strong(expected, site, std::memory_order_acq_rel) || expected == site) {
                return &e;
            }
        }
    }
    return nullptr;
}

/// Phase clock of MakeRecord for the draws the generators issue: 0 setup, 1 Synthesize (registers), 2 Fixed::Build, 3 user data of the vertex stage, 4 user data of the pixel stage, 5 the rest.
std::atomic<u64> mr_phase_ticks[6];
std::atomic<u64> mr_phase_calls;
struct PhaseClockMr {
    bool on;
    u64 last{0};
    PhaseClockMr() : on(generator_issuing && TagCensus()) {
        if (on) {
            last = TagNow();
            mr_phase_calls.fetch_add(1, std::memory_order_relaxed);
        }
    }
    void Mark(u32 phase) {
        if (on) {
            const u64 now = TagNow();
            mr_phase_ticks[phase].fetch_add(now - last, std::memory_order_relaxed);
            last = now;
        }
    }
    ~PhaseClockMr() { Mark(5); }
};

const std::array<u8, 65536>& GroupTable();
thread_local const Signature* record_sig = nullptr;

// ---- A5.2: the state half of a record by key ---------------------------------------------------------------------------------------------------
// Synthesize (the register groups of the targets, the fixed function state, the vertex and pixel program, the extents and flags of a record) is a function of the engine's state: the
// objects the context holds (identity), the engine's cached copies of what PrepareDraw wrote, the vertex shader's fetch object and the content of the target blocks (A5.1 audit:
// 0 differences over 7.5 M records). A package of its output is made at the first sight of a key; a record whose key is known takes the package instead of synthesizing. One record in
// `TLG_NATIVE_LIST_VERIFY` is synthesized as well and compared with the package; a difference drops the package (and is counted).
bool NativeListOn() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_NATIVE_LIST");
        return e == nullptr || *e != '0'; // default on since 2026-10-27 (the owner's play test); TLG_NATIVE_LIST=0 turns it off
    }();
    return on;
}
struct StatePackage {
    std::atomic<u64> key{0};
    std::atomic<u32> ready{0}; // 1 usable, 2 dropped by a verify difference
    u32 count{0};
    std::array<SynthReg, MaxSynthRegs> regs{};
    u32 flags{0}, reason{0}, cb_extent_mask{0}, db_extent{0}, rt_info{0};
    std::array<u32, 8> cb_extent{};
    u64 vs_gnm{0}, ps_gnm{0}, dbg_vs{0}, dbg_fetch{0}, fetch_address{0}, synth_vs{0};
    // A5.3: the registers by register group (the order TakeExecDraw gives a typed draw), the hash of the groups the render target inputs come from
    bool lazy_ok{false};
    std::array<SynthReg, MaxSynthRegs> grouped_regs{};
    std::array<u16, NumRegisterGroups + 1> begin{};
    u64 inputs_key{0};
};
constexpr u32 PackageSlots = 1u << 13;
std::unique_ptr<StatePackage[]> packages;
std::once_flag packages_once;
std::atomic<u64> nl_records{0}, nl_used{0}, nl_first{0}, nl_table_full{0};

u64 StateKeyOf(u64 ctx, const Signature& sig, u32 kind) {
    Hasher h;
    for (u32 g = 0; g < NumGroups; ++g) {
        if (g == Shaders || g == InputObjects || g == Targets || g == States) {
            h.Add(sig.group[g]);
        }
    }
    h.Add(sig.pipeline_key);
    h.Add(kind);
    h.Add(Rd<u64>(ctx, 0x4440));
    for (const u32 offset : {0x4448u, 0x46d0u, 0x4710u, 0x4714u, 0x130c8u}) {
        h.Add(Rd<u32>(ctx, offset));
    }
    h.Add(Rd<u8>(ctx, 0x46d8));
    h.Add(Rd<u64>(ctx, 0x4450));
    h.Add(Rd<u64>(ctx, 0x4680));
    h.Add(Rd<u64>(ctx, 0x4688));
    if (const u64 vs = Rd<u64>(ctx, Ctx::VertexShader)) {
        h.Add(Rd<u64>(vs, 0x420));
        if (const u64 fetch = Rd<u64>(vs + 0x30, 0xe0)) {
            h.Add(Rd<u64>(fetch, 0x30));
            h.Add(Rd<u32>(fetch, 0x40));
            h.Add(Rd<u32>(fetch, 0x48));
            h.Add(Rd<u32>(fetch, 0x4c));
        }
    }
    // the target blocks by content (the register values of CB_COLORi_* come from them)
    const auto block = [&](u64 view) {
        h.Add(view);
        if (view != 0) {
            for (u32 k = 0; k < 16; ++k) {
                h.Add(Rd<u32>(view + 0x54, k * 4));
            }
        }
    };
    for (u32 slot = 0; slot < 7; ++slot) {
        block(Rd<u64>(ctx, Ctx::RenderTargets + slot * 8));
    }
    block(Rd<u64>(ctx, 0x130e0));
    if (const u64 dsv = Rd<u64>(ctx, Ctx::DepthStencilView)) {
        for (u32 k = 0; k < 13; ++k) {
            h.Add(Rd<u32>(dsv + 0x58, k * 4));
        }
        if (const u64 resource = Rd<u64>(dsv, 0x30); resource != 0) {
            h.Add(resource);
            if (Rd<u64>(resource, 0x48) != 0) {
                h.Add(Rd<u32>(resource, 0x158));
                h.Add(Rd<u8>(resource, 0x15c));
                h.Add(Rd<u32>(resource, 0x178));
                h.Add(Rd<u32>(resource, 0x17c));
            }
        }
    }
    return h.h | 4; // never 0 or 1
}

StatePackage* FindPackage(u64 key) {
    std::call_once(packages_once, [] { packages = std::make_unique<StatePackage[]>(PackageSlots); });
    u32 index = static_cast<u32>(key >> 51);
    for (u32 probe = 0; probe < 16; ++probe, index = (index + 1) & (PackageSlots - 1)) {
        StatePackage& p = packages[index];
        const u64 current = p.key.load(std::memory_order_acquire);
        if (current == key && p.ready.load(std::memory_order_acquire) == 1) {
            return &p;
        }
        if (current == 0) {
            return nullptr;
        }
    }
    return nullptr;
}

/// The grouped form of the package's registers and the hash of the render target input groups, the way TakeExecDraw makes them for a typed draw. Not usable (`lazy_ok` false) when
/// a register belongs to a user data group (those go into the typed arrays).
void GroupPackage(StatePackage& p) {
    const auto& table = GroupTable();
    std::array<u16, NumRegisterGroups> counts{};
    p.lazy_ok = true;
    for (u32 i = 0; i < p.count; ++i) {
        const u32 g = table[p.regs[i].index & 0xffff];
        if (g == GroupVsUserData || g == GroupPsUserData || p.regs[i].index >= 65536) {
            p.lazy_ok = false;
        }
        ++counts[g];
    }
    p.begin[0] = 0;
    for (u32 g = 0; g < NumRegisterGroups; ++g) {
        p.begin[g + 1] = p.begin[g] + counts[g];
    }
    std::array<u16, NumRegisterGroups> next{};
    for (u32 g = 0; g < NumRegisterGroups; ++g) {
        next[g] = p.begin[g];
    }
    for (u32 i = 0; i < p.count; ++i) {
        p.grouped_regs[next[table[p.regs[i].index & 0xffff]]++] = p.regs[i];
    }
    Hasher values;
    for (const u32 group : {static_cast<u32>(GroupTargets), static_cast<u32>(GroupOther),
                            static_cast<u32>(GroupVsProgram)}) {
        values.Add(group);
        for (u32 i = p.begin[group]; i < p.begin[group + 1]; ++i) {
            values.Add(p.grouped_regs[i].index);
            values.Add(p.grouped_regs[i].value);
        }
    }
    p.inputs_key = values.h | 1;
}

void StorePackage(u64 key, const NativeRecord& slot) {
    std::call_once(packages_once, [] { packages = std::make_unique<StatePackage[]>(PackageSlots); });
    u32 index = static_cast<u32>(key >> 51);
    for (u32 probe = 0; probe < 16; ++probe, index = (index + 1) & (PackageSlots - 1)) {
        StatePackage& p = packages[index];
        u64 expected = 0;
        if (p.key.compare_exchange_strong(expected, key, std::memory_order_acq_rel)) {
            p.count = slot.count;
            std::copy_n(slot.regs.begin(), slot.count, p.regs.begin());
            p.flags = synth_flags;
            p.reason = synth_reason;
            p.cb_extent_mask = synth_cb_extent_mask;
            p.db_extent = synth_db_extent;
            p.rt_info = synth_rt_info;
            p.cb_extent = synth_cb_extent;
            p.vs_gnm = slot.vs_gnm;
            p.ps_gnm = slot.ps_gnm;
            p.dbg_vs = dbg_vs;
            p.dbg_fetch = dbg_fetch;
            p.fetch_address = synth_fetch_address;
            p.synth_vs = synth_vs_gnm;
            GroupPackage(p);
            p.ready.store(1, std::memory_order_release);
            return;
        }
        if (expected == key && p.ready.load(std::memory_order_acquire) == 1) {
            return; // another thread made it
        }
    }
    nl_table_full.fetch_add(1, std::memory_order_relaxed);
}

/// The package's content equals what the synthesis just produced (`slot` and the thread's synthesis outputs).
/// Guest thread: builds the record of a draw. Returns its number.
u32 RecordBindingsStateImpl(u64 seq, const RecordBinding* b, u32 n) {
    // note 154 shadow: would a pointer to the record slot's bindings still be valid when the draw executes (the raster thread reads while the hook may refill the slot)
    if (seq == 0) {
        return 3;
    }
    const auto& s = Slot(seq);
    if (s.seq.load(std::memory_order_acquire) != seq || s.bindings_for != seq) {
        return 1;
    }
    if (s.binding_count != n) {
        return 2;
    }
    for (u32 i = 0; i < n && i < MaxRecordBindings; ++i) {
        if (!SameBinding(s.bindings[i], b[i])) {
            return 2;
        }
    }
    return 0;
}

std::atomic<u64> g_l6_make_ns{0}, g_l6_make_n{0};
u64 MakeRecord(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3, u64 caller) {
    L6Timers::Scope l6_scope{g_l6_make_ns, g_l6_make_n};
    PhaseClockMr mr;
    const u64 seq = TakeSeq();
    BeginTables(seq);
    auto& slot = Slot(seq);
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.unsupported_inputs = 0;
    slot.unsupported_mask = 0;
    slot.package_for = 0;
    synth_flags = 0;
    synth_reason = 0;
    synth_cb_extent_mask = 0;
    mr.Mark(0);
    bool state_from_package = false;
    u64 package_key = 0;
    StatePackage* package = nullptr;
    if (kind <= 2 && record_sig != nullptr && NativeListOn()) {
        nl_records.fetch_add(1, std::memory_order_relaxed);
        package_key = StateKeyOf(ctx, *record_sig, kind);
        package = FindPackage(package_key);
        if (package != nullptr) {
            state_from_package = true;
            slot.count = package->count;
            std::copy_n(package->regs.begin(), package->count, slot.regs.begin());
            slot.vs_gnm = package->vs_gnm;
            slot.ps_gnm = package->ps_gnm;
            synth_flags = package->flags;
            synth_reason = package->reason;
            synth_cb_extent_mask = package->cb_extent_mask;
            synth_db_extent = package->db_extent;
            synth_rt_info = package->rt_info;
            synth_cb_extent = package->cb_extent;
            dbg_vs = package->dbg_vs;
            dbg_fetch = package->dbg_fetch;
            synth_fetch_address = package->fetch_address;
            synth_vs_gnm = package->synth_vs;
            if (package->lazy_ok) {
                slot.package = package;
                slot.package_for = seq;
            }
            nl_used.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!state_from_package) {
        slot.count = Synthesize(ctx, slot.regs.data(), &slot.vs_gnm, &slot.ps_gnm);
        if (package_key != 0 && slot.count != 0) {
            if (package == nullptr) {
                nl_first.fetch_add(1, std::memory_order_relaxed);
                StorePackage(package_key, slot);
            }
        }
    }
    if (kind <= 2 && Core::NativeTargetDesc::Enabled()) {
        Core::NativeTargetDesc::Observe(ctx); // E7 Task 2: shadow only, compares the target blocks with the engine's objects
    }
    slot.other_stage = kind <= 2 && (Rd<u64>(ctx, 0x4678) | Rd<u64>(ctx, 0x4680) | Rd<u64>(ctx, 0x4688)) != 0; // F3.2: domain, geometry, hull shader (PrepareDraw)
    if (kind <= 2 && Core::NativeTargetDesc::UseOn()) {
        slot.native_targets = Core::NativeTargetDesc::PrepareDraw(ctx); // E7 (TLG_TARGET_DESC_USE): the description travels with the record
        slot.native_targets_seq = seq;
    }
    mr.Mark(1);
    slot.fixed = nullptr;
    if (kind <= 2) {
        slot.fixed = Fixed::Build(ctx, ResolveDevice());
        if (Core::HookDiff::DiffOn()) [[unlikely]] {
            Fixed::ShadowCompare(slot.fixed); // note 153
        }
    }
    mr.Mark(2);
    slot.cb_extent = synth_cb_extent;
    slot.cb_extent_mask = synth_cb_extent_mask;
    slot.db_extent = synth_db_extent;
    {
        // E3: the resources the bound views look at (the engine's ids), so the rasterizer names its targets without the register address
        const auto resource_id = [&](u64 view) -> u64 {
            if (!IsHeapPointer(view) || (view & 7) != 0) {
                return 0;
            }
            const u64 resource = Rd<u64>(view, 0x30);
            return IsHeapPointer(resource) && (resource & 7) == 0 ? Rd<u64>(resource, 0x10) : 0;
        };
        slot.target_resources = {};
        // note 103: [9 + i] the view's own id (a view is fixed at its creation: its texture, mip and slice)
        const auto view_id = [&](u64 view) -> u64 { return IsHeapPointer(view) && (view & 7) == 0 ? Rd<u64>(view, 0x10) : 0; };
        const u32 targets = std::min<u32>(Rd<u32>(ctx, Ctx::RenderTargetCount), 7);
        for (u32 i = 0; i < targets; ++i) {
            const u64 view = Rd<u64>(ctx, Ctx::RenderTargets + i * 8);
            slot.target_resources[i] = resource_id(view);
            slot.target_resources[9 + i] = slot.target_resources[i] != 0 ? view_id(view) : 0;
        }
        const u64 depth_view = Rd<u64>(ctx, Ctx::DepthStencilView);
        slot.target_resources[8] = resource_id(depth_view);
        slot.target_resources[17] = slot.target_resources[8] != 0 ? view_id(depth_view) : 0;
    }
    slot.flags = synth_flags | (table_overflow || bad_object_seen ? SpecialPipeline : 0u);
    slot.rt_info = synth_rt_info;
    slot.kind = kind;
    slot.caller = caller;
    slot.a1 = static_cast<u32>(a1);
    slot.a2 = static_cast<u32>(a2);
    slot.dbg_vs = dbg_vs;
    slot.dbg_fetch = dbg_fetch;
    slot.dbg_layout = Rd<u64>(ctx, 0x68);
    {
        u32 n = slot.count;
        const u64 vertex_shader = Rd<u64>(ctx, Ctx::VertexShader);
        const u64 pixel_shader = Rd<u64>(ctx, Ctx::PixelShader);
        synth_desc_key = {};
        slot.binding_count = 0;
        slot.geometry_id_count = 0;
        slot.bindings_overflow = false;
        slot.bindings_for = seq;
        binding_record = &slot;
        // note 179: a covered shader object's stage skips its descriptor user data (real mode), or is counted (shadow)
        slot.shader_ids = {vertex_shader != 0 ? Rd<u64>(vertex_shader, 0x10) : 0, pixel_shader != 0 ? Rd<u64>(pixel_shader, 0x10) : 0};
        slot.ud_skipped = slot.ud_would_skip = 0;
        bool skip_stage[2] = {false, false};
        if (const u32 skip_mode = SkipUserDataModeImpl(); skip_mode != 0 && kind <= 2) {
            for (u32 st = 0; st < 2; ++st) {
                const u32 covered = CoveredShader(slot.shader_ids[st], st == 0 ? slot.vs_gnm : slot.ps_gnm);
                if (covered == 2) {
                    NoteSkipUserDataImpl(5);
                } else if (covered == 1) {
                    slot.ud_would_skip |= static_cast<u8>(1u << st);
                    skip_stage[st] = skip_mode == 2;
                    NoteSkipUserDataImpl(skip_mode == 2 ? 1 : 2);
                }
            }
        }
        SynthesizeUserData(ctx, 0, vertex_shader + 0x30, slot.vs_gnm, 0x28, ShBase + 0x4c, slot.regs.data(), n, slot, skip_stage[0]);
        mr.Mark(3);
        SynthesizeUserData(ctx, 1, pixel_shader + 0x30, slot.ps_gnm, 0x3c, ShBase + 0x0c, slot.regs.data(), n, slot, skip_stage[1]);
        slot.ud_skipped = static_cast<u8>((skip_stage[0] ? 1u : 0u) | (skip_stage[1] ? 2u : 0u));
        mr.Mark(4);
        binding_record = nullptr;
        if (Core::HookDiff::DiffShadow() && kind <= 2) [[unlikely]] {
            HookDiffBindings(slot); // note 153 (shadow mode only)
        }
        slot.no_inputs = slot.binding_count == 0 && (slot.vs_gnm != 0 || slot.ps_gnm != 0) && (slot.vs_gnm == 0 || Rd<u8>(slot.vs_gnm, 3) == 0) &&
                         (slot.ps_gnm == 0 || Rd<u8>(slot.ps_gnm, 3) == 0);
        slot.desc_key = synth_desc_key;
        // draw arguments: VGT_NUM_INDICES / VGT_NUM_INSTANCES, then for indexed draws the index buffer view
        // (IT_INDEX_BASE), the base vertex and the draw packet's maximum size
        slot.args = {};
        if (kind != 2) {
            // an inlined draw (the count is only known to the draw packet) keeps the instance count the game set
            const bool unknown_count = a1 == Core::NativeDraw::UnknownDrawCount;
            if (!unknown_count) {
                slot.regs[n++] = {UconfigBase + 0x24c, static_cast<u32>(a1)};
                slot.args.mask |= DrawArgs::NumIndices;
                slot.args.num_indices = static_cast<u32>(a1);
            }
            slot.regs[n++] = {UconfigBase + 0x24d, inline_instances != 0 ? inline_instances : 1u}; // DrawIndexedCommon and DrawAuto reset the instance count
            slot.args.mask |= DrawArgs::NumInstances;
            slot.args.num_instances = inline_instances != 0 ? inline_instances : 1u;
            // PrepareDraw hands the first vertex (base vertex of an indexed draw) and the first instance to the vertex shader in the
            // user data registers its block names (bytes 0xe8 / 0xe9 of the block, 0 = not used)
            if (vertex_shader != 0) {
                const u32 vertex_location = Rd<u8>(vertex_shader + 0x30, 0xe8);
                const u32 instance_location = Rd<u8>(vertex_shader + 0x30, 0xe9);
                if (vertex_location != 0) {
                    const u32 first_vertex = inline_instances != 0 ? Rd<u32>(ctx, 0x479c) : static_cast<u32>(kind == 0 ? a3 : a2);
                    slot.regs[n++] = {ShBase + 0x4c + vertex_location, first_vertex};
                }
                if (instance_location != 0) {
                    slot.regs[n++] = {ShBase + 0x4c + instance_location, inline_instances != 0 ? Rd<u32>(ctx, 0x47a0) : 0u};
                }
            }
        }
        if (kind == 2) {
            // indirect indexed draw: the argument buffer, the index buffer view and the registers that receive the
            // base vertex / start instance (nibbles of a byte in the vertex shader)
            // ctx + 0x4acc (the stage configuration) is what PrepareDraw sets next: 0 for a vertex / pixel pipeline,
            // which is the case when no tessellation or geometry stage is bound
            if (const u64 view = Rd<u64>(ctx, 0x58); view != 0 && a1 != 0 && slot.vs_gnm != 0 && Rd<u64>(ctx, 0x4680) == 0 &&
                                                       Rd<u64>(ctx, 0x4688) == 0) {
                AddGeometryId(slot, view);
                slot.regs[n++] = {ContextBase + 0x1fa, Rd<u32>(view, 0x60) & 0xfffffffeu};
                slot.regs[n++] = {ContextBase + 0x1f9, Rd<u32>(view, 0x64) & 0xff};
                slot.regs[n++] = {ContextBase + 0x102, Rd<u32>(ctx, 0x64)};
                slot.regs[n++] = {ContextBase + 0x29e, Rd<u32>(view, 0x68)};
                slot.args.mask |= DrawArgs::IndexBase | DrawArgs::IndexType | DrawArgs::MaxIndexSize;
                slot.args.index_base_lo = Rd<u32>(view, 0x60) & 0xfffffffeu;
                slot.args.index_base_hi = Rd<u32>(view, 0x64) & 0xff;
                slot.args.index_type = Rd<u32>(ctx, 0x64);
                slot.args.max_index_size = Rd<u32>(view, 0x68);
                const u64 args = Rd<u64>(a1, 0x30);
                slot.args_addr = (args & 0xfffffff8ull) | ((args >> 32) & 0xff) << 32;
                const u32 locations = Rd<u8>(slot.vs_gnm, 0x27);
                constexpr u32 VertexStageSgprBase = 0x4c;
                slot.vertex_sgpr = (locations & 0xf) == 0 ? 0 : (locations & 0xf) + VertexStageSgprBase;
                slot.instance_sgpr = (locations >> 4) == 0 ? 0 : (locations >> 4) + VertexStageSgprBase;
                if (Rd<u32>(ctx, 0x60) != 0x39) {
                    slot.flags |= SpecialPipeline;
                    synth_reason |= ReasonIndexType;
                }
            } else {
                slot.flags |= SpecialPipeline;
                synth_reason |= ReasonIndirectView | (Rd<u64>(ctx, 0x58) == 0 ? 0x1000u : 0u) | (a1 == 0 ? 0x2000u : 0u) |
                                (slot.vs_gnm == 0 ? 0x4000u : 0u) | (Rd<u64>(ctx, 0x4680) != 0 || Rd<u64>(ctx, 0x4688) != 0 ? 0x8000u : 0u);
            }
        }
        if (kind == 0) {
            if (const u64 view = Rd<u64>(ctx, 0x58); view != 0) {
                AddGeometryId(slot, view);
                slot.regs[n++] = {ContextBase + 0x1fa, Rd<u32>(view, 0x60) & 0xfffffffeu};
                slot.regs[n++] = {ContextBase + 0x1f9, Rd<u32>(view, 0x64) & 0xff};
                slot.regs[n++] = {ContextBase + 0x102, Rd<u32>(ctx, 0x64)};
                slot.args.mask |= DrawArgs::IndexBase | DrawArgs::IndexType;
                slot.args.index_base_lo = Rd<u32>(view, 0x60) & 0xfffffffeu;
                slot.args.index_base_hi = Rd<u32>(view, 0x64) & 0xff;
                slot.args.index_type = Rd<u32>(ctx, 0x64);
                if (Rd<u32>(ctx, 0x60) != 0x39) {
                    slot.flags |= SpecialPipeline;
                    synth_reason |= ReasonIndexType;
                }
            }
            slot.regs[n++] = {ContextBase + 0x29e, static_cast<u32>(a1)};
            slot.args.mask |= DrawArgs::MaxIndexSize;
            slot.args.max_index_size = static_cast<u32>(a1);
        }
        if (slot.unsupported_inputs != 0) {
            slot.flags |= SpecialPipeline;
            synth_reason |= ReasonUnsupportedInput;
        }
        slot.count = n;
        slot.reason = synth_reason | (table_overflow ? ReasonTableOverflow : 0u) | (bad_object_seen ? ReasonBadObject : 0u);
    }
    GroupRegisters(slot);
    slot.hook_pipeline = 0;
    slot.hook_plan_state = 0;
    slot.seq.store(seq, std::memory_order_release);
    return seq;
}

/// Guest thread: the record of a dispatch from the device context's compute stage (the shader at ctx + 0x4670,
/// resource tables of API stage 5, unordered access views at ctx + 0x2098): the user data registers and the
/// program registers the compute constant update engine writes, and the dispatch arguments.
u64 ShadowBuildRecordImpl(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    auto* saved = v2_collect;
    v2_collect = nullptr;
    const u64 seq = Guarded([&] { return MakeRecord(ctx, kind, a1, a2, a3, 0); });
    v2_collect = saved;
    return seq;
}

u32 CompareRecordsImpl(u64 seq_a, u64 seq_b, std::vector<std::string>& out) {
    const auto& a = Slot(seq_a);
    const auto& b = Slot(seq_b);
    u32 differences = 0;
    const auto note = [&](std::string text) {
        ++differences;
        out.push_back(std::move(text));
    };
    if (a.kind != b.kind) {
        note("kind");
    }
    if (a.flags != b.flags) {
        note(fmt::format("flags {:#x} / {:#x}", a.flags, b.flags));
    }
    if (a.reason != b.reason) {
        note(fmt::format("reason {:#x} / {:#x}", a.reason, b.reason));
    }
    if (a.desc_key != b.desc_key) {
        note("descriptor key");
    }
    if (a.cb_extent != b.cb_extent || a.cb_extent_mask != b.cb_extent_mask || a.db_extent != b.db_extent) {
        note("render target extents");
    }
    if (a.fixed != b.fixed) {
        note("fixed state object");
    }
    // registers that point to a per draw table differ by address: leave them out
    std::array<bool, 65536> skip{};
    for (u32 i = 0; i < a.check_count && i < a.checks.size(); ++i) {
        const u32 reg = a.checks[i].reg;
        if (reg < skip.size()) {
            skip[reg] = true;
        }
        if (reg + 1 < skip.size()) {
            skip[reg + 1] = true;
        }
    }
    if (a.count != b.count) {
        note(fmt::format("register count {} / {}", a.count, b.count));
    } else {
        for (u32 i = 0; i < a.count; ++i) {
            if (a.regs[i].index != b.regs[i].index) {
                note(fmt::format("register #{} index {:#x} / {:#x}", i, a.regs[i].index, b.regs[i].index));
                break;
            }
            if (a.regs[i].value != b.regs[i].value && !(a.regs[i].index < skip.size() && skip[a.regs[i].index])) {
                note(fmt::format("register {:#x} value {:#x} / {:#x}", a.regs[i].index, a.regs[i].value, b.regs[i].value));
            }
        }
    }
    if (a.binding_count != b.binding_count || a.bindings_overflow != b.bindings_overflow) {
        note(fmt::format("binding count {} / {}", a.binding_count, b.binding_count));
    } else {
        for (u32 i = 0; i < a.binding_count; ++i) {
            const auto& x = a.bindings[i];
            const auto& y = b.bindings[i];
            if (x.stage != y.stage || x.kind != y.kind || x.offset != y.offset || x.slot != y.slot || x.dwords != y.dwords || x.table_sgpr != y.table_sgpr || x.id != y.id ||
                std::memcmp(x.words, y.words, sizeof(x.words)) != 0) {
                note(fmt::format("binding {} (stage {} kind {} slot {} offset {:#x} id {:#x} / id {:#x})", i, x.stage, x.kind, x.slot, x.offset, x.id, y.id));
                break;
            }
        }
    }
    if (a.geometry_id_count != b.geometry_id_count || std::memcmp(a.geometry_ids.data(), b.geometry_ids.data(), a.geometry_id_count * sizeof(u64)) != 0) {
        note(fmt::format("geometry ids ({} / {})", a.geometry_id_count, b.geometry_id_count));
    }
    return differences;
}

u64 MakeComputeRecord(u64 ctx, u64 x, u64 y, u64 z, u64 caller) {
    const u64 seq = TakeSeq();
    BeginTables(seq);
    auto& slot = Slot(seq);
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.unsupported_inputs = 0;
    slot.unsupported_mask = 0;
    synth_flags = 0;
    synth_fetch_address = 0;
    slot.kind = 3;
    slot.caller = caller;
    slot.a1 = static_cast<u32>(x);
    slot.a2 = static_cast<u32>(y);
    slot.rt_info = 0;
    slot.dbg_vs = slot.dbg_fetch = slot.dbg_layout = 0;
    slot.ps_gnm = 0;
    const u64 shader = Rd<u64>(ctx, 0x4670);
    const u64 gnm = shader ? Rd<u64>(shader, 0x120) : 0;
    slot.vs_gnm = gnm;
    u32 n = 0;
    if (gnm == 0) {
        synth_flags |= NoVertexShader;
    } else {
        const u64 regs = gnm + 8;
        const auto cs_reg = [&](u32 dword, u32 value) { slot.regs[n++] = {Core::NativeDraw::ComputeRegisterBase + dword, value}; };
        cs_reg(0x00, (u32(Rd<u8>(ctx, 0x13015)) * 8 & 0x18) + 1); // dispatch initiator
        cs_reg(0x01, static_cast<u32>(x));
        cs_reg(0x02, static_cast<u32>(y));
        cs_reg(0x03, static_cast<u32>(z));
        cs_reg(0x07, Rd<u32>(regs, 16)); // COMPUTE_NUM_THREAD_X / Y / Z
        cs_reg(0x08, Rd<u32>(regs, 20));
        cs_reg(0x09, Rd<u32>(regs, 24));
        cs_reg(0x0c, Rd<u32>(regs, 0)); // COMPUTE_PGM_LO / HI: the shader bind
        cs_reg(0x0d, 0);
        cs_reg(0x12, Rd<u32>(regs, 8)); // COMPUTE_PGM_RSRC1 / RSRC2
        cs_reg(0x13, Rd<u32>(regs, 12));
        slot.binding_count = 0;
        slot.geometry_id_count = 0;
        slot.bindings_overflow = false;
        slot.bindings_for = seq;
        binding_record = &slot;
        SynthesizeUserData(ctx, 5, shader + 0x30, gnm, 0x28, Core::NativeDraw::ComputeRegisterBase + 0x40, slot.regs.data(),
                           n, slot);
        binding_record = nullptr;
    }
    slot.flags = (table_overflow || bad_object_seen ? SpecialPipeline : 0u) | synth_flags | (slot.unsupported_inputs != 0 ? SpecialPipeline : 0u);
    slot.count = n;
    FlightRecordMade(seq, slot.kind, slot.caller); // L1
    slot.seq.store(seq, std::memory_order_release);
    return seq;
}

/// Guest thread: the record of a dispatch of the game's async compute context (JsComputeContext, the SDK's lightweight
/// compute constant update engine at +0xa0). The engine objects (shader at +0x1d10, samplers +0x2178, constant buffers
/// +0x21f8, shader resource views +0x1d18, unordered access views +0x2118) are described to the shader through user
/// data: small descriptors go straight into the user data registers, the others into a table (the engine's staging
/// copy at +0x138 holds its content) that a register points to. Returns 0 when this dispatch needs the game's own path.
thread_local u32 asc_fail; ///< source line of the check that made MakeAscRecord give up (diagnostics)

/// Append / consume counters the dispatch initializes before it runs: the game writes the value into the GDS counter with a
/// DMA packet; with execution a GDS fill record does.
struct CounterInit {
    u32 index;
    u32 value;
};
thread_local std::array<CounterInit, 8> asc_counter_inits;
thread_local u32 asc_counter_init_count;

u64 MakeAscRecord(u64 jcc, u64 x, u64 y, u64 z, u64 caller) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    asc_fail = 0;
    asc_counter_init_count = 0;
    const u64 cs_obj = Rd<u64>(jcc, 0x1d10);
    const u64 gnm = valid(cs_obj) ? Rd<u64>(cs_obj, 0x120) : 0;
    if (!valid(cs_obj) || !valid(gnm) || Rd<u8>(jcc, 0x1c7c) == 0) {
        asc_fail = __LINE__;
        return 0;
    }
    const u64 offs = cs_obj + 0x130;
    const u32 table_dwords = Rd<u16>(offs, 0);
    if (table_dwords > 0x600) {
        asc_fail = __LINE__;
        return 0;
    }
    const u64 seq = TakeSeq();
    BeginTables(seq);
    auto& slot = Slot(seq);
    slot.binding_count = 0;
    slot.geometry_id_count = 0;
    slot.bindings_overflow = false;
    slot.bindings_for = seq;
    binding_record = &slot;
    struct BindingScope {
        ~BindingScope() { binding_record = nullptr; }
    } binding_scope;
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.unsupported_inputs = 0;
    slot.unsupported_mask = 0;
    slot.kind = 3;
    slot.caller = caller;
    slot.a1 = static_cast<u32>(x);
    slot.a2 = static_cast<u32>(y);
    slot.rt_info = 0;
    slot.dbg_vs = slot.dbg_fetch = slot.dbg_layout = 0;
    slot.ps_gnm = 0;
    slot.vs_gnm = gnm;
    u32 n = 0;
    const auto cs_reg = [&](u32 dword, u32 value) { slot.regs[n++] = {Core::NativeDraw::ComputeRegisterBase + dword, value}; };
    const u64 shader_regs = gnm + 8;
    cs_reg(0x00, ((Rd<u8>(gnm, 0x24) & 3u) << 3) + 1); // dispatch initiator
    cs_reg(0x01, static_cast<u32>(x));
    cs_reg(0x02, static_cast<u32>(y));
    cs_reg(0x03, static_cast<u32>(z));
    cs_reg(0x07, Rd<u32>(shader_regs, 16)); // COMPUTE_NUM_THREAD_X / Y / Z
    cs_reg(0x08, Rd<u32>(shader_regs, 20));
    cs_reg(0x09, Rd<u32>(shader_regs, 24));
    cs_reg(0x0c, Rd<u32>(shader_regs, 0)); // COMPUTE_PGM_LO / HI
    cs_reg(0x0d, 0);
    cs_reg(0x12, Rd<u32>(shader_regs, 8)); // COMPUTE_PGM_RSRC1 / RSRC2
    cs_reg(0x13, Rd<u32>(shader_regs, 12));
    // the descriptor table: the engine's staging copy with this dispatch's descriptors placed in it
    u32* table = AllocTable(std::max(table_dwords, 4u));
    std::memcpy(table, reinterpret_cast<const void*>(jcc + 0x138), table_dwords * sizeof(u32));
    bool ok = true;
    const auto place = [&](u16 offset, const u32* source, u32 dwords) {
        if (offset == 0xffff) {
            return;
        }
        const u32 index = offset & 0x3fff;
        if ((offset & 0x8000) != 0) {
            if (index + dwords > 16) { // only 16 user data registers exist
                ok = false; asc_fail = __LINE__;
                return;
            }
            for (u32 k = 0; k < dwords; ++k) {
                cs_reg(0x40 + index + k, source[k]);
            }
        } else if (index + dwords <= table_dwords) {
            std::memcpy(table + index, source, dwords * sizeof(u32));
        } else {
            ok = false; asc_fail = __LINE__;
        }
    };
    // the engine hands the shader up to four pointers into the staging table (user data registers `offs[8 + k]`, at dword offsets `offs[0x16 / 0x1a / 0x1c / 0x1e]`) and, in some layouts, one
    // for the whole table (`offs[7]`): a table index entry is reached through the pointer whose table starts at the largest offset not above it
    const auto table_for = [&](u32 tag, u32& table_base) -> u32 {
        table_base = 0;
        if (tag == 0xffff || (tag & 0x8000) != 0) {
            return Rd<u8>(offs, 7);
        }
        static constexpr std::array<u32, 4> starts{0x16, 0x1a, 0x1c, 0x1e};
        const u32 index = tag & 0x3fff;
        u32 best = 0xff;
        bool found = false;
        for (u32 k = 0; k < 4; ++k) {
            const u32 sgpr = Rd<u8>(offs, 8 + k);
            const u32 start = Rd<u16>(offs, starts[k]);
            if (sgpr != 0xff && start <= index && (!found || start >= table_base)) {
                best = sgpr;
                table_base = start;
                found = true;
            }
        }
        if (!found) {
            table_base = 0;
            return Rd<u8>(offs, 7);
        }
        return best;
    };
    std::array<u32, 8> descriptor;
    const auto read_descriptor = [&](u64 address, u32 dwords) {
        for (u32 k = 0; k < dwords; ++k) {
            descriptor[k] = Rd<u32>(address, k * 4);
        }
    };
    for (u32 mask = Rd<u32>(cs_obj, 0xe4), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // samplers
        if ((mask & 1) != 0) {
            const u64 sampler = Rd<u64>(jcc, 0x2178 + index * 8);
            if (!valid(sampler)) {
                ok = false; asc_fail = __LINE__;
                break;
            }
            read_descriptor(sampler + 0x64, 4);
            NoteDescriptor(5, 3, descriptor.data());
            SetLastDescriptorObject(sampler, true);
            { u32 table_base = 0; const u32 table_sgpr = table_for(Rd<u16>(offs, 0x142 + index * 2), table_base); NoteBinding(5, 3, index, Rd<u16>(offs, 0x142 + index * 2), descriptor.data(), 4, table_sgpr, TaggedOffsets, table_base); }
            place(Rd<u16>(offs, 0x142 + index * 2), descriptor.data(), 4);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, 0xe0), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // constant buffers
        if ((mask & 1) != 0) {
            const u64 buffer = Rd<u64>(jcc, 0x21f8 + index * 8);
            if (!valid(buffer)) {
                ok = false; asc_fail = __LINE__;
                break;
            }
            read_descriptor(buffer + 0x60, 4);
            NoteDescriptor(5, 1, descriptor.data());
            SetLastDescriptorObject(buffer);
            { u32 table_base = 0; const u32 table_sgpr = table_for(Rd<u16>(offs, 0x162 + index * 2), table_base); NoteBinding(5, 1, index, Rd<u16>(offs, 0x162 + index * 2), descriptor.data(), 4, table_sgpr, TaggedOffsets, table_base); }
            place(Rd<u16>(offs, 0x162 + index * 2), descriptor.data(), 4);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, 0xf0), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // shader resource views
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, 0x1d18 + index * 8);
            if (!valid(view)) {
                ok = false; asc_fail = __LINE__;
                break;
            }
            const u32 kind = Rd<u32>(view, 0x44);
            if (kind == 0xb || kind == 1) { // buffer: the engine rewrites two fields of its V# first
                descriptor[0] = Rd<u32>(view, 0x78);
                descriptor[1] = (Rd<u32>(view, 0x7c) & 0xffff0fffu) | 0xb000u;
                descriptor[2] = Rd<u32>(view, 0x80);
                descriptor[3] = (Rd<u32>(view, 0x84) & 0xc7ffffffu) | 0x18000000u;
                NoteDescriptor(5, 1, descriptor.data());
                SetLastDescriptorObject(view);
                { u32 table_base = 0; const u32 table_sgpr = table_for(Rd<u16>(offs, 0x22 + index * 2), table_base); NoteBinding(5, 1, index, Rd<u16>(offs, 0x22 + index * 2), descriptor.data(), 4, table_sgpr, TaggedOffsets, table_base); }
                place(Rd<u16>(offs, 0x22 + index * 2), descriptor.data(), 4);
            } else {
                read_descriptor(view + 0x58, 8);
                NoteDescriptor(5, 2, descriptor.data());
                SetLastDescriptorObject(view);
                { u32 table_base = 0; const u32 table_sgpr = table_for(Rd<u16>(offs, 0x22 + index * 2), table_base); NoteBinding(5, 2, index, Rd<u16>(offs, 0x22 + index * 2), descriptor.data(), 8, table_sgpr, TaggedOffsets, table_base); }
                place(Rd<u16>(offs, 0x22 + index * 2), descriptor.data(), 8);
            }
        }
    }
    u32 counter_range = Rd<u32>(jcc, 0x1940);
    for (u32 mask = Rd<u32>(cs_obj, 0x100), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // unordered access views
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, 0x2118 + index * 8);
            if (!valid(view)) {
                ok = false; asc_fail = __LINE__;
                break;
            }
            if (Rd<u32>(view, 0x44) == 1) {
                read_descriptor(view + 0x74, 4);
                NoteDescriptor(5, 1, descriptor.data());
                SetLastDescriptorObject(view);
                { u32 table_base = 0; const u32 table_sgpr = table_for(Rd<u16>(offs, 0x122 + index * 2), table_base); NoteBinding(5, 1, index, Rd<u16>(offs, 0x122 + index * 2), descriptor.data(), 4, table_sgpr, TaggedOffsets, table_base); }
                place(Rd<u16>(offs, 0x122 + index * 2), descriptor.data(), 4);
                if ((Rd<u8>(view, 0x50) & 2) != 0) {
                    if (const u32 init = Rd<u32>(jcc, 0x2158 + index * 4); init != 0xffffffffu) {
                        if (asc_counter_init_count >= asc_counter_inits.size()) {
                            ok = false; asc_fail = __LINE__;
                            break;
                        }
                        asc_counter_inits[asc_counter_init_count++] = {index, init};
                    }
                    if (Rd<u8>(offs, 0xd) != 0xff) {
                        counter_range = Rd<u32>(jcc, 0x22f8) << 16 | 0x10;
                    }
                }
            } else {
                read_descriptor(view + 0x54, 8);
                NoteDescriptor(5, 2, descriptor.data());
                SetLastDescriptorObject(view);
                { u32 table_base = 0; const u32 table_sgpr = table_for(Rd<u16>(offs, 0x122 + index * 2), table_base); NoteBinding(5, 2, index, Rd<u16>(offs, 0x122 + index * 2), descriptor.data(), 8, table_sgpr, TaggedOffsets, table_base); }
                place(Rd<u16>(offs, 0x122 + index * 2), descriptor.data(), 8);
            }
        }
    }
    if (!ok || table_overflow) {
        if (asc_fail == 0) {
            asc_fail = __LINE__;
        }
        return 0;
    }
    // what the flush of the constant update engine puts into user data: pointers into the table and two immediates
    const u64 table_address = reinterpret_cast<u64>(table);
    u32 checks = 0;
    const auto pointer = [&](u32 start, u64 address, u32 dwords) {
        if (start == 0xff) {
            return;
        }
        if (start + 2 > 16 || checks >= slot.checks.size()) { // outside the 16 user data registers: not a layout we know
            ok = false; asc_fail = __LINE__;
            return;
        }
        slot.checks[checks] = {Core::NativeDraw::ComputeRegisterBase + 0x40 + start, 20 + checks, dwords, address, 0, {~0ull, ~0ull}};
        ++checks;
    };
    pointer(Rd<u8>(offs, 7), table_address, table_dwords);
    static constexpr std::array<u32, 4> table_offsets{0x16, 0x1a, 0x1c, 0x1e};
    for (u32 k = 0; k < 4; ++k) {
        const u32 offset = Rd<u16>(offs, table_offsets[k]);
        pointer(Rd<u8>(offs, 8 + k), table_address + offset * 4ull, offset < table_dwords ? table_dwords - offset : 0);
    }
    for (const u32 start : {Rd<u8>(offs, 0xc), Rd<u8>(offs, 0xd), Rd<u8>(offs, 0xe)}) {
        if (start != 0xff && start + 2 > 16) {
            ok = false; asc_fail = __LINE__;
        }
    }
    if (!ok) {
        asc_fail = __LINE__;
        return 0;
    }
    if (const u32 start = Rd<u8>(offs, 0xc); start != 0xff) {
        const u64 global_table = Rd<u64>(jcc, 0x118);
        cs_reg(0x40 + start, static_cast<u32>(global_table));
        cs_reg(0x40 + start + 1, static_cast<u32>(global_table >> 32));
    }
    if (const u32 start = Rd<u8>(offs, 0xd); start != 0xff) {
        cs_reg(0x40 + start, counter_range);
    }
    if (const u32 start = Rd<u8>(offs, 0xe); start != 0xff) {
        cs_reg(0x40 + start, Rd<u32>(jcc, 0x1944));
    }
    slot.check_count = checks;
    slot.flags = 0;
    slot.count = n;
    FlightRecordMade(seq, slot.kind, slot.caller); // L1
    slot.seq.store(seq, std::memory_order_release);
    return seq;
}

/// Guest thread: the record of a CsCopyBufferDwords dispatch. The state is fully given by the arguments and the device's
/// copy shader: the source buffer is the shader resource of slot 0, the destination the RW resource of slot 0, both
/// described by V# words built from the addresses. No program packets are written by the game's path for this one
/// beyond the shader bind, so the record carries the program registers too.
u64 MakeCopyRecord(u64 ctx, u64 destination, u64 source, u64 bytes, u64 caller, bool async_context = false) {
    const u64 seq = TakeSeq();
    BeginTables(seq);
    auto& slot = Slot(seq);
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.unsupported_inputs = 0;
    slot.unsupported_mask = 0;
    synth_flags = 0;
    slot.kind = 3;
    slot.caller = caller;
    slot.a1 = (static_cast<u32>(bytes) + 3) >> 2;
    slot.a2 = 1;
    if (!async_context) {
        slot.copy_destination = destination;
        slot.copy_source = source;
        slot.copy_bytes = static_cast<u32>(bytes);
    }
    slot.rt_info = 0;
    slot.dbg_vs = slot.dbg_fetch = slot.dbg_layout = 0;
    slot.ps_gnm = 0;
    const VAddr image = image_base.load(std::memory_order_relaxed);
    const u64 device = image ? Rd<u64>(image + 0x6b03540 - 0x1000000, 0) : 0;
    const u64 gnm = device ? Rd<u64>(device, 0x120) : 0;
    slot.vs_gnm = gnm;
    u32 n = 0;
    if (gnm == 0) {
        synth_flags |= NoVertexShader;
    } else {
        const u64 regs = gnm + 8;
        const u32 words = (static_cast<u32>(bytes) + 3) >> 2;
        const auto cs_reg = [&](u32 dword, u32 value) {
            slot.regs[n++] = {Core::NativeDraw::ComputeRegisterBase + dword, value};
        };
        cs_reg(0x00, async_context ? ((Rd<u8>(gnm, 0x24) & 3u) << 3) + 1 : (u32(Rd<u8>(ctx, 0x13015)) * 8 & 0x18) + 1);
        cs_reg(0x01, (words + 0x3f) >> 6);
        cs_reg(0x02, 1);
        cs_reg(0x03, 1);
        cs_reg(0x07, Rd<u32>(regs, 16));
        cs_reg(0x08, Rd<u32>(regs, 20));
        cs_reg(0x09, Rd<u32>(regs, 24));
        cs_reg(0x0c, Rd<u32>(regs, 0));
        cs_reg(0x0d, 0);
        cs_reg(0x12, Rd<u32>(regs, 8));
        cs_reg(0x13, Rd<u32>(regs, 12));
        // the async context describes the source like the destination (read-write flags)
        const std::array<u32, 4> source_descriptor{static_cast<u32>(source),
                                                   static_cast<u32>(source >> 32) & 0xfff | (async_context ? 0x47000u : 0x40000u), words,
                                                   async_context ? 0x18024004u : 0x20024004u};
        const std::array<u32, 4> destination_descriptor{static_cast<u32>(destination),
                                                        static_cast<u32>(destination >> 32) & 0xfff | 0x47000, words,
                                                        0x18024004};
        std::array<u32, 16> sgpr{};
        for (u32 i = 0; i < Rd<u8>(gnm, 3) && i < 40; ++i) {
            const u64 e = gnm + 0x28 + i * 4;
            const u32 type = Rd<u8>(e, 0);
            const u32 slot_index = Rd<u8>(e, 1);
            const u32 start = Rd<u8>(e, 2);
            if (start > 12) {
                ++slot.unsupported_inputs;
            } else if ((type == 0 || type == 4) && slot_index == 0) {
                const auto& descriptor = type == 0 ? source_descriptor : destination_descriptor;
                for (u32 k = 0; k < 4; ++k) {
                    sgpr[start + k] = descriptor[k];
                }
                for (u32 k = 0; k < 4; ++k) {
                    cs_reg(0x40 + start + k, descriptor[k]);
                }
            } else if (type == 26) {
                const u64 table = Rd<u64>(ctx, async_context ? 0x118 : 0x12f30);
                cs_reg(0x40 + start, static_cast<u32>(table));
                cs_reg(0x40 + start + 1, static_cast<u32>(table >> 32));
            } else {
                ++slot.unsupported_inputs;
            }
        }
    }
    slot.flags = (table_overflow || bad_object_seen ? SpecialPipeline : 0u) | synth_flags | (slot.unsupported_inputs != 0 ? SpecialPipeline : 0u);
    slot.count = n;
    FlightRecordMade(seq, slot.kind, slot.caller); // L1
    slot.seq.store(seq, std::memory_order_release);
    return seq;
}

/// Guest thread: the record of a JsDeviceContext::CopyResource of a two dimensional texture (a compute dispatch of the
/// device's copy shader for the destination's format: shader resource = the source subresource, constant buffer = the
/// source size at the subresource's mip, RW resource = the destination subresource). Returns 0 when the arguments are not
/// the plain case.
/// The T# of a resource's subresource as the game's copy functions hand it to their copy shader.
void ResourceTextureDescriptor(u64 resource, u32 subresource, bool writable, std::array<u32, 8>& t) {
    for (u32 k = 0; k < 8; ++k) {
        t[k] = Rd<u32>(resource, 0x70 + k * 4);
    }
    const u32 mips = t[3] > 0xdfffffffu ? 1u : ((t[3] >> 16) & 0xf) + 1;
    if (((t[3] >> 28) | 1) != 0xf) {
        const u32 mip = (subresource % mips) & 0xf;
        t[3] = (mip << 16) | (mip << 12) | (t[3] & 0xfff00fffu);
    }
    const u32 slice = subresource / mips;
    t[5] = ((slice & 0x1fff) << 13) | (slice & 0x1fff) | (t[5] & 0xfc000000u);
    if (writable) {
        t[3] &= ~(1u << 26);
        t[1] = (t[1] & 0x3fffff3fu) | 0xc0000040u;
    }
}

/// The record of the texture copy dispatch (the game's copy shader: a T# in, a T# out, the extent as constants).
/// F5: with `source_resource` and `destination_resource` (the engine's resources behind the two T#) the record names its three
/// bindings (source image, destination image, the extent constants), so the dispatch binds from the record and not from the flat user data.
thread_local MapUpload t_map_upload{}; ///< note 173: set by MakeMapUploadRecord around its MakeUploadRecord call

u64 MakeUploadRecord(u64 ctx, const std::array<u32, 8>& srv, const std::array<u32, 8>& uav, u32 width, u32 height, u64 caller, bool readback = false,
                     u64 source_resource = 0, u64 destination_resource = 0, bool source_is_scratch = false, u32 source_sub = 0, u32 destination_sub = 0) {
    const VAddr image = image_base.load(std::memory_order_relaxed);
    if (image == 0 || width == 0 || height == 0) {
        return 0;
    }
    const u32 format_bits = (uav[1] >> 20) & 0x3f;
    const u32 class_entry = format_bits < 0x3d ? Rd<u32>(image + 0x25e0520 - 0x1000000, format_bits * 4) : 0;
    const u64 shader_index = format_bits < 0x3d ? static_cast<u64>(static_cast<s64>(static_cast<s32>(class_entry) + 3)) : 3;
    if (shader_index > 12) {
        return 0;
    }
    const u64 device = Rd<u64>(image + 0x6b034e0 - 0x1000000, shader_index * 8);
    const u64 gnm = device ? Rd<u64>(device, 0x120) : 0;
    if (gnm == 0) {
        return 0;
    }
    const u64 seq = TakeSeq();
    BeginTables(seq);
    auto& slot = Slot(seq);
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.unsupported_inputs = 0;
    slot.unsupported_mask = 0;
    synth_flags = 0;
    slot.kind = 3;
    slot.caller = caller;
    slot.a1 = (width + 7) >> 3;
    slot.a2 = (height + 7) >> 3;
    slot.rt_info = 0;
    slot.dbg_vs = slot.dbg_fetch = slot.dbg_layout = 0;
    slot.ps_gnm = 0;
    slot.vs_gnm = gnm;
    u32 n = 0;
    const auto cs_reg = [&](u32 dword, u32 value) { slot.regs[n++] = {Core::NativeDraw::ComputeRegisterBase + dword, value}; };
    const u64 program = gnm + 8;
    cs_reg(0x00, (u32(Rd<u8>(ctx, 0x13015)) * 8 & 0x18) + 1);
    cs_reg(0x01, slot.a1);
    cs_reg(0x02, slot.a2);
    cs_reg(0x03, 1);
    cs_reg(0x07, Rd<u32>(program, 16));
    cs_reg(0x08, Rd<u32>(program, 20));
    cs_reg(0x09, Rd<u32>(program, 24));
    cs_reg(0x0c, Rd<u32>(program, 0));
    cs_reg(0x0d, 0);
    cs_reg(0x12, Rd<u32>(program, 8));
    cs_reg(0x13, Rd<u32>(program, 12));
    u32* constants = AllocTable(8);
    constants[0] = width;
    constants[4] = height;
    constants[1] = constants[2] = constants[3] = constants[5] = constants[6] = constants[7] = 0;
    const u64 constants_address = reinterpret_cast<u64>(constants);
    const std::array<u32, 2> constant_descriptor_tail{2u, 0x20077facu};
    std::array<u32, 16> eud{};
    u32 eud_dwords = 0;
    bool have_eud_pointer = false;
    u32 eud_pointer_sgpr = 0;
    u32 checks = 0;
    const auto put = [&](u32 start, const u32* words, u32 size) {
        for (u32 k = 0; k < size; ++k) {
            const u32 reg = start + k;
            if (reg < 16) {
                cs_reg(0x40 + reg, words[k]);
            } else if (reg - 16 < eud.size()) {
                eud[reg - 16] = words[k];
                eud_dwords = std::max(eud_dwords, reg - 16 + 1);
            } else {
                ++slot.unsupported_inputs;
            }
        }
    };
    // (a Map upload reads a linear scratch of the engine's: no engine object behind the source, its binding has id 0)
    const bool name_bindings = destination_resource != 0 && (source_resource != 0 || source_is_scratch);
    if (name_bindings) {
        slot.binding_count = 0;
        slot.geometry_id_count = 0;
        slot.bindings_overflow = false;
        slot.bindings_for = seq;
        binding_record = &slot;
    }
    // a descriptor goes into the list at its flat offset (an offset from 16 on is the extended user data, as in the other record builders)
    const auto name = [&](u32 kind, u64 object, u32 start, const u32* words, u32 dwords, u32 subresource = 0, bool written = false) {
        if (!name_bindings) {
            return;
        }
        SetLastDescriptorObject(object);
        if (kind == 2 && last_descriptor_object.view_id == 0 && Core::ViewTable::StorageMode() != 0) {
            // note 113: no view object; the texture, the subresource and read or write name the T# exactly
            last_descriptor_object.view_id = Core::ViewTable::SubresourceKey(last_descriptor_object.id, subresource, written);
        }
        AddRecordBinding(5, kind, 0, start, words, dwords);
    };
    for (u32 i = 0; i < Rd<u8>(gnm, 3) && i < 40; ++i) {
        const u64 e = gnm + 0x28 + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot_index = Rd<u8>(e, 1);
        const u32 start = Rd<u8>(e, 2);
        const u32 size = (Rd<u8>(e, 3) & 1) ? 8 : 4;
        if (type == 27) {
            have_eud_pointer = true;
            eud_pointer_sgpr = start;
        } else if (slot_index != 0 || (type != 0 && type != 2 && type != 4) || (type != 2 && size != 8)) {
            ++slot.unsupported_inputs;
        } else if (type == 0) {
            put(start, srv.data(), 8);
            name(2, source_resource, start, srv.data(), 8, source_sub, false);
        } else if (type == 4) {
            put(start, uav.data(), 8);
            name(2, destination_resource, start, uav.data(), 8, destination_sub, true);
        } else if (start + 4 > 16 || checks >= slot.checks.size()) {
            ++slot.unsupported_inputs;
        } else {
            // the constant buffer descriptor holds the address of the constants: compared by content
            slot.checks[checks++] = {Core::NativeDraw::ComputeRegisterBase + 0x40 + start, 30, 8, constants_address, 0, {~0ull, ~0ull}, 0x100000};
            put(start + 2, constant_descriptor_tail.data(), 2);
            // the words the dispatch will hold once the check wrote the address (as TakeExecDraw does)
            const u64 window = ArenaWindowAddress(reinterpret_cast<const void*>(constants_address));
            const std::array<u32, 4> constant_words{static_cast<u32>(window), static_cast<u32>(window >> 32) | 0x100000u, constant_descriptor_tail[0],
                                                    constant_descriptor_tail[1]};
            name(1, 0, start, constant_words.data(), 4);
        }
    }
    binding_record = nullptr;
    if (have_eud_pointer) {
        if (eud_pointer_sgpr + 2 > 16 || checks >= slot.checks.size() || eud_dwords == 0) {
            ++slot.unsupported_inputs;
        } else {
            u32* table = AllocTable(eud_dwords);
            std::memcpy(table, eud.data(), eud_dwords * sizeof(u32));
            slot.checks[checks++] = {Core::NativeDraw::ComputeRegisterBase + 0x40 + eud_pointer_sgpr, 27, eud_dwords,
                                     reinterpret_cast<u64>(table), 0, {~0ull, ~0ull}};
        }
    } else if (eud_dwords != 0) {
        ++slot.unsupported_inputs;
    }
    slot.check_count = checks;
    slot.count = n;
    slot.readback = readback;
    slot.flags = (table_overflow || bad_object_seen ? SpecialPipeline : 0u) | synth_flags | (slot.unsupported_inputs != 0 ? SpecialPipeline : 0u);
    FlightRecordMade(seq, slot.kind, slot.caller); // L1
    slot.map_upload = t_map_upload; // note 173 (zero for every other upload record)
    slot.map_upload.seq = t_map_upload.scratch != 0 ? seq : 0;
    slot.seq.store(seq, std::memory_order_release);
    return seq;
}

bool TakeMapUploadImpl(u64 seq, MapUpload& out) {
    out = {};
    const auto& slot = Slot(seq);
    if (seq == 0 || slot.seq.load(std::memory_order_acquire) != seq || slot.map_upload.seq != seq) {
        return false;
    }
    out = slot.map_upload;
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        out = {};
        return false;
    }
    return true;
}

u64 MakeCopyResourceRecord(u64 ctx, u64 destination, u32 destination_sub, u64 source, u32 source_sub, u64 caller) {
    std::array<u32, 8> srv{}, uav{};
    ResourceTextureDescriptor(destination, destination_sub, true, uav);
    ResourceTextureDescriptor(source, source_sub, false, srv);
    const u32 source_mips = Rd<u32>(source, 0x188);
    if (source_mips == 0) {
        return 0;
    }
    const u32 mip_shift = (source_sub % source_mips) & 0x1f;
    const bool readback = Core::NativeResources::ResourceUsage(destination) == 3;
    return MakeUploadRecord(ctx, srv, uav, Rd<u32>(source, 0x180) >> mip_shift, Rd<u32>(source, 0x184) >> mip_shift, caller, readback, source, destination, false, source_sub, destination_sub);
}

/// Guest thread: the record of FUN_02485c00 with a source of several different dwords: the device's copy-with-wrap shader
/// (destination[i] = source[i mod size]; the variant for a power-of-two size is a mask) with the destination as read-write
/// buffer, the source as buffer and a constant buffer holding the element count and the size mask. `writer` is the draw
/// context's command buffer structure (context + 0x47c0).
u64 MakeFillPatternRecord(u64 writer, u64 destination, u32 count, u64 source, u32 size, u64 caller) {
    const u64 ctx = writer - 0x47c0;
    const VAddr image = image_base.load(std::memory_order_relaxed);
    if (image == 0 || count == 0 || size == 0) {
        return 0;
    }
    const bool power_of_two = ((size - 1) & size) == 0;
    const u64 device = Rd<u64>(image + (power_of_two ? 0x6b03550 : 0x6b03548) - 0x1000000, 0);
    const u64 gnm = device ? Rd<u64>(device, 0x120) : 0;
    if (gnm == 0) {
        return 0;
    }
    const u64 seq = TakeSeq();
    BeginTables(seq);
    auto& slot = Slot(seq);
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.unsupported_inputs = 0;
    slot.unsupported_mask = 0;
    synth_flags = 0;
    slot.kind = 3;
    slot.caller = caller;
    slot.a1 = (count + 0x3f) >> 6;
    slot.a2 = 1;
    if (size <= 4) {
        slot.fill_destination = destination;
        slot.fill_bytes = count * 4;
        slot.fill_dwords = size;
        for (u32 k = 0; k < size; ++k) {
            slot.fill_pattern[k] = Rd<u32>(source, k * 4);
        }
    }
    slot.rt_info = 0;
    slot.dbg_vs = slot.dbg_fetch = slot.dbg_layout = 0;
    slot.ps_gnm = 0;
    slot.vs_gnm = gnm;
    u32 n = 0;
    const auto cs_reg = [&](u32 dword, u32 value) { slot.regs[n++] = {Core::NativeDraw::ComputeRegisterBase + dword, value}; };
    const u64 program = gnm + 8;
    cs_reg(0x00, (u32(Rd<u8>(ctx, 0x13015)) * 8 & 0x18) + 1);
    cs_reg(0x01, slot.a1);
    cs_reg(0x02, 1);
    cs_reg(0x03, 1);
    cs_reg(0x07, Rd<u32>(program, 16));
    cs_reg(0x08, Rd<u32>(program, 20));
    cs_reg(0x09, Rd<u32>(program, 24));
    cs_reg(0x0c, Rd<u32>(program, 0));
    cs_reg(0x0d, 0);
    cs_reg(0x12, Rd<u32>(program, 8));
    cs_reg(0x13, Rd<u32>(program, 12));
    const std::array<u32, 4> uav{static_cast<u32>(destination), static_cast<u32>(destination >> 32) & 0xfff | 0x47000, count, 0x18024004u};
    const std::array<u32, 4> srv{static_cast<u32>(source), static_cast<u32>(source >> 32) & 0xfff | 0x40000, size, 0x20024004u};
    u32* constants = AllocTable(4);
    constants[0] = count;
    constants[1] = size - (power_of_two ? 1u : 0u);
    constants[2] = constants[3] = 0;
    const u64 constants_address = reinterpret_cast<u64>(constants);
    const std::array<u32, 2> constant_descriptor_tail{1u, 0x20077facu};
    std::array<u32, 16> eud{};
    u32 eud_dwords = 0;
    bool have_eud_pointer = false;
    u32 eud_pointer_sgpr = 0;
    u32 checks = 0;
    const auto put = [&](u32 start, const u32* words, u32 words_count) {
        for (u32 k = 0; k < words_count; ++k) {
            const u32 reg = start + k;
            if (reg < 16) {
                cs_reg(0x40 + reg, words[k]);
            } else if (reg - 16 < eud.size()) {
                eud[reg - 16] = words[k];
                eud_dwords = std::max(eud_dwords, reg - 16 + 1);
            } else {
                ++slot.unsupported_inputs;
            }
        }
    };
    for (u32 i = 0; i < Rd<u8>(gnm, 3) && i < 40; ++i) {
        const u64 e = gnm + 0x28 + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot_index = Rd<u8>(e, 1);
        const u32 start = Rd<u8>(e, 2);
        const bool big = (Rd<u8>(e, 3) & 1) != 0;
        if (type == 27) {
            have_eud_pointer = true;
            eud_pointer_sgpr = start;
        } else if (type == 26) {
            const u64 table = Rd<u64>(ctx, 0x12f30);
            const std::array<u32, 2> words{static_cast<u32>(table), static_cast<u32>(table >> 32)};
            put(start, words.data(), 2);
        } else if (slot_index != 0 || big || (type != 0 && type != 2 && type != 4)) {
            ++slot.unsupported_inputs;
        } else if (type == 0) {
            put(start, srv.data(), 4);
        } else if (type == 4) {
            put(start, uav.data(), 4);
        } else if (start + 4 > 16 || checks >= slot.checks.size()) {
            ++slot.unsupported_inputs;
        } else {
            // the constant buffer descriptor holds the address of the constants: compared by content
            slot.checks[checks++] = {Core::NativeDraw::ComputeRegisterBase + 0x40 + start, 31, 2, constants_address, 0, {~0ull, ~0ull}, 0x100000};
            put(start + 2, constant_descriptor_tail.data(), 2);
        }
    }
    if (have_eud_pointer) {
        if (eud_pointer_sgpr + 2 > 16 || checks >= slot.checks.size() || eud_dwords == 0) {
            ++slot.unsupported_inputs;
        } else {
            u32* table = AllocTable(eud_dwords);
            std::memcpy(table, eud.data(), eud_dwords * sizeof(u32));
            slot.checks[checks++] = {Core::NativeDraw::ComputeRegisterBase + 0x40 + eud_pointer_sgpr, 27, eud_dwords,
                                     reinterpret_cast<u64>(table), 0, {~0ull, ~0ull}};
        }
    } else if (eud_dwords != 0) {
        ++slot.unsupported_inputs;
    }
    slot.check_count = checks;
    slot.count = n;
    slot.flags = (table_overflow || bad_object_seen ? SpecialPipeline : 0u) | synth_flags | (slot.unsupported_inputs != 0 ? SpecialPipeline : 0u);
    FlightRecordMade(seq, slot.kind, slot.caller); // L1
    slot.seq.store(seq, std::memory_order_release);
    return seq;
}

struct VerifyStats {
    std::mutex mutex;
    u64 draws_checked{};
    u64 draws_missing{};
    u64 registers_compared{};
    u64 mismatches{};
    u64 draws_with_mismatch{};
    u64 draws_flagged{};
    u64 compute_checked{};
    u64 compute_differ{};
    u64 compute_flagged{};
    u64 draws_clean_mismatch{};
    std::array<u64, 4> flag_counts{};
    std::unordered_map<u64, u64> index_type_pairs;
    std::unordered_map<u32, u64> rt_odd_info;
    std::map<std::tuple<u64, u32, u32, u32>, u64> flagged_causes; ///< caller, flags, reason bits, unsupported input types -> draws
    std::map<std::pair<u64, bool>, u64> callers; ///< draw call return address, differs
    struct PerReg {
        u64 count{};
        u32 expected{};
        u32 actual{};
    };
    std::unordered_map<u32, PerReg> by_register;
    std::unordered_map<u32, PerReg> by_register_cs; ///< differences of dispatch records
    std::unordered_map<u32, u64> uncovered; ///< registers that changed between draws without being in the record
    std::unordered_map<u32, std::pair<u32, u32>> uncovered_values; ///< last value and the one before
    u64 last_log_ns{};
} verify_stats;

}  // namespace

void VerifyRecord(u64 seq, const u32* reg_array) {
    NoteConsumed(seq);
    auto& slot = Slot(seq);
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        std::scoped_lock lk{verify_stats.mutex};
        ++verify_stats.draws_missing;
        return;
    }
    // copy: the guest thread may reuse the slot while this is compared
    std::array<SynthReg, MaxSynthRegs> regs = slot.regs;
    u32 count = slot.count;
    const u64 vs_gnm = slot.vs_gnm;
    const u64 ps_gnm = slot.ps_gnm;
    const u32 flags = slot.flags;
    const u32 reason = slot.reason;
    const u32 unsupported_types = slot.unsupported_mask;
    const u32 record_kind = slot.kind;
    const u64 caller = slot.caller;
    const u32 rt_info = slot.rt_info;
    const u64 dbg_vs = slot.dbg_vs;
    const u64 dbg_fetch = slot.dbg_fetch;
    const u64 dbg_layout = slot.dbg_layout;
    u32 check_count = slot.check_count;
    auto checks = slot.checks;
    const u32 unsupported = slot.unsupported_inputs;
    const u32 unsupported_mask = slot.unsupported_mask;
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        std::scoped_lock lk{verify_stats.mutex};
        ++verify_stats.draws_missing;
        return;
    }
    std::scoped_lock lk{verify_stats.mutex};
    auto& s = verify_stats;
    auto& by_reg = record_kind == 3 ? s.by_register_cs : s.by_register;
    ++s.draws_checked;
    bool any = false;
    bool critical = false;
    {
        static std::map<u64, u32> caller_dumps;
        u32& dumped_for_caller = caller_dumps[caller];
        if (dumped_for_caller < (flags == 0 ? 12u : 2u)) {
            std::string diff;
            u32 differing = 0;
            for (u32 i = 0; i < count; ++i) {
                if (reg_array[regs[i].index] != regs[i].value && regs[i].index != ShBase + 0x4a) {
                    ++differing;
                    if (differing <= 30) {
                        diff += fmt::format(" {:#x}:{:x}/{:x}", regs[i].index, regs[i].value, reg_array[regs[i].index]);
                    }
                }
            }
            if (differing > 0 && count > 0) {
                ++dumped_for_caller;
                const VAddr base = image_base.load(std::memory_order_relaxed);
                LOG_INFO(Core, "native draw diff: caller {:#x} kind {} count {} actual count {} flags {} regs differ {} (built/actual):{}",
                         base ? caller - base + 0x1000000 : caller, slot.kind, slot.a1,
                         record_kind == 3 ? 0u : reg_array[UconfigBase + 0x24c], flags, differing, diff);
            }
        }
    }
    for (u32 i = 0; i < count; ++i) {
        ++s.registers_compared;
        const u32 actual = reg_array[regs[i].index];
        if (actual != regs[i].value) {
            critical |= regs[i].index != ShBase + 0x4a;
            if (regs[i].index == ShBase + 0x4c || regs[i].index == ShBase + 0x4a) {
                static u32 fetch_dumps = 0;
                static std::map<u64, u32> fetch_dumped_vs;
                if (fetch_dumps < 200 && dbg_vs != 0 && fetch_dumped_vs[dbg_vs]++ < 2) {
                    ++fetch_dumps;
                    const auto rd = [](u64 base, u64 off) { return base ? Rd<u64>(base, off) : u64{0}; };
                    const u64 alt = rd(dbg_vs + 0x330, 0xe0);
                    LOG_INFO(Core,
                             "native fetch diff: layout {:#x} caller {:#x} reg {:#x} vs {:#x} variant420 {:#x} fetch_obj {:#x} built {:#x} actual {:#x}/{:#x} "
                             "obj30 {:#x} 38 {:#x} 40 {:#x} 48 {:#x} | variant330 obj {:#x}: 30 {:#x} 40 {:#x}",
                             dbg_layout, caller, regs[i].index, dbg_vs, rd(dbg_vs, 0x420), dbg_fetch, regs[i].value, actual, reg_array[ShBase + 0x4d],
                             rd(dbg_fetch, 0x30), rd(dbg_fetch, 0x38), rd(dbg_fetch, 0x40), rd(dbg_fetch, 0x48), alt,
                             rd(alt, 0x30), rd(alt, 0x40));
                }
            }
            if (regs[i].index == ContextBase + 0x29f) {
                ++s.index_type_pairs[(u64(regs[i].value) << 32) | actual];
            }
            ++s.mismatches;
            any = true;
            auto& r = by_reg[regs[i].index];
            ++r.count;
            r.expected = regs[i].value;
            r.actual = actual;
        }
    }
    // tables the user data points to: compare their content
    for (u32 c = 0; c < check_count; ++c) {
        ++s.registers_compared;
        const auto& check = checks[c];
        const u64 ptr = ((u64(reg_array[check.reg + 1]) << 32) | reg_array[check.reg]) & 0x0000ffffffffffffull;
        bool same = false;
        u32 first_actual = 0;
        if (ptr != 0 && Core::Memory::Instance()->IsValidMapping(ptr, check.dwords * 4)) {
            if (check.entry_dwords == 0) {
                same = std::memcmp(reinterpret_cast<const void*>(check.address), reinterpret_cast<const void*>(ptr),
                                   check.dwords * 4) == 0;
            } else {
                same = true;
                for (u32 slot = 0; slot < check.dwords / check.entry_dwords && same; ++slot) {
                    if (slot < 128 && ((check.slot_mask[slot >> 6] >> (slot & 63)) & 1) != 0) {
                        same = std::memcmp(reinterpret_cast<const u32*>(check.address) + slot * check.entry_dwords,
                                           reinterpret_cast<const void*>(ptr + slot * check.entry_dwords * 4),
                                           check.entry_dwords * 4) == 0;
                    }
                }
            }
            first_actual = Rd<u32>(ptr, 0);
        }
        if (!same) {
            critical = true;
            static u32 table_dumps = 0;
            static std::map<std::pair<u64, u32>, u32> table_dumped;
            if (ptr != 0 && table_dumps < 300 && table_dumped[{caller, check.reg}]++ < 2 && Core::Memory::Instance()->IsValidMapping(ptr, check.dwords * 4)) {
                ++table_dumps;
                std::string text;
                for (u32 k = 0; k < check.dwords && k < 48; ++k) {
                    const u32 b = Rd<u32>(check.address, k * 4);
                    const u32 a = Rd<u32>(ptr, k * 4);
                    text += b == a ? fmt::format(" {:x}", a) : fmt::format(" [{}:{:x}/{:x}]", k, b, a);
                }
                const VAddr image = image_base.load(std::memory_order_relaxed);
                LOG_INFO(Core, "native table diff: caller {:#x} kind {} reg {:#x} dwords {} used {:#x}/{:#x} (built/actual):{}",
                         image ? caller - image + 0x1000000 : caller, check.kind, check.reg, check.dwords, check.slot_mask[0],
                         check.slot_mask[1], text);
            }
            ++s.mismatches;
            any = true;
            auto& r = by_reg[0x90000000u + check.kind * 0x100 + (check.reg & 0xff)];
            ++r.count;
            r.expected = Rd<u32>(check.address, 0);
            r.actual = first_actual;
        }
    }
    if (unsupported != 0) {
        auto& r = by_reg[0x91000000u];
        r.count += unsupported;
        for (u32 bit = 0; bit < 32; ++bit) {
            if ((unsupported_mask >> bit) & 1) {
                ++by_reg[0x91000100u + bit].count;
            }
        }
    }
    if (record_kind != 3) {
        constexpr u32 ContextFirst = 0xA000, ContextCount = 0x400, ShFirst = 0x2C00, ShCount = 0x280, UconfigFirst = 0xC200,
                      UconfigCount = 0x80;
        constexpr u32 Total = ContextCount + ShCount + UconfigCount;
        static std::array<u32, Total> previous{};
        static std::array<u64, Total> covered_in{};
        static u64 stamp = 0;
        static bool have_previous = false;
        ++stamp;
        const auto slot_of = [](u32 index) -> u32 {
            if (index >= ContextFirst && index < ContextFirst + ContextCount) {
                return index - ContextFirst;
            }
            if (index >= ShFirst && index < ShFirst + ShCount) {
                return ContextCount + index - ShFirst;
            }
            if (index >= UconfigFirst && index < UconfigFirst + UconfigCount) {
                return ContextCount + ShCount + index - UconfigFirst;
            }
            return Total;
        };
        for (u32 i = 0; i < count; ++i) {
            if (const u32 slot_index = slot_of(regs[i].index); slot_index < Total) {
                covered_in[slot_index] = stamp;
            }
        }
        for (u32 c = 0; c < check_count; ++c) {
            for (u32 k = 0; k < 2; ++k) {
                if (const u32 slot_index = slot_of(checks[c].reg + k); slot_index < Total) {
                    covered_in[slot_index] = stamp;
                }
            }
        }
        for (u32 slot_index = 0; slot_index < Total; ++slot_index) {
            const u32 index = slot_index < ContextCount ? ContextFirst + slot_index
                              : slot_index < ContextCount + ShCount ? ShFirst + slot_index - ContextCount
                                                                    : UconfigFirst + slot_index - ContextCount - ShCount;
            const u32 value = reg_array[index];
            if (have_previous && flags == 0 && value != previous[slot_index] && covered_in[slot_index] != stamp) {
                ++s.uncovered[index];
                if (index == ShFirst + 0x0c || index == ShFirst + 0x54 || index == ShFirst + 0x58) {
                    static std::array<u32, 3> sgpr_dumps{};
                    u32& dumped_count = sgpr_dumps[index == ShFirst + 0x0c ? 0 : index == ShFirst + 0x54 ? 1 : 2];
                    if (dumped_count < 8) {
                        ++dumped_count;
                        const u64 gnm = index == ShFirst + 0x0c ? ps_gnm : vs_gnm;
                        std::string inputs, ud;
                        for (u32 k = 0; gnm && k < Rd<u8>(gnm, 3) && k < 40; ++k) {
                            const u64 e = gnm + (index == ShFirst + 0x0c ? 0x3c : 0x28) + k * 4;
                            inputs += fmt::format("[{} s{} r{} f{}]", Rd<u8>(e, 0), Rd<u8>(e, 1), Rd<u8>(e, 2), Rd<u8>(e, 3));
                        }
                        const u32 base = index == ShFirst + 0x0c ? ShFirst + 0x0c : ShFirst + 0x4c;
                        for (u32 k = 0; k < 16; ++k) {
                            ud += fmt::format(" {:x}", reg_array[base + k]);
                        }
                        LOG_INFO(Core, "native uncovered user data {:#x}: shader {:#x} inputs {} | actual{}", index, gnm,
                                 inputs, ud);
                    }
                }
                s.uncovered_values[index] = {value, previous[slot_index]};
            }
            previous[slot_index] = value;
        }
        have_previous = true;
    }
    s.draws_with_mismatch += any;
    s.draws_flagged += flags != 0;
    if (record_kind == 3) {
        ++s.compute_checked;
        s.compute_differ += any;
        s.compute_flagged += flags != 0;
    }
    ++s.callers[{caller, critical}];
    if (flags & OddRenderTarget) {
        ++s.rt_odd_info[rt_info];
    }
    if (flags != 0 && record_kind != 3) {
        ++s.flagged_causes[{caller, flags, reason, unsupported_types}];
    }
    for (u32 bit = 0; bit < 4; ++bit) {
        s.flag_counts[bit] += (flags >> bit) & 1;
    }
    s.draws_clean_mismatch += any && flags == 0;
    {
        // the first draws of each distinct vertex/pixel shader pair: input table and the actual user data
        static std::unordered_map<u64, u32> dumped;
        const u64 pair = vs_gnm * 31 + ps_gnm;
        if (dumped.size() < 60 && vs_gnm && dumped.emplace(pair, 0).second) {
            const auto dump_inputs = [&](u64 gnm, u64 inputs_offset) {
                std::string text;
                const u32 n_inputs = Rd<u8>(gnm, 3);
                for (u32 i = 0; i < n_inputs && i < 40; ++i) {
                    const u64 e = gnm + inputs_offset + i * 4;
                    text += fmt::format("[{} s{} r{} f{}]", Rd<u8>(e, 0), Rd<u8>(e, 1), Rd<u8>(e, 2), Rd<u8>(e, 3));
                }
                return text;
            };
            std::string vs_ud, ps_ud;
            for (u32 i = 0; i < 16; ++i) {
                vs_ud += fmt::format(" {:x}", reg_array[ShBase + 0x4c + i]);
                ps_ud += fmt::format(" {:x}", reg_array[ShBase + 0x0c + i]);
            }
            std::string ps_words, ps_inputs_cntl;
            for (u32 i = 0; ps_gnm && i < 40; ++i) {
                ps_words += fmt::format(" {:x}", Rd<u32>(ps_gnm, i * 4));
            }
            for (u32 i = 0; i < 12; ++i) {
                ps_inputs_cntl += fmt::format(" {:x}", reg_array[ContextBase + 0x191 + i]);
            }
            LOG_INFO(Core, "native ps words: gnm {:#x}:{} | actual 0x191..:{}", ps_gnm, ps_words, ps_inputs_cntl);
            LOG_INFO(Core, "native shader dump: vs {:#x} inputs {} | actual vs user data{} | ps {:#x} inputs {} | actual ps user data{}",
                     vs_gnm, dump_inputs(vs_gnm, 0x28), vs_ud, ps_gnm, ps_gnm ? dump_inputs(ps_gnm, 0x3c) : std::string{}, ps_ud);
        }
    }

    const u64 now = NowNs();
    if (now - s.last_log_ns > 5'000'000'000ull) {
        if (s.last_log_ns != 0) {
            std::vector<std::pair<u32, VerifyStats::PerReg>> top(s.by_register.begin(), s.by_register.end());
            std::ranges::sort(top, [](const auto& a, const auto& b) { return a.second.count > b.second.count; });
            LOG_INFO(Core,
                     "native front end check: {} draws checked, {} without record, {} registers compared, {} differ "
                     "({} draws with a difference)",
                     s.draws_checked, s.draws_missing, s.registers_compared, s.mismatches, s.draws_with_mismatch);
            LOG_INFO(Core, "native front end check: dispatches: {} checked, {} differ, {} cannot run natively",
                     s.compute_checked, s.compute_differ, s.compute_flagged);
            LOG_INFO(Core,
                     "native front end check: {} draws cannot run natively (no vertex shader {}, no fetch object {}, odd "
                     "render target {}, special pipeline {}); {} of the others differ",
                     s.draws_flagged, s.flag_counts[0], s.flag_counts[1], s.flag_counts[2], s.flag_counts[3],
                     s.draws_clean_mismatch);
            for (size_t k = 0; k < top.size() && k < 12; ++k) {
                LOG_INFO(Core, "native front end check: register {:#x} differs {} times (last: built {:#x}, actual {:#x})",
                         top[k].first, top[k].second.count, top[k].second.expected, top[k].second.actual);
            }
            {
                std::vector<std::pair<u32, VerifyStats::PerReg>> top_cs(s.by_register_cs.begin(), s.by_register_cs.end());
                std::ranges::sort(top_cs, [](const auto& x, const auto& y) { return x.second.count > y.second.count; });
                for (size_t k = 0; k < top_cs.size() && k < 6; ++k) {
                    LOG_INFO(Core, "native front end check: dispatch register {:#x} differs {} times (last: built {:#x}, actual {:#x})",
                             top_cs[k].first, top_cs[k].second.count, top_cs[k].second.expected, top_cs[k].second.actual);
                }
            }
            for (const auto& [pair, count] : s.index_type_pairs) {
                LOG_INFO(Core, "native front end check: index type built {:#x} actual {:#x}: {} draws", pair >> 32,
                         pair & 0xffffffff, count);
            }
            {
                std::vector<std::pair<u64, std::tuple<u64, u32, u32, u32>>> causes;
                for (const auto& [key, count] : s.flagged_causes) {
                    causes.emplace_back(count, key);
                }
                std::ranges::sort(causes, [](const auto& x, const auto& y) { return x.first > y.first; });
                const VAddr image = image_base.load(std::memory_order_relaxed);
                for (size_t k = 0; k < causes.size() && k < 14; ++k) {
                    const auto& [caller_address, cause_flags, cause_reason, cause_types] = causes[k].second;
                    LOG_INFO(Core, "native front end check: cannot run natively: caller {:#x} flags {:#x} reason {:#x} unsupported types {:#x}: {} draws",
                             image ? caller_address - image + 0x1000000 : caller_address, cause_flags, cause_reason, cause_types, causes[k].first);
                }
                s.flagged_causes.clear();
            }
            for (const auto& [info, count] : s.rt_odd_info) {
                LOG_INFO(Core, "native front end check: odd render targets: count {} views {:#x} empty blocks {:#x}: {} draws",
                         info & 0xff, (info >> 8) & 0xff, (info >> 16) & 0xff, count);
            }
            {
                const VAddr base = image_base.load(std::memory_order_relaxed);
                std::vector<std::pair<u64, u64>> bad;
                for (const auto& [key, count] : s.callers) {
                    if (key.second) {
                        const u64 total = count + s.callers[{key.first, false}];
                        bad.push_back({key.first, count * 1000000 + total});
                    }
                }
                std::ranges::sort(bad, [](const auto& x, const auto& y) { return x.second > y.second; });
                for (size_t k = 0; k < bad.size() && k < 6; ++k) {
                    LOG_INFO(Core, "native front end check: draws called from {:#x} differ {} of {}",
                             base ? bad[k].first - base + 0x1000000 : bad[k].first, bad[k].second / 1000000,
                             bad[k].second % 1000000);
                }
            }
            std::vector<std::pair<u32, u64>> gaps(s.uncovered.begin(), s.uncovered.end());
            std::ranges::sort(gaps, [](const auto& x, const auto& y) { return x.second > y.second; });
            std::string gap_text;
            for (size_t k = 0; k < gaps.size() && k < 90; ++k) {
                const auto v = s.uncovered_values[gaps[k].first];
                gap_text += fmt::format("\n  {:#x}: {} draws (last {:#x} was {:#x})", gaps[k].first, gaps[k].second,
                                        v.first, v.second);
            }
            LOG_INFO(Core, "native front end gaps ({} registers changed outside the record, register:draws):{}",
                     gaps.size(), gap_text);
        }
        s.draws_checked = s.draws_missing = s.registers_compared = s.mismatches = s.draws_with_mismatch = 0;
        s.draws_flagged = s.draws_clean_mismatch = 0;
        s.compute_checked = s.compute_differ = s.compute_flagged = 0;
        s.flag_counts = {};
        s.by_register.clear();
        s.by_register_cs.clear();
        s.uncovered.clear();
        s.index_type_pairs.clear();
        s.callers.clear();
        s.rt_odd_info.clear();
        s.uncovered_values.clear();
        s.last_log_ns = now;
    }
}

void VerifyComputeRecord(u64 seq, const u32* cs_dwords) {
    VerifyRecord(seq, cs_dwords - ComputeRegisterBase);
}

namespace {

/// Appends the register writes of `packets` to `out`; false when something else is in them. `strict_nops`: padding must be
/// plain (no markers, tags or flips).
bool ParseStateSequence(const u32* packets, u32 dwords, StateTemplate& out, bool strict_nops, bool log) {
    for (u32 at = 0; at < dwords;) {
        const u32 header = packets[at];
        if ((header >> 30) != 3) {
            return false;
        }
        const u32 opcode = (header >> 8) & 0xff;
        const u32 size = ((header >> 16) & 0x3fff) + 2;
        if (at + size > dwords) {
            if (opcode == 0x10 && !strict_nops) {
                return true; // padding that runs to the end of the buffer
            }
            if (log) {
                LOG_INFO(Core, "hardware state sequence: packet {:#x} at dword {} of {} runs past the table", opcode, at, dwords);
            }
            return false;
        }
        switch (opcode) {
        case 0x10: // NOP
            if (strict_nops && size > 2 && ((packets[at + 1] >> 16) == 0x6875 || packets[at + 1] == VideoCore::NativeTagMagic)) {
                return false;
            }
            break;
        case 0x28: // CONTEXT_CONTROL
        case 0x58: // ACQUIRE_MEM
            break;
        case 0x12:
            out.writes.push_back({StateWrite::ClearState, 0, 0});
            break;
        case 0x2f:
            out.writes.push_back({StateWrite::NumInstances, 0, packets[at + 1]});
            break;
        case 0x2a:
            out.writes.push_back({StateWrite::IndexType, 0, packets[at + 1]});
            break;
        case 0x69:
        case 0x76:
        case 0x79: {
            const u32 offset = packets[at + 1];
            const u8 kind = opcode == 0x69 ? StateWrite::Context : opcode == 0x76 ? StateWrite::Sh : StateWrite::Uconfig;
            for (u32 k = 0; k + 2 < size; ++k) {
                // colour and depth target registers carry a trailing extent hint the packet handler reads
                if (kind == StateWrite::Context && ((offset + k >= 0x318 && offset + k < 0x3a0) || (offset + k >= 0x10 && offset + k < 0x20))) {
                    if (log) {
                        LOG_INFO(Core, "hardware state sequence: target register {:#x} is written", offset + k);
                    }
                    return false;
                }
                out.writes.push_back({kind, offset + k, packets[at + 2 + k]});
            }
            break;
        }
        default:
            if (log) {
                LOG_INFO(Core, "hardware state sequence: unsupported packet {:#x} at dword {}", opcode, at);
            }
            return false;
        }
        at += size;
    }
    return true;
}

} // namespace

const StateTemplate* HardwareStateTemplate(const u32* prefix, u32 prefix_dwords, const u32* sequence, u32 sequence_dwords) {
    static std::mutex mutex;
    static std::map<const u32*, std::unique_ptr<StateTemplate>> templates;
    std::lock_guard lock{mutex};
    if (const auto it = templates.find(sequence); it != templates.end()) {
        return it->second.get();
    }
    auto result = std::make_unique<StateTemplate>();
    const bool supported = ParseStateSequence(prefix, prefix_dwords, *result, false, true) &&
                           ParseStateSequence(sequence, sequence_dwords, *result, false, true);
    if (!supported) {
        LOG_INFO(Core, "hardware state sequence {} is not a plain register sequence: it stays packets", static_cast<const void*>(sequence));
    }
    const StateTemplate* out = supported ? result.get() : nullptr;
    templates[sequence] = supported ? std::move(result) : nullptr;
    return out;
}

const StateTemplate* IndirectStateTemplate(const u32* packets, u32 dwords) {
    struct Entry {
        std::unique_ptr<StateTemplate> state;
        u32 dwords{};
    };
    static std::mutex mutex;
    static std::unordered_map<u64, Entry> templates;
    u64 hash = 0xcbf29ce484222325ull ^ dwords;
    for (u32 i = 0; i < dwords; ++i) {
        hash = (hash ^ packets[i]) * 0x100000001b3ull;
    }
    std::lock_guard lock{mutex};
    if (const auto it = templates.find(hash); it != templates.end()) {
        return it->second.dwords == dwords ? it->second.state.get() : nullptr;
    }
    if (templates.size() > 256) {
        return nullptr; // the buffers are not constant: stop spending time on them
    }
    auto result = std::make_unique<StateTemplate>();
    const bool supported = ParseStateSequence(packets, dwords, *result, true, false);
    if (supported) {
        LOG_INFO(Core, "indirect buffer of {} dwords is a constant state sequence: {} register writes", dwords, result->writes.size());
    }
    Entry entry;
    entry.dwords = dwords;
    if (supported) {
        entry.state = std::move(result);
    }
    const StateTemplate* out = entry.state.get();
    templates.emplace(hash, std::move(entry));
    return out;
}

u32 RecordDrawCount(u64 seq) {
    auto& slot = Slot(seq);
    const u32 count = slot.a1;
    return slot.seq.load(std::memory_order_acquire) == seq ? count : 0xffffffffu;
}

u32 RecordUserData(u64 seq, u32* vs, u32* ps) {
    auto& slot = Slot(seq);
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        return 0xffffffffu;
    }
    u32 vs_mask = 0, ps_mask = 0;
    for (u32 i = 0; i < slot.count; ++i) {
        const u32 index = slot.regs[i].index;
        if (index - VsUserDataRegister < 16) {
            vs[index - VsUserDataRegister] = slot.regs[i].value;
            vs_mask |= 1u << (index - VsUserDataRegister);
        } else if (index - PsUserDataRegister < 16) {
            ps[index - PsUserDataRegister] = slot.regs[i].value;
            ps_mask |= 1u << (index - PsUserDataRegister);
        }
    }
    return vs_mask | (ps_mask << 16);
}

u32 RecordRegisterWith(u64 seq, u32 value, u32* count) {
    auto& slot = Slot(seq);
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        *count = 0;
        return 0xfffffffeu;
    }
    *count = slot.count;
    for (u32 i = 0; i < slot.count; ++i) {
        if (slot.regs[i].value == value) {
            return slot.regs[i].index;
        }
    }
    return 0xffffffffu;
}

u64 RecordCaller(u64 seq) {
    auto& slot = Slot(seq);
    return slot.seq.load(std::memory_order_acquire) == seq ? slot.caller : 0;
}

bool RecordReadsBack(u64 seq) {
    auto& slot = Slot(seq);
    return slot.seq.load(std::memory_order_acquire) == seq && slot.readback;
}

bool IsArenaWindow(u64 address, u64 size) {
    const u64 offset = address - ArenaWindowBase;
    return table_arena && offset < TableArenaBytes && size <= TableArenaBytes - offset;
}

bool CopyFromArenaWindow(u64 address, u8* dest, u64 size) {
    const u64 offset = address - ArenaWindowBase;
    if (!table_arena || offset >= TableArenaBytes || size > TableArenaBytes - offset) {
        return false;
    }
    std::memcpy(dest, reinterpret_cast<const u8*>(table_arena.get()) + offset, size);
    return true;
}

namespace {
/// The register group of every register index (the table of the draw state's grouping, looked up once per index).
const std::array<u8, 65536>& GroupTable() {
    static const auto table = [] {
        std::array<u8, 65536> t{};
        // register file word offsets of the three banks (the record's register index is the word index)
        constexpr u32 Ctx = 0xA000, Sh = 0x2C00, Uc = 0xC000;
        const auto set = [&](u32 base, u32 first, u32 last, u32 group) {
            for (u32 r = first; r <= last; ++r) {
                t[base + r] = static_cast<u8>(group);
            }
        };
        set(Uc, 0x24c, 0x24d, GroupArguments);
        for (const u32 r : {0x29eu, 0x1f9u, 0x1fau, 0x102u}) {
            t[Ctx + r] = GroupArguments;
        }
        set(Sh, 0x48, 0x4b, GroupVsProgram);
        for (const u32 r : {0x207u, 0x1b1u, 0x1c3u, 0x2a8u, 0x2a9u}) {
            t[Ctx + r] = GroupVsProgram;
        }
        set(Sh, 0x4c, 0x5b, GroupVsUserData);
        set(Sh, 0x08, 0x0b, GroupPsProgram);
        for (const u32 r : {0x1c4u, 0x1c5u, 0x1b3u, 0x1b4u, 0x1b6u, 0x1b8u, 0x203u, 0x8fu}) {
            t[Ctx + r] = GroupPsProgram;
        }
        set(Sh, 0x0c, 0x1b, GroupPsUserData);
        set(Ctx, 0x191, 0x1b0, GroupInterpolants);
        set(Ctx, 0x000, 0x01f, GroupTargets);
        set(Ctx, 0x318, 0x38f, GroupTargets);
        return t;
    }();
    return table;
}
} // namespace

namespace {
std::atomic<u64> lazy_taken{0}, lazy_declined{0}, lazy_materialized{0};
} // namespace

static bool TakeExecDrawImpl(u64 seq, ExecDraw& out, bool typed, bool allow_lazy) {
    out.seq = seq;
    out.lazy = nullptr;
    auto& slot = Slot(seq);
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        return false;
    }
    out.binding_count = 0;
    out.bindings_complete = false;
    out.bindings_overflow = slot.bindings_for == seq && slot.bindings_overflow;
    out.geometry_id_count = 0;
    if (slot.kind <= 2 && slot.bindings_for == seq) {
        out.geometry_id_count = slot.geometry_id_count;
        for (u32 i = 0; i < slot.geometry_id_count; ++i) {
            out.geometry_ids[i] = slot.geometry_ids[i];
        }
    }
    if (slot.kind <= 2 && slot.bindings_for == seq && !slot.bindings_overflow && (slot.binding_count != 0 || slot.no_inputs)) {
        out.binding_count = slot.binding_count;
        out.bindings_complete = true;
        for (u32 i = 0; i < slot.binding_count; ++i) {
            out.bindings[i] = slot.bindings[i];
        }
    }
    u32 n = 0;
    const auto user_data_slot = [&](u32 index, u32 value) {
        if (index - VsUserDataRegister < 16) {
            out.vs_user_data[index - VsUserDataRegister] = value;
            out.vs_user_data_mask |= 1u << (index - VsUserDataRegister);
            return true;
        }
        if (index - PsUserDataRegister < 16) {
            out.ps_user_data[index - PsUserDataRegister] = value;
            out.ps_user_data_mask |= 1u << (index - PsUserDataRegister);
            return true;
        }
        return false;
    };
    const bool grouped = slot.kind <= 2 && slot.grouped != 0 && slot.grouped == slot.count && slot.count <= ExecDraw::MaxRegisters - 2 * slot.check_count;
    out.inputs_key = 0;
    // A5.3: the first registers of the record are the copy of a state package: the groups, their order and the hash of the render target inputs are the package's, only the
    // registers the record added to it (the arguments group, the user data) are sorted here
    bool lazy_done = false;
    if (allow_lazy && typed && grouped && slot.package_for == seq && slot.package != nullptr) {
        const StatePackage& p = *slot.package;
        const auto& table = GroupTable();
        std::array<u16, NumRegisterGroups> extra{};
        bool usable = p.count <= slot.count;
        for (u32 i = p.count; usable && i < slot.count; ++i) {
            const u32 g = table[slot.regs[i].index & 0xffff];
            if (g == GroupVsUserData || g == GroupPsUserData) {
                continue;
            }
            if (g == GroupTargets || g == GroupOther || g == GroupVsProgram) {
                usable = false; // the hash of the package covers these groups
                break;
            }
            ++extra[g];
        }
        if (usable) {
            out.typed = true;
            out.group_begin[0] = 0;
            std::array<u16, NumRegisterGroups> next{};
            for (u32 g = 0; g < NumRegisterGroups; ++g) {
                const u32 held = p.begin[g + 1] - p.begin[g];
                next[g] = out.group_begin[g] + held;
                out.group_begin[g + 1] = out.group_begin[g] + held + extra[g];
            }
            for (u32 i = p.count; i < slot.count; ++i) {
                if (user_data_slot(slot.regs[i].index, slot.regs[i].value)) {
                    continue;
                }
                out.regs[next[table[slot.regs[i].index & 0xffff]]++] = {slot.regs[i].index, slot.regs[i].value};
            }
            n = out.group_begin[NumRegisterGroups];
            out.grouped = n;
            out.group_sig = slot.group_sig;
            out.inputs_key = p.inputs_key;
            out.lazy = &p;
            lazy_done = true;
        } else {
            lazy_declined.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (lazy_done) {
        // nothing more: the groups are in place
    } else if (grouped) {
        // The registers go out by group (stable within a group, so the last write of a register still wins); with `typed` the user data of the two stages go into
        // the typed arrays instead.
        const auto& group_table = GroupTable();
        std::array<u8, MaxSynthRegs> group_of;
        std::array<u16, NumRegisterGroups> counts{};
        for (u32 i = 0; i < slot.count; ++i) {
            const u32 group = group_table[slot.regs[i].index & 0xffff];
            group_of[i] = static_cast<u8>(group);
            ++counts[group];
        }
        if (typed) {
            out.typed = true;
            counts[GroupVsUserData] = 0;
            counts[GroupPsUserData] = 0;
        }
        out.group_begin[0] = 0;
        for (u32 g = 0; g < NumRegisterGroups; ++g) {
            out.group_begin[g + 1] = out.group_begin[g] + counts[g];
        }
        std::array<u16, NumRegisterGroups> next{};
        for (u32 g = 0; g < NumRegisterGroups; ++g) {
            next[g] = out.group_begin[g];
        }
        for (u32 i = 0; i < slot.count; ++i) {
            if (typed && user_data_slot(slot.regs[i].index, slot.regs[i].value)) {
                continue;
            }
            out.regs[next[group_of[i]]++] = {slot.regs[i].index, slot.regs[i].value};
        }
        n = out.group_begin[NumRegisterGroups];
        out.grouped = n;
        out.group_sig = slot.group_sig;
        // what the render target inputs of the draw come from: the values of the target, other state and vertex program groups
        Hasher values;
        for (const u32 group : {static_cast<u32>(GroupTargets), static_cast<u32>(GroupOther),
                                static_cast<u32>(GroupVsProgram)}) {
            values.Add(group);
            for (u32 i = out.group_begin[group]; i < out.group_begin[group + 1]; ++i) {
                values.Add(out.regs[i].index);
                values.Add(out.regs[i].value);
            }
        }
        out.inputs_key = values.h | 1;
    } else {
        for (u32 i = 0; i < slot.count && n < ExecDraw::MaxRegisters - 2 * slot.check_count; ++i) {
            out.regs[n++] = {slot.regs[i].index, slot.regs[i].value};
        }
    }
    for (u32 c = 0; c < slot.check_count; ++c) {
        const auto& check = slot.checks[c];
        const u64 address = check.kind == 30 || check.kind == 31 ? ArenaWindowAddress(reinterpret_cast<const void*>(check.address)) : check.address;
        const u32 low = static_cast<u32>(address);
        const u32 high = static_cast<u32>(address >> 32) | check.hi_flags;
        if (out.typed && check.reg + 1 - VsUserDataRegister < 16 && user_data_slot(check.reg, low)) {
            user_data_slot(check.reg + 1, high);
            continue;
        }
        if (out.typed && check.reg + 1 - PsUserDataRegister < 16 && user_data_slot(check.reg, low)) {
            user_data_slot(check.reg + 1, high);
            continue;
        }
        out.regs[n++] = {check.reg, low};
        out.regs[n++] = {check.reg + 1, high};
    }
    out.stage_key = 0;
    if (slot.kind <= 2 && out.grouped != 0) {
        const auto& sig = out.group_sig;
        const std::array<u32, 5> needed{GroupOther, GroupVsProgram, GroupPsProgram, GroupInterpolants, GroupTargets};
        bool known = true;
        Hasher h;
        for (const u32 group : needed) {
            known &= sig[group] != 0;
            h.Add(sig[group]);
        }
        h.Add(slot.desc_key[0]);
        h.Add(slot.desc_key[1]);
        out.stage_key = known ? h.h | 1 : 0;
    }
    out.count = n;
    out.kind = slot.kind;
    out.start_index = slot.a2;
    out.a1 = slot.a1;
    out.args_addr = slot.args_addr;
    out.extra_addr = slot.extra_addr;
    out.offset = slot.a2;
    out.vertex_sgpr = slot.vertex_sgpr;
    out.cb_extent = slot.cb_extent;
    out.cb_extent_mask = slot.cb_extent_mask;
    out.db_extent = slot.db_extent;
    out.target_resources = slot.target_resources;
    out.native_targets = slot.native_targets_seq == seq ? slot.native_targets : nullptr;
    out.has_extents = slot.kind != 3;
    out.cb_extents_only = slot.kind == 4;
    out.instance_sgpr = slot.instance_sgpr;
    // a fast clear eliminate is not an ordinary draw: it keeps the register based classification
    if (slot.kind == 3 && slot.fill_dwords != 0) {
        out.fill_destination = slot.fill_destination;
        out.fill_bytes = slot.fill_bytes;
        out.fill_dwords = slot.fill_dwords;
        out.fill_pattern = slot.fill_pattern;
    }
    if (slot.kind == 3 && slot.copy_bytes != 0) {
        out.copy_destination = slot.copy_destination;
        out.copy_source = slot.copy_source;
        out.copy_bytes = slot.copy_bytes;
    }
    out.fixed = slot.kind == 4 ? nullptr : slot.fixed;
    out.args = slot.args;
    out.vs_gnm = slot.vs_gnm;
    out.ps_gnm = slot.ps_gnm;
    out.shader_ids = slot.kind <= 2 ? slot.shader_ids : std::array<u64, 2>{};
    out.hook_pipeline = slot.kind <= 2 ? slot.hook_pipeline : 0;
    out.hook_plan_state = slot.kind <= 2 ? slot.hook_plan_state : 0;
    out.ud_skipped = slot.kind <= 2 ? slot.ud_skipped : 0;
    out.ud_would_skip = slot.kind <= 2 ? slot.ud_would_skip : 0;
    out.fetch_object = slot.dbg_fetch;
    out.other_stage = slot.other_stage;
    out.dst_usage = slot.kind == 9 || slot.kind == 10 ? slot.dst_usage : ~0u;
    return slot.seq.load(std::memory_order_acquire) == seq;
}

namespace {
std::array<std::atomic<u64>, 4> g_compact{};
std::atomic<u32> g_compact_logged{0};
} // namespace

u32 CompactTakeMode() noexcept {
    static const u32 mode = [] {
        const char* e = std::getenv("TLG_COMPACT_TAKE");
        if (e == nullptr || e[0] == 0) {
            return 2u; // note 186: default 2 since 2026-11-12 (owner play p13play); LEGACY(compact_take): =0 the full record take, =1 shadow
        }
        return e[0] == '1' || e[0] == '2' ? static_cast<u32>(e[0] - '0') : 0u;
    }();
    return mode;
}
void NoteCompactTake(u32 what) noexcept {
    if (what < g_compact.size()) {
        g_compact[what].fetch_add(1, std::memory_order_relaxed);
    }
}
std::array<u64, 4> CompactTakeCounts() noexcept {
    std::array<u64, 4> out{};
    for (u32 i = 0; i < out.size(); ++i) {
        out[i] = g_compact[i].load(std::memory_order_relaxed);
    }
    return out;
}

bool TakeExecDrawCompact(u64 seq, ExecDraw& out) {
    NoteConsumed(seq);
    out.seq = seq;
    out.lazy = nullptr;
    auto& slot = Slot(seq);
    if (slot.seq.load(std::memory_order_acquire) != seq || slot.kind > 2 || slot.hook_plan_seq != seq) {
        return false;
    }
    // what the full take gives a typed draw, less the binding list, the register list and the hashes the hook made
    out.bindings_overflow = slot.bindings_for == seq && slot.bindings_overflow;
    out.binding_count = 0;
    out.bindings_complete = false;
    if (slot.bindings_for == seq && !slot.bindings_overflow && (slot.binding_count != 0 || slot.no_inputs)) {
        out.binding_count = slot.binding_count; // (the list stays in the record; the plan holds its copy)
        out.bindings_complete = true;
    }
    out.geometry_id_count = 0;
    if (slot.bindings_for == seq) {
        out.geometry_id_count = slot.geometry_id_count;
        for (u32 i = 0; i < slot.geometry_id_count; ++i) {
            out.geometry_ids[i] = slot.geometry_ids[i];
        }
    }
    out.typed = true;
    out.vs_user_data_mask = 0;
    out.ps_user_data_mask = 0;
    const auto user_data_slot = [&](u32 index, u32 value) {
        if (index - VsUserDataRegister < 16) {
            out.vs_user_data[index - VsUserDataRegister] = value;
            out.vs_user_data_mask |= 1u << (index - VsUserDataRegister);
            return true;
        }
        if (index - PsUserDataRegister < 16) {
            out.ps_user_data[index - PsUserDataRegister] = value;
            out.ps_user_data_mask |= 1u << (index - PsUserDataRegister);
            return true;
        }
        return false;
    };
    for (u32 i = 0; i < slot.count; ++i) {
        user_data_slot(slot.regs[i].index, slot.regs[i].value);
    }
    for (u32 c = 0; c < slot.check_count; ++c) {
        const auto& check = slot.checks[c];
        const u64 address = check.kind == 30 || check.kind == 31 ? ArenaWindowAddress(reinterpret_cast<const void*>(check.address)) : check.address;
        if ((check.reg + 1 - VsUserDataRegister < 16 || check.reg + 1 - PsUserDataRegister < 16) && user_data_slot(check.reg, static_cast<u32>(address))) {
            user_data_slot(check.reg + 1, static_cast<u32>(address >> 32) | check.hi_flags);
        }
    }
    out.count = 0;
    out.grouped = slot.count != 0 ? slot.count : 1;
    out.group_sig = slot.group_sig;
    {
        const std::array<u32, 5> needed{GroupOther, GroupVsProgram, GroupPsProgram, GroupInterpolants, GroupTargets};
        bool known = true;
        Hasher h;
        for (const u32 group : needed) {
            known &= slot.group_sig[group] != 0;
            h.Add(slot.group_sig[group]);
        }
        h.Add(slot.desc_key[0]);
        h.Add(slot.desc_key[1]);
        out.stage_key = known ? h.h | 1 : 0;
    }
    out.inputs_key = slot.hook_inputs_key;
    out.kind = slot.kind;
    out.start_index = slot.a2;
    out.a1 = slot.a1;
    out.args_addr = slot.args_addr;
    out.extra_addr = slot.extra_addr;
    out.offset = slot.a2;
    out.vertex_sgpr = slot.vertex_sgpr;
    out.cb_extent = slot.cb_extent;
    out.cb_extent_mask = slot.cb_extent_mask;
    out.db_extent = slot.db_extent;
    out.target_resources = slot.target_resources;
    out.native_targets = slot.native_targets_seq == seq ? slot.native_targets : nullptr;
    out.has_extents = true;
    out.cb_extents_only = false;
    out.instance_sgpr = slot.instance_sgpr;
    out.fixed = slot.fixed;
    out.args = slot.args;
    out.vs_gnm = slot.vs_gnm;
    out.ps_gnm = slot.ps_gnm;
    out.shader_ids = slot.shader_ids;
    out.hook_pipeline = slot.hook_pipeline;
    out.hook_plan_state = slot.hook_plan_state;
    out.ud_skipped = slot.ud_skipped;
    out.ud_would_skip = slot.ud_would_skip;
    out.fetch_object = slot.dbg_fetch;
    out.other_stage = slot.other_stage;
    out.dst_usage = ~0u;
    return slot.seq.load(std::memory_order_acquire) == seq;
}

void CompareCompactTake(const ExecDraw& a, const ExecDraw& b) noexcept {
    g_compact[0].fetch_add(1, std::memory_order_relaxed);
    const char* what = nullptr;
    const auto masked_equal = [](u16 mask, const std::array<u32, 16>& x, const std::array<u32, 16>& y) {
        for (u32 m = mask; m != 0; m &= m - 1) {
            const u32 i = static_cast<u32>(std::countr_zero(m));
            if (x[i] != y[i]) {
                return false;
            }
        }
        return true;
    };
    if (a.seq != b.seq || a.kind != b.kind || a.start_index != b.start_index || a.a1 != b.a1 || a.args_addr != b.args_addr || a.offset != b.offset ||
        a.vertex_sgpr != b.vertex_sgpr || a.instance_sgpr != b.instance_sgpr) {
        what = "header";
    } else if (a.cb_extent != b.cb_extent || a.cb_extent_mask != b.cb_extent_mask || a.db_extent != b.db_extent || a.target_resources != b.target_resources ||
               a.native_targets != b.native_targets || a.has_extents != b.has_extents || a.cb_extents_only != b.cb_extents_only) {
        what = "targets";
    } else if (a.fixed != b.fixed || std::memcmp(&a.args, &b.args, sizeof(a.args)) != 0 || a.other_stage != b.other_stage) {
        what = "fixed state or arguments";
    } else if (a.typed != b.typed || a.vs_user_data_mask != b.vs_user_data_mask || a.ps_user_data_mask != b.ps_user_data_mask ||
               !masked_equal(a.vs_user_data_mask, a.vs_user_data, b.vs_user_data) || !masked_equal(a.ps_user_data_mask, a.ps_user_data, b.ps_user_data)) {
        what = "user data";
    } else if (a.stage_key != b.stage_key || a.inputs_key != b.inputs_key || (a.grouped != 0) != (b.grouped != 0)) {
        what = "keys";
    } else if (a.shader_ids != b.shader_ids || a.ud_skipped != b.ud_skipped || a.ud_would_skip != b.ud_would_skip || a.vs_gnm != b.vs_gnm || a.ps_gnm != b.ps_gnm ||
               a.fetch_object != b.fetch_object) {
        what = "shaders";
    } else if (a.binding_count != b.binding_count || a.bindings_complete != b.bindings_complete || a.bindings_overflow != b.bindings_overflow ||
               a.geometry_id_count != b.geometry_id_count || !std::equal(a.geometry_ids.begin(), a.geometry_ids.begin() + a.geometry_id_count, b.geometry_ids.begin())) {
        what = "bindings or geometry";
    }
    if (what != nullptr) {
        g_compact[1].fetch_add(1, std::memory_order_relaxed);
        if (g_compact_logged.fetch_add(1, std::memory_order_relaxed) < 12) {
            LOG_WARNING(Core, "note 186: the compact take of record {} differs from the full take: {}", a.seq, what);
        }
    }
}

void RebuildSkippedUserDataFromRecord(u64 seq, u8 ud_skipped, std::array<u32, 16>& vs, std::array<u32, 16>& ps);

void MaterializeRegs(ExecDraw& d) {
    if (d.lazy == nullptr) {
        return;
    }
    const auto& p = *static_cast<const StatePackage*>(d.lazy);
    for (u32 g = 0; g < NumRegisterGroups; ++g) {
        for (u32 k = 0; k < static_cast<u32>(p.begin[g + 1] - p.begin[g]); ++k) {
            const SynthReg& r = p.grouped_regs[p.begin[g] + k];
            d.regs[d.group_begin[g] + k] = {r.index, r.value};
        }
    }
    d.lazy = nullptr;
    lazy_materialized.fetch_add(1, std::memory_order_relaxed);
}

u32 RecordBindingsState(u64 seq, const RecordBinding* b, u32 n) {
    return RecordBindingsStateImpl(seq, b, n); // note 154
}

u64 RecordCallerGhidra(u64 seq) {
    auto& slot = Slot(seq);
    const u64 caller = slot.caller;
    return slot.seq.load(std::memory_order_acquire) == seq && caller >= ImageBase() ? caller - ImageBase() + 0x1000000 : 0;
}

bool TakeMapUpload(u64 seq, MapUpload& out) {
    return TakeMapUploadImpl(seq, out); // note 173
}

u32 SkipUserDataMode() noexcept {
    return SkipUserDataModeImpl();
}
u32 HookPlanMode() noexcept {
    return HookPlanModeImpl();
}
void PublishHookPlan(u64 stage_key, u64 fixed, u64 pipeline) noexcept {
    // (one writer, the front thread: the value first, then the key)
    const u64 key = PlanKey(stage_key, fixed);
    const u64 h = key >> 48;
    for (u64 i = 0; i < 32; ++i) {
        const u64 at = (h + i) & 65535;
        const u64 cur = g_plan_key[at].load(std::memory_order_acquire);
        if (cur == key) {
            g_plan_pipeline[at].store(pipeline, std::memory_order_release);
            return;
        }
        if (cur == 0) {
            g_plan_pipeline[at].store(pipeline, std::memory_order_release);
            g_plan_key[at].store(key, std::memory_order_release);
            g_hook_plan_counts[5].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}
void NoteHookPlan(u32 what) noexcept {
    NoteHookPlanImpl(what);
}
void SetHookPlanner(HookPlanner planner, HookPlanRecycler recycler) noexcept {
    g_hook_recycler.store(recycler, std::memory_order_release);
    g_hook_planner.store(planner, std::memory_order_release);
}
void* TakeHookPlan(u64 seq, u64& epoch) noexcept {
    auto& slot = Slot(seq);
    void* plan = slot.hook_plan.exchange(nullptr, std::memory_order_acq_rel);
    if (plan != nullptr && slot.hook_plan_seq != seq) {
        RecycleHookPlanImpl(plan); // (the plan of another record in this slot)
        NoteHookPlanImpl(14);
        return nullptr;
    }
    epoch = slot.hook_plan_epoch;
    return plan;
}
void RecycleHookPlan(void* plan) noexcept {
    RecycleHookPlanImpl(plan);
}
std::array<u64, 16> HookPlanCounts() noexcept {
    std::array<u64, 16> out{};
    for (u32 i = 0; i < out.size(); ++i) {
        out[i] = g_hook_plan_counts[i].load(std::memory_order_relaxed);
    }
    return out;
}
void NoteSkipUserData(u32 what) noexcept {
    NoteSkipUserDataImpl(what);
}
std::array<u64, 6> SkipUserDataCounts() noexcept {
    return SkipUserDataCountsImpl();
}
void NoteCoveredShader(u64 id, u64 gnm) noexcept {
    NoteCoveredShaderImpl(id, gnm);
}

static void RebuildSkippedUserDataList(const RecordBinding* list, u32 list_count, u8 ud_skipped, std::array<u32, 16>& vs, std::array<u32, 16>& ps);

void RebuildSkippedUserData(const ExecDraw& draw, std::array<u32, 16>& vs, std::array<u32, 16>& ps) {
    RebuildSkippedUserDataList(draw.bindings.data(), draw.binding_count, draw.ud_skipped, vs, ps);
}

void RebuildSkippedUserDataFromRecord(u64 seq, u8 ud_skipped, std::array<u32, 16>& vs, std::array<u32, 16>& ps) {
    const auto& slot = Slot(seq);
    const u32 n = slot.bindings_for == seq && !slot.bindings_overflow ? slot.binding_count : 0u;
    RebuildSkippedUserDataList(slot.bindings.data(), n, ud_skipped, vs, ps); // note 186: in place (the record is the front's until it is consumed)
}

static void RebuildSkippedUserDataList(const RecordBinding* list, u32 list_count, u8 ud_skipped, std::array<u32, 16>& vs, std::array<u32, 16>& ps) {
    // note 179: the descriptors of each skipped stage back into its SGPRs, and its descriptor tables (the listed slots) into the front's arena, their pointers into the SGPRs
    static thread_local std::vector<u32> arena(1u << 18);
    static thread_local u32 arena_at = 0;
    for (u32 st = 0; st < 2; ++st) {
        if (((ud_skipped >> st) & 1) == 0) {
            continue;
        }
        auto& ud = st == 0 ? vs : ps;
        struct Table {
            u32 sgpr;
            u32 entry;
            u32 slots;
        };
        std::array<Table, 8> tables{};
        u32 table_count = 0;
        for (u32 i = 0; i < list_count; ++i) {
            const auto& b = list[i];
            if (b.stage != st) {
                continue;
            }
            if (b.offset != 0xffff) {
                for (u32 k = 0; k < b.dwords && b.offset + k < 16; ++k) {
                    ud[b.offset + k] = b.words[k];
                }
            } else if (b.table_sgpr != 0xff && b.table_sgpr < 15 && b.entry_dwords != 0) {
                u32 t = 0;
                while (t < table_count && tables[t].sgpr != b.table_sgpr) {
                    ++t;
                }
                if (t == table_count && table_count < tables.size()) {
                    tables[table_count++] = {b.table_sgpr, b.entry_dwords, 0};
                }
                if (t < table_count) {
                    tables[t].slots = std::max<u32>(tables[t].slots, b.slot + 1u);
                }
            }
        }
        for (u32 t = 0; t < table_count; ++t) {
            const u32 dwords = std::max<u32>(tables[t].slots, 1u) * tables[t].entry;
            if (arena_at + dwords > arena.size()) {
                arena_at = 0;
            }
            u32* table = arena.data() + arena_at;
            arena_at += (dwords + 63) & ~63u;
            std::memset(table, 0, dwords * sizeof(u32));
            for (u32 i = 0; i < list_count; ++i) {
                const auto& b = list[i];
                if (b.stage == st && b.offset == 0xffff && b.table_sgpr == tables[t].sgpr) {
                    for (u32 k = 0; k < b.dwords && k < tables[t].entry; ++k) {
                        table[b.slot * tables[t].entry + k] = b.words[k];
                    }
                }
            }
            const u64 address = reinterpret_cast<u64>(table);
            ud[tables[t].sgpr] = static_cast<u32>(address);
            ud[tables[t].sgpr + 1] = static_cast<u32>(address >> 32);
        }
        NoteSkipUserData(3);
    }
}

namespace {
/// Note 185: the typed user data the front would hold for a draw, kept per device context on the recording thread (the front keeps one set in submission order; the
/// shadow compares them apart, `user data differs`).
struct HookUserData {
    u64 ctx{};
    std::array<u32, 16> vs{}, ps{};
};
thread_local std::array<HookUserData, 16> hook_user_data; // (note 192: the planner thread sees the contexts of every recording thread)
thread_local u32 hook_user_data_next;
thread_local std::unique_ptr<ExecDraw> hook_draw;

HookUserData& HookUserDataOf(u64 ctx) {
    for (auto& state : hook_user_data) {
        if (state.ctx == ctx) {
            return state;
        }
    }
    auto& state = hook_user_data[hook_user_data_next++ % hook_user_data.size()];
    state = {};
    state.ctx = ctx;
    return state;
}
} // namespace

/// Note 185 (R3.4d-1): the hook plans an executed draw from its own record and the published copies, at record time (the record is this thread's until its tag is submitted).
void HookPlanDraw(u64 seq, u64 ctx, u32 draw_class) {
    const auto planner = g_hook_planner.load(std::memory_order_acquire);
    if (planner == nullptr) {
        return;
    }
    if (!hook_draw) {
        hook_draw = std::make_unique<ExecDraw>();
    }
    ExecDraw& d = *hook_draw;
    d.typed = false;
    d.grouped = 0;
    d.vs_user_data_mask = 0;
    d.ps_user_data_mask = 0;
    d.lazy = nullptr;
    if (!TakeExecDrawImpl(seq, d, true, NativeListOn()) || !d.typed) {
        return;
    }
    HookUserData& ud = HookUserDataOf(ctx);
    for (u32 mask = d.vs_user_data_mask; mask != 0; mask &= mask - 1) {
        const u32 i = static_cast<u32>(std::countr_zero(mask));
        ud.vs[i] = d.vs_user_data[i];
    }
    for (u32 mask = d.ps_user_data_mask; mask != 0; mask &= mask - 1) {
        const u32 i = static_cast<u32>(std::countr_zero(mask));
        ud.ps[i] = d.ps_user_data[i];
    }
    if (d.ud_skipped != 0) {
        RebuildSkippedUserData(d, ud.vs, ud.ps);
    }
    if (d.kind > 2 || d.cb_extents_only || d.fixed == nullptr || d.other_stage || d.stage_key == 0) {
        return;
    }
    u64 epoch = 0;
    void* plan = nullptr;
    // (the SRT walker reads guest memory through the user data, on the game's thread: a fault leaves the draw to the front, as the record builder's own reads do)
    Guarded([&] {
        plan = planner(d, ud.vs, ud.ps, draw_class, &epoch);
        return u64{0};
    });
    if (plan == nullptr) {
        NoteHookPlanImpl(7);
        return;
    }
    auto& slot = Slot(seq);
    slot.hook_plan_seq = seq;
    slot.hook_plan_epoch = epoch;
    slot.hook_inputs_key = d.inputs_key;
    if (void* old = slot.hook_plan.exchange(plan, std::memory_order_acq_rel); old != nullptr) {
        RecycleHookPlanImpl(old);
    }
    NoteHookPlanImpl(6);
}

namespace {
// ---- note 192 (plan R7.2 item 2, `TLG_PLANNER_THREAD`: 0 the game's thread plans at the tag, 1 a planner thread does): a bounded queue of plan requests (many producers, one
// consumer: the cell's stamp says whose turn it is), filled at the tag of an executed draw, emptied by the planner thread in order (per recording thread the order of its draws)
struct PlanRequest {
    std::atomic<u64> stamp{0};
    u64 seq{}, ctx{};
    u32 draw_class{};
};
constexpr u64 PlanQueueSize = 1u << 14;
std::array<PlanRequest, PlanQueueSize> g_plan_queue;
std::atomic<u64> g_plan_head{0};
u64 g_plan_tail = 0; // planner thread only
std::atomic<u32> g_planner_sleeping{0};
std::atomic<u32> g_planner_signal{0};
std::once_flag g_planner_once;
std::array<std::atomic<u64>, 8> g_pt{}; // 0 requests queued, 1 queue full (planned on the game's thread), 2 planned by the thread, 3 front waited for a pending plan, 4 front gave up waiting,
                                        // 5 front wait time (us)

void PlannerLoop() {
    Common::SetCurrentThreadName("shadPS4:Planner");
    while (true) {
        PlanRequest& cell = g_plan_queue[g_plan_tail & (PlanQueueSize - 1)];
        if (cell.stamp.load(std::memory_order_acquire) != g_plan_tail + 1) {
            // stays awake through a burst of draws (they come every few microseconds while a frame is recorded): a sleep costs the game's thread a wake-up
            static const u64 spin_us = [] { const char* e = std::getenv("TLG_PLANNER_SPIN_US"); return e != nullptr ? static_cast<u64>(std::atoi(e)) : 50ull; }();
            bool found = false;
            const auto spin_start = std::chrono::steady_clock::now();
            for (u32 spin = 0; !found; ++spin) {
                _mm_pause();
                found = cell.stamp.load(std::memory_order_acquire) == g_plan_tail + 1;
                if ((spin & 63) == 63 && std::chrono::steady_clock::now() - spin_start > std::chrono::microseconds(spin_us)) {
                    break;
                }
            }
            if (!found) {
                const u32 signal = g_planner_signal.load(std::memory_order_acquire);
                g_planner_sleeping.store(1, std::memory_order_seq_cst);
                if (cell.stamp.load(std::memory_order_seq_cst) != g_plan_tail + 1) {
                    g_planner_signal.wait(signal, std::memory_order_acquire);
                    g_pt[7].fetch_add(1, std::memory_order_relaxed); // sleeps
                }
                g_planner_sleeping.store(0, std::memory_order_relaxed);
                continue;
            }
        }
        const u64 seq = cell.seq;
        const u64 ctx = cell.ctx;
        const u32 draw_class = cell.draw_class;
        cell.stamp.store(g_plan_tail + PlanQueueSize, std::memory_order_release);
        ++g_plan_tail;
        HookPlanDraw(seq, ctx, draw_class);
        g_pt[2].fetch_add(1, std::memory_order_relaxed);
        auto& slot = Slot(seq);
        u64 expected = seq;
        slot.hook_plan_pending.compare_exchange_strong(expected, 0, std::memory_order_acq_rel); // (a reused slot holds another record: left alone)
    }
}

u32 PlannerThreadModeImpl() noexcept {
    static const u32 mode = [] {
        const char* e = std::getenv("TLG_PLANNER_THREAD");
        return e != nullptr && e[0] == '1' ? 1u : 0u; // note 192: 0 the game's thread plans, 1 the planner thread
    }();
    return mode;
}

/// The game's thread at the tag: queue the plan request (false: the queue is full, the caller plans itself).
bool QueuePlanRequest(u64 seq, u64 ctx, u32 draw_class) {
    std::call_once(g_planner_once, [] {
        for (u64 i = 0; i < PlanQueueSize; ++i) {
            g_plan_queue[i].stamp.store(i, std::memory_order_relaxed);
        }
        std::thread{PlannerLoop}.detach();
    });
    u64 pos = g_plan_head.load(std::memory_order_relaxed);
    while (true) {
        PlanRequest& cell = g_plan_queue[pos & (PlanQueueSize - 1)];
        const u64 stamp = cell.stamp.load(std::memory_order_acquire);
        if (stamp == pos) {
            if (g_plan_head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                Slot(seq).hook_plan_pending.store(seq, std::memory_order_release);
                cell.seq = seq;
                cell.ctx = ctx;
                cell.draw_class = draw_class;
                cell.stamp.store(pos + 1, std::memory_order_release);
                break;
            }
        } else if (stamp < pos) {
            g_pt[1].fetch_add(1, std::memory_order_relaxed);
            return false; // full
        } else {
            pos = g_plan_head.load(std::memory_order_relaxed);
        }
    }
    g_pt[0].fetch_add(1, std::memory_order_relaxed);
    if (g_planner_sleeping.load(std::memory_order_seq_cst) != 0) {
        g_planner_signal.fetch_add(1, std::memory_order_release);
        g_planner_signal.notify_one();
        g_pt[6].fetch_add(1, std::memory_order_relaxed); // wake-ups the game's thread paid for
    }
    return true;
}
} // namespace

u32 PlannerThreadMode() noexcept {
    return PlannerThreadModeImpl();
}

void* TakeHookPlanWaiting(u64 seq, u64& epoch) noexcept {
    void* plan = TakeHookPlan(seq, epoch);
    if (plan != nullptr || PlannerThreadModeImpl() == 0) {
        return plan;
    }
    auto& slot = Slot(seq);
    if (slot.hook_plan_pending.load(std::memory_order_acquire) != seq) {
        return nullptr;
    }
    // note 192: the planner thread is still making this record's plan: the front waits for it (a short while: it plans in microseconds)
    g_pt[3].fetch_add(1, std::memory_order_relaxed);
    const auto start = std::chrono::steady_clock::now();
    while (slot.hook_plan_pending.load(std::memory_order_acquire) == seq) {
        if (std::chrono::steady_clock::now() - start > std::chrono::microseconds(500)) {
            g_pt[4].fetch_add(1, std::memory_order_relaxed);
            return nullptr; // (the front plans it; a plan stored later is recycled when the slot is reused)
        }
        _mm_pause();
    }
    g_pt[5].fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
    return TakeHookPlan(seq, epoch);
}

nlohmann::json PlannerThreadReport() {
    return {{"mode", PlannerThreadModeImpl()}, {"requests_queued", g_pt[0].load()}, {"queue_full_planned_on_game_thread", g_pt[1].load()}, {"planned_by_the_thread", g_pt[2].load()},
            {"front_waited_for_a_pending_plan", g_pt[3].load()}, {"front_gave_up_waiting", g_pt[4].load()}, {"front_wait_us_total", g_pt[5].load()},
            {"wakeups_paid_by_the_game_thread", g_pt[6].load()}, {"planner_sleeps", g_pt[7].load()}};
}

bool TakeDispatchBindings(u64 seq, RecordBinding* out, u32 max, u32& count) {
    count = 0;
    auto& slot = Slot(seq);
    // kind 3: a dispatch record; kind 11: an indirect dispatch executed from its record (the same list, built by MakeComputeRecord; F5: the two RenderScene indirect sites)
    if (slot.seq.load(std::memory_order_acquire) != seq || (slot.kind != 3 && slot.kind != 11) || slot.bindings_for != seq) {
        return false;
    }
    const u32 n = slot.binding_count;
    if (slot.bindings_overflow || n == 0 || n > max) {
        return false;
    }
    for (u32 i = 0; i < n; ++i) {
        out[i] = slot.bindings[i];
    }
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        return false; // recycled while copying
    }
    count = n;
    return true;
}

std::string DescribeMissingRecord(u64 seq) {
    const auto& slot = Slot(seq);
    return fmt::format("slot holds record {} (kind {}), newest record made {}, newest consumed {}, slots {}", slot.seq.load(std::memory_order_acquire), slot.kind, next_seq.load(std::memory_order_relaxed) - 1,
                       consumed_seq.load(std::memory_order_relaxed), RecordSlots);
}

bool TakeExecDraw(u64 seq, ExecDraw& out, bool typed) {
    NoteConsumed(seq);
    const bool ok = TakeExecDrawImpl(seq, out, typed, NativeListOn());
    if (!ok || out.lazy == nullptr) {
        return ok;
    }
    lazy_taken.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

namespace {

std::atomic<u64> tags_written{};
std::atomic<u64> tags_skipped_class{};
std::atomic<u64> tags_failed{};
std::atomic<u64> last_tag_log_ns{0};

constexpr u32 ExecFlag = 1u << 16; ///< tag meta: the draw is executed from its record, the game wrote no packets for it
struct ContextState {
    u64 ctx{};
    u64 target_signature{}; ///< render targets as the game's own path last bound them
    u64 target_pointers{};  ///< view pointers whose bind side effects were applied
    u32 draws{};
};

thread_local std::array<ContextState, 4> context_states;
thread_local u32 context_state_next;

ContextState& ContextStateOf(u64 ctx) {
    for (auto& state : context_states) {
        if (state.ctx == ctx) {
            return state;
        }
    }
    auto& state = context_states[context_state_next++ % context_states.size()];
    state = {};
    state.ctx = ctx;
    return state;
}

/// Hash of everything PrepareDraw writes for the render and depth targets.
u64 TargetSignature(u64 ctx) {
    Hasher h;
    const u32 count = Rd<u32>(ctx, Ctx::RenderTargetCount);
    h.Add(count);
    const auto add_view = [&](u64 view) {
        h.Add(view);
        if (view) {
            for (u32 k = 0; k < 14; ++k) {
                h.Add(Rd<u32>(view + 0x54, k * 4));
            }
        }
    };
    for (u32 slot = 0; slot < 7; ++slot) {
        add_view(slot < count ? Rd<u64>(ctx, Ctx::RenderTargets + slot * 8) : 0);
    }
    add_view(Rd<u64>(ctx, 0x130e0));
    const u64 dsv = Rd<u64>(ctx, Ctx::DepthStencilView);
    h.Add(dsv);
    if (dsv) {
        for (u32 k = 0; k < 12; ++k) {
            h.Add(Rd<u32>(dsv + 0x58, k * 4));
        }
        h.Add(Rd<u64>(dsv, 0x30));
    }
    return h.h | 1;
}

/// The game's own path runs PrepareDraw: remember the targets it bound.
u64 PS4_SYSV_ABI PrepareNote(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx != 0) {
        ContextStateOf(ctx).target_signature = TargetSignature(ctx);
    }
    return 0;
}

std::atomic<u64> exec_drawn{};
std::atomic<u64> asc_drawn{}, asc_packet_path{}, asc_no_record{};
std::atomic<u64> compute_drawn{};
std::atomic<u64> exec_fallback{};

/// Why draws stayed on the game's packet path (per 5 s window, logged with the tag counters).
enum Fallback : u32 { FbFlags, FbPostDraw, FbRing, FbTargets, FbCount };
std::array<std::atomic<u64>, FbCount> fallback_counts;
constexpr const char* FallbackNames[FbCount] = {"record flags", "post-draw flag", "record ring", "targets changed"};

bool ExecEligible(u64 ctx, u64 seq, u64 caller) {
    const auto no = [](Fallback why) {
        fallback_counts[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    if (Slot(seq).flags != 0) {
        return no(FbFlags);
    }
    if ((Rd<u8>(ctx, 0x13009) & 1) != 0 || (Rd<u8>(ctx, 0x48de) & 1) != 0) {
        return no(FbPostDraw);
    }
    if (RecordRingFull(seq)) {
        return no(FbRing);
    }
    return true;
}

/// A render target that was cleared with a fast clear and is now sampled needs its clear eliminated. The game does it with
/// a full-screen quad in eliminate mode; the command processor only needs the target's registers, the eliminate mode of
/// CB_COLOR_CONTROL and the extent hint, which come from the resource's own render target description (+0xb0, hint +0xec).
std::atomic<u64> track_native{}, track_eliminated{}, track_game_second{}, track_game_depth{};

/// The game's resource tracking function (FUN_02479db0); with the tracking hook installed, its original entry.
void(PS4_SYSV_ABI* GameTrackFunction())(u64, u64) {
    u64 entry = Core::GuestHooks::OriginalEntry("ResTransition");
    if (entry == 0) {
        entry = image_base.load(std::memory_order_relaxed) + 0x2479db0 - 0x1000000;
    }
    return reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(entry);
}

bool EmitFastClearEliminate(u64 ctx, u64 resource) {
    const u64 seq = TakeSeq();
    BeginTables(seq);
    auto& slot = Slot(seq);
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.kind = 4;
    slot.flags = 0;
    slot.a1 = 3;
    slot.caller = 0;
    u32 n = 0;
    for (u32 k = 0; k < 14; ++k) {
        slot.regs[n++] = {ContextBase + 0x318 + k, Rd<u32>(resource, 0xb0 + k * 4)};
    }
    slot.regs[n++] = {ContextBase + 0x202, 0xcc0020u}; // CB_COLOR_CONTROL: eliminate fast clear
    slot.count = n;
    slot.cb_extent = {};
    slot.cb_extent[0] = Rd<u32>(resource, 0xec);
    slot.cb_extent_mask = 1;
    slot.target_resources = {}; // E3: the eliminate's target is the resource itself (the ring slot may hold the ids of an earlier draw)
    slot.target_resources[0] = Rd<u64>(resource, 0x10);
    slot.native_targets = Core::NativeTargetDesc::UseOn() ? Core::NativeTargetDesc::PrepareEliminate(resource) : nullptr; // E7 (TLG_TARGET_DESC_USE)
    slot.native_targets_seq = seq;
    FlightRecordMade(seq, slot.kind, slot.caller); // L1
    slot.seq.store(seq, std::memory_order_release);
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8);
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (4u << 8) | ExecFlag;
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    return WriteDwords(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1);
}

/// Native replacement of the game's per-resource tracking for the common cases: usage flags are cleared (the cache
/// flush has no host effect) and a render target in state 1 / 2 that was cleared with a fast clear gets its clear
/// eliminated, then state 3. Resources with depth transitions or the second resource (+0x138) keep the game's function.
void TrackResource(u64 ctx, u64 resource, void(PS4_SYSV_ABI* game_track)(u64, u64)) {
    if (Rd<u64>(resource, 0x138) != 0) {
        track_game_second.fetch_add(1, std::memory_order_relaxed);
        Live().track_game_second.fetch_add(1, std::memory_order_relaxed);
    } else if ((Rd<u32>(resource, 0x144) - 1u) < 2) {
        track_game_depth.fetch_add(1, std::memory_order_relaxed);
        Live().track_game_depth.fetch_add(1, std::memory_order_relaxed);
    }
    if (Rd<u64>(resource, 0x138) != 0 || (Rd<u32>(resource, 0x144) - 1u) < 2) {
        Core::Vkb::WorkCensus::Note(Rd<u64>(resource, 0x138) != 0 ? "transition_engine_second" : "transition_engine_depth", 0); // D2 census (debug)
        Core::Vkb::WorkCensus::Scope scope{"ResTransition"};
        Core::Vkb::SideCensus::Scope side{Rd<u64>(resource, 0x138) != 0 ? "ResTransition_second" : "ResTransition_depth", ctx, {ctx, resource}};
        game_track(ctx, resource);
        return;
    }
    track_native.fetch_add(1, std::memory_order_relaxed);
    Live().track_native.fetch_add(1, std::memory_order_relaxed);
    if (Rd<u32>(resource, 0x124) == 1) {
        return;
    }
    if (Rd<u32>(resource, 0x134) != 0) {
        Wr<u32>(resource, 0x134, 0);
    }
    const u32 state = Rd<u32>(resource, 0x14c);
    if (state == 1 || state == 2) {
        Core::Vkb::WorkCensus::Note("transition_compressed_colour", 0); // D2 census (debug)
        if (Core::Vkb::SkipEnginePs4()) { // note 76: no eliminate packets (our targets are never compressed); the state the engine expects after it
            Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::FastClearEliminate);
        } else if ((Rd<u8>(resource, 0xc1) & 0x20) != 0 && Rd<u32>(resource, 0xcc) != 0 && !EmitFastClearEliminate(ctx, resource)) {
            Core::Vkb::WorkCensus::Scope scope{"ResTransition"};
            Core::Vkb::SideCensus::Scope side{"ResTransition_colour_engine", ctx, {ctx, resource}};
            game_track(ctx, resource);
            return;
        }
        track_eliminated.fetch_add(1, std::memory_order_relaxed);
        Live().track_fce.fetch_add(1, std::memory_order_relaxed);
        Wr<u32>(resource, 0x14c, 3);
    }
}

/// The resource tracking at the start of PrepareDraw: for every shader resource view the vertex and pixel shader
/// use, the game's own tracking function runs (it may write barrier packets or draw internal full-screen quads).
void RunResourceTracking(u64 ctx) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    const auto track = GameTrackFunction();
    // engine objects live in the game's heap; anything else is a stale table entry (the game would fault on it too)
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    const auto run_stage = [&](u64 mask_lo, u64 mask_hi, u64 table, u32 stage) {
        for (u32 slot = 0; slot < 128; ++slot) {
            const u64 mask = slot < 64 ? mask_lo : mask_hi;
            if (((mask >> (slot & 63)) & 1) == 0) {
                continue;
            }
            const u64 view = Rd<u64>(ctx, table + slot * 8);
            if (view == 0) {
                continue;
            }
            const u64 resource = valid(view) ? Rd<u64>(view, 0x30) : 0;
            if (!valid(resource)) {
                static std::atomic<u32> reports{0};
                if (reports.fetch_add(1) < 6) {
                    TLG_LOG(CP, Warn, "native tracking: stage {} slot {} has view {:#x} with resource {:#x}: skipped", stage,
                                slot, view, resource);
                }
                continue;
            }
            TrackResource(ctx, resource, track);
        }
    };
    if (const u64 vs = Rd<u64>(ctx, Ctx::VertexShader); valid(vs) && Rd<u8>(vs + 0x30, 0xd6) == 0) {
        run_stage(Rd<u64>(vs + 0x30, 0xc0), Rd<u64>(vs + 0x30, 0xc8), Ctx::ShaderResourceTable(0), 0);
    }
    if (const u64 ps = Rd<u64>(ctx, Ctx::PixelShader); valid(ps) && Rd<u8>(ps, 0x106) == 0) {
        run_stage(Rd<u64>(ps, 0xf0), Rd<u64>(ps, 0xf8), Ctx::ShaderResourceTable(1), 1);
    }
}

/// The resource tracking of PrepareDispatch (0x2479b70) for the compute shader's views, done natively.
void RunComputeTracking(u64 ctx) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    const auto track = GameTrackFunction();
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    const u64 cs = Rd<u64>(ctx, 0x4670);
    const auto track_view = [&](u64 view) {
        if (view != 0 && valid(view)) {
            if (const u64 resource = Rd<u64>(view, 0x30); valid(resource)) {
                TrackResource(ctx, resource, track);
            }
        }
    };
    for (u32 bits = Rd<u32>(cs, 0x100), slot = 0; bits != 0; bits >>= 1, ++slot) {
        if ((bits & 1) != 0) {
            track_view(Rd<u64>(ctx, 0x2098 + slot * 8));
        }
    }
    for (u32 slot = 0; slot < 128; ++slot) {
        if (((Rd<u64>(cs, slot < 64 ? 0xf0 : 0xf8) >> (slot & 63)) & 1) != 0) {
            track_view(Rd<u64>(ctx, 0x1980 + slot * 8));
        }
    }
}

/// What PrepareDispatch and the compute part of the constant update engine flush (FUN_0247dad0) leave in the engine's
/// objects besides command packets: the last-use stamps of the shader, its samplers and views, and the append / consume
/// counter range. The descriptor tables of the flush are rebuilt by the next flush that runs (nothing reads them here).
void ComputeSideEffects(u64 ctx) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    const u64 cs = Rd<u64>(ctx, 0x4670);
    const u32 stamp = Rd<u32>(ctx, 0x47ac);
    Wr<u32>(cs, 0x2c, stamp);
    // the masks sit in the stage block at shader + 0x30 (0247dad0 gets shader + 0x30): constant buffers + 0xe0, resources + 0xf0 / + 0xf8, unordered views + 0x100 (issue 66:
    // they were read 0x30 too low, so what a dispatch used got no last-use stamp)
    const u32 buffers = Rd<u32>(cs, 0xe0) & 0xffff;
    for (u32 slot = 0; slot < 16; ++slot) {
        if (((buffers >> slot) & 1) != 0) {
            if (const u64 buffer = Rd<u64>(ctx, 5 * 0x80 + 0x280 + slot * 8); valid(buffer)) {
                Wr<u32>(buffer, 0x2c, stamp);
            }
        }
    }
    for (u32 slot = 0; slot < 128; ++slot) {
        if (((Rd<u64>(cs, slot < 64 ? 0xf0 : 0xf8) >> (slot & 63)) & 1) != 0) {
            if (const u64 view = Rd<u64>(ctx, 0x1980 + slot * 8); valid(view)) {
                Wr<u32>(view, 0x2c, stamp);
                if (const u64 resource = Rd<u64>(view, 0x30); valid(resource)) {
                    Wr<u32>(resource, 0x2c, stamp);
                }
            }
        }
    }
    for (u32 bits = Rd<u32>(cs, 0x100), slot = 0; bits != 0 && slot < 8; bits >>= 1, ++slot) {
        if ((bits & 1) != 0) {
            if (const u64 view = Rd<u64>(ctx, 0x2098 + slot * 8); valid(view)) {
                Wr<u32>(view, 0x2c, stamp);
                if (Rd<u32>(view, 0x44) == 1) {
                    Wr<u32>(view, 0x84, slot);
                    Wr<u32>(ctx, 0x4f18, Rd<u32>(ctx, 0x130b8) << 16 | 0x10);
                }
            }
        }
    }
}

/// Cheap identity of the bound render and depth views (the flags and stamps of a target bind depend on these only).
u64 TargetPointers(u64 ctx) {
    Hasher h;
    const u32 count = Rd<u32>(ctx, Ctx::RenderTargetCount);
    h.Add(count);
    for (u32 slot = 0; slot < 7 && slot < count; ++slot) {
        h.Add(Rd<u64>(ctx, Ctx::RenderTargets + slot * 8));
    }
    h.Add(Rd<u64>(ctx, 0x130e0));
    h.Add(Rd<u64>(ctx, Ctx::DepthStencilView));
    return h.h | 1;
}

/// The refresh PrepareDraw runs when the targets are marked dirty: every bound render target view updates its register
/// block through its virtual function (+0x18), the depth view through FUN_024755f0.
void RefreshTargets(u64 ctx) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (Rd<u8>(ctx, 0x44c8) != 0) {
        const u32 count = Rd<u32>(ctx, Ctx::RenderTargetCount);
        for (u32 slot = 0; slot < count && slot < 7; ++slot) {
            const u64 view = Rd<u64>(ctx, Ctx::RenderTargets + slot * 8);
            if (valid(view) && valid(Rd<u64>(view, 0))) {
                if (const u64 function = Rd<u64>(Rd<u64>(view, 0), 0x18); function != 0) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(function)(view);
                }
            }
        }
    }
    if (Rd<u8>(ctx, 0x44d8) != 0) {
        if (const u64 dsv = Rd<u64>(ctx, Ctx::DepthStencilView); valid(dsv)) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(base + 0x24755f0 - 0x1000000)(dsv);
        }
    }
}

/// What the game's target bind leaves in the resources and views: usage flags and the last-use stamp.
void ApplyTargetSideEffects(u64 ctx) {
    const u32 stamp = Rd<u32>(ctx, 0x47ac);
    const u32 count = Rd<u32>(ctx, Ctx::RenderTargetCount);
    for (u32 slot = 0; slot < count && slot < 7; ++slot) {
        const u64 view = Rd<u64>(ctx, Ctx::RenderTargets + slot * 8);
        if (view == 0) {
            continue;
        }
        if (const u64 resource = Rd<u64>(view, 0x30); resource != 0) {
            if (Rd<u32>(resource, 0x14c) == 1) {
                Wr<u32>(resource, 0x14c, 2);
            }
            Wr<u32>(resource, 0x134, Rd<u32>(resource, 0x134) | (0x40u << slot));
        }
        Wr<u32>(view, 0x2c, stamp);
    }
    if (const u64 dsv = Rd<u64>(ctx, Ctx::DepthStencilView); dsv != 0) {
        if (const u64 resource = Rd<u64>(dsv, 0x30); resource != 0) {
            Wr<u8>(resource, 0x135, Rd<u8>(resource, 0x135) | 0x40);
        }
        Wr<u32>(dsv, 0x2c, stamp);
    }
}

/// The shadow copies PrepareDraw keeps of the first vertex / first instance registers of the vertex stage (stage 2 of a
/// vertex and pixel pipeline), so that the game's own draws after an executed one write what the hardware lacks.
void FirstVertexShadows(u64 ctx) {
    constexpr u32 Stage = 2;
    const u64 vertex_shader = Rd<u64>(ctx, Ctx::VertexShader);
    if (vertex_shader == 0) {
        return;
    }
    const u32 vertex_location = Rd<u8>(vertex_shader + 0x30, 0xe8);
    const u32 instance_location = Rd<u8>(vertex_shader + 0x30, 0xe9);
    if (vertex_location == 0) {
        Wr<u32>(ctx, 0x4764 + Stage * 4, 0);
    } else {
        Wr<u32>(ctx, 0x472c + Stage * 4, Rd<u32>(ctx, 0x479c));
        Wr<u32>(ctx, 0x4764 + Stage * 4, vertex_location);
    }
    if (instance_location == 0) {
        Wr<u32>(ctx, 0x4780 + Stage * 4, 0);
    } else {
        Wr<u32>(ctx, 0x4748 + Stage * 4, Rd<u32>(ctx, 0x47a0));
        Wr<u32>(ctx, 0x4780 + Stage * 4, instance_location);
    }
}

/// What the game's draw functions and PrepareDraw leave in the engine's objects besides command packets.
void ExecSideEffects(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (kind == 2) {
        Wr<u32>(ctx, 0x4720, 0);
        const u32 stamp = Rd<u32>(ctx, 0x47ac);
        for (const u64 object : {Rd<u64>(ctx, Ctx::VertexShader), Rd<u64>(ctx, Ctx::PixelShader),
                                 Rd<u64>(ctx, Ctx::BlendState), Rd<u64>(ctx, Ctx::RasterizerState),
                                 Rd<u64>(ctx, Ctx::DepthStencilState)}) {
            if (object != 0) {
                Wr<u32>(object, 0x2c, stamp);
            }
        }
        return;
    }
    if (Rd<u32>(ctx, 0x4724) != 1) {
        Wr<u32>(ctx, 0x4724, 1);
    }
    Wr<u32>(ctx, 0x479c, static_cast<u32>(kind == 0 ? a3 : a2));
    Wr<u32>(ctx, 0x47a0, 0);
    FirstVertexShadows(ctx);
    Wr<u32>(ctx, 0x30, Rd<u32>(ctx, 0x30) + 1);
    Wr<u32>(ctx, 0x38, Rd<u32>(ctx, 0x38) + static_cast<u32>(a1));
    const u32 stamp = Rd<u32>(ctx, 0x47ac);
    for (const u64 object : {Rd<u64>(ctx, Ctx::VertexShader), Rd<u64>(ctx, Ctx::PixelShader),
                             Rd<u64>(ctx, Ctx::BlendState), Rd<u64>(ctx, Ctx::RasterizerState),
                             Rd<u64>(ctx, Ctx::DepthStencilState)}) {
        if (object != 0) {
            Wr<u32>(object, 0x2c, stamp);
        }
    }
    if (const u64 layout = Rd<u64>(ctx, Ctx::InputLayout); layout != 0) {
        Wr<u32>(layout, 0x2c, stamp);
        const u32 elements = Rd<u32>(layout, Layout::ElementCount);
        for (u32 e = 0; e < elements && e < 32; ++e) {
            const u32 vertex_slot = Rd<u32>(layout + Layout::Elements + e * Layout::ElementStride, 8);
            if (const u64 buffer = vertex_slot < 32 ? Rd<u64>(ctx, Ctx::VertexBufferSlots + vertex_slot * 8) : 0; buffer != 0) {
                Wr<u32>(buffer, 0x2c, stamp);
            }
        }
    }
}

/// Set when the PrepareDraw hook skipped PrepareDraw of an inlined draw: the constant update engine flush that the
/// game's code runs right after it is skipped too (the record carries the user data).
thread_local bool skip_cue_flush = false;

/// What PrepareDraw itself leaves in the engine's objects (the draw function around it does its own counters).
void PrepareDrawSideEffects(u64 ctx) {
    Wr<u32>(ctx, 0x47a0, 0);
    FirstVertexShadows(ctx);
    const u32 stamp = Rd<u32>(ctx, 0x47ac);
    for (const u64 object : {Rd<u64>(ctx, Ctx::VertexShader), Rd<u64>(ctx, Ctx::PixelShader), Rd<u64>(ctx, Ctx::BlendState),
                             Rd<u64>(ctx, Ctx::RasterizerState), Rd<u64>(ctx, Ctx::DepthStencilState)}) {
        if (object != 0) {
            Wr<u32>(object, 0x2c, stamp);
        }
    }
    if (const u64 layout = Rd<u64>(ctx, Ctx::InputLayout); layout != 0) {
        Wr<u32>(layout, 0x2c, stamp);
        const u32 elements = Rd<u32>(layout, Layout::ElementCount);
        for (u32 e = 0; e < elements && e < 32; ++e) {
            const u32 vertex_slot = Rd<u32>(layout + Layout::Elements + e * Layout::ElementStride, 8);
            if (const u64 buffer = vertex_slot < 32 ? Rd<u64>(ctx, Ctx::VertexBufferSlots + vertex_slot * 8) : 0; buffer != 0) {
                Wr<u32>(buffer, 0x2c, stamp);
            }
        }
    }
}

using GuestDraw6 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64);

/// The record of a draw was flagged only because the fetch object of its vertex shader did not exist yet, and the tag is written. The game's
/// draw function runs now (it creates the object and writes its packets after the tag); the record is built again from the state the
/// draw started with, with the object in place, and the tag is patched to point at it. When the record is executed the packets the
/// game wrote after the tag become one no-op. Returns the value of the skipped call, or 0 when nothing was done (the hook then runs the
/// game's function as usual).
u64 RebuildAfterGame(u64 ctx, u64 tag_address, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u32 kind, u64 caller) {
    constexpr u32 SnapshotBytes = 0x13200;
    constexpr u32 TagDwords = 2 + VideoCore::NativeTagPayloadDwords - 1;
    const u64 original = Core::GuestHooks::OriginalEntry(kind == 0 ? "DrawIndexedCommon" : "DrawAuto");
    if (original == 0) {
        return 0;
    }
    static thread_local std::vector<u8> snapshot;
    snapshot.resize(SnapshotBytes);
    if (!Guarded([&] {
            std::memcpy(snapshot.data(), reinterpret_cast<const void*>(ctx), SnapshotBytes);
            return 1u;
        })) {
        return 0;
    }
    const u64 snapshot_ctx = reinterpret_cast<u64>(snapshot.data());
    const u64 writer = ctx + 0x47c0;
    const u64 base_before = Rd<u64>(writer, 0x0);
    const u64 value = 0x8000000000000000ull | (reinterpret_cast<GuestDraw6>(original)(ctx, a1, a2, a3, a4, a5) & 0x7fffffffffffffffull);
    auto& live = Live();
    live.fetch_rebuild_tried.fetch_add(1, std::memory_order_relaxed);
    const u64 span_begin = tag_address + TagDwords * sizeof(u32);
    const u64 span_end = Rd<u64>(writer, 0x10);
    static std::atomic<u32> refusals_logged{0};
    const auto refused = [&](const char* why, u64 new_seq) {
        live.fetch_rebuild_refused.fetch_add(1, std::memory_order_relaxed);
        if (refusals_logged.fetch_add(1, std::memory_order_relaxed) < 32) {
            LOG_INFO(Core, "fetch rebuild refused ({}): caller {:#x} kind {} new record flags {:#x} reason {:#x}", why, caller - ImageBase() + 0x1000000, kind,
                     new_seq != 0 ? Slot(new_seq).flags : 0u, new_seq != 0 ? Slot(new_seq).reason : 0u);
        }
        return value;
    };
    if (Rd<u64>(writer, 0x0) != base_before || span_end < span_begin + 2 * sizeof(u32) || span_end > Rd<u64>(writer, 0x8)) {
        return refused("the command buffer changed", 0);
    }
    const u64 seq = Guarded([&] { return MakeRecord(snapshot_ctx, kind, a1, a2, a3, caller); });
    if (seq == 0 || Slot(seq).flags != 0) {
        return refused(seq == 0 ? "no record" : "the new record is still flagged", seq);
    }
    const bool exec = ExecEligible(snapshot_ctx, seq, caller);
    u32 words[TagDwords];
    std::memcpy(words, reinterpret_cast<const void*>(tag_address), sizeof(words));
    std::memcpy(&words[9], &seq, sizeof(u64));
    if (exec) {
        words[2] |= ExecFlag;
    }
    std::memcpy(reinterpret_cast<void*>(tag_address), words, sizeof(words));
    live.fetch_rebuilt.fetch_add(1, std::memory_order_relaxed);
    if (exec) {
        u32 remaining = static_cast<u32>((span_end - span_begin) / sizeof(u32));
        u64 at = span_begin;
        while (remaining != 0) {
            u32 count = std::min<u32>(remaining, 0x4001);
            if (remaining - count == 1) {
                --count;
            }
            Wr<u32>(at, 0, 0xC0000000u | ((count - 2) << 16) | (0x10u << 8));
            at += count * sizeof(u32);
            remaining -= count;
        }
        live.fetch_rebuild_exec.fetch_add(1, std::memory_order_relaxed);
        live.gfx_exec.fetch_add(1, std::memory_order_relaxed);
        exec_drawn.fetch_add(1, std::memory_order_relaxed);
    }
    return value;
}

/// `inline_draw`: the draw is an inlined copy of a draw function; PrepareDraw is what is hooked. With execution the hook
/// skips PrepareDraw and makes the caller skip the draw (it does the counters the caller would have done).
/// Phase clock of the tag for the draws the generators issue (`TLG_GEN_CENSUS=1`): 0 hooks and policy, 1 resource tracking (and the registry), 2 signature, 3 record build, 4 the rest
/// (tag words, execution side effects).
std::atomic<u64> record_cache_lookups, record_cache_hits_big, record_cache_hits_small;

/// Merge census (`TLG_GEN_CENSUS=1`): could a record be merged into an earlier one of the same thread, i.e. is it equal except for the draw arguments (count, instance count)? Compared:
/// the registers (not the three draw argument registers), the fixed function state, the flags, the bindings, the descriptor tables (by content), the geometry ids.
std::atomic<u64> merge_draws, merge_same_as_previous, merge_same_as_last16, merge_first_half_same_as_previous, merge_registers_same_as_previous, merge_bindings_differ_only, merge_group_of_draws_total;
bool RecordsEqual(const NativeRecord& a, const NativeRecord& b, bool bindings_too, bool registers_only) {
    if (a.count != b.count || a.kind != b.kind) {
        return false;
    }
    for (u32 i = 0; i < a.count; ++i) {
        const u32 index = a.regs[i].index;
        if (index != b.regs[i].index) {
            return false;
        }
        if (index == UconfigBase + 0x24c || index == UconfigBase + 0x24d || index == ContextBase + 0x29e) {
            continue;
        }
        if (a.regs[i].value != b.regs[i].value) {
            return false;
        }
    }
    if (registers_only) {
        return true;
    }
    if (a.fixed != b.fixed || a.flags != b.flags || a.vs_gnm != b.vs_gnm || a.ps_gnm != b.ps_gnm) {
        return false;
    }
    if (!bindings_too) {
        return true;
    }
    if (a.binding_count != b.binding_count || a.check_count != b.check_count || a.geometry_id_count != b.geometry_id_count) {
        return false;
    }
    if (std::memcmp(a.bindings.data(), b.bindings.data(), a.binding_count * sizeof(RecordBinding)) != 0 || std::memcmp(a.geometry_ids.data(), b.geometry_ids.data(), a.geometry_id_count * sizeof(u64)) != 0) {
        return false;
    }
    for (u32 c = 0; c < a.check_count; ++c) {
        if (a.checks[c].reg != b.checks[c].reg || a.checks[c].dwords != b.checks[c].dwords ||
            std::memcmp(reinterpret_cast<const void*>(a.checks[c].address), reinterpret_cast<const void*>(b.checks[c].address), a.checks[c].dwords * sizeof(u32)) != 0) {
            return false;
        }
    }
    return true;
}
/// Shader input table audit (N7 groundwork, `TLG_GEN_CENSUS=1`): per pipeline (vertex and pixel shader binaries) of the generated draws, the entries of both input usage tables and, per binding
/// a record carries (stage, kind, slot, table or immediate), how many draws used it and how many different resources / descriptor contents it saw. A slot whose resource or contents change
/// from draw to draw is per draw data; one that never changes within a pass is per pass data.
struct InputEntry {
    u8 type, slot, start, flags;
};
struct BindingStat {
    u64 draws{0};
    std::unordered_set<u64> ids, contents;
    u32 dwords{0};
    bool table_entry{false};
    u8 table_sgpr{0xff};
    u64 changes{0}; ///< draws whose descriptor contents differ from the previous draw of the same thread in the same pipeline
};
struct PipelineAudit {
    u64 draws{0};
    u32 pass_class{0};
    std::vector<InputEntry> vs, ps;
    std::map<u32, BindingStat> bindings; // stage << 24 | kind << 16 | slot
};
std::mutex audit_mutex;
std::map<std::pair<u64, u64>, PipelineAudit> audit_pipelines;
void AuditBindings(u64 seq, u32 pass_class) {
    const NativeRecord& r = Slot(seq);
    if (r.vs_gnm == 0 || r.ps_gnm == 0) {
        return;
    }
    std::scoped_lock lock{audit_mutex};
    const std::pair<u64, u64> p_key{r.vs_gnm, r.ps_gnm};
    auto [it, fresh] = audit_pipelines.try_emplace(p_key);
    PipelineAudit& p = it->second;
    if (fresh) {
        p.pass_class = pass_class;
        for (u32 stage = 0; stage < 2; ++stage) {
            const u64 gnm = stage == 0 ? r.vs_gnm : r.ps_gnm;
            const u64 offset = stage == 0 ? 0x28 : 0x3c;
            const u32 count = std::min<u32>(Rd<u8>(gnm, 3), 40);
            for (u32 i = 0; i < count; ++i) {
                const u64 e = gnm + offset + i * 4;
                (stage == 0 ? p.vs : p.ps).push_back({Rd<u8>(e, 0), Rd<u8>(e, 1), Rd<u8>(e, 2), Rd<u8>(e, 3)});
            }
        }
    }
    ++p.draws;
    for (u32 i = 0; i < r.binding_count; ++i) {
        const RecordBinding& b = r.bindings[i];
        BindingStat& s = p.bindings[u32{b.stage} << 24 | u32{b.kind} << 16 | (b.offset != 0xffff ? 0x8000u | b.offset : b.slot)];
        ++s.draws;
        s.dwords = b.dwords;
        s.table_entry = b.offset == 0xffff;
        s.table_sgpr = b.table_sgpr;
        if (s.ids.size() < 4096) {
            s.ids.insert(b.id);
        }
        u64 h = 0xcbf29ce484222325ull;
        for (u32 w = 0; w < b.dwords && w < 8; ++w) {
            h = (h ^ b.words[w]) * 0x100000001b3ull;
        }
        if (s.contents.size() < 4096) {
            s.contents.insert(h);
        }
        thread_local std::map<std::tuple<u64, u64, u32>, u64> last;
        auto& previous = last[{p_key.first, p_key.second, u32{b.stage} << 24 | u32{b.kind} << 16 | (b.offset != 0xffff ? 0x8000u | b.offset : b.slot)}];
        if (previous != h) {
            if (previous != 0) {
                ++s.changes;
            }
            previous = h;
        }
    }
}
void InputAuditRead(nlohmann::json& out) {
    std::scoped_lock lock{audit_mutex};
    static constexpr const char* classes[4] = {"depth", "g_buffer", "forward", "other"};
    nlohmann::json pipelines = nlohmann::json::array();
    struct Aggregate {
        u32 pipelines{0};
        u64 draws{0};
        u64 max_ids{0}, max_contents{0};
        u64 varying_pipelines{0}; // pipelines in which the slot saw more than one resource or content
    };
    std::map<std::tuple<u32, u32, u32, u32>, Aggregate> aggregate;
    std::vector<const std::pair<const std::pair<u64, u64>, PipelineAudit>*> sorted;
    for (const auto& entry : audit_pipelines) {
        sorted.push_back(&entry);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) { return a->second.draws > b->second.draws; });
    for (const auto* entry : sorted) {
        const PipelineAudit& p = entry->second;
        for (const auto& [key, s] : p.bindings) {
            auto& a = aggregate[{p.pass_class, key >> 24, (key >> 16) & 0xff, key & 0xffff}];
            ++a.pipelines;
            a.draws += s.draws;
            a.max_ids = std::max<u64>(a.max_ids, s.ids.size());
            a.max_contents = std::max<u64>(a.max_contents, s.contents.size());
            a.varying_pipelines += (s.ids.size() > 1 || s.contents.size() > 1) ? 1 : 0;
        }
    }
    nlohmann::json agg = nlohmann::json::array();
    for (const auto& [key, a] : aggregate) {
        agg.push_back({{"pass", classes[std::get<0>(key)]},
                       {"stage", std::get<1>(key) == 0 ? "vertex" : "pixel"},
                       {"kind", std::get<2>(key) == 1 ? "buffer" : std::get<2>(key) == 2 ? "image" : "sampler"},
                       {"slot_or_user_data_start", (std::get<3>(key) & 0x8000) != 0 ? fmt::format("user data {}", std::get<3>(key) & 0x7fff) : fmt::format("table slot {}", std::get<3>(key))},
                       {"pipelines_using_it", a.pipelines},
                       {"draws", a.draws},
                       {"pipelines_where_it_varies_between_draws", a.varying_pipelines},
                       {"max_distinct_resources_in_a_pipeline", a.max_ids},
                       {"max_distinct_descriptor_contents_in_a_pipeline", a.max_contents}});
    }
    out["by_pass_stage_kind_slot"] = agg;
    for (size_t n = 0; n < sorted.size() && n < 24; ++n) {
        const PipelineAudit& p = sorted[n]->second;
        nlohmann::json j = {{"pass", classes[p.pass_class]}, {"vertex_shader_binary", fmt::format("{:#x}", sorted[n]->first.first)}, {"pixel_shader_binary", fmt::format("{:#x}", sorted[n]->first.second)}, {"draws", p.draws}};
        const auto dump = [](const std::vector<InputEntry>& entries) {
            nlohmann::json a = nlohmann::json::array();
            for (const auto& e : entries) {
                a.push_back(fmt::format("type {} slot {} start {} flags {:#x}", e.type, e.slot, e.start, e.flags));
            }
            return a;
        };
        j["vertex_input_table"] = dump(p.vs);
        j["pixel_input_table"] = dump(p.ps);
        nlohmann::json b = nlohmann::json::array();
        for (const auto& [key, s] : p.bindings) {
            b.push_back({{"stage", (key >> 24) == 0 ? "vertex" : "pixel"},
                         {"kind", ((key >> 16) & 0xff) == 1 ? "buffer" : ((key >> 16) & 0xff) == 2 ? "image" : "sampler"},
                         {"slot_or_user_data_start", (key & 0x8000) != 0 ? fmt::format("user data {}", key & 0x7fff) : fmt::format("table slot {}", key & 0xffff)},
                         {"draws", s.draws},
                         {"dwords", s.dwords},
                         {"in_a_table", s.table_entry},
                         {"table_sgpr", s.table_sgpr},
                         {"distinct_resources", s.ids.size()},
                         {"distinct_descriptor_contents", s.contents.size()},
                         {"draws_that_differ_from_the_previous_draw", s.changes}});
        }
        j["bindings"] = b;
        pipelines.push_back(j);
    }
    out["pipelines_by_draws"] = pipelines;
    out["pipelines_total"] = sorted.size();
}

void CountMerge(u64 seq) {
    thread_local std::array<u64, 16> recent{};
    thread_local u32 next = 0;
    merge_draws.fetch_add(1, std::memory_order_relaxed);
    const NativeRecord& now = Slot(seq);
    bool last16 = false;
    for (u32 i = 0; i < 16; ++i) {
        const u64 other = recent[(next + 15 - i) & 15];
        if (other == 0 || Slot(other).seq.load(std::memory_order_acquire) != other) {
            continue;
        }
        const bool equal = RecordsEqual(now, Slot(other), true, false);
        if (i == 0) {
            if (equal) {
                merge_same_as_previous.fetch_add(1, std::memory_order_relaxed);
            }
            if (RecordsEqual(now, Slot(other), false, false)) {
                merge_first_half_same_as_previous.fetch_add(1, std::memory_order_relaxed);
            }
            if (RecordsEqual(now, Slot(other), false, true)) {
                merge_registers_same_as_previous.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (equal) {
            last16 = true;
            break;
        }
    }
    if (last16) {
        merge_same_as_last16.fetch_add(1, std::memory_order_relaxed);
    }
    recent[next++ & 15] = seq;
}
struct PhaseClock {
    bool on;
    u64 last{0};
    PhaseClock() : on(generator_issuing && TagCensus()) {
        if (on) {
            last = TagNow();
            tag_phase_calls.fetch_add(1, std::memory_order_relaxed);
        }
    }
    void Mark(u32 phase) {
        if (on) {
            const u64 now = TagNow();
            tag_phase_ticks[phase].fetch_add(now - last, std::memory_order_relaxed);
            last = now;
        }
    }
    ~PhaseClock() { Mark(4); }
};

/// V1 of the engine-to-Vulkan backend (documents/tlg/native plan/engine-vulkan-backend.md), `TLG_VKB=1`: the engine's draw and dispatch calls
/// end here. What the engine's own functions leave in its objects (last-use stamps, draw / dispatch counters) is kept; the PS4 backend below them
/// (PrepareDraw, the resource tracking, the command writer), our record, plan and tag never run. Nothing is drawn yet (V2 to V4 add the Vulkan work).
/// R3b: this thread's in-place Map of a dynamic buffer, until its writes are taken (its Unmap, or the first GPU work after it)
struct DynMap {
    u64 resource{}, memory{}, bytes{};
    u64 caller{}; ///< pointer trace census (debug): the Map's call site
};
thread_local DynMap t_dyn_map{};
std::atomic<u64> c_dyn_taken_at_work{0};
/// Pointer trace 2026-11-19: the engine's Unmap is empty (0x2480f80) and its devirtualized callers (RenderFrame 0x1c55885 / 0x1c57852, RenderScene 0x1c5a23c /
/// 0x1c5a273 / 0x1c5baab / 0x1c5bba8 / ...) never call it: they fill the mapped memory and go on to draw. On PS4 the GPU reads that memory when it runs, so every write
/// made before the draw is seen. Our dynamic buffer lives in device memory and gets the writes by a copy in the frame stream, so the copy must come before the first
/// draw, dispatch or copy this thread records after the Map (it came at the thread's next Map: thousands of draws a run read the old contents).
/// Issue 259: this thread's Map of a texture for writing (types 2, 3, 4), until its block is taken (its Unmap, the thread's next Map, or the first GPU work after it).
/// The engine hands the CPU a linear block and records a GPU copy of it into the texture in the command buffer the new engine never runs; the callers fill the block and
/// go on (the engine's Unmap is empty), as for the dynamic buffers above.
struct TexMap {
    u64 resource{}, texture_id{}, pointer{};
    u32 subresource{}, row_pitch{}, depth_pitch{}, width{}, height{}; ///< width, height: the engine's texture size (mip 0)
};
thread_local TexMap t_tex_map{};
inline void TakePendingTextureMap() {
    if (t_tex_map.pointer == 0) [[likely]] {
        return;
    }
    const TexMap m = t_tex_map;
    t_tex_map = {};
    (void)Core::Vkb::TextureMapWritten(m.texture_id, m.subresource, reinterpret_cast<const u8*>(m.pointer), m.row_pitch, m.depth_pitch, m.width, m.height); // refusals are counted there
}
/// Issue 85: a Map that discards (0247f990) hands out a block of the frame ring and records the copy of that block into the buffer at once, before the caller has filled
/// it. The console runs the copy after the game's submit. With the work sent in call order (Stream::Hold, mode 2) the copy is made here instead: at the first draw,
/// dispatch or copy the thread makes after the Map (nothing of its work lies between, so the order is the same), as its other Maps are taken. A thread that is not
/// the engine's render thread may never make one: its copies go at once and wait for the game's submit.
struct MapCopy {
    u64 destination, source, bytes, hash; ///< hash: of the block at the Map (late check only)
};
thread_local std::vector<MapCopy> t_map_copies;
/// (late check) every thread's waiting copies: what writes into, or moves, a buffer whose copy waits
struct WaitingCopy {
    u64 destination, bytes;
    u32 thread;
};
std::mutex waiting_copies_mutex;
std::vector<WaitingCopy> waiting_copies;
thread_local std::map<u64, MapCopy> t_made_copies; ///< (late check) by block: this frame's last copy, with the block's hash when it was made
std::atomic<u64> c_blocks_done{0}, c_blocks_filled_late{0};
std::array<std::atomic<u64>, 2> c_under_waiting_copy{}; ///< [0] a processor write announced, [1] a memory copy of another thread
thread_local u64 t_map_caller = 0; ///< (late check) the call site of this thread's last Map
std::mutex map_callers_mutex;
std::map<std::pair<u64, u64>, u64> map_callers; ///< (late check) call site, bytes -> copies
std::atomic<u32> render_thread{0}; ///< the thread of the last graphics submit
std::atomic<u64> c_map_copies{0}, c_map_copies_other_thread{0}, c_map_copies_filled{0}, c_map_copies_same{0}, c_map_copies_at_submit{0};
bool MapCopyLateCheck() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_LATE_CHECK"); return e != nullptr && e[0] == '1'; }();
    return on;
}
u64 MapBlockHash(const MapCopy& c) {
    u64 h = 0;
    (void)Core::NativeContent::HashGuarded3(c.source, c.bytes, h);
    return h;
}
u32 ThisThread() {
    static std::atomic<u32> next{0};
    thread_local const u32 id = next.fetch_add(1, std::memory_order_relaxed) + 1;
    return id;
}
void TakeMapCopiesNow() {
    std::vector<MapCopy> copies;
    copies.swap(t_map_copies);
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue};
    for (const MapCopy& c : copies) {
        if (MapCopyLateCheck()) [[unlikely]] {
            const u64 now = MapBlockHash(c);
            (now != c.hash ? c_map_copies_filled : c_map_copies_same).fetch_add(1, std::memory_order_relaxed);
            MapCopy made = c;
            made.hash = now;
            t_made_copies.insert_or_assign(c.source, made);
        }
        (void)Core::Vkb::CopyBuffer(c.destination, c.source, c.bytes);
    }
    if (MapCopyLateCheck()) [[unlikely]] {
        std::scoped_lock lock{waiting_copies_mutex};
        std::erase_if(waiting_copies, [me = ThisThread()](const WaitingCopy& w) { return w.thread == me; });
    }
    copies.clear();
    if (t_map_copies.empty()) {
        t_map_copies.swap(copies); // (its storage is kept)
    }
}
inline void TakePendingMapCopies() {
    if (!t_map_copies.empty()) [[unlikely]] {
        TakeMapCopiesNow();
    }
}
/// Picture test (TLG_VKB_LATE_FORCE=1, issue 85): the worst case of issue 74 made to happen every time. After the 512-byte copy of a Map (the list the wetness shader
/// reads) everything made so far runs on the GPU to its end, and only then does the engine's Map return and its caller fill the block. A copy sent at the Map has read
/// old bytes then; one that is held or made later has not.
bool LateForced(u64 bytes, u64 ret) {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_LATE_FORCE"); return e != nullptr && e[0] == '1'; }();
    if (!on || bytes != 512) [[likely]] {
        return false;
    }
    const u64 at = ret - ImageBase() + 0x1000000;
    return at >= 0x247f990 && at < 0x247f990 + 4567;
}
std::atomic<u64> c_late_forced{0};
void RunAllNow() {
    auto done = std::make_shared<std::atomic<u32>>(0u);
    Core::Vkb::Stream::DeferUnlocked([done](vk::CommandBuffer) {
        Core::Vkb::Stream::Wait(Core::Vkb::Stream::Submit());
        done->store(1, std::memory_order_release);
        done->notify_one();
    });
    done->wait(0, std::memory_order_acquire);
    c_late_forced.fetch_add(1, std::memory_order_relaxed);
}
/// (CsCopyBufferDwords called by the engine's Map) true: the copy is made later, or was made to wait
bool KeepMapCopy(u64 destination, u64 source, u64 bytes, u64 ret) {
    const u64 at = ret - ImageBase() + 0x1000000;
    if (Core::TestDelay::ReleaseMode() != 2 || at < 0x247f990 || at >= 0x247f990 + 4567) {
        return false;
    }
    static const bool control = [] { const char* e = std::getenv("TLG_VKB_LATE_CONTROL"); return e != nullptr && e[0] == '1'; }(); // the late check's control: too early, it must say so
    if (control) {
        return false;
    }
    if (render_thread.load(std::memory_order_relaxed) != ThisThread()) {
        const Core::Vkb::LateDataScope late;
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue};
        c_map_copies_other_thread.fetch_add(1, std::memory_order_relaxed);
        (void)Core::Vkb::CopyBuffer(destination, source, bytes);
        return true;
    }
    MapCopy c{destination, source, bytes, 0};
    if (MapCopyLateCheck()) [[unlikely]] {
        c.hash = MapBlockHash(c);
        std::scoped_lock lock{map_callers_mutex};
        ++map_callers[{t_map_caller, bytes}];
        std::scoped_lock waiting_lock{waiting_copies_mutex};
        waiting_copies.push_back({destination, bytes, ThisThread()});
    }
    t_map_copies.push_back(c);
    c_map_copies.fetch_add(1, std::memory_order_relaxed);
    return true;
}
inline void TakePendingDynamicMap() {
    TakePendingTextureMap(); // issue 259: a texture Map's block too
    TakePendingMapCopies();  // issue 85
    if (t_dyn_map.resource == 0) [[likely]] {
        return;
    }
    Core::Vkb::DynamicCheck(t_dyn_map.memory, t_dyn_map.bytes, true); // TLG_VKB_DYN_CHECK=1 (debug): written again before its next Map?
    Core::Vkb::DynamicUnmapped(t_dyn_map.memory, t_dyn_map.bytes);
    t_dyn_map = {};
    ::tlg_ptrtrace_pending_caller = 0;
    c_dyn_taken_at_work.fetch_add(1, std::memory_order_relaxed);
}

namespace Vkb {
std::atomic<u64> fills_kept{0}, fills_of_cleared_targets_dropped{0}, fills_of_cleared_depth_dropped{0};
std::atomic<u64> fetch_builds{0}; ///< draws the engine's own path ran to make a fetch shader ///< fills with a pattern of more than one value (the engine's path, packets unread)
bool On() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB");
        return e != nullptr && *e == '1';
    }();
    return on;
}
Core::Trims::Tally draws{0}, inline_draws{0}, dispatches{0}, indirect_dispatches{0}, async_dispatches{0};
Core::Trims::Tally instance_resets{0}; ///< R5: draws whose instance count the engine's entry write set back to 1
/// perf (heaviest save): our time on the engine thread per captured draw / dispatch (TakeDraw, TakeDispatch whole) and inside Graphics::Draw / Compute::Dispatch
std::atomic<u64> take_draw_ns{0}, take_draw_n{0}, graphics_draw_ns{0}, take_dispatch_ns{0}, take_dispatch_n{0}, compute_dispatch_ns{0}, note_shader_ns{0};
/// note 45: the capture timers run only with TLG_VKB_TIMES=1 (they cost about 0.2 us per draw)
inline bool TimesOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_TIMES"); return e != nullptr && e[0] == '1'; }(); return on; }
inline u64 TakeNs() { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
/// V0d census (TLG_VKB=1): for each shader object used at a draw or dispatch, once, the entry types of its input usage table (Gnm block `shader + 0x120`, entries
/// of 4 bytes {type, slot, start register, flags} from `inputs_offset`, count at +3). Classes: 0 vertex, 1 pixel, 2 compute of the device context, 3 compute of an async context.
std::mutex census_mutex;
std::unordered_set<u64> census_seen;
std::array<u64, 4> census_shaders{};
std::array<std::array<u64, 32>, 4> census_types{};       ///< shaders whose table has the type
std::array<std::array<u64, 32>, 4> census_type_uses{};   ///< draws / dispatches of shaders whose table has the type
std::unordered_map<u64, u32> census_mask_of;             ///< shader -> its types (bit per type)
std::array<u64, 4> census_too_long{};
/// note 8 census of the shaders' input types (debug, TLG_VKB_SHADER_CENSUS=1; note 82: a mutex and a hash map twice per draw on the render thread otherwise)
bool ShaderCensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_SHADER_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
void NoteShader(u32 cls, u64 shader, u32 inputs_offset) {
    if (!ShaderCensusOn() || shader == 0 || !IsHeapPointer(shader)) {
        return;
    }
    std::scoped_lock lock{census_mutex};
    auto [it, fresh] = census_mask_of.try_emplace(shader, 0u);
    if (fresh) {
        const u64 gnm = Rd<u64>(shader, 0x120);
        if (gnm != 0 && IsHeapPointer(gnm)) {
            const u32 count = Rd<u8>(gnm, 3);
            if (count > 40) {
                ++census_too_long[cls];
            }
            for (u32 i = 0; i < count && i < 40; ++i) {
                it->second |= 1u << (Rd<u8>(gnm + inputs_offset + i * 4, 0) & 31);
            }
        }
        ++census_shaders[cls];
        for (u32 t = 0; t < 32; ++t) {
            if ((it->second >> t) & 1) {
                ++census_types[cls][t];
            }
        }
    }
    for (u32 t = 0; t < 32; ++t) {
        if ((it->second >> t) & 1) {
            ++census_type_uses[cls][t];
        }
    }
}
nlohmann::json CensusReport() {
    std::scoped_lock lock{census_mutex};
    static constexpr const char* Names[4] = {"vertex", "pixel", "compute", "async_compute"};
    nlohmann::json out = nlohmann::json::object();
    for (u32 c = 0; c < 4; ++c) {
        nlohmann::json types = nlohmann::json::object();
        for (u32 t = 0; t < 32; ++t) {
            if (census_types[c][t] != 0) {
                types[std::to_string(t)] = {{"shaders", census_types[c][t]}, {"uses", census_type_uses[c][t]}};
            }
        }
        out[Names[c]] = {{"shaders", census_shaders[c]}, {"tables_over_40_entries", census_too_long[c]}, {"input_types", types}};
    }
    return out;
}
void Publish() {
    // note 82: at most once a second (every 4,096th call was about 70 times a second, each building this whole report on the render thread)
    thread_local u64 calls = 0; // per thread: one shared counter bounced between the render and the async threads
    static std::atomic<u64> last_ns{0};
    if ((calls++ & 4095) != 0) {
        return;
    }
    const u64 now_ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now_ns - last_ns.load(std::memory_order_relaxed) < 1'000'000'000ull) {
        return;
    }
    last_ns.store(now_ns, std::memory_order_relaxed);
    {
        Core::DebugServer::Publish("vkb", {{"draws", draws.load()}, {"inline_draws", inline_draws.load()}, {"draws_instance_count_set_to_1", instance_resets.load()}, {"dispatches", dispatches.load()},
                                           {"indirect_dispatches", indirect_dispatches.load()}, {"async_dispatches", async_dispatches.load()},
                                           {"shader_census", CensusReport()},
                                           {"engine_thread", {{"take_draw_us_mean", take_draw_n.load() ? static_cast<double>(take_draw_ns.load()) / 1e3 / static_cast<double>(take_draw_n.load()) : 0.0},
                                                              {"graphics_draw_us_mean", take_draw_n.load() ? static_cast<double>(graphics_draw_ns.load()) / 1e3 / static_cast<double>(take_draw_n.load()) : 0.0},
                                                              {"note_shader_us_mean", take_draw_n.load() ? static_cast<double>(note_shader_ns.load()) / 1e3 / static_cast<double>(take_draw_n.load() + take_dispatch_n.load()) : 0.0},
                                                              {"take_dispatch_us_mean", take_dispatch_n.load() ? static_cast<double>(take_dispatch_ns.load()) / 1e3 / static_cast<double>(take_dispatch_n.load()) : 0.0},
                                                              {"compute_dispatch_us_mean", take_dispatch_n.load() ? static_cast<double>(compute_dispatch_ns.load()) / 1e3 / static_cast<double>(take_dispatch_n.load()) : 0.0},
                                                              {"take_draw_ms_total", take_draw_ns.load() / 1000000}, {"take_dispatch_ms_total", take_dispatch_ns.load() / 1000000},
                                                              {"takes_draw_dispatch", {take_draw_n.load(), take_dispatch_n.load()}}}}, {"fills_kept_on_the_engine_path", fills_kept.load()}, {"dynamic_maps_taken_at_work", c_dyn_taken_at_work.load()}, {"fills_of_cleared_targets_dropped", fills_of_cleared_targets_dropped.load()}, {"fills_of_cleared_depth_dropped", fills_of_cleared_depth_dropped.load()}, {"engine_draws_for_a_fetch_shader", fetch_builds.load()}, {"compute", Core::Vkb::Compute::Report()}, {"graphics", Core::Vkb::Graphics::Report()},
                                           {"work_census", Core::Vkb::WorkCensus::Report()}, {"side_census", Core::Vkb::SideCensus::Report()}, {"engine_calls_skipped", Core::Vkb::EngineCallsSkipped()},
                                           {"dev_log", Core::Vkb::DevLog::Report()}});
    }
}
/// Note 108 kill experiment (A/B only, never default): TLG_VKB_TEST_ZPASS=skip skips the shadow cascade passes (Z pass view types 1 and 2) whole; =nodraw runs the engine's
/// loop for them but drops our per-draw work (the draws are not captured: Graphics::Draw is not called). The fps ceilings of removing all / only our side of those passes.
int ZPassTest() {
    static const int mode = [] {
        const char* e = std::getenv("TLG_VKB_TEST_ZPASS");
        if (e == nullptr) {
            return 0;
        }
        return std::string{e} == "skip" ? 1 : std::string{e} == "nodraw" ? 2 : 0;
    }();
    return mode;
}
thread_local bool t_drop_draws = false;
/// A draw (kind 0 indexed, 1 auto, 2 indirect; `inline_draw`: the decal loop's inlined auto draw, where the hook sits on PrepareDraw).
/// `track`: the engine's draw notes the resources it uses (PrepareDraw's third argument).
u64 TakeDrawImpl(u64 ctx, u64 a1, u64 a2, u64 a3, u32 kind, bool inline_draw, bool track);
u64 TakeDraw(u64 ctx, u64 a1, u64 a2, u64 a3, u32 kind, bool inline_draw, bool track) {
    if (!TimesOn()) {
        return TakeDrawImpl(ctx, a1, a2, a3, kind, inline_draw, track);
    }
    const u64 t0 = TakeNs();
    const u64 r = TakeDrawImpl(ctx, a1, a2, a3, kind, inline_draw, track);
    take_draw_ns.fetch_add(TakeNs() - t0, std::memory_order_relaxed);
    take_draw_n.fetch_add(1, std::memory_order_relaxed);
    return r;
}
u64 TakeDrawImpl(u64 ctx, u64 a1, u64 a2, u64 a3, u32 kind, bool inline_draw, bool track) {
    if (auto& state = ContextStateOf(ctx); state.target_pointers != TargetPointers(ctx)) {
        state.target_pointers = TargetPointers(ctx);
        ApplyTargetSideEffects(ctx);
    }
    Publish();
    const u64 n0 = TimesOn() ? TakeNs() : 0;
    NoteShader(0, Rd<u64>(ctx, Ctx::VertexShader), 0x28);
    NoteShader(1, Rd<u64>(ctx, Ctx::PixelShader), 0x3c);
    if (TimesOn()) {
        note_shader_ns.fetch_add(TakeNs() - n0, std::memory_order_relaxed);
    }
    if (inline_draw) {
        inline_draws.fetch_add(1, std::memory_order_relaxed);
        TakePendingDynamicMap(); // pointer trace: as for every draw
        // note 58: the decal loop's inlined auto draw (0x1c727a7) was taken over and never drawn. It is drawn now, like any auto draw (its instance count is the loop's,
        // in ctx + 0x4724). TLG_VKB_TEST_DROP_INLINE=1 drops it again (A/B only).
        static const bool drop_inline = [] { const char* e = std::getenv("TLG_VKB_TEST_DROP_INLINE"); return e != nullptr && e[0] == '1'; }();
        if (!drop_inline) {
            draws.fetch_add(1, std::memory_order_relaxed);
            const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
            Core::Vkb::Graphics::Draw(ctx, kind, a1, a2, a3);
        }
        PrepareDrawSideEffects(ctx);
        Wr<u32>(ctx, 0x30, Rd<u32>(ctx, 0x30) + 1);
        Wr<u32>(ctx, 0x38, Rd<u32>(ctx, 0x38) + Rd<u32>(ctx, 0x4724) * static_cast<u32>(a1));
        return 0x8000000000000000ull; // PrepareDraw returns false: the caller does not draw
    }
    if (const u64 vs = Rd<u64>(ctx, Ctx::VertexShader); vs != 0 && Rd<u64>(ctx, Ctx::InputLayout) != 0 && Rd<u64>(vs + 0x30, 0xe0) == 0) {
        // V4: the engine makes the fetch shader of a vertex shader and an input layout in PrepareDraw the first time the two meet (FUN_02488580, stored at vs + 0x30 + 0xe0): its
        // PrepareDraw runs here once (its packets go unread) and the draw is ours like every later one (issue 66: the draw itself went to the engine's path too, whose packets
        // nobody reads, so the first draw of each vertex shader was missing). The draw functions set the instance count before PrepareDraw
        fetch_builds.fetch_add(1, std::memory_order_relaxed);
        static const u64 original_prepare = Core::GuestHooks::OriginalEntry("PrepareDraw");
        if (original_prepare == 0) {
            return 0;
        }
        if (kind != 2 && Rd<u32>(ctx, 0x4724) != 1) {
            Wr<u32>(ctx, 0x4724, 1);
        }
        reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(original_prepare)(ctx, kind == 2 ? 1 : 0, track ? 1 : 0); // as the three draw functions call it (0248e0a7, 024882f7, 0248e475)
        if (Rd<u64>(vs + 0x30, 0xe0) == 0) {
            return 0; // not made: the engine's own path, as before
        }
    }
    // R5: the hooked draw functions (DrawAuto 0x2488220, DrawIndexedCommon 0x248e080) set the instance count to 1 at their entry, before they draw; the hook sits at that
    // entry, so the write comes first here. Without it a draw took the count the decal loop's inlined draw left (11 to 43: one 4K full-screen pass drawn that many times).
    static const bool stale_instances = [] { const char* e = std::getenv("TLG_VKB_STALE_INSTANCES"); return e != nullptr && e[0] == '1'; }(); // A/B only: the old bug
    if (kind != 2 && !stale_instances && Rd<u32>(ctx, 0x4724) != 1) {
        Wr<u32>(ctx, 0x4724, 1);
        instance_resets.fetch_add(1, std::memory_order_relaxed);
    }
    draws.fetch_add(1, std::memory_order_relaxed);
    TakePendingDynamicMap(); // pointer trace: this thread's in-place Map's writes before the draw that may read them
    const u64 g0 = TimesOn() ? TakeNs() : 0;
    if (t_drop_draws) {
        return 1; // note 108 kill experiment only
    }
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
    Core::Vkb::Graphics::Draw(ctx, kind, a1, a2, a3); // V4: our pipeline for the bound shaders and state
    if (TimesOn()) {
        graphics_draw_ns.fetch_add(TakeNs() - g0, std::memory_order_relaxed);
    }
    ExecSideEffects(ctx, kind, a1, a2, a3);
    return 1;
}
/// P1 (parallel passes, TLG_VKB_PAR_ZPASS): an indexed draw of a pass made on another thread from a private copy of the device context (`ctx`). What TakeDrawImpl does for an
/// indexed draw, without what belongs to the engine's thread: the target side effects (the engine's thread made them when it handed the pass over), the per-context state
/// table, the census. False: not drawn (the vertex shader's fetch shader is not made yet: the engine's own path must run once; the caller keeps such draws on its thread).
Core::Trims::Tally worker_draws{0}, worker_refused{0};
bool TakeDrawWorker(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (const u64 vs = Rd<u64>(ctx, Ctx::VertexShader); vs != 0 && Rd<u64>(ctx, Ctx::InputLayout) != 0 && Rd<u64>(vs + 0x30, 0xe0) == 0) {
        worker_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (kind != 2 && Rd<u32>(ctx, 0x4724) != 1) {
        Wr<u32>(ctx, 0x4724, 1);
    }
    draws.fetch_add(1, std::memory_order_relaxed);
    worker_draws.fetch_add(1, std::memory_order_relaxed);
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: a pass of the device context, made on another thread
    Core::Vkb::Graphics::Draw(ctx, kind, a1, a2, a3);
    ExecSideEffects(ctx, kind, a1, a2, a3);
    return true;
}
/// The decal pass on a pass worker: its inlined auto draw from the worker's context copy (the instance count is the one in ctx + 0x4724, unlike a draw function's reset to 1)
void TakeInlineDrawWorker(u64 ctx, u32 count) {
    draws.fetch_add(1, std::memory_order_relaxed);
    worker_draws.fetch_add(1, std::memory_order_relaxed);
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: a pass of the device context, made on another thread
    Core::Vkb::Graphics::Draw(ctx, 1, count, 0, 0);
}
/// ... and on the engine's thread, where that draw would have been: what PrepareDraw and the inlined draw leave in the engine's objects and counters
void NoteInlineDrawNotMade(u64 ctx, u32 count, u32 instances) {
    inline_draws.fetch_add(1, std::memory_order_relaxed);
    PrepareDrawSideEffects(ctx);
    Wr<u32>(ctx, 0x30, Rd<u32>(ctx, 0x30) + 1);
    Wr<u32>(ctx, 0x38, Rd<u32>(ctx, 0x38) + instances * count);
}
/// A pass's draw recorded for a pass worker, on the engine's thread where the draw would have been: what TakeDrawImpl does around our draw
void NoteDrawNotMade(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (auto& state = ContextStateOf(ctx); state.target_pointers != TargetPointers(ctx)) {
        state.target_pointers = TargetPointers(ctx);
        ApplyTargetSideEffects(ctx);
    }
    NoteShader(0, Rd<u64>(ctx, Ctx::VertexShader), 0x28);
    NoteShader(1, Rd<u64>(ctx, Ctx::PixelShader), 0x3c);
    if (kind != 2 && Rd<u32>(ctx, 0x4724) != 1) {
        Wr<u32>(ctx, 0x4724, 1);
    }
    TakePendingDynamicMap();
    ExecSideEffects(ctx, kind, a1, a2, a3);
}
void NoteTargetsHandedOver(u64 ctx) {
    ApplyTargetSideEffects(ctx);
    TakePendingDynamicMap(); // P2: this thread's in-place Map is taken before the pass it may feed (as its first draw here would take it)
}
/// A dispatch of the device context (direct, fenced: the fence is an in-stream scratch label, see TagDispatchFenced; or indirect).
u64 TakeDispatchImpl(u64 ctx, u64 x, u64 y, u64 z, bool indirect, u64 args_address);
u64 TakeDispatch(u64 ctx, u64 x, u64 y, u64 z, bool indirect, u64 args_address = 0) {
    if (!TimesOn()) {
        return TakeDispatchImpl(ctx, x, y, z, indirect, args_address);
    }
    const u64 t0 = TakeNs();
    const u64 r = TakeDispatchImpl(ctx, x, y, z, indirect, args_address);
    take_dispatch_ns.fetch_add(TakeNs() - t0, std::memory_order_relaxed);
    take_dispatch_n.fetch_add(1, std::memory_order_relaxed);
    return r;
}
u64 TakeDispatchImpl(u64 ctx, u64 x, u64 y, u64 z, bool indirect, u64 args_address) {
    (indirect ? indirect_dispatches : dispatches).fetch_add(1, std::memory_order_relaxed);
    Publish();
    NoteShader(2, Rd<u64>(ctx, 0x4670), 0x28);
    TakePendingDynamicMap(); // pointer trace: this thread's in-place Map's writes before the dispatch that may read them
    const u64 c0 = TimesOn() ? TakeNs() : 0;
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
    Core::Vkb::Compute::Dispatch(ctx, static_cast<u32>(x), static_cast<u32>(y), static_cast<u32>(z), args_address); // V3: our pipeline, bound and recorded
    if (TimesOn()) {
        compute_dispatch_ns.fetch_add(TakeNs() - c0, std::memory_order_relaxed);
    }
    if (Rd<u64>(ctx, 0x4670) != 0) {
        ComputeSideEffects(ctx);
    }
    Wr<u32>(ctx, 0x34, Rd<u32>(ctx, 0x34) + 1);
    if (!indirect) {
        Wr<u32>(ctx, 0x3c, Rd<u32>(ctx, 0x3c) + static_cast<u32>(x) * static_cast<u32>(y) * static_cast<u32>(z));
    }
    return 1;
}
} // namespace Vkb

std::atomic<u64> g_l6_tag_ns{0}, g_l6_tag_n{0}; std::atomic<u64> g_l6_draw_ns{0}, g_l6_draw_n{0}, g_l6_dispatch_ns{0}, g_l6_dispatch_n{0};
thread_local u64 t_tag_seq = 0; ///< S2a: the record the last Tag made on this thread (0: none)
u64 Tag(u64 ctx, u64 a1, u64 a2, u64 a3, u64 ret, u32 kind, bool track, bool inline_draw = false, u64 a4 = 0, u64 a5 = 0) {
    t_tag_seq = 0;
    // EXPERIMENT (branch experiment, TLG_X_NO_RECORD=1): the draw is taken over and dropped: no record, no PS4 packet (the cost of the translation at the source)
    static const bool x_no_record = [] {
        const char* e = std::getenv("TLG_X_NO_RECORD");
        return e != nullptr && *e == '1';
    }();
    if (x_no_record && ctx != 0) {
        return 0x8000000000000000ull;
    }
    if (Vkb::On() && ctx != 0) [[unlikely]] {
        Core::Vkb::WorkCensus::Note(inline_draw ? "draw_inline" : kind == 0 ? "draw_indexed" : kind == 1 ? "draw_auto" : "draw_indirect", ret); // D2 census (debug)
        return Vkb::TakeDraw(ctx, a1, a2, a3, kind, inline_draw, track);
    }
    if (Core::NativeTsharpWatch::CtxCensusOn()) [[unlikely]] {
        Core::NativeTsharpWatch::CtxCensusNote(ctx); // S1b census (experiment branch)
    }
    L6Timers::Scope l6_scope{g_l6_tag_ns, g_l6_tag_n};
    PhaseClock clock;
    FrameTimeline::Hook();
    if (ctx == 0) {
        return 0;
    }
    const Class cls = Classify(ret);
    if (((Core::NativeConfig::DrawClasses >> cls) & 1) == 0) {
        tags_skipped_class.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    clock.Mark(0);
    SiteEntry* census_site = SiteCensusOn() ? SiteFor(static_cast<u32>(ret - ImageBase() + 0x1000000)) : nullptr;
    if (census_site != nullptr) {
        census_site->draws.fetch_add(1, std::memory_order_relaxed);
        census_site->kinds.fetch_or(1u << (kind & 31), std::memory_order_relaxed);
        if (generator_issuing) {
            census_site->generated.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // The game's resource tracking runs first (as it does at the start of PrepareDraw): it may update view descriptors
    // and write barrier packets or draw internal quads, which then come before the tag.
    RefreshTargets(ctx);
    if (track) {
        const u64 vertex_shader = Rd<u64>(ctx, Ctx::VertexShader);
        if (vertex_shader != 0 && Rd<u64>(vertex_shader, 0x420) == 0 && Rd<u64>(ctx, 0x4680) == 0 &&
            Rd<u64>(ctx, 0x4688) == 0 && Rd<u32>(ctx, 0x130c8) != 0x200) {
            RunResourceTracking(ctx);
        }
    }
    {
        static std::atomic<u32> forward_dumps{0};
        const VAddr base = image_base.load(std::memory_order_relaxed);
        if (base != 0 && ret - base + 0x1000000 == 0x1c7819d && forward_dumps.fetch_add(1) < 8) {
            const u64 ps = Rd<u64>(ctx, Ctx::PixelShader);
            std::string text = fmt::format("ps {:#x} flags 106={:#x} 107={:#x} 108={:#x} masks {:#x}/{:#x}:", ps,
                                           Rd<u8>(ps, 0x106), Rd<u8>(ps, 0x107), Rd<u32>(ps, 0x108), Rd<u64>(ps, 0xf0),
                                           Rd<u64>(ps, 0xf8));
            for (u32 slot = 0; slot < 16; ++slot) {
                const u64 view = Rd<u64>(ctx, Ctx::ShaderResourceTable(1) + slot * 8);
                if (view) {
                    text += fmt::format(" [{}: view {:#x} kind {} T# {:x} {:x} res {:#x}]", slot, view, Rd<u32>(view, 0x44),
                                        Rd<u32>(view, 0x58), Rd<u32>(view, 0x5c), Rd<u64>(view, 0x30));
                }
            }
            const u64 ps_gnm_dump = Rd<u64>(ps, 0x120);
            for (u32 k = 0; ps_gnm_dump && k < Rd<u8>(ps_gnm_dump, 3) && k < 40; ++k) {
                const u64 e = ps_gnm_dump + 0x3c + k * 4;
                text += fmt::format(" <{} s{} r{} f{}>", Rd<u8>(e, 0), Rd<u8>(e, 1), Rd<u8>(e, 2), Rd<u8>(e, 3));
            }
            LOG_INFO(Core, "native forward dump: {}", text);
        }
    }
    static thread_local NativeRegistry::DrawResources draw_resources;
    NativeRegistry::DrawResources* v2 = nullptr;
    if (NativeRegistry::enabled.load(std::memory_order_relaxed)) {
        draw_resources = {};
        v2 = &draw_resources;
        Guarded([&] { ObserveContext(ctx, v2); return u64{0}; });
        static std::atomic<u32> scan_counter{0};
        if (const u32 n = scan_counter.fetch_add(1, std::memory_order_relaxed); n % 16 == 0) {
            // which slots of the device context hold a Js resource, and which of those the description above did not collect (marked with bit 31 of the offset);
            // only the ones the description missed are counted (the byte width of buffers is part of the key)
            Guarded([&] {
                for (u32 offset = 0; offset < 0x13200; offset += 8) {
                    const u64 pointer = Obj(Rd<u64>(ctx, offset));
                    if (pointer > 0x10000) {
                        if (const u32 kind = Rd<u32>(pointer, 0x124); kind >= 1 && kind <= 4 && Rd<u64>(pointer, 0x30) > 0x100000000ull) {
                            bool collected = false;
                            const u64 address = Rd<u64>(pointer, 0x30);
                            if (kind == 1) {
                                for (u32 i = 0; i < v2->buffer_count && !collected; ++i) {
                                    collected = v2->buffers[i].begin == address;
                                }
                            } else {
                                for (u32 i = 0; i < v2->image_count && !collected; ++i) {
                                    collected = v2->images[i] == address;
                                }
                            }
                            if (!collected) {
                                NativeRegistry::NoteContextSlot(offset | 0x80000000u, kind | (kind == 1 ? Rd<u32>(pointer, 0x180) << 8 : 0u));
                            }
                        }
                    }
                }
                return u64{0};
            });
        }
    }
    clock.Mark(1);
    const Signature sig = Compute(ctx, a1, a2, a3, kind);
    clock.Mark(2);
    if (generator_issuing && TagCensus()) {
        // would a cache of records keyed by the whole signature (every group but the draw arguments) have hit?
        u64 key = 0xcbf29ce484222325ull;
        for (u32 g = 0; g < NumGroups; ++g) {
            if (g != Args) {
                key = (key ^ sig.group[g]) * 0x100000001b3ull;
            }
        }
        key = (key ^ sig.pipeline_key ^ kind) * 0x100000001b3ull;
        static std::array<std::atomic<u64>, 1u << 20> big;
        static std::array<std::atomic<u64>, 1u << 16> small;
        const u32 bi = static_cast<u32>(key >> 44), si = static_cast<u32>(key >> 48);
        record_cache_lookups.fetch_add(1, std::memory_order_relaxed);
        if (big[bi].exchange(key, std::memory_order_relaxed) == key) {
            record_cache_hits_big.fetch_add(1, std::memory_order_relaxed);
        }
        if (small[si].exchange(key, std::memory_order_relaxed) == key) {
            record_cache_hits_small.fetch_add(1, std::memory_order_relaxed);
        }
    }
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    const u64 k1 = sig.pipeline_key;
    Hasher h2, h3;
    h2.Add(sig.group[Targets]);
    h2.Add(sig.group[States]);
    h3.Add(sig.group[ShaderResources]);
    h3.Add(sig.group[Samplers]);
    const u64 k2 = h2.h;
    const u64 k3 = h3.h;
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(cls) | (kind << 8);
    std::memcpy(&words[3], &k1, sizeof(u64));
    std::memcpy(&words[5], &k2, sizeof(u64));
    std::memcpy(&words[7], &k3, sizeof(u64));
    v2_collect = v2;
    record_sig = &sig;
    const u64 seq = Guarded([&] { return MakeRecord(ctx, kind, a1, a2, a3, ret); });
    t_tag_seq = seq;
    record_sig = nullptr;
    v2_collect = nullptr;
    if (seq != 0) {
        const auto& record = Slot(seq);
        SignRecord(Slot(seq), sig, ctx);
    }
    clock.Mark(3);
    if (seq != 0 && generator_issuing && TagCensus()) {
        CountMerge(seq);
        AuditBindings(seq, cls);
    }
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    if (v2 != nullptr && seq != 0) {
        v2->seq = seq;
        NativeRegistry::StoreDraw(*v2);
    }
    const bool exec = seq != 0 && ExecEligible(ctx, seq, ret);
    if (exec && kind <= 2 && HookPlanModeImpl() != 0) [[unlikely]] {
        if (PlannerThreadModeImpl() == 0 || !QueuePlanRequest(seq, ctx, static_cast<u32>(cls))) {
            HookPlanDraw(seq, ctx, static_cast<u32>(cls)); // note 185 (note 192: on the planner thread instead)
        }
    }
    if (census_site != nullptr) {
        (exec ? census_site->executed : census_site->packet_path).fetch_add(1, std::memory_order_relaxed);
    }
    if (exec) {
        words[2] |= ExecFlag;
    } else {
        static std::mutex mutex;
        static std::map<std::tuple<u64, u32, u32>, u32> not_executed; ///< caller, kind, record flags -> draws
        static u64 last_ms = 0;
        std::lock_guard lock{mutex};
        ++not_executed[{ret - ImageBase() + 0x1000000, kind, seq != 0 ? (Slot(seq).flags | Slot(seq).reason << 8) : 0xffffu}];
        const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - last_ms >= 5000) {
            last_ms = now;
            for (const auto& [key, count] : not_executed) {
                LOG_INFO(Core, "draws left on the packet path per 5 s: caller {:#x} kind {} record flags {:#x} reason {:#x}: {} draws", std::get<0>(key),
                         std::get<1>(key), std::get<2>(key) & 0xff, std::get<2>(key) >> 8, count);
            }
            not_executed.clear();
        }
    }
    if (WriteDwords(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        tags_written.fetch_add(1, std::memory_order_relaxed);
        Live().gfx_tags.fetch_add(1, std::memory_order_relaxed);
        if (exec) {
            if (auto& state = ContextStateOf(ctx); state.target_pointers != TargetPointers(ctx)) {
                state.target_pointers = TargetPointers(ctx);
                ApplyTargetSideEffects(ctx);
            }
            exec_drawn.fetch_add(1, std::memory_order_relaxed);
            Live().gfx_exec.fetch_add(1, std::memory_order_relaxed);
            if (inline_draw) {
                PrepareDrawSideEffects(ctx);
                // what the inlined caller does after a successful PrepareDraw and draw packet
                Wr<u32>(ctx, 0x30, Rd<u32>(ctx, 0x30) + 1);
                Wr<u32>(ctx, 0x38, Rd<u32>(ctx, 0x38) + Rd<u32>(ctx, 0x4724) * static_cast<u32>(a1));
                return 0x8000000000000000ull; // PrepareDraw returns false: the caller does not draw
            }
            ExecSideEffects(ctx, kind, a1, a2, a3);
            return 1;
        }
        if (seq != 0 && kind <= 1 && !inline_draw &&
            Slot(seq).flags == (NoFetchObject | SpecialPipeline) && Slot(seq).reason == (ReasonNoFetchObject | ReasonUnsupportedInput)) {
            const u64 cursor = Rd<u64>(ctx + 0x47c0, 0x10);
            if (const u64 result = RebuildAfterGame(ctx, cursor - (2 + VideoCore::NativeTagPayloadDwords - 1) * sizeof(u32), a1, a2, a3,
                                                    a4, a5, kind, ret);
                result != 0) {
                return result;
            }
        }
    } else {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 t = NowNs();
    u64 last = last_tag_log_ns.load(std::memory_order_relaxed);
    if (t - last > 5'000'000'000ull && last_tag_log_ns.compare_exchange_strong(last, t) && last != 0) {
        LOG_INFO(Core, "native draw tags: {} written, {} failed, {} skipped (class not enabled), {} drawn from records",
                 tags_written.exchange(0), tags_failed.exchange(0), tags_skipped_class.exchange(0),
                 exec_drawn.exchange(0) + compute_drawn.exchange(0));
        std::string why;
        for (u32 k = 0; k < FbCount; ++k) {
            why += fmt::format(" {}: {};", FallbackNames[k], fallback_counts[k].exchange(0));
        }
        LOG_INFO(Core, "native draws on the packet path:{}", why);
        LOG_INFO(Core, "async compute dispatches: {} from records, {} on the packet path, {} without a record",
                 asc_drawn.exchange(0), asc_packet_path.exchange(0), asc_no_record.exchange(0));
        LOG_INFO(Core, "native tracking: {} resources, {} fast clear eliminates; game function: {} second resource, {} depth state",
                 track_native.exchange(0), track_eliminated.exchange(0), track_game_second.exchange(0),
                 track_game_depth.exchange(0));
    }
    return 0;
}

// The frame allocator (AllocFrameGarlic(allocator, size, align)) hands out memory from one ring: base at
// allocator + 0x18, size in the low half of the first qword. With native_draw_mode 3 and readbacks off the ring is taken out of page tracking.
std::atomic<bool> ring_checked{false};

// Study (documents/tlg/frame-pipeline-read-2026-10-23.md): who calls the engine's WaitRender (Ghidra 0x1c4efb0), which blocks the game thread until the render
// thread is idle. Counts the calls by return address (Ghidra address) and logs the table every 5 s; never skips the function.
u64 PS4_SYSV_ABI WaitRenderProbe(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static std::mutex mutex;
    static std::map<u32, u32> callers;
    static u64 last_ms = 0;
    const u32 site = static_cast<u32>(ret - ImageBase() + 0x1000000);
    std::lock_guard lock{mutex};
    ++callers[site];
    const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - last_ms >= 5000) {
        last_ms = now;
        for (const auto& [caller, count] : callers) {
            TLG_LOG(CP, Warn, "WaitRender per 5 s: caller {:#x}: {} calls", caller, count);
        }
        callers.clear();
    }
    return 0;
}

// Frame profiler, job level (documents/tlg/frame-profiler.md): the engine runs every job through one function, FUN_01e4baf0(pool, job) (Ghidra 0x1e4baf0). While a
// capture runs, a call hook on it replaces the return address with the exit stub and times the call; the job's own function (the first entry of the table at job+0x30)
// and its setup function (job+8) are recorded as the job's identity. Jobs shorter than TLG_JOB_MIN_US (default 8) are not written.
constexpr u32 JobSpanId = 1000;
struct JobShadow {
    u64 ret;
    u64 start;
    u64 exec;
    u64 setup;
};
thread_local JobShadow job_shadow[512];
thread_local u32 job_depth = 0;

u64 PS4_SYSV_ABI JobSpanExit() {
    const u64 end = FrameTimeline::Now();
    const JobShadow e = job_shadow[--job_depth];
    static const u64 min_ns = [] {
        const char* env = std::getenv("TLG_JOB_MIN_US");
        return (env && *env ? std::strtoull(env, nullptr, 10) : 8ull) * 1000;
    }();
    if (end - e.start >= min_ns) {
        const u64 base = ImageBase();
        const auto ghidra = [base](u64 address) { return address >= base ? address - base + 0x1000000 : address; };
        FrameTimeline::Record(FrameTimeline::GuestSpanInfo, ghidra(e.exec), end, ghidra(e.setup));
        FrameTimeline::Record(FrameTimeline::GuestSpan, (end - e.start) | (u64{JobSpanId} << 48), end, e.start);
    }
    return e.ret;
}

u64 PS4_SYSV_ABI JobSpanEnter(u64 pool, u64 job, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    if (!FrameTimeline::capture_active.load(std::memory_order_relaxed) || job_depth >= 512) {
        return 0;
    }
    static const u64 exit_stub = [] {
        FrameTimeline::RegisterSpan(JobSpanId, "Job:Run");
        return GuestHooks::ExitStub(reinterpret_cast<u64>(&JobSpanExit));
    }();
    if (exit_stub == 0) {
        return 0;
    }
    JobShadow& e = job_shadow[job_depth++];
    e.ret = ret;
    e.exec = 0;
    e.setup = 0;
    if (job != 0) {
        e.setup = *reinterpret_cast<const u64*>(job + 8);
        if (const u64 table = *reinterpret_cast<const u64*>(job + 0x30); table != 0) {
            e.exec = *reinterpret_cast<const u64*>(table);
        }
    }
    e.start = FrameTimeline::Now();
    *reinterpret_cast<u64*>(caller_rsp - 8) = exit_stub; // the function returns into the exit stub
    return 0;
}

// Task manager study (documents/tlg/light-scene-cap-plan.md section 8). The engine's task manager (one thread) keeps nodes on a waiting list (manager + 0x58, next node at
// node + 0x90) and a ready list (manager + 0x68); its poll function FUN_01e4b060(manager) moves one node whose dependencies are all finished to the ready list, or sleeps; its
// dispatch FUN_01e4a6f0(node) starts a node. A node's dependencies are at node + 0x40 (array) and node + 0x48 (count); a dependency is finished when
// (state at +0x80 == 3) ? pending at +0x78 == 1 : pending == 0 (the test the poll function itself uses). Both hooks only read and record while a capture runs.
/// Prototype (/test_delay?sched_all=1): the engine's poll, moving EVERY node whose dependencies are finished (same test, same waiting-list order) to
/// the tail of the ready list in one pass. Moved any: the engine's poll (and its yield) is skipped. None: 0, the engine's poll runs as it is (it finds
/// none again and waits on its semaphore or yields). Runs on the task manager's own thread, the only one that touches these lists.
u64 SchedPollAll(u64 m) {
    const auto rd32 = [](u64 address) { return *reinterpret_cast<const volatile u32*>(address); };
    const auto rd64 = [](u64 address) { return *reinterpret_cast<const volatile u64*>(address); };
    const auto wr64 = [](u64 address, u64 value) { *reinterpret_cast<volatile u64*>(address) = value; };
    const bool drops = Core::TestDelay::DropDepsOn();
    const u64 base = ImageBase();
    const auto vtable_of = [&](u64 object) -> u64 {
        const u64 vt = rd64(object);
        return vt >= base && vt < base + 0x4000000 ? vt - base + 0x1000000 : 0;
    };
    u32 moved = 0;
    u64 prev = 0;
    u64 node = rd64(m + 0x58);
    for (u32 guard = 0; node != 0 && guard < 4096; ++guard) {
        const u64 next = rd64(node + 0x90);
        const u64 deps = rd64(node + 0x40);
        const u32 count = rd32(node + 0x48);
        const auto finished = [&](u64 dep) {
            const u32 pending = rd32(dep + 0x78);
            return rd32(dep + 0x80) == 3 ? pending == 1 : pending == 0;
        };
        bool ok = true;
        for (u32 i = 0; ok && i < count; ++i) {
            const u64 dep = rd64(deps + 8ull * i);
            if (drops && Core::TestDelay::DropDep(vtable_of(node), vtable_of(dep))) {
                // side by side: wait only for the input's own inputs
                const u64 deps2 = rd64(dep + 0x40);
                const u32 count2 = rd32(dep + 0x48);
                for (u32 k = 0; ok && k < count2 && k < 512; ++k) {
                    ok = finished(rd64(deps2 + 8ull * k));
                }
                continue;
            }
            ok = finished(dep);
        }
        if (!ok) {
            prev = node;
            node = next;
            continue;
        }
        // unlink (the engine's code: head or predecessor's next; the waiting tail at +0x60 follows)
        if (prev == 0) {
            wr64(m + 0x58, next);
        } else {
            wr64(prev + 0x90, next);
        }
        if (rd64(m + 0x60) == node) {
            wr64(m + 0x60, prev);
        }
        // append to the ready list (head +0x68, tail +0x70)
        wr64(node + 0x90, 0);
        if (rd64(m + 0x70) == 0) {
            wr64(m + 0x68, node);
        } else {
            wr64(rd64(m + 0x70) + 0x90, node);
        }
        wr64(m + 0x70, node);
        ++moved;
        node = next;
    }
    Core::TestDelay::NoteSchedPoll(moved);
    return moved != 0 ? 1ull << 63 : 0;
}

u64 PS4_SYSV_ABI SchedPoll(u64 manager, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    const bool all = manager != 0 && (Core::TestDelay::SchedAll() || Core::TestDelay::DropDepsOn());
    if (!FrameTimeline::capture_active.load(std::memory_order_relaxed) || manager == 0) {
        return all ? SchedPollAll(manager) : 0;
    }
    const auto rd32 = [](u64 address) { return *reinterpret_cast<const volatile u32*>(address); };
    const auto rd64 = [](u64 address) { return *reinterpret_cast<const volatile u64*>(address); };
    u32 waiting = 0;
    u32 finished = 0;
    u64 first = 0;
    u64 node = rd64(manager + 0x58);
    for (u32 guard = 0; node != 0 && guard < 1024; ++guard, node = rd64(node + 0x90)) {
        ++waiting;
        const u64 deps = rd64(node + 0x40);
        const u32 count = rd32(node + 0x48);
        bool ok = true;
        for (u32 i = 0; ok && deps != 0 && i < count && i < 512; ++i) {
            const u64 dep = rd64(deps + 8ull * i);
            if (dep == 0) {
                continue;
            }
            const u32 state = rd32(dep + 0x80);
            const u32 pending = rd32(dep + 0x78);
            ok = state == 3 ? pending == 1 : pending == 0;
        }
        if (ok) {
            ++finished;
            if (first == 0) {
                first = node;
            }
            if (finished <= 6) {
                FrameTimeline::Record(FrameTimeline::SchedNode, node, FrameTimeline::Now(), 1);
            }
        }
    }
    const u64 ready = rd64(manager + 0x68);
    FrameTimeline::Record(FrameTimeline::SchedPoll, u64{waiting} | (u64{finished} << 16) | (u64{ready != 0} << 32), FrameTimeline::Now(), first);
    return all ? SchedPollAll(manager) : 0;
}

u64 PS4_SYSV_ABI SchedDispatch(u64 node, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    if (!FrameTimeline::capture_active.load(std::memory_order_relaxed) || node == 0) {
        return 0;
    }
    const u32 state = *reinterpret_cast<const volatile u32*>(node + 0x80);
    const u32 pending = *reinterpret_cast<const volatile u32*>(node + 0x78);
    const u32 flags = *reinterpret_cast<const volatile u32*>(node + 0x84);
    const u64 now = FrameTimeline::Now();
    FrameTimeline::Record(FrameTimeline::SchedNode, node, now, 2 | (u64{state} << 8) | (u64{pending} << 16) | (u64{flags} << 32));
    // the node is the task object: kind 3 = its vtable (Ghidra address) << 8, then kind 4 = each dependency node with its vtable << 8 (fix A cost trace, 2026-11-27)
    const u64 base = ImageBase();
    const auto vtable_of = [base](u64 object) -> u64 {
        if (!IsHeapPointer(object) || (object & 7) != 0) {
            return 0;
        }
        const u64 vt = *reinterpret_cast<const volatile u64*>(object);
        return vt >= base && vt < base + 0x4000000 ? vt - base + 0x1000000 : 0;
    };
    FrameTimeline::Record(FrameTimeline::SchedNode, node, now, 3 | (vtable_of(node) << 8));
    const u64 deps = *reinterpret_cast<const volatile u64*>(node + 0x40);
    const u32 count = *reinterpret_cast<const volatile u32*>(node + 0x48);
    for (u32 i = 0; IsHeapPointer(deps) && i < count && i < 64; ++i) {
        const u64 dep = *reinterpret_cast<const volatile u64*>(deps + 8ull * i);
        if (dep != 0) {
            FrameTimeline::Record(FrameTimeline::SchedNode, dep, now, 4 | (vtable_of(dep) << 8));
        }
    }
    return 0;
}

/// F2.2: `FUN_01c98930(texture holder, rows)` maps a dynamic texture for writing (Map discard), `memcpy`s its rows into the mapped window and returns without an Unmap (an empty function
/// in the engine). The window is announced here, when the copy is done, not at the next frame start: until then an upload of the image sees the window's announcement lag behind its bytes.
u64 PS4_SYSV_ABI DynTextureFill(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)ret;
    static const u64 original = Core::GuestHooks::OriginalEntry("DynTextureFill");
    if (Core::Vkb::On() && original != 0 && IsHeapPointer(a0)) [[unlikely]] {
        Core::Vkb::WorkCensus::Note("dyn_texture_fill", ret); // D2 census (debug)
        Core::Vkb::WorkCensus::Scope scope{"DynTextureFill"};
        // V2e: the engine maps the dynamic texture (holder + 0x40) write-discard and copies its rows in, once a frame (holder + 0x20 is the frame it did); our image gets the new contents
        const u64 before = Rd<u64>(a0, 0x20);
        const u64 result = reinterpret_cast<GuestDraw6>(original)(a0, a1, a2, a3, a4, a5);
        // issue 259: the rows go into the Map's linear block, not into the texture's memory, so re-reading that memory brought back old contents. The block is
        // complete here: it goes into our image now (TextureMapWritten), in the stream before any later work reads the texture (taken only at the thread's next
        // draw, the copy came after work that already read the texture: rocks stayed wet in 6 of 8 takes, 0 of 7 when taken here). LEGACY(texture_maps):
        // TLG_LEGACY_TEXTURE_MAPS=1 re-reads the texture's memory here, as before
        TakePendingTextureMap();
        if (const u64 texture = Rd<u64>(a0, 0x40); !Core::Vkb::TextureMapsOn() && Rd<u64>(a0, 0x20) != before && IsHeapPointer(texture)) {
            Core::Vkb::TextureCpuWritten(Rd<u64>(texture, 0x10), 0); // D4-01: both of the engine's write branches map subresource 0 only (01c98930)
        }
        return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
    }
    return 0;
}

/// `TLG_LIGHT_RING=1`: the frame allocator (`JsDevice_AllocFrameGarlic`, Ghidra 0x2476350) bumps its offset (`allocator + 4`) with plain reads and writes: the engine only calls it from the render thread.
/// The light ring redirect calls it from the thread that writes the lights, so every call (the engine's own, through the hook below, and ours) takes this lock.
bool FrameAllocLocked() {
    // TLG_SLOT_RING=1 allocates from the slot writers' thread too
    static const bool on = [] {
        const char* e = std::getenv("TLG_LIGHT_RING");
        const char* s = std::getenv("TLG_SLOT_RING");
        const char* k = std::getenv("TLG_SKIN_RING");
        // default on since 2026-11-11 (review notes A3): each ring is on unless its switch is =0
        return (e == nullptr || e[0] != '0') || (s == nullptr || s[0] != '0') || (k == nullptr || k[0] != '0');
    }();
    return on;
}
std::mutex g_frame_alloc_mutex;
thread_local bool t_host_side_alloc = false;   // R3c: this allocation is for the slot ring with its blocks in normal memory (slot_blocks.h)

u64 LockedFrameAlloc(u64 original, u64 allocator, u64 size, u64 alignment) {
    u64 block;
    {
        std::scoped_lock lock{g_frame_alloc_mutex};
        u64 host_base = 0, host_size = 0;
        if (t_host_side_alloc && Core::Vkb::HostSideRing(host_base, host_size)) {
            // R3a/R3c: the slot ring's blocks come from the ring's old window in host memory (the engine's own blocks, and the skin, light and recording redirects', are
            // in device memory now); a bump allocator as the engine's (its size rounding included), wrapping at the end: a lap is hundreds of frames for these
            static u64 host_offset = 0; // (under g_frame_alloc_mutex)
            const u64 align = std::max<u64>(alignment & 0xffffffffull, 1);
            const u64 need = ((size & 0xffffffffull) + 0x43f) & ~0x3full;
            u64 at = (host_base + host_offset + align - 1) & ~(align - 1);
            if (at + need > host_base + host_size) {
                at = (host_base + align - 1) & ~(align - 1);
            }
            host_offset = at + need - host_base;
            block = at;
        } else {
            block = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(original)(allocator, size, alignment);
        }
    }
    return block;
}

std::atomic<u64> g_frame_allocator{0}; ///< the engine's frame allocator (freeze_sim test)
u32 FrameAllocMarkImpl() {
    const u64 a = g_frame_allocator.load(std::memory_order_acquire);
    if (a == 0) {
        return 0;
    }
    std::scoped_lock lock{g_frame_alloc_mutex};
    return Rd<u32>(a, 4);
}
void FrameAllocRewindImpl(u32 mark) {
    const u64 a = g_frame_allocator.load(std::memory_order_acquire);
    if (a == 0 || mark == 0) {
        return;
    }
    std::scoped_lock lock{g_frame_alloc_mutex};
    Wr<u32>(a, 4, mark);
}
u64 PS4_SYSV_ABI RingDiscover(u64 allocator, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (allocator != 0) {
        g_frame_allocator.store(allocator, std::memory_order_release);
    }
    if (allocator != 0 && Core::Vkb::On()) {
        (void)Core::Vkb::PlaceFrameRing(allocator); // R3a (TLG_VKB_RING_VRAM=1), once
        Core::Vkb::NoteFrameRing(Rd<u64>(allocator, 0x18), Rd<u64>(allocator, 0x0) & 0xffffffffull);
    }
    // with a ring redirect on (FrameAllocLocked), the engine's allocation runs here under the allocator lock and its result is returned
    u64 allocated = 0;
    bool ran = false;
    if (FrameAllocLocked() && allocator != 0) {
        if (static const u64 original = Core::GuestHooks::OriginalEntry("AllocFrameGarlic"); original != 0) {
            allocated = LockedFrameAlloc(original, allocator, a1, a2);
            ran = true;
        }
    }
    const auto finish = [&]() -> u64 { return ran ? (0x8000000000000000ull | (allocated & 0x7fffffffffffffffull)) : 0; };
    if (ring_checked.load(std::memory_order_relaxed)) {
        return finish();
    }
    if (EmulatorSettings.GetReadbacksMode() != 0 || allocator == 0) {
        return finish();
    }
    if (ring_checked.exchange(true)) {
        return finish();
    }
    const u64 base = Rd<u64>(allocator, 0x18);
    const u64 size = Rd<u64>(allocator, 0x0) & 0xffffffffull;
    if (base == 0 || (base & 0xfff) != 0 || (size & 0xfff) != 0 || size < (1ull << 20) ||
        size > (1ull << 30)) {
        TLG_LOG(CP, Warn, "native draw: frame allocator ring not recognised (base {:#x}, size {:#x})",
                    base, size);
        return finish();
    }
    VideoCore::UntrackedRing::Get().Set(base, size);
    // Pages the tracker already protected become writable; nothing protects them again.
    Core::Memory::Instance()->GetAddressSpace().Protect(base, size, Core::MemoryPermission::ReadWrite);
    LOG_INFO(Core, "native draw: upload ring {:#x} + {:#x} is no longer page tracked", base, size);
    return finish();
}

u64 PS4_SYSV_ABI TagIndexed(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (NativePassLoops::engine_recording) { // A5b verify: the engine's draw
        if (NativePassLoops::EngineDraw(ctx, 0, a1 & 0xffffffffu, a2 & 0xffffffffu, a3 & 0xffffffffu)) {
            return 1ull << 63;
        }
    }
    return Tag(ctx, a1, a2, a3, ret, 0, (a4 & 0xff) != 0, false, a4, a5);
}
bool ExecEligibleCompute(u64 ctx, u64 seq, u64 caller) {
    if (Slot(seq).flags != 0 || (Rd<u8>(ctx, 0x13009) & 1) != 0) {
        return false;
    }
    if (RecordRingFull(seq)) {
        return false;
    }
    return true;
}

/// A dispatch wrapper (x, y, z thread groups): PrepareDispatch, the constant update engine flush and the dispatch packet.
/// With execution the game's PrepareDispatch still runs (it tracks the bound resources and writes the program
/// packets); the flush and the dispatch packet are replaced by the tag.
u64 TagCompute(u64 ctx, u64 x, u64 y, u64 z, u64 ret, bool exec_capable) {
    if (ctx == 0 || x == 0 ||
        ((Core::NativeConfig::DrawClasses >> Other) & 1) == 0) {
        return 0;
    }
    if (Vkb::On()) [[unlikely]] {
        Core::Vkb::WorkCensus::Note("dispatch", ret); // D2 census (debug)
        return Vkb::TakeDispatch(ctx, x, y, z, false);
    }
    // The resource tracking runs natively first; the descriptor flush and the program packets of PrepareDispatch are the
    // game's own and only run (in the wrapper) when the dispatch is not executed from its record
    if (NativeRegistry::enabled.load(std::memory_order_relaxed)) {
        Guarded([&] { ObserveComputeContext(ctx); return u64{0}; });
    }
    if (Rd<u64>(ctx, 0x4670) != 0) {
        RunComputeTracking(ctx);
    }
    static thread_local NativeRegistry::DrawResources dispatch_resources;
    NativeRegistry::DrawResources* v2 = nullptr;
    if (NativeRegistry::enabled.load(std::memory_order_relaxed)) {
        dispatch_resources = {};
        v2 = &dispatch_resources;
    }
    v2_collect = v2;
    const u64 seq = Guarded([&] { return MakeComputeRecord(ctx, x, y, z, ret); });
    v2_collect = nullptr;
    if (v2 != nullptr && seq != 0) {
        v2->seq = seq;
        NativeRegistry::StoreDraw(*v2);
    }
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (3u << 8);
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    const bool exec = exec_capable && ExecEligibleCompute(ctx, seq, ret);
    if (exec) {
        words[2] |= ExecFlag;
    }
    if (!WriteDwords(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    tags_written.fetch_add(1, std::memory_order_relaxed);
    Live().compute_tags.fetch_add(1, std::memory_order_relaxed);
    if (!exec) {
        return 0;
    }
    Live().compute_exec.fetch_add(1, std::memory_order_relaxed);
    ComputeSideEffects(ctx);
    Wr<u32>(ctx, 0x34, Rd<u32>(ctx, 0x34) + 1);
    Wr<u32>(ctx, 0x3c, Rd<u32>(ctx, 0x3c) + static_cast<u32>(x) * static_cast<u32>(y) * static_cast<u32>(z));
    compute_drawn.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// JsDeviceContext::DispatchIndirect(context, argument buffer, offset): PrepareDispatch, the set-base packet with the
/// argument buffer and the indirect dispatch packet. The record is the compute record without the group counts (they are
/// read from the argument buffer when the dispatch runs); while the call site is not verified it is tagged like a direct
/// dispatch and compared with the game's packets.
u64 PS4_SYSV_ABI TagDispatchIndirect(u64 ctx, u64 buffer, u64 offset, u64 a3, u64 a4, u64 a5, u64 ret) {
    NativeSiteGen::CensusDispatch(ret, generator_issuing);
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (ctx == 0 || !valid(buffer) ||
        ((Core::NativeConfig::DrawClasses >> Other) & 1) == 0 ||
        Rd<u64>(ctx, 0x4670) == 0) {
        return 0;
    }
    if (Vkb::On()) [[unlikely]] {
        const u64 args = (static_cast<u64>(Rd<u32>(buffer, 0x30)) & 0xfffffff8ull) | (static_cast<u64>(Rd<u32>(buffer, 0x34)) & 0xff) << 32;
        return Vkb::TakeDispatch(ctx, 0, 0, 0, true, args != 0 ? args + offset : 0);
    }
    RunComputeTracking(ctx);
    static thread_local NativeRegistry::DrawResources indirect_resources;
    NativeRegistry::DrawResources* v2 = nullptr;
    if (NativeRegistry::enabled.load(std::memory_order_relaxed)) {
        indirect_resources = {};
        v2 = &indirect_resources;
    }
    v2_collect = v2;
    const u64 seq = Guarded([&] { return MakeComputeRecord(ctx, 1, 1, 1, ret); });
    v2_collect = nullptr;
    if (v2 != nullptr && seq != 0) {
        v2->seq = seq;
        NativeRegistry::StoreDraw(*v2);
    }
    auto& slot = Slot(seq);
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        return 0;
    }
    u32 kept = 0;
    for (u32 i = 0; i < slot.count; ++i) {
        const u32 index = slot.regs[i].index;
        if (index < Core::NativeDraw::ComputeRegisterBase + 1 || index > Core::NativeDraw::ComputeRegisterBase + 3) {
            slot.regs[kept++] = slot.regs[i]; // the group counts come from the argument buffer
        }
    }
    slot.count = kept;
    const u64 address = (static_cast<u64>(Rd<u32>(buffer, 0x30)) & 0xfffffff8ull) | (static_cast<u64>(Rd<u32>(buffer, 0x34)) & 0xff) << 32;
    const bool exec = ExecEligibleCompute(ctx, seq, ret);
    slot.kind = exec ? 11 : 3;
    slot.args_addr = address;
    slot.a2 = static_cast<u32>(offset);
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | ((exec ? 11u : 3u) << 8) | (exec ? ExecFlag : 0u);
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    if (!WriteDwords(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    tags_written.fetch_add(1, std::memory_order_relaxed);
    Live().compute_tags.fetch_add(1, std::memory_order_relaxed);
    if (!exec) {
        return 0;
    }
    Live().compute_exec.fetch_add(1, std::memory_order_relaxed);
    ComputeSideEffects(ctx);
    Wr<u32>(ctx, 0x34, Rd<u32>(ctx, 0x34) + 1);
    compute_drawn.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// Issue 74: the game queue of an async compute context: the Gnm virtual queue id at + 0x1c88 (see TypedUnitRelease); UnknownQueue when it cannot be read
u32 AsyncQueueOf(u64 jcc) {
    if (!Core::Vkb::ReleaseAtSubmit()) {
        return Core::Vkb::NoQueue; // switch off: not read
    }
    if (!IsHeapPointer(jcc) || !IsHeapPointer(jcc + 0x1c88)) {
        return Core::Vkb::UnknownQueue;
    }
    const u32 queue = Rd<u32>(jcc, 0x1c88);
    return queue >= 1 && queue <= 64 ? queue : Core::Vkb::UnknownQueue;
}

/// CsCopyBufferDwords(writer, destination, source, bytes): the game's own code builds the descriptors and binds the copy
/// shader; with execution the record replaces that and the dispatch packet.
u64 TagCsCopy(u64 writer, u64 destination, u64 source, u64 bytes, u64 ret) {
    const u64 ctx = writer - 0x47c0;
    if (writer == 0 ||
        ((Core::NativeConfig::DrawClasses >> Other) & 1) == 0) {
        return 0;
    }
    if (Vkb::On()) [[unlikely]] {
        Core::Vkb::WorkCensus::Note("cs_copy", ret, bytes); // D2 census (debug)
        const bool forced = LateForced(bytes, ret); // (picture test)
        if (KeepMapCopy(destination, source, bytes, ret)) { // issue 85 (first: a second Map does not end the filling of the first one's block)
            if (forced) [[unlikely]] {
                RunAllNow();
            }
            return 1;
        }
        TakePendingDynamicMap(); // pointer trace: before a buffer copy that may read this thread's mapped buffer
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
        (void)Core::Vkb::CopyBuffer(destination, source, bytes); // V3c for buffers: our copy in the frame stream (the engine's copy shader and its packets are skipped)
        if (forced) [[unlikely]] {
            RunAllNow();
        }
        return 1;
    }
    if (bytes >= (8u << 20)) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 12) {
            LOG_INFO(Core, "CsCopyBufferDwords of {} bytes: caller {:#x} destination {:#x} source {:#x}", bytes, ret - ImageBase() + 0x1000000,
                     destination, source);
        }
    }
    const u64 seq = Guarded([&] { return MakeCopyRecord(ctx, destination, source, bytes, ret); });
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (3u << 8);
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    const bool exec = (Rd<u8>(ctx, 0x13009) & 1) == 0 && ExecEligibleCompute(ctx, seq, ret);
    if (exec) {
        words[2] |= ExecFlag;
    }
    if (!WriteDwords(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    tags_written.fetch_add(1, std::memory_order_relaxed);
    Live().compute_tags.fetch_add(1, std::memory_order_relaxed);
    if (!exec) {
        return 0;
    }
    Live().compute_exec.fetch_add(1, std::memory_order_relaxed);
    compute_drawn.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

bool ExecEligibleAsc(u64 seq, u64 caller);

/// FUN_02473340(async compute context, destination, source, bytes): the async context's buffer copy, the device's copy shader
/// with both buffers described as read-write buffers. While the record of the call site is not verified the tag precedes the
/// game's packets; then the function is replaced by the tag.
u64 PublishAscMemoryCopy(u64 jcc, u64 destination, u64 source, u64 to, u64 from, u64 bytes, u64 ret);

u64 PS4_SYSV_ABI TagAscCsCopy(u64 jcc, u64 destination, u64 source, u64 bytes_arg, u64 a4, u64 a5, u64 ret) {
    const u64 bytes = bytes_arg & 0xffffffff;
    if (jcc == 0 || Rd<u8>(jcc, 0x1c7c) == 0 || bytes == 0 ||
        bytes > (1ull << 30) || destination == 0 || source == 0) {
        return 0;
    }
    if (Vkb::On()) [[unlikely]] {
        TakePendingMapCopies(); // issue 85
        Core::Vkb::WorkCensus::Note("async_cs_copy", ret, bytes); // D2 census (debug)
        const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(jcc)}; // issue 74: the async compute context's work
        // api-contract.md W5b: the engine's buffer move (GpuHeap_MoveOneResource, the call at 01f7eec3) swaps the holder to the new buffer as soon as this returns
        if (ret - ImageBase() + 0x1000000 == 0x1f7eec8 && Core::Vkb::MoveBufferNow(destination, source, bytes)) {
            return 1;
        }
        (void)Core::Vkb::CopyBuffer(destination, source, bytes); // our copy in the frame stream
        return 1;
    }
    const auto in_guest_memory = [](u64 pointer) { return IsHeapPointer(pointer); };
    if (in_guest_memory(destination) && in_guest_memory(source) && (bytes & 3) == 0) {
        // the device's buffer copy is a copy of memory: the command processor copies it (two images of the same layout as images)
        return PublishAscMemoryCopy(jcc, 0, 0, destination, source, bytes, ret);
    }
    const u64 seq = Guarded([&] { return MakeCopyRecord(jcc, destination, source, bytes, ret, true); });
    if (seq == 0 || Slot(seq).flags != 0) {
        return 0;
    }
    const bool exec = ExecEligibleAsc(seq, ret);
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (3u << 8) | (exec ? ExecFlag : 0u);
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    if (!WriteDwordsAt(jcc + 0x60, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    tags_written.fetch_add(1, std::memory_order_relaxed);
    if (!exec) {
        asc_packet_path.fetch_add(1, std::memory_order_relaxed);
        Live().asc_packet.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    asc_drawn.fetch_add(1, std::memory_order_relaxed);
    Live().asc_exec.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// issue 83 P4 (TLG_VKB_COUNTER_VALUE_STREAM, default on; 0: the old processor write at record time): a counter's value as a fill in the frame stream
inline bool CounterValueInStream() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_COUNTER_VALUE_STREAM"); return e == nullptr || e[0] != '0'; }();
    return on;
}

using GuestFunction6 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64);
bool StripPackets(u64 begin, u64 end);

std::atomic<u64> g_aabb_count_buffer{0};         ///< K1 check: the render device's + 0x27a8 (set at BeginRecording)
std::atomic<u32> g_aabb_readbacks_since_read{0}; ///< K1 check: CounterReadbacks into it since the last AABB read (a BeginRecording that dispatched)
std::atomic<u32> g_rec_groups_at_dispatch{0};    ///< K1 check: the recording BeginRecording's group count (set at its start)
std::atomic<u64> c_aabb_guarded{0};              ///< K2 check: AABB reads whose records name groups not in the table (logged; the pass flags should leave none)
std::atomic<u32> g_reads_since_dispatch{0}, g_dispatch_groups{0}; ///< K1 check: reads of the records since the last AABB dispatch; that dispatch's frame group count

/// FUN_02471530(async compute context, counter buffer, unordered access view): hands an append / consume counter back to its
/// buffer. A counter without a GDS slot or with a pending initial value is a CPU write of that value; otherwise the GPU
/// counter in GDS is copied to the buffer's memory (a DMA packet and a scratch label in the game's function): a GDS read-back
/// record (kind 9).
u64 PS4_SYSV_ABI TagAscCounterReadback(u64 jcc, u64 buffer, u64 view, u64 a3, u64 a4, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (jcc == 0 || !valid(buffer) || !valid(view)) {
        return 0;
    }
    if (buffer == g_aabb_count_buffer.load(std::memory_order_relaxed)) {
        g_aabb_readbacks_since_read.fetch_add(1, std::memory_order_relaxed); // K1 check: the AABB count's readback (BeginRecording dispatched)
        g_reads_since_dispatch.store(0, std::memory_order_relaxed);
        g_dispatch_groups.store(g_rec_groups_at_dispatch.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    const u64 memory = ((static_cast<u64>(Rd<u32>(buffer, 0x64)) & 0xfff) << 32) + Rd<u32>(buffer, 0x60);
    if (memory == 0 || (memory & 3) != 0) {
        return 0;
    }
    const u32 slot = Rd<u32>(view, 0x84);
    u32 pending = 0xffffffffu;
    if (slot != 0xffffffffu) {
        if (slot >= 8) {
            return 0;
        }
        pending = Rd<u32>(jcc, 0x2158 + slot * 4);
    }
    if (Vkb::On() && slot != 0xffffffffu && pending == 0xffffffffu) [[unlikely]] {
        TakePendingMapCopies(); // issue 85: the counter goes into a buffer the game may just have mapped and filled
        const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(jcc)}; // issue 74: the async compute context's work
        (void)Core::Vkb::CopyFromGds(Rd<u32>(jcc, 0x22f8) + slot * 4ull, memory, sizeof(u32)); // the GPU counter, GDS to memory in the frame stream
        Wr<u32>(buffer, 0x2c, Rd<u32>(jcc, 0x22fc));
        return 1;
    }
    if (slot != 0xffffffffu && pending == 0xffffffffu) {
        // the GPU counter: GDS to memory, in stream order
        const u64 seq = TakeSeq();
        if (RecordRingFull(seq)) {
            return 0;
        }
        auto& record = Slot(seq);
        record.seq.store(0, std::memory_order_release);
        record.check_count = 0;
        record.count = 0;
        record.kind = 9;
        record.flags = 0;
        record.caller = ret;
        record.a1 = 1;
        record.a2 = static_cast<u32>(Rd<u32>(jcc, 0x22f8) + slot * 4ull); // GDS byte offset
        record.args_addr = memory;
        record.dst_usage = Core::NativeResources::ResourceUsage(buffer);
        record.seq.store(seq, std::memory_order_release);
        u32 words[2 + VideoCore::NativeTagPayloadDwords];
        words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
        words[1] = VideoCore::NativeTagMagic;
        words[2] = static_cast<u32>(Other) | (9u << 8) | ExecFlag;
        std::memset(&words[3], 0, 3 * sizeof(u64));
        std::memcpy(&words[9], &seq, sizeof(u64));
        words[11] = 0;
        words[12] = 0;
        if (!WriteDwordsAt(jcc + 0x60, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
            return 0;
        }
        tags_written.fetch_add(1, std::memory_order_relaxed);
    } else {
        // the counter's value (no GPU counter, or a start value set on the context): the engine writes it into the buffer's memory
        u32 value = pending;
        if (slot == 0xffffffffu) {
            value = Rd<u32>(view, 0x88) != 0xffffffffu ? Rd<u32>(view, 0x88) : 0;
        }
        // issue 83 P4: with Vkb on the GPU owns this buffer (a counter buffer; its other case above is a GPU copy from GDS), so the value is a 4-byte
        // fill at this point of the frame stream, in the game's order, like the copy from GDS. The engine's own processor write landed at record time, while
        // earlier work on the buffer could still be in flight, and never reached a device copy of it. TLG_VKB_COUNTER_VALUE_STREAM=0: that old write.
        if (Vkb::On() && CounterValueInStream()) [[unlikely]] {
            TakePendingMapCopies(); // issue 85
            if (Core::Vkb::FillBuffer(memory, sizeof(u32), value)) {
                Live().counter_value_stream.fetch_add(1, std::memory_order_relaxed);
            } else { // not one of our buffers (counted; the engine's write is the only way left)
                if (Live().counter_value_not_ours.fetch_add(1, std::memory_order_relaxed) == 0) {
                    LOG_WARNING(Render_Vulkan, "vkb counter value: the counter buffer at {:#x} is not one of our buffers; the value is written by the processor (counted)", memory);
                }
                Wr<u32>(memory, 0, value);
            }
        } else {
            Wr<u32>(memory, 0, value);
        }
    }
    Wr<u32>(buffer, 0x2c, Rd<u32>(jcc, 0x22fc));
    Live().counter_readback.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// JsDeviceContext::CopyStructureCount (ctx slot 16, FUN_0247e770; line-pass-gaps.md LG2), the device context's twin of the counter read-back above:
/// (ctx, destination buffer, destination offset, unordered access view). The engine ignores the offset: the count always lands at the buffer's byte 0.
/// The view's counter slot is `view + 0x84`; a count set on the context this frame (`ctx + 0x20d8 + 4 * slot`, not -1) is the engine's own CPU write of that value
/// into the buffer (it runs, and our copy of the buffer gets the bytes); otherwise the GPU counter (GDS `ctx + 0x130b8 + 4 * slot`) is copied to the buffer in the
/// frame stream and the engine's DMA packet is not written.
/// tier-2 gap pass (debug, contract census): FUN_018b4090 copies a mesh's slot-0 buffer B into a new '_c_gbuf' buffer; its source is B's CPU copy (+ 0x50) or, when
/// B has none, B's GPU memory (holder + 0x38 -> + 0x20 -> + 0x30) read by the CPU. Under our backend that memory is stale when B lives in our device memory.
/// Counts the source kind; the game's function then runs as it is.
u64 PS4_SYSV_ABI NoteCGbufVariant(u64 a0, u64 mesh, u64 instance, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a0, (void)instance, (void)a3, (void)a4, (void)a5, (void)ret;
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (!Vkb::On() || !Core::Vkb::ContractCensusOn() || !valid(mesh)) {
        return 0;
    }
    Guarded([&]() -> u64 {
        const u64 set = Rd<u64>(mesh, 0x88) != 0 ? Rd<u64>(mesh, 0x88) : Rd<u64>(mesh, 0x80);
        if (!valid(set) || Rd<u32>(set, 0x68) == 0 || !valid(Rd<u64>(set, 0x60))) {
            return 0;
        }
        const u64 b = Rd<u64>(Rd<u64>(set, 0x60), 0);
        if (!valid(b)) {
            return 0;
        }
        if (Rd<u64>(b, 0x50) != 0) {
            Core::Vkb::ContractNote("T2 c_gbuf source: CPU copy");
            return 0;
        }
        const u64 holder = Rd<u64>(b, 0x38);
        const u64 js = valid(holder) ? Rd<u64>(holder, 0x20) : 0;
        if (!valid(js)) {
            Core::Vkb::ContractNote("T2 c_gbuf source: none");
            return 0;
        }
        Core::Vkb::ContractNote(Core::Vkb::BufferOnDevice(Rd<u64>(js, 0x30), Rd<u32>(js, 0x180)) ? "T2 c_gbuf source: GPU memory, lives in our device memory (stale)"
                                                                                                : "T2 c_gbuf source: GPU memory, in engine memory");
        return 0;
    });
    return 0;
}

u64 PS4_SYSV_ABI TagCopyStructureCount(u64 ctx, u64 buffer, u64 offset, u64 view, u64 a4, u64 a5, u64 ret) {
    (void)ret;
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (!Vkb::On() || !valid(ctx) || !valid(buffer) || !valid(view)) {
        return 0;
    }
    const u64 memory = ((static_cast<u64>(Rd<u32>(buffer, 0x64)) & 0xfff) << 32) + Rd<u32>(buffer, 0x60);
    const u32 slot = Rd<u32>(view, 0x84);
    if (memory == 0 || (memory & 3) != 0 || slot >= 8) {
        return 0; // the game's function as it is
    }
    if (Rd<u32>(ctx, 0x20d8 + slot * 4) == 0xffffffffu) {
        TakePendingMapCopies(); // issue 85
        (void)Core::Vkb::CopyFromGds(Rd<u32>(ctx, 0x130b8) + slot * 4ull, memory, sizeof(u32));
        Wr<u32>(buffer, 0x2c, Rd<u32>(ctx, 0x47ac)); // the engine's use stamp (frame stamp), as its function does
        return 1;
    }
    static const u64 original = Core::GuestHooks::OriginalEntry("CopyStructureCount");
    if (original == 0) {
        return 0;
    }
    TakePendingMapCopies(); // issue 85: the count after the block the game mapped and filled for it
    reinterpret_cast<GuestFunction6>(original)(ctx, buffer, offset, view, a4, a5);
    Core::Vkb::BufferCpuWritten(memory, sizeof(u32));
    return 1;
}

/// FUN_024717c0(async compute context, destination resource, source resource): AsyncCopyResource. The game copies the
/// resource memory with DMA packets (a buffer's bytes, a texture's width x height bytes) and orders it with a scratch label;
/// with execution it is a memory copy record (kind 10). Copies of more than one DMA chunk keep the game's function.
/// Writes the tag of a memory copy record (kind 10: destination, source, bytes) for the async compute context `jcc`.
/// `destination` / `source` are the engine resources to stamp as used (0 when the copy was given plain addresses).
u64 PublishAscMemoryCopy(u64 jcc, u64 destination, u64 source, u64 to, u64 from, u64 bytes, u64 ret) {
    const u64 seq = TakeSeq();
    if (RecordRingFull(seq)) {
        return 0;
    }
    auto& record = Slot(seq);
    record.seq.store(0, std::memory_order_release);
    record.check_count = 0;
    record.count = 0;
    record.kind = 10;
    record.flags = 0;
    record.caller = ret;
    record.a1 = static_cast<u32>(bytes);
    record.args_addr = to;
    record.extra_addr = from;
    record.dst_usage = destination != 0 ? Core::NativeResources::ResourceUsage(destination) : ~0u;
    record.seq.store(seq, std::memory_order_release);
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (10u << 8) | ExecFlag;
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    if (!WriteDwordsAt(jcc + 0x60, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        return 0;
    }
    tags_written.fetch_add(1, std::memory_order_relaxed);
    if (destination != 0) {
        Wr<u32>(destination, 0x2c, Rd<u32>(jcc, 0x22fc));
        Wr<u32>(source, 0x2c, Rd<u32>(jcc, 0x22fc));
    }
    Live().async_copy_exec.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI TagAscCopyResource(u64 jcc, u64 destination, u64 source, u64 a3, u64 a4, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (jcc == 0 || !valid(destination) || !valid(source)) {
        return 0;
    }
    const VAddr image = image_base.load(std::memory_order_relaxed);
    if (image == 0) {
        return 0;
    }
    const auto texture_base = reinterpret_cast<u32(PS4_SYSV_ABI*)(u64)>(image + 0x246b850 - 0x1000000);
    const auto address_of = [&](u64 resource) -> u64 {
        if (Rd<u32>(resource, 0x124) == 1) {
            return static_cast<u64>(Rd<u32>(resource, 0x60)) | (static_cast<u64>(Rd<u32>(resource, 0x64)) & 0xfff) << 32;
        }
        return static_cast<u64>(texture_base(resource + 0x70)) << 8;
    };
    u64 bytes;
    if (Rd<u32>(source, 0x124) == 1) {
        const u32 stride = (Rd<u32>(source, 0x64) >> 16) & 0x3fff;
        bytes = static_cast<u64>(stride != 0 ? stride : 1) * Rd<u32>(source, 0x68);
    } else {
        bytes = (static_cast<u64>((Rd<u32>(source, 0x78) >> 14) & 0x3fff) + 1) * (((Rd<u32>(source, 0x80) >> 13) & 0x3fff) + 1);
    }
    bytes = (bytes + 3) & ~3ull;
    const u64 to = address_of(destination);
    const u64 from = address_of(source);
    if (bytes == 0 || bytes >= 0x1ffffc || to == 0 || from == 0) {
        return 0;
    }
    if (Vkb::On()) [[unlikely]] {
        // our copy: a buffer's bytes, or a texture's first subresource (what the engine's memory copy of width x height bytes covers)
        TakePendingMapCopies(); // issue 85
        const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(jcc)}; // issue 74: the async compute context's work
        if (Rd<u32>(source, 0x124) == 1 && Rd<u32>(destination, 0x124) == 1) {
            (void)Core::Vkb::CopyBuffer(to, from, bytes);
        } else {
            (void)Core::Vkb::CopyTexture(Rd<u64>(destination, 0x10), 0, Rd<u64>(source, 0x10), 0);
        }
        Wr<u32>(destination, 0x2c, Rd<u32>(jcc, 0x22fc));
        Wr<u32>(source, 0x2c, Rd<u32>(jcc, 0x22fc));
        return 1;
    }
    return PublishAscMemoryCopy(jcc, destination, source, to, from, bytes, ret);
}

/// FUN_02480d60(draw context): a CPU visible fence. The function takes eight bytes from the frame ring, stores 0x11 in them, writes
/// an end-of-pipe packet that stores 0x10 there, and returns the address the game polls. The game's function runs (it owns the
/// label); the packet it wrote becomes a fence tag (ConvertSyncPacket).
u64 PS4_SYSV_ABI TagFenceSignal(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static std::atomic<u64> original_entry{0};
    if (ctx == 0) {
        return 0;
    }
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("FenceEop");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0;
    }
    const u64 before = Rd<u64>(ctx, 0x47d0);
    const u64 label = reinterpret_cast<GuestFunction6>(original)(ctx, a1, a2, a3, a4, a5);
    if (Core::Vkb::On()) {
        Core::NativeSync::Fence fence;
        fence.address = label;
        fence.value = 0x10;
        fence.source = Core::NativeSync::Source::Immediate64;
        Core::Vkb::Fence(fence, Core::Vkb::GraphicsQueue);
        return label | (1ull << 63);
    }
    const u64 after = Rd<u64>(ctx, 0x47d0);
    if (after == before + 6 * sizeof(u32) && (before & 3) == 0) {
        // E7b Task 1: what FenceEop says it wrote, built from its own result and its documented behaviour (it stores 0x11 at the label, the packet stores 0x10 there when the GPU
        // has finished all earlier work, no interrupt): an end-of-pipe write of a 64 bit immediate (data_sel 2 in dword 3 of the packet, Ghidra FUN_02480d60) to the label it returns
        Core::NativeSync::Fence typed;
        typed.address = label;
        typed.value = 0x10;
        typed.source = Core::NativeSync::Source::Immediate64;
        typed.interrupt = false;
        Core::NativeSync::Typed::Expect(before, typed, Core::NativeSync::Typed::KindEop);
    }
    if (after == before + 6 * sizeof(u32) && (before & 3) == 0 && ConvertSyncPacket(before) == SyncEop) {
        CountSyncConverted(SyncEop, Live().sync_converted_hook);
    } else {
        Live().fence_packets_kept.fetch_add(1, std::memory_order_relaxed);
    }
    return label | (1ull << 63);
}

/// FUN_02472050(async compute context, label address): the engine's fence wait on the async queue, the wait half of the fence API (FenceEop is the signal half). One WAIT_REG_MEM
/// (7 dwords at the buffer cursor `ctx + 0x70`): continue when the 32 bit value at the label equals 0x10. The game's function runs; the typed record is built from the argument
///. An address that fits 16 bits is a register wait in the packet and is not typed here.
u64 PS4_SYSV_ABI TagAscWaitFence(u64 ctx, u64 label, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0) {
        return 0; // the game's function runs as it is
    }
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("AscWaitFence");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0 || !IsHeapPointer(ctx) || !IsHeapPointer(ctx + 0x88)) {
        return 0;
    }
    const u64 before = Rd<u64>(ctx, 0x70);
    reinterpret_cast<GuestFunction6>(original)(ctx, label, a2, a3, a4, a5);
    if (Core::Vkb::On()) {
        Core::Vkb::Census::AsyncWait((label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32); // R6 census (note 36)
        Core::Vkb::QueueWait(AsyncQueueOf(ctx), (label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32); // issue 74: the async queue stops here until the label is signalled
    }
    const u64 after = Rd<u64>(ctx, 0x70);
    if (after == before + 7 * sizeof(u32) && (before & 3) == 0 && label > 0xffff) {
        Core::NativeSync::LabelWait typed;
        typed.memory = true;
        typed.pfp = false;
        typed.function = Core::NativeSync::LabelWait::Function::Equal;
        typed.address = (label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32;
        typed.ref = 0x10;
        typed.mask = 0xffffffffu;
        typed.poll_interval = 10;
        Core::NativeSync::Typed::Expect(before, typed);
    }
    return 1;
}

/// RenderDev_vfn28_RenderFrame (0x1c55690) writes the FenceEop idiom inline at two places (0x1c57329, 0x1c57790): a label of 8 bytes from the frame ring that holds 0x11, an
/// end-of-pipe packet that stores 0x10 there, and then `(*vtable[0xb0])(fence tracker, label)`: the label is handed to a CPU side object, so these fences are read by the CPU.
/// The mid hooks sit right after the packet is written (cursor `ctx + 0x47d0` advanced, `rbx` = the draw context) and before that call; the label is in r12 (first site) or r15
/// (second site). The typed record is what the idiom says it wrote;
/// V1b (TLG_VKB=1): an end-of-pipe store of 0x10 at `address` on the graphics queue (the FenceEop idiom), with no interrupt
void VkbGraphicsFence(u64 address, u64 value, bool interrupt, Core::NativeSync::Source source = Core::NativeSync::Source::Immediate64) {
    Core::NativeSync::Fence fence;
    fence.address = address;
    fence.value = value;
    fence.source = source;
    fence.interrupt = interrupt;
    Core::Vkb::Fence(fence, Core::Vkb::GraphicsQueue);
}
void NoteRenderFrameFence(u64 ctx, u64 label) {
    if (ctx == 0 || !IsHeapPointer(ctx) || !IsHeapPointer(ctx + 0x4800)) {
        return;
    }
    if (Core::Vkb::On()) {
        VkbGraphicsFence(label, 0x10, false);
        return;
    }
    const u64 cursor = Rd<u64>(ctx, 0x47d0);
    if (cursor < 6 * sizeof(u32) || (cursor & 3) != 0) {
        return;
    }
    Core::NativeSync::Fence typed;
    typed.address = label;
    typed.value = 0x10;
    typed.source = Core::NativeSync::Source::Immediate64;
    typed.interrupt = false;
    Core::NativeSync::Typed::Expect(cursor - 6 * sizeof(u32), typed, Core::NativeSync::Typed::KindEop);
}
/// 01c804a0 (probe cubemaps into the cube array): mid hook at 01c80691, just before its CsCopyBufferDwords of one mip / face. [rbp - 0x60] = the cube array's T#
/// (its texture + 0x70), r15 = the probe view's T# (view + 0x58; the view's texture at + 0x30), r14 = the mip, r12 = the face, r13 + r12 = the cube array's layer.
u64 PS4_SYSV_ABI ProbeFaceCopy(Core::GuestHooks::MidContext* c) {
    if (!Core::Vkb::On() || c->r15 < 0x58 || c->rbp < 0x60) {
        return 0;
    }
    const u64 dst_tsharp = Rd<u64>(c->rbp - 0x60, 0);
    const u64 view = c->r15 - 0x58;
    if (!IsHeapPointer(dst_tsharp) || !IsHeapPointer(view)) {
        return 0;
    }
    const u64 dst_texture = dst_tsharp - 0x70;
    const u64 src_texture = Rd<u64>(view, 0x30);
    if (src_texture == 0) {
        return 0;
    }
    const u32 face = static_cast<u32>(c->r12), mip = static_cast<u32>(c->r14), layer = static_cast<u32>(c->r13 + c->r12);
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the copy that follows is the device context's (CsCopyBufferDwords)
    Core::Vkb::TextureLayerCopied(Rd<u64>(dst_texture, 0x10), layer, Rd<u64>(src_texture, 0x10), face, mip);
    return 0; // the engine's copy runs (its guest memory stays the same as our image)
}
/// api-contract.md K1 check: the AABB readback reader (01c4c570, AabbCompute.cpp) at 01c4c5de, right after its wait for the readback label (r14 = the render device,
/// rdx = the frame data). It reads the record count (device + 0x27a8, written by CounterReadback) and the records (+ 0x27a0, AsyncCopyResource of + 0x2798) the last
/// BeginRecording's AABB dispatches made; each record's group (dword 0x20 >> 16) indexes the frame data's group table (+ 0x31e60, count + 0x31e68) with no check, and
/// a group past the table was the crash after the shield cutscene. Counts reads, records and records whose group is not in the table (logged, the first ones in full),
/// and BeginRecordings with no read between them (the case where an older unit's end could land after a newer submit).
std::atomic<u64> c_aabb_reads{0}, c_aabb_records{0}, c_aabb_bad{0}, c_aabb_bad_reads{0}, c_aabb_unpaired{0}, c_aabb_reads_no_readback{0};
std::atomic<u32> g_recordings_since_read{0};
std::atomic<u64> g_rec_frame{0};               ///< the last recording BeginRecording's frame data
std::atomic<u32> g_rec_groups{0}, g_rec_active{0}; ///< its group count / active groups (+0x18 != 0 and +0x30 != 0) at its entry
/// The group table (frame data + 0x31e60, count + 0x31e68) is one of the engine's locked arrays. Adding a group (FUN_01ce5da0, the push FUN_01ce5ea0) raises the count
/// before it writes the new entry and may move the whole table to new memory, all under the array's spin lock (+ 0x31e74: FUN_01ce58e0 sets it from 0 to 1, the
/// release stores 0). The engine's own reads of the table (BeginRecording, the reader 01c4c570) hold that lock. Read without it, the table can be an old copy that was
/// just moved away or end in an entry not written yet: valid records then seem to name a group not in the table (issue 36, log cause E: K1 error, K2 skipped a good read).
/// Our reads take the same lock the same way. Safe from self deadlock: at each of our hook points the engine takes this lock itself right after, so its thread
/// cannot hold it there. The lock word is the engine's 32 bit int (FUN_01ce58e0 compares and swaps a dword). The wait has a time limit (100 ms; a push holds the lock for
/// microseconds): past it the read goes on without the lock, as before this change, counted and logged (it should never happen).
/// LEGACY(aabb_table_unlocked): TLG_AABB_TABLE_LOCK=0 reads the table without the lock (the old way).
class GroupTableLock {
public:
    explicit GroupTableLock(u64 frame) {
        static const bool on = [] { const char* e = std::getenv("TLG_AABB_TABLE_LOCK"); return e == nullptr || e[0] != '0'; }();
        if (!on || !IsHeapPointer(frame)) {
            return;
        }
        auto* const word = reinterpret_cast<std::atomic<u32>*>(frame + 0x31e74);
        std::chrono::steady_clock::time_point limit{};
        bool waited = false;
        for (u32 tries = 0;; ++tries) {
            u32 expected = 0;
            if (word->compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                word_ = word;
                break;
            }
            waited = true;
            if (tries < 64) {
                _mm_pause();
                continue;
            }
            const auto now = std::chrono::steady_clock::now();
            if (tries == 64) {
                limit = now + std::chrono::milliseconds(100);
            } else if (now > limit) {
                const u64 n = Live().aabb_table_lock_timeouts.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 16) {
                    TLG_LOG(CP, Error, "K1 AABB group table: the engine's lock at {:#x} is still taken after 100 ms (value {:#x}): read without it ({} so far)", frame + 0x31e74,
                            word->load(std::memory_order_relaxed), n);
                }
                break;
            }
            std::this_thread::yield();
        }
        if (waited) {
            Live().aabb_table_lock_waits.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ~GroupTableLock() {
        if (word_ != nullptr) {
            word_->store(0, std::memory_order_release);
        }
    }
    GroupTableLock(const GroupTableLock&) = delete;
    GroupTableLock& operator=(const GroupTableLock&) = delete;

private:
    std::atomic<u32>* word_ = nullptr;
};
/// Call with the frame's GroupTableLock held
u32 ActiveGroups(u64 frame) {
    const u32 groups = Rd<u32>(frame, 0x31e68);
    const u64 table = Rd<u64>(frame, 0x31e60);
    u32 active = 0;
    for (u32 i = 0; i < groups && i < 4096 && table != 0; ++i) {
        const u64 g = Rd<u64>(table, i * 8ull);
        active += IsHeapPointer(g) && Rd<u32>(g, 0x18) != 0 && Rd<u32>(g, 0x30) != 0 ? 1 : 0;
    }
    return active;
}
std::atomic<u32> g_last_recordings{0}, g_last_readbacks{0}; ///< at the reader's start: BeginRecordings / AABB CounterReadbacks since its previous start
/// The reader's start (01c4c5de, after its label wait): what happened since its previous start
bool K2CheckOn();
u64 PS4_SYSV_ABI AabbReadStart(Core::GuestHooks::MidContext* c) {
    (void)c;
    if (!K2CheckOn()) {
        return 0;
    }
    const u32 recordings = g_recordings_since_read.exchange(0, std::memory_order_relaxed);
    g_last_recordings.store(recordings, std::memory_order_relaxed);
    g_last_readbacks.store(g_aabb_readbacks_since_read.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
    if (recordings > 1) {
        c_aabb_unpaired.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}
/// K1/K2 check (debug, TLG_K2_CENSUS=1): the reader's record block at 01c4cd08, after its AsyncMaps of the count (+ 0x27a8, pointer at [rbp - 0x4a0]) and the records
/// (+ 0x27a0, [rbp - 0x4b0]) (r12 = the frame data, r14 = the render device). Counts reads whose records name a group not in the table: the crash after the shield
/// flashback (a 7-group pass read against a 4-group table) came from the soldiers' late queries; K2 fix A (AnimQueryOrder) removed them and the guard that skipped
/// those reads was deleted 2026-11-19 (0 hits in two owner plays with A). The engine's read runs as it is.
bool K2CheckOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_K2_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
u64 PS4_SYSV_ABI AabbReadCheck(Core::GuestHooks::MidContext* c) {
    if (!K2CheckOn()) {
        return 0;
    }
    const u64 device = c->r14, frame = c->r12;
    const u32 recordings = g_last_recordings.load(std::memory_order_relaxed), readbacks = g_last_readbacks.load(std::memory_order_relaxed);
    if (!IsHeapPointer(device) || !IsHeapPointer(frame) || c->rbp < 0x4b0) {
        return 0;
    }
    const u64 count_memory = Rd<u64>(c->rbp - 0x4a0, 0), records = Rd<u64>(c->rbp - 0x4b0, 0);
    const GroupTableLock lock(frame); // the table as the engine's reader sees it (it takes this lock right after our hook; issue 36 cause E)
    const u64 table = Rd<u64>(frame, 0x31e60);
    if (count_memory == 0 || records == 0 || table == 0 || Rd<u32>(count_memory, 0) == 0) {
        return 0;
    }
    const u32 reads_since_dispatch = g_reads_since_dispatch.fetch_add(1, std::memory_order_relaxed);
    const u32 count = std::min(Rd<u32>(count_memory, 0), 0x2000u), groups = Rd<u32>(frame, 0x31e68);
    static std::once_flag announced;
    std::call_once(announced, [&] { TLG_LOG(CP, Warn, "K2 AABB check active (first read: {} records, {} groups)", count, groups); });
    u32 bad = 0, first_bad = 0, bad_group = 0;
    for (u32 i = 0; i < count; ++i) {
        const u32 group = Rd<u32>(records + i * 0x90ull, 0x80) >> 16;
        if (group >= groups || Rd<u64>(table, group * 8ull) == 0) {
            if (bad++ == 0) {
                first_bad = i, bad_group = group;
            }
        }
    }
    if (readbacks == 0 && count != 0) {
        c_aabb_reads_no_readback.fetch_add(1, std::memory_order_relaxed); // the records of an earlier dispatch (no CounterReadback since the last read)
    }
    if (const u64 reads = c_aabb_reads.fetch_add(1, std::memory_order_relaxed) + 1; reads % 1800 == 0) {
        TLG_LOG(CP, Warn, "K1 AABB readback: {} reads, {} records, {} with a group not in the table, {} reads after more than one BeginRecording, {} reads with records but no "
                "readback since the last; K2 reads with a group past the table {}",
                reads, c_aabb_records.load() + count, c_aabb_bad.load(), c_aabb_unpaired.load(), c_aabb_reads_no_readback.load(), c_aabb_guarded.load());
    }
    c_aabb_records.fetch_add(count, std::memory_order_relaxed);
    if (bad != 0) {
        c_aabb_bad.fetch_add(bad, std::memory_order_relaxed);
        const u64 reads_bad = c_aabb_bad_reads.fetch_add(1, std::memory_order_relaxed);
        if (reads_bad < 16) {
            const u64 label = Rd<u64>(device, 0x2c0);
            TLG_LOG(CP, Error,
                    "K1 AABB readback: {} of {} records name a group not in the table ({} groups, {} active now; first: record {} group {}), label {:#x} = {:#x}, BeginRecordings "
                    "since the last read {}, CounterReadbacks since {}, records read {} times before since their dispatch (its frame had {} groups), reader frame {:#x}, last "
                    "BeginRecording frame {:#x} with {} groups / {} active at its start, unpaired so far {}",
                    bad, count, groups, ActiveGroups(frame), first_bad, bad_group, label, IsHeapPointer(label) ? Rd<u64>(label, 0) : 0, recordings, readbacks,
                    reads_since_dispatch, g_dispatch_groups.load(), frame, g_rec_frame.load(), g_rec_groups.load(), g_rec_active.load(), c_aabb_unpaired.load());
        }
        c_aabb_guarded.fetch_add(1, std::memory_order_relaxed);
    }
    return 0;
}
u64 PS4_SYSV_ABI RenderFrameFenceA(Core::GuestHooks::MidContext* c) {
    NoteRenderFrameFence(c->rbx, c->r12);
    return 0;
}
u64 PS4_SYSV_ABI RenderFrameFenceB(Core::GuestHooks::MidContext* c) {
    NoteRenderFrameFence(c->rbx, c->r15);
    return 0;
}

/// JsSwapChain_SubmitAndFlip (0x1c4dfa0) writes two end-of-pipe packets: the frame's fence value (64 bit, to the label of the frame record; r15 = label masked to 40 bits and
/// 8 byte aligned, r14 = the value, rbx = the draw context, the cursor `ctx + 0x47d0` is still at the packet) and, after the compute queue marker, an interrupt only (no data) on the
/// graphics context in r13. The mid hooks sit at the cursor update of each packet; the typed records are what the function says it wrote.
u64 PS4_SYSV_ABI FlipFrameFence(Core::GuestHooks::MidContext* c) {
    if (!IsHeapPointer(c->rbx) || !IsHeapPointer(c->rbx + 0x4800)) {
        return 0;
    }
    if (Core::Vkb::On()) {
        VkbGraphicsFence(c->r15, c->r14, false);
        return 0;
    }
    const u64 packet = Rd<u64>(c->rbx, 0x47d0);
    if ((packet & 3) != 0 || packet == 0) {
        return 0;
    }
    Core::NativeSync::Fence typed;
    typed.address = c->r15;
    typed.value = c->r14;
    typed.source = Core::NativeSync::Source::Immediate64;
    Core::NativeSync::Typed::Expect(packet, typed, Core::NativeSync::Typed::KindEop);
    return 0;
}
/// The same fence idiom (label 0x11 from FUN_02476350, end-of-pipe store of 0x10, then the label is handed to a CPU side callback) written inline in three big render functions
/// (0x1c5fd91, 0x1c626a0, 0x1c649de). The mid hooks sit at `add [rbx+0x47d0], 0x18` (rbx = the draw context, the cursor still at the packet). The label address the packet carries is
/// the label masked to 40 bits: r15 & r12 (first site, r12 is the mask), r15 & 0xfffffffff8 (second), rsi (third, already masked).
void NoteInlineFence(u64 ctx, u64 address) {
    if (!IsHeapPointer(ctx) || !IsHeapPointer(ctx + 0x4800)) {
        return;
    }
    if (Core::Vkb::On()) {
        VkbGraphicsFence(address, 0x10, false);
        return;
    }
    const u64 packet = Rd<u64>(ctx, 0x47d0);
    if ((packet & 3) != 0 || packet == 0) {
        return;
    }
    Core::NativeSync::Fence typed;
    typed.address = address;
    typed.value = 0x10;
    typed.source = Core::NativeSync::Source::Immediate64;
    typed.interrupt = false;
    Core::NativeSync::Typed::Expect(packet, typed, Core::NativeSync::Typed::KindEop);
}
u64 PS4_SYSV_ABI InlineFenceA(Core::GuestHooks::MidContext* c) {
    NoteInlineFence(c->rbx, c->r15 & c->r12);
    return 0;
}
u64 PS4_SYSV_ABI InlineFenceB(Core::GuestHooks::MidContext* c) {
    NoteInlineFence(c->rbx, c->r15 & 0xfffffffff8ull);
    return 0;
}
u64 PS4_SYSV_ABI InlineFenceC(Core::GuestHooks::MidContext* c) {
    NoteInlineFence(c->rbx, c->rsi);
    return 0;
}
/// The engine's inline label wait (WAIT_REG_MEM, 7 dwords, function equal, mask all ones, poll 10) written by hand in many render functions: the label address is split into a masked low
/// dword and a 16 bit high part that sit in registers when the mid hook runs (right after the packet's stores, before the cursor moves); the reference value is a constant of the site.
/// Template arguments: draw context, low part and high part registers, reference.
template <u64 Core::GuestHooks::MidContext::*Ctx, u64 Core::GuestHooks::MidContext::*Lo, u64 Core::GuestHooks::MidContext::*Hi, u32 Ref>
u64 PS4_SYSV_ABI InlineWait(Core::GuestHooks::MidContext* c) {
    const u64 ctx = c->*Ctx;
    if (!IsHeapPointer(ctx) || !IsHeapPointer(ctx + 0x4800)) {
        return 0;
    }
    if (Core::Vkb::On()) {
        Core::Vkb::Census::GraphicsWait(((c->*Lo) & 0xffffffffull) | ((c->*Hi) & 0xffffull) << 32); // R6 census (note 36)
        Core::Vkb::QueueWait(Core::Vkb::GraphicsQueue, ((c->*Lo) & 0xffffffffull) | ((c->*Hi) & 0xffffull) << 32); // issue 74: the device context stops here until the label is signalled
        return 0;
    }
    const u64 packet = Rd<u64>(ctx, 0x47d0);
    if ((packet & 3) != 0 || packet == 0) {
        return 0;
    }
    const u64 low = (c->*Lo) & 0xffffffffull;
    const u64 high = (c->*Hi) & 0xffffull;
    Core::NativeSync::LabelWait typed;
    typed.memory = high != 0 || low > 0xffff;
    typed.pfp = false;
    typed.function = Core::NativeSync::LabelWait::Function::Equal;
    typed.address = low | high << 32;
    typed.reg = typed.memory ? 0u : static_cast<u32>(low);
    typed.ref = Ref;
    typed.mask = 0xffffffffu;
    typed.poll_interval = 10;
    Core::NativeSync::Typed::Expect(packet, typed);
    return 0;
}
/// FUN_024a5e20(dcb, destination, source, bytes): the Gnm copyData helper. One CP DMA packet (7 dwords at the dcb cursor `dcb + 0x10`) per chunk of 0x1ffffc bytes, memory to memory. The
/// game's function runs; when the cursor moved by exactly the packets the arguments call for, each is typed from the arguments.
u64 PS4_SYSV_ABI TagDmaCopy(u64 dcb, u64 destination, u64 source, u64 bytes, u64 a4, u64 a5, u64 ret) {
    if (!IsHeapPointer(dcb) || !IsHeapPointer(dcb + 0x28)) {
        return 0;
    }
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("DmaCopy");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0;
    }
    constexpr u32 chunk = 0x1ffffc;
    const u64 before = Rd<u64>(dcb, 0x10);
    reinterpret_cast<GuestFunction6>(original)(dcb, destination, source, bytes, a4, a5);
    const u64 after = Rd<u64>(dcb, 0x10);
    const u32 size = static_cast<u32>(bytes);
    if (Core::Vkb::On()) {
        TakePendingMapCopies(); // issue 85
        NoteUnderWaitingCopy(destination, size, 1);
        NoteUnderWaitingCopy(source, size, 1);
        Core::Vkb::WorkCensus::Note("dma_copy", ret, size); // D2 census (debug)
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
        if (size != 0 && !Core::Vkb::CopyBuffer(destination, source, size)) {
            Core::NativeSync::DmaCopy typed;
            typed.kind = Core::NativeSync::DmaCopy::Kind::MemoryToMemory;
            typed.destination = destination;
            typed.source = source;
            typed.bytes = size;
            Core::Vkb::Dma(typed, Core::Vkb::GraphicsQueue);
        }
        return 1;
    }
    if (size != 0 && (before & 3) == 0) {
        const u32 rest = size % chunk;
        const u32 last = rest != 0 ? rest : chunk;
        const u32 full = size / chunk - (rest == 0 ? 1 : 0);
        if (after == before + (full + 1) * 7 * sizeof(u32)) {
            for (u32 i = 0; i <= full; ++i) {
                Core::NativeSync::DmaCopy typed;
                typed.kind = Core::NativeSync::DmaCopy::Kind::MemoryToMemory;
                typed.destination = destination + static_cast<u64>(i) * chunk;
                typed.source = source + static_cast<u64>(i) * chunk;
                typed.fill = static_cast<u32>(typed.source);
                typed.bytes = i < full ? chunk : last;
                Core::NativeSync::Typed::Expect(before + i * 7 * sizeof(u32), typed);
            }
        }
    }
    return 1;
}
u64 PS4_SYSV_ABI FlipInterrupt(Core::GuestHooks::MidContext* c) {
    if (!IsHeapPointer(c->r13) || !IsHeapPointer(c->r13 + 0x4800)) {
        return 0;
    }
    if (Core::Vkb::On()) {
        VkbGraphicsFence(0, 0, true, Core::NativeSync::Source::None);
        return 0;
    }
    const u64 packet = Rd<u64>(c->r13, 0x47d0);
    if ((packet & 3) != 0 || packet == 0) {
        return 0;
    }
    Core::NativeSync::Fence typed;
    typed.source = Core::NativeSync::Source::None;
    typed.interrupt = true;
    Core::NativeSync::Typed::Expect(packet, typed, Core::NativeSync::Typed::KindEop);
    return 0;
}

/// FUN_02472ed0(compute context, label address): the unit the engine writes into the async compute buffer (`ctx + 0x70`) before it submits that buffer: the label dword pair is set to
/// 0x11 by the CPU, then a release memory stores 1 (64 bit) there (7 dwords), a wait for 1 (7 dwords, poll interval 10) and a CPU style write of 0x10 (64 bit, 6 dwords). The first mid hook
/// is right after the release packet's address is known (rax = the packet, r14 = the label), the second where the three packets are done (rax = the cursor): when the cursor moved by
/// exactly the three packets, the wait and the write are typed too.
thread_local u64 t_csub_packet = 0, t_csub_label = 0, t_csub_unit = 0;
thread_local u32 t_csub_queue = 0;
void TypedUnitRelease(u64 ctx, u64 packet, u64 label, u64 value, bool unit, bool shared_label = false) {
    t_csub_packet = 0;
    if (Core::Vkb::On()) {
        if (!IsHeapPointer(ctx) || !IsHeapPointer(ctx + 0x1ce8)) {
            return;
        }
        // the compute context's queue: the Gnm virtual queue id its constructor (FUN_024728d0) stored at +0x1c88 from sceGnmMapComputeQueueWithPriority
        const u32 queue = Rd<u32>(ctx, 0x1c88);
        Core::NativeSync::Fence fence;
        fence.address = (label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32;
        fence.value = value;
        fence.source = Core::NativeSync::Source::Immediate64;
        fence.interrupt = true;
        // api-contract.md K1: JsComputeQueue_Submit's label is shared by its units (one per caller, reused every frame): this unit is now its newest
        const u64 unit_number = shared_label ? Core::Vkb::BeginLabelUnit(fence.address) : 0;
        Core::Vkb::Fence(fence, queue, unit_number);
        if (unit) {
            t_csub_packet = 1; // the unit's write follows (ComputeUnitEnd)
            t_csub_label = label;
            t_csub_queue = queue;
            t_csub_unit = unit_number;
        }
        return;
    }
    if (!IsHeapPointer(ctx) || !IsHeapPointer(ctx + 0x1ce8) || packet != Rd<u64>(ctx, 0x70) || (packet & 3) != 0) {
        return;
    }
    if (unit) {
        t_csub_packet = packet;
        t_csub_label = label;
    }
    Core::NativeSync::Fence typed;
    typed.address = (label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32;
    typed.value = value;
    typed.source = Core::NativeSync::Source::Immediate64;
    typed.interrupt = true; // dw2 0x43000000: data 64 bit, interrupt when the write is confirmed
    Core::NativeSync::Typed::Expect(packet, typed, Core::NativeSync::Typed::KindRelease);
}
u64 PS4_SYSV_ABI ComputeSubmitRelease(Core::GuestHooks::MidContext* c) {
    TypedUnitRelease(c->rbx, c->rax, c->r14, 1, true, true);
    return 0;
}
/// FUN_024712d0 (the same unit, label in r12) and FUN_02471f40 (the fence signal: label NOP + the release alone, value 0x10, label in r15; AscWaitFence waits for it)
u64 PS4_SYSV_ABI FenceUnitRelease(Core::GuestHooks::MidContext* c) {
    TypedUnitRelease(c->rbx, c->rax, c->r12, 1, true);
    return 0;
}
u64 PS4_SYSV_ABI FenceSignalRelease(Core::GuestHooks::MidContext* c) {
    TypedUnitRelease(c->rbx, c->rax, c->r15, 0x10, false);
    return 0;
}
void ComputeUnitEnd(u64 cursor) {
    const u64 packet = t_csub_packet, label = t_csub_label;
    t_csub_packet = 0;
    if (Core::Vkb::On()) {
        if (packet != 0) {
            // the unit's wait for 1 (nothing to wait for) and its CPU style write of 0x10 (64 bit)
            static const u32 data[2] = {0x10, 0};
            Core::Vkb::Write((label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32, data, 8, t_csub_queue, t_csub_unit);
        }
        return;
    }
    if (packet == 0 || cursor != packet + (7 + 7 + 6) * sizeof(u32)) {
        return; // the buffer was switched in between: only the release is typed
    }
    const u64 address = (label & 0xfffffffcull) | ((label >> 32) & 0xffffull) << 32;
    Core::NativeSync::LabelWait wait;
    wait.memory = label > 0xffff;
    wait.pfp = false;
    wait.function = Core::NativeSync::LabelWait::Function::Equal;
    wait.address = address;
    wait.ref = 1;
    wait.mask = 0xffffffffu;
    wait.poll_interval = 10;
    Core::NativeSync::Typed::Expect(packet + 7 * sizeof(u32), wait);
    static const u32 data[2] = {0x10, 0};
    Core::NativeSync::LabelWrite write;
    write.address = address;
    write.data = data;
    write.bytes = 8;
    Core::NativeSync::Typed::Expect(packet + 14 * sizeof(u32), write);
}
/// Same unit, as the game's compute context writes it for a fenced async dispatch (FUN_0246f5f0, unit label NOP + release + wait + write; rbx = context). The release hook is ComputeSubmitRelease.
u64 PS4_SYSV_ABI ComputeSubmitEnd(Core::GuestHooks::MidContext* c) {
    ComputeUnitEnd(c->rax);
    return 0;
}
u64 PS4_SYSV_ABI AscFencedEnd(Core::GuestHooks::MidContext* c) {
    if (IsHeapPointer(c->rbx) && IsHeapPointer(c->rbx + 0x88)) {
        ComputeUnitEnd(Rd<u64>(c->rbx, 0x70));
    }
    return 0;
}

/// JsComputeContext::AsyncMap (FUN_02473600): the engine hands out the CPU address of a resource the async queue computed. The game's
/// function runs; the range it returns is noted (explicit readbacks, step 1: measurement only).
u64 PS4_SYSV_ABI NoteAsyncMap(u64 resource, u64 out, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (Core::Vkb::On() && Core::Vkb::ContractCensusOn()) {
        Core::Vkb::ContractNote("Y6 AsyncMap hook entered");
    }
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("AsyncMap");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0 || resource == 0 || out == 0) {
        return 0;
    }
    reinterpret_cast<GuestFunction6>(original)(resource, out, a2, a3, a4, a5);
    const u64 mapped = Rd<u64>(out, 0);
    const u32 mapped_size = Rd<u32>(out, 8);
    if (Core::Vkb::On() && mapped != 0 && mapped_size != 0 && Rd<u32>(resource, 0x124) == 1) {
        Core::Vkb::BufferCpuAddressable(Rd<u64>(resource, 0x10)); // api-contract.md Y6: the buffer lives where this pointer writes (by its engine id)
    }
    if (Core::Vkb::On() && Core::Vkb::ContractCensusOn() && mapped != 0) { // api-contract.md Y6 (debug): the CPU reads this memory in place
        const u32 kind = Rd<u32>(resource, 0x124);
        Core::Vkb::ContractNote(kind == 1 ? fmt::format("Y6 AsyncMap of a buffer ({} B, caller {:#x}): ours lives in {}", mapped_size, ret - ImageBase() + 0x1000000,
                                                        Core::Vkb::ContractWhereLives(mapped, std::max<u32>(mapped_size, 4)))
                                          : fmt::format("Y6 AsyncMap of a texture (kind {}, caller {:#x}): our image never writes the memory back", kind, ret - ImageBase() + 0x1000000));
    }
    return 1;
}

/// RenderTexture_CopyToNewMemory (01c97a00, from GpuHeap_MoveOneResource / GpuHeap_DropTopMipsOverBudget): (old render texture, compute queue, mip) -> the new render
/// texture, whose memory the engine fills by a raw copy of the old one's (mip -1: the whole texture; else from that mip on into a half-size texture). The engine's function
/// runs; then our new image gets the old image's contents (api-contract.md W5, by the two engine objects: each render texture's Js texture at + 0x40, its id at + 0x10).
u64 PS4_SYSV_ABI TextureMove(u64 old_texture, u64 queue, u64 mip, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)ret;
    if (!Core::Vkb::On() || old_texture == 0) {
        return 0; // the original runs
    }
    static const u64 original = Core::GuestHooks::OriginalEntry("TextureMove");
    if (original == 0) {
        return 0;
    }
    const u64 old_js = Rd<u64>(old_texture, 0x40);
    const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(queue)}; // issue 74: the move runs on that compute context (its own copy calls are hooked too)
    const u64 moved = reinterpret_cast<GuestFunction6>(original)(old_texture, queue, mip, a3, a4, a5);
    if (moved != 0 && old_js != 0 && IsHeapPointer(moved)) {
        const u64 new_js = Rd<u64>(moved, 0x40);
        const s32 first = static_cast<s32>(mip);
        if (new_js != 0) {
            Core::Vkb::TextureMoved(Rd<u64>(new_js, 0x10), Rd<u64>(old_js, 0x10), first < 0 ? 0u : static_cast<u32>(first));
        }
    }
    return moved | (1ull << 63); // the original ran here: its result is the hooked function's value
}

/// FUN_01c4c570: the worker job that reads the four staging ranges. The window between entering and leaving it is the time the CPU may read
/// them (explicit readbacks, step 3: landings that begin inside it are counted).
u64 PS4_SYSV_ABI StagingWorkerWindow(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("StagingWorker");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0;
    }
    reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, a4, a5);
    if (Core::NativeRaycast::ShadowOn()) {
        Core::NativeRaycast::CompareAfterRead();
    }
    return 1;
}

/// FUN_024826c0(draw context): the reset at the start of a frame. It sets the engine fields, has the driver write the hardware
/// default state (a template tag with padding) and then writes a few context registers and the index type itself. Those
/// register packets after the padding become one state template tag.
u64 PS4_SYSV_ABI TagDeviceBegin(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static std::atomic<u64> original_entry{0};
    if (ctx == 0) {
        return 0;
    }
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("DeviceBegin");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0;
    }
    reinterpret_cast<GuestFunction6>(original)(ctx, a1, a2, a3, a4, a5);
    const u64 begin = Rd<u64>(ctx, 0x47c0);
    const u64 end = Rd<u64>(ctx, 0x47d0);
    if (end <= begin || end - begin > 0x4000 || (begin & 3) != 0) {
        return 1;
    }
    // the driver's block: a template tag followed by one large padding packet; everything after it is the reset's own
    u64 tail = 0;
    for (u64 at = begin; at < end;) {
        const u32 header = Rd<u32>(at, 0);
        if ((header >> 30) != 3) {
            return 1;
        }
        const u32 size = (((header >> 16) & 0x3fff) + 2) * 4;
        at += size;
        if (((header >> 8) & 0xff) == 0x10 && size >= 128 * 4 && Rd<u32>(at - size, 4) != VideoCore::NativeTagMagic) {
            tail = at;
            break;
        }
    }
    constexpr u32 TagDwords = 2 + VideoCore::NativeTagPayloadDwords - 1;
    if (tail == 0 || tail >= end || (end - tail) / 4 < TagDwords + 2) {
        return 1;
    }
    const u32 tail_dwords = static_cast<u32>((end - tail) / 4);
    const StateTemplate* state = IndirectStateTemplate(reinterpret_cast<const u32*>(tail), tail_dwords);
    if (state == nullptr) {
        return 1;
    }
    u32 words[TagDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8);
    words[1] = VideoCore::NativeTagMagic;
    words[2] = (12u << 8) | ExecFlag;
    std::memset(&words[3], 0, (TagDwords - 3) * sizeof(u32));
    const u64 pointer = reinterpret_cast<u64>(state);
    std::memcpy(&words[3], &pointer, sizeof(pointer));
    for (u32 k = 0; k < TagDwords; ++k) {
        Wr<u32>(tail, k * 4, words[k]);
    }
    const u32 rest = tail_dwords - TagDwords;
    Wr<u32>(tail + TagDwords * 4, 0, 0xC0000000u | ((rest - 2) << 16) | (0x10u << 8));
    Wr<u32>(tail + TagDwords * 4, 4, 0);
    Live().device_begin_stripped.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// JsComputeContext / JsDeviceContext::SetComputeResourceLimits (FUN_024720f0, FUN_02480ed0): one COMPUTE_RESOURCE_LIMITS
/// register write; nothing of the host reads it.
u64 PS4_SYSV_ABI SkipResourceLimits(u64 context, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return context != 0
               ? 1
               : 0;
}

/// FUN_0246e8e0(async compute context): the start of a command buffer. The game's function resets the context and writes the
/// cache acquire, the hardware state block and the scratch ring size; those packets are replaced by one NOP.
u64 PS4_SYSV_ABI TagAscBegin(u64 jcc, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static std::atomic<u64> original_entry{0};
    if (jcc == 0) {
        return 0;
    }
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("AscBegin");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0;
    }
    reinterpret_cast<GuestFunction6>(original)(jcc, a1, a2, a3, a4, a5);
    const u64 begin = Rd<u64>(jcc, 0x60);
    const u64 end = Rd<u64>(jcc, 0x70);
    if (end > begin && end - begin < 0x2000 && (begin & 3) == 0 && StripPackets(begin, end)) {
        Live().asc_begin_stripped.fetch_add(1, std::memory_order_relaxed);
    }
    return 1;
}

/// The D3D11 usage of an engine texture (3 = staging). The creators copy the description to +0x180, so the usage word sits where each kind's description has it:
/// 1D (kind 2) desc +0x10 -> +0x190, 2D (kind 3) +0x1c -> +0x19c, 3D (kind 4) +0x14 -> +0x194 (JsTexture1D / 2D / 3D creators; tier-1-readback-findings.md D4-02).
/// ~0u for anything else.
u32 TextureUsage(u64 resource) {
    switch (Rd<u32>(resource, 0x124)) {
    case 2:
        return Rd<u32>(resource, 0x190);
    case 3:
        return Rd<u32>(resource, 0x19c);
    case 4:
        return Rd<u32>(resource, 0x194);
    default:
        return ~0u;
    }
}

/// JsDeviceContext::CopyResource(context, destination, destination subresource, source, source subresource) for two
/// dimensional textures: the tracking of both resources, the switch to compute mode and one dispatch of the copy shader.
/// While the record of the call site is not yet verified the tag is written in front of the game's own packets (they are
/// compared with it); then the whole function is replaced by the tag.
u64 PS4_SYSV_ABI TagCopyResource(u64 ctx, u64 destination, u64 destination_sub, u64 source, u64 source_sub, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (ctx == 0 || !valid(destination) ||
        !valid(source) || destination == source) {
        return 0;
    }
    if (Vkb::On()) [[unlikely]] {
        TakePendingDynamicMap(); // pointer trace: this thread's in-place Map's writes before a copy that may read them
        // V3c for textures: our copy of the subresource in the frame stream; the engine's function then runs for its tracking and state (its copy shader's packets go unread).
        // A buffer's copy is the engine's CsCopyBufferDwords, our copy at its own hook.
        const u32 kind = Rd<u32>(destination, 0x124);
        if (kind >= 2 && kind <= 4 && TextureUsage(destination) == 3) { // engine API map, data paths: a copy into a staging texture (a CPU read-back of a texture)
            Core::Vkb::DevLog::Count(Core::Vkb::DevLog::Kind::CopyIntoStagingTexture);
            static std::atomic<u32> logged{0};
            if (Core::Vkb::DevLog::On() && logged.fetch_add(1) < 24) { // a developer dump (Vkb::DevLog)
                LOG_INFO(Core, "api map: CopyResource into a staging texture: caller {:#x} {}x{} format {} mips {} sub {} from texture {}x{} sub {}", ret - ImageBase() + 0x1000000,
                            Rd<u32>(destination, 0x180), Rd<u32>(destination, 0x184), Rd<u32>(destination, 0x190), Rd<u32>(destination, 0x188), destination_sub,
                            Rd<u32>(source, 0x180), Rd<u32>(source, 0x184), source_sub);
            }
        }
        // D4-12 (JsDeviceContext_CopyResource 0247eb00): the engine copies nothing when the two textures' formats differ ("Format is not same"): the format word
        // sits at + 0x18c for a 1D texture, + 0x190 for 2D and 3D
        const u64 format_field = kind == 2 ? 0x18c : 0x190;
        const bool same_format = Rd<u32>(destination, format_field) == Rd<u32>(source, format_field);
        if (kind >= 2 && kind <= 4 && kind == Rd<u32>(source, 0x124) && !same_format) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1) < 8) {
                LOG_WARNING(Core, "api map: CopyResource between formats {} and {} (caller {:#x}): no copy, as the engine", Rd<u32>(source, format_field),
                            Rd<u32>(destination, format_field), ret - ImageBase() + 0x1000000);
            }
        }
        if (kind >= 2 && kind <= 4 && kind == Rd<u32>(source, 0x124) && same_format) {
            const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
            if (Core::Vkb::CopyTexture(Rd<u64>(destination, 0x10), static_cast<u32>(destination_sub), Rd<u64>(source, 0x10), static_cast<u32>(source_sub)) &&
                TextureUsage(destination) == 3) {
                Core::Vkb::StagingCopied(Rd<u64>(destination, 0x10), static_cast<u32>(destination_sub)); // note 42: the CPU reads it back through Map(READ)
            }
            if (Core::Vkb::SkipEnginePs4()) { // note 76: the engine's copy shader packets and its descriptor cache are not written
                Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::CopyTexture);
                return 1;
            }
        }
        if (Core::Vkb::WorkCensus::On() || Core::Vkb::SideCensus::On()) { // D2 census / note 76 side census (debug): the engine's function runs here
            Core::Vkb::WorkCensus::Note(kind >= 2 && kind <= 4 ? "copy_resource_texture" : "copy_resource_other", ret);
            static const u64 original = Core::GuestHooks::OriginalEntry("CopyResource");
            if (original != 0) {
                Core::Vkb::WorkCensus::Scope scope{"CopyResource"};
                Core::Vkb::SideCensus::Scope side{kind >= 2 && kind <= 4 ? "CopyResource_texture" : "CopyResource_other", ctx, {ctx, destination, destination_sub, source, source_sub}};
                reinterpret_cast<GuestDraw6>(original)(ctx, destination, destination_sub, source, source_sub, a5);
                return 1;
            }
        }
        return 0;
    }
    const u32 format = Rd<u32>(destination, 0x190);
    if (Rd<u32>(destination, 0x124) != 3 || Rd<u32>(source, 0x124) != 3 || Rd<u32>(destination, 0x19c) == 1 ||
        (Rd<u8>(destination, 0x1a0) & 0x40) != 0 || format != Rd<u32>(source, 0x190) || format > 0x65 ||
        ((Rd<u32>(destination, 0x194) | Rd<u32>(source, 0x194)) > 1) || Rd<u32>(source, 0x188) == 0) {
        return 0; // the game's function reports the error or handles another resource kind
    }
    if (Rd<u32>(destination, 0x180) >= 1900) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 12) {
            LOG_INFO(Core, "CopyResource of a large texture: caller {:#x} destination {:#x} ({}x{} format {} mips {} sub {}) source {:#x} (sub {})",
                     ret - ImageBase() + 0x1000000, Rd<u64>(destination, 0x30), Rd<u32>(destination, 0x180), Rd<u32>(destination, 0x184), format,
                     Rd<u32>(destination, 0x188), destination_sub, Rd<u64>(source, 0x30), source_sub);
        }
    }
    const u32 current_mode = Rd<u32>(ctx, 0x278);
    if ((current_mode != 0 && current_mode != 0x8000) || (Rd<u8>(ctx, 0x13009) & 1) != 0) {
        return 0;
    }
    const u64 seq = Guarded([&] {
        return MakeCopyResourceRecord(ctx, destination, static_cast<u32>(destination_sub), source, static_cast<u32>(source_sub), ret);
    });
    if (seq == 0) {
        return 0;
    }
    const bool exec = ExecEligibleCompute(ctx, seq, ret);
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (3u << 8) | (exec ? ExecFlag : 0u);
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    if (!exec) {
        if (!WriteDwords(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
            tags_failed.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        tags_written.fetch_add(1, std::memory_order_relaxed);
        Live().compute_tags.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const auto game_track = GameTrackFunction();
    TrackResource(ctx, destination, game_track);
    TrackResource(ctx, source, game_track);
    if (Rd<u32>(ctx, 0x278) != 0x8000) {
        Wr<u32>(ctx, 0x4acc, 0x8000);
        Wr<u8>(ctx, 0x47b4, 1);
        if (Rd<u8>(ctx, 0x47a4) != 0 || Rd<u32>(ctx, 0x130dc) != Rd<u32>(ctx, 0x130d8)) {
            Wr<u32>(ctx, 0x130dc, Rd<u32>(ctx, 0x130d8));
            Wr<u8>(ctx, 0x47a4, 0);
        }
        Wr<u32>(ctx, 0x278, 0x8000);
    }
    if (!WriteDwords(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
        Wr<u64>(ctx, 0x20f8, 0);
        return 0;
    }
    tags_written.fetch_add(1, std::memory_order_relaxed);
    Live().compute_tags.fetch_add(1, std::memory_order_relaxed);
    Live().compute_exec.fetch_add(1, std::memory_order_relaxed);
    compute_drawn.fetch_add(1, std::memory_order_relaxed);
    Wr<u64>(ctx, 0x20f8, 0);
    return 1;
}

/// JsDeviceContext::Map of a 2D texture with a map type that is not a pure read or no-overwrite (the game maps three small dynamic
/// textures a frame with type 4): the function allocates a linear scratch, returns it for the CPU to fill and records the copy
/// dispatch that later moves the scratch into the texture (the shader of CopyResource: T# in, T# out, extent constants). `map_native`
/// 1: the tag points at the record built from the objects and the game's packets stay, so the record is compared with them; 2: the
/// record is executed and the packets become one no-op. The game's function always runs (it sets the scratch, the output and the
/// engine's fields); only what it wrote into the command buffer changes.
u64 MakeMapUploadRecord(u64 ctx, u64 resource, u64 scratch, u64 caller) {
    std::array<u32, 8> uav{}, srv{};
    ResourceTextureDescriptor(resource, 0, true, uav);
    ResourceTextureDescriptor(resource, 0, false, srv);
    const u32 width = Rd<u32>(resource, 0x180);
    const u32 height = Rd<u32>(resource, 0x184);
    const u32 bits = NativeDesc::BitsPerElementOfDataFormat((srv[1] >> 20) & 0x3f);
    if (bits == 0 || bits % 8 != 0 || (scratch & 0xff) != 0 || scratch >= (1ull << 48)) {
        return 0;
    }
    // the scratch is read as a linear aligned texture whose rows are padded to 64 bytes
    const u32 bytes = bits / 8;
    const u32 pitch = (width * bytes + 63) / 64 * 64 / bytes;
    const u64 base = scratch >> 8;
    srv[0] = static_cast<u32>(base);
    srv[1] = (srv[1] & ~0xffu) | static_cast<u32>((base >> 32) & 0xff);
    srv[3] = (srv[3] & ~(0x1fu << 20)) | (8u << 20);
    srv[4] = (srv[4] & ~(0x3fffu << 13)) | (((pitch - 1) & 0x3fffu) << 13);
    // note 173: the copy's typed fields (scratch, texture id, extent, texel bytes, row pitch in texels), for the native copy at the raster thread
    t_map_upload = {0, scratch, Rd<u64>(resource, 0x10), width, height, bytes, pitch, (u64{uav[0]} | (u64{uav[1]} & 0x3f) << 32) << 8} /* the T# base: 38 bits */;
    const u64 made = MakeUploadRecord(ctx, srv, uav, width, height, caller, false, 0, resource, true);
    t_map_upload = {};
    return made;
}

using GuestMap7 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);

/// N5b: the skinning prelude `FUN_01c93730(ring, scene, flag)` copies the bone matrices of every skin job (a linked list at scene + 0x29e00; per job a source pointer at +0x48
/// and a matrix count at +0x50, 64 bytes each) with memcpy into the memory of one of four buffers of a ring (the buffer object at ring + 4 * index, index = the counter at
/// ring + 0x40 after its increment; the memory pointer at buffer + 0x30), without any Map. The writes are announced here, before the function runs: the range is the
/// buffer memory from the start for the sum of the counts (jobs the function skips make the range larger than what it writes, never smaller).
/// B5: the wet simulation `FUN_0199bf00(wet system, device context, scene)`, a virtual of the wet system: a generator behind `TLG_WET_GEN=1` (core/native_zpass_gen.cpp, B5).
u64 PS4_SYSV_ABI WetSim(u64 system, u64 ctx, u64 scene, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    if (NativeZPassGen::WetEnabled() && IsHeapPointer(system) && IsHeapPointer(ctx) && IsHeapPointer(scene)) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("WetSim");
        if (NativeZPassGen::HandleWet(system, ctx, scene, loop_entry)) {
            return 1;
        }
    }
    return 0;
}

/// Guard for the engine's render data creation `FUN_01c45170(render data, resource, kind, ...)` when the GPU instancing loop `FUN_01ee5130` calls it at first use. A buffer whose usage bits
/// (high word of resource + 0x58, bits 2 and 3) are not set yet, asked for an unordered access view (kind bit 0x80) without a view format (resource + 0x84) and without raw or structured
/// bits, gets the format 0 in `FUN_024999e0`, whose element size is 0: an integer divide by zero (seen once in about 50 starts while the game loads; the description of the resource is
/// not filled in yet). A resource without its element size (resource + 0x44) divides by zero earlier in the same function. Both return failure here, which the instancing loop handles
/// (it deletes the half made render data and creates it again on the next frame). Other callers treat a failure as fatal and are left alone.
std::atomic<u64> render_data_guard_calls{0}, render_data_guard_stopped[2];
u64 PS4_SYSV_ABI RenderDataCreateGuard(u64 render_data, u64 resource, u64 kind, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)render_data, (void)a3, (void)a4, (void)a5, (void)caller_rsp;
    const u64 site = ret - ImageBase() + 0x1000000;
    if (site < 0x01ee5130 || site >= 0x01ee9ac8 || !IsHeapPointer(resource)) {
        return 0;
    }
    render_data_guard_calls.fetch_add(1, std::memory_order_relaxed);
    const auto stop = [&](u32 why) {
        const u64 count = render_data_guard_stopped[why].fetch_add(1, std::memory_order_relaxed);
        if (count < 3) {
            TLG_LOG(CP, Warn, "render data guard: the instancing loop asks for a view of resource {:#x} that the engine would divide by zero on ({}): kind {:#x}, +0x40 {:#x}, +0x44 {:#x}, +0x58 {:#x}, +0x60 {:#x}, +0x84 {:#x}",
                        resource, why == 0 ? "no element size" : "unordered access view without a format", static_cast<u32>(kind), Rd<u32>(resource, 0x40), Rd<u32>(resource, 0x44), Rd<u64>(resource, 0x58),
                        Rd<u32>(resource, 0x60), Rd<u32>(resource, 0x84));
        }
        return 0x8000000000000000ull; // skip the function, it returns 0 (failure)
    };
    u64 verdict = 0;
    Guarded([&]() -> u64 {
        const u32 element = Rd<u32>(resource, 0x44);
        if (element == 0) {
            verdict = stop(0);
            return 0;
        }
        const u64 size = Rd<u64>(resource, 0x58);
        const u32 low = static_cast<u32>(size);
        if (low == low % element || (size & 0x2000000000ull) != 0) {
            return 0; // the engine leaves early
        }
        const u32 high = static_cast<u32>(size >> 32);
        const u32 flags = static_cast<u32>(kind) | Rd<u32>(resource, 0x60);
        const bool buffer = Rd<u32>(resource, 0x40) - 1u < 2u;
        if (buffer && ((high >> 2) & 1) == 0 && ((high >> 3) & 1) == 0 && (flags & 0x80) != 0 && (flags & 3) == 0 && Rd<u32>(resource, 0x84) == 0) {
            verdict = stop(1);
        }
        return 0;
    });
    return verdict;
}

/// B4: the GPU instancing loop `FUN_01ee5130(holder, scene)`: a generator behind `TLG_INST_GEN=1` (core/native_zpass_gen.cpp, B4).
u64 PS4_SYSV_ABI InstanceLoop(u64 holder, u64 scene, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a2, (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    if (NativeZPassGen::InstEnabled() && IsHeapPointer(holder) && IsHeapPointer(scene)) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("InstanceLoop");
        if (NativeZPassGen::HandleInst(holder, scene, loop_entry)) {
            return 1;
        }
    }
    return 0;
}


// ---- TLG_SKIN_RING=1 (memory-ownership-plan, dev loop table: skin matrices as a copy, not a wait) ---------------------------------------------------------------------
// The skinning pass (FUN_01c93730, render thread, two passes per frame) picks matrix slot (ring+0x40 + 1) & 3, copies the bone matrices into the slot buffer's memory
// (buffer = ring + idx*8, memory pointer buffer+0x30, read once after the pick) and binds the slot's GPU view (ring + 0x20 + idx*8, buffer V# at view+0x78) for its
// compute dispatches, all inside the one call (the native generator does the same reads). A ring of 4 with 2 passes per frame covers 2 frames only. Rename instead of
// waiting: before the pass, the slot's memory pointer and the V# of its view and buffer point at a fresh frame-ring block, so the matrices land there and the dispatches
// read them there; after the pass the memory pointer is put back (the engine's object stays its own). (The old TLG_SKIN_GATE wait is removed.)
namespace {
bool SkinRingOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_SKIN_RING"); return e == nullptr || e[0] != '0'; }(); // LEGACY(skin_ring): default on since 2026-11-11 (review notes A3), =0 old path
    return on;
}
std::atomic<u64> c_skr_passes{0}, c_skr_renamed{0}, c_skr_bytes{0}, c_skr_declined{0}, c_skr_alloc_failed{0};
struct SkinRename {
    u64 buffer{0}, memory{0};
    u64 block{0}, bytes{0}; ///< TLG_HOOK_RING: the ring block the engine writes the matrices into during the pass
};
SkinRename SkinRingRename(u64 ring, u64 scene) {
    SkinRename r;
    Guarded([&]() -> u64 {
        const VAddr base = image_base.load(std::memory_order_relaxed);
        const u64 holder = base != 0 ? Rd<u64>(base + 0x6b03558 - 0x1000000, 0) : 0;
        const u64 allocator = holder != 0 ? Rd<u64>(holder, 0x10238) : 0;
        const u32 index = (Rd<u32>(ring, 0x40) + 1) & 3;
        const u64 buffer = Rd<u64>(ring, index * 8ull);
        const u64 view = Rd<u64>(ring, 0x20 + index * 8ull);
        if (allocator == 0 || !IsHeapPointer(buffer) || !IsHeapPointer(view)) {
            c_skr_declined.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        const u32 kind = Rd<u32>(view, 0x44);
        const u64 memory = Rd<u64>(buffer, 0x30);
        const u32 size = Rd<u32>(buffer, 0x180);
        if ((kind != 1 && kind != 0xb) || memory == 0 || size == 0 || size > (16u << 20)) {
            c_skr_declined.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        // only the matrices this pass writes (64 bytes each, counted over the job list as the pass does), not the slot buffer's whole size
        u64 matrices = 0;
        u32 jobs = 0;
        for (u64 node = Rd<u64>(scene, 0x29e00); node != 0 && jobs < 100000; node = Rd<u64>(node, 0), ++jobs) {
            matrices += Rd<u32>(node, 0x50);
        }
        const u64 bytes = std::min<u64>(size, (std::max<u64>(matrices, 1) * 64 + 0xff) & ~u64{0xff});
        static const u64 alloc_original = Core::GuestHooks::OriginalEntry("AllocFrameGarlic");
        const u64 alloc_entry = alloc_original != 0 ? alloc_original : base + 0x2476350 - 0x1000000;
        const u64 block = LockedFrameAlloc(alloc_entry, allocator, bytes, 0x100);
        if (block == 0) {
            c_skr_alloc_failed.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        const u32 hi = static_cast<u32>(block >> 32) & 0xfffu;
        Wr<u32>(view, 0x78, static_cast<u32>(block));
        Wr<u32>(view, 0x7c, (Rd<u32>(view, 0x7c) & ~0xfffu) | hi);
        Wr<u32>(buffer, 0x60, static_cast<u32>(block));
        Wr<u32>(buffer, 0x64, (Rd<u32>(buffer, 0x64) & ~0xfffu) | hi);
        const s64 version = reinterpret_cast<std::atomic<s64>*>(holder + 0x302a0)->fetch_add(1);
        Wr<s64>(buffer, 0x160, version);
        Wr<u64>(buffer, 0x30, block);
        r.buffer = buffer;
        r.memory = memory;
        r.block = block;
        r.bytes = bytes;
        Core::Vkb::NoteRingBlock(block, bytes); // (late check: the view says 4 MiB, the pass reads this much)
        c_skr_renamed.fetch_add(1, std::memory_order_relaxed);
        c_skr_bytes.fetch_add(bytes, std::memory_order_relaxed);
        return 0;
    });
    return r;
}
void SkinRingRestore(const SkinRename& r) {
    if (r.buffer != 0 && r.block != 0) {
    }
    if (r.buffer != 0) {
        Guarded([&]() -> u64 {
            Wr<u64>(r.buffer, 0x30, r.memory);
            return 0;
        });
    }
    const u64 n = c_skr_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 255) == 1) {
        Core::DebugServer::Publish("skin_ring", {{"passes", n}, {"slots_renamed", c_skr_renamed.load()}, {"bytes", c_skr_bytes.load()}, {"declined", c_skr_declined.load()},
                                                 {"ring_allocation_failed", c_skr_alloc_failed.load()}});
    }
}
} // namespace


u64 PS4_SYSV_ABI SkinWrites(u64 ring, u64 scene, u64 flag, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    if (SkinRingOn() && IsHeapPointer(ring) && IsHeapPointer(scene)) {
        bool work = false;
        Guarded([&]() -> u64 {
            work = Rd<u64>(scene, 0x29e00) != 0;
            return 0;
        });
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("SkinWrites");
        if (work && loop_entry != 0) {
            const SkinRename renamed = SkinRingRename(ring, scene);
            if (!(NativeZPassGen::SkinEnabled() && NativeZPassGen::HandleSkin(ring, scene, flag, loop_entry))) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(loop_entry)(ring, scene, flag);
            }
            SkinRingRestore(renamed);
            return 0x8000000000000000ull;
        }
    }
    if (NativeZPassGen::SkinEnabled() && IsHeapPointer(ring) && IsHeapPointer(scene)) {
        // B3: the loop is generated
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("SkinWrites");
        if (NativeZPassGen::HandleSkin(ring, scene, flag, loop_entry)) {
            return 1;
        }
        return 0;
    }
    return 0;
}

/// N5b: `FUN_01eeb610(object, source)` fills a 160 byte light constant structure from the source (colour, position, ...) straight into the memory of a buffer of a ring of
/// three (the buffer object at object + 0xc0 + index * 0xb0 and, when the source has a second part, at object + 0x2d0 + index * 0xb0; index = the counter at object + 0x440
/// after its increment modulo 3; memory pointer at buffer + 0x30), no Map. Announced before the function runs.
u64 PS4_SYSV_ABI LightWrites(u64 object, u64 source, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a2, (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    // native-v3-writers (TLG_LIGHT_RING=1): the light constants sit in a ring of three buffers that the game rewrites 4 submissions (about 2 frames) after a draw recorded them, while the raster thread
    // may still read them with the game two frames ahead (late read samples, 2026-11-04: record submit 597, slot rewritten at 601). The game runs here; the 160 bytes it wrote are then copied into a
    // fresh block of the frame ring (64 MB, lapped after about 50 frames) and the buffer's descriptor is pointed at the block, the way the game's UpdateSubresource does it for a dynamic constant buffer.
    static const bool light_ring = [] { const char* e = std::getenv("TLG_LIGHT_RING"); return e == nullptr || e[0] != '0'; }(); // LEGACY(light_ring): default on since 2026-11-11 (review notes A3), =0 old path
    static const u64 original = Core::GuestHooks::OriginalEntry("LightWrites");
    if (!light_ring || original == 0 || !IsHeapPointer(object)) {
        return 0;
    }
    reinterpret_cast<GuestDraw6>(original)(object, source, a2, a3, a4, a5);
    Guarded([&]() -> u64 {
        const u64 holder = Rd<u64>(ImageBase() + 0x6b03558 - 0x1000000, 0);
        const u64 allocator = holder != 0 ? Rd<u64>(holder, 0x10238) : 0;
        if (allocator == 0) {
            return 0;
        }
        static const u64 alloc_original = Core::GuestHooks::OriginalEntry("AllocFrameGarlic");
        const u64 alloc_entry = alloc_original != 0 ? alloc_original : ImageBase() + 0x2476350 - 0x1000000;
        const u32 index = Rd<u32>(object, 0x440);
        const u64 second = Rd<u64>(source, 0x40);
        const bool has_second = second != 0 && Rd<u64>(second, 0x58) != 0;
        for (const u64 base : {u64{0xc0}, u64{0x2d0}}) {
            if (base == 0x2d0 && !has_second) {
                continue;
            }
            const u64 buffer = Rd<u64>(object, base + index * 0xb0ull);
            if (!IsHeapPointer(buffer)) {
                continue;
            }
            const u64 memory = Rd<u64>(buffer, 0x30);
            const u32 size = Rd<u32>(buffer, 0x180);
            if (memory == 0 || size == 0 || size > 0x1000) {
                continue;
            }
            const u64 block = LockedFrameAlloc(alloc_entry, allocator, size, 0x10);
            if (block == 0) {
                continue;
            }
            std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(memory), size);
            Wr<u32>(buffer, 0x60, static_cast<u32>(block));
            Wr<u32>(buffer, 0x64, static_cast<u32>(block >> 32) & 0xfffu | 0x100000u);
            Wr<u32>(buffer, 0x6c, 0x20077facu);
            Wr<u32>(buffer, 0x68, (size + 0xfu) >> 4);
            const s64 version = reinterpret_cast<std::atomic<s64>*>(holder + 0x302a0)->fetch_add(1);
            Wr<s64>(buffer, 0x160, version);
        }
        return 0;
    });
    return 0x8000000000000000ull;
}

/// N5b: `RenderDev::BeginRecording(this)` fills two small dynamic buffers directly (no Map) once per frame: the buffer at this + 0x2830 (28,672 bytes: 256 records of 0x70)
/// and the buffer at this + 0x26e0 (4,096 bytes: 128 records of 32), from the arrays of the frame data (the loops at 0x1c4b13e and 0x1c49a7b). Both are announced whole
/// (the buffers are small); the size is the buffer's ByteWidth (description at +0x180).
void InstallUnmapSlot();

/// K2 root census (debug, TLG_K2_CENSUS=1, api-contract.md "K2 root, step 1"): the engine assumes every readback group of frame N is registered into frame data N after
/// its reset (SceneDraw) and before BeginRecording(N). Logged: each registration into table B (AABB) or C (third pass) made after that frame data's BeginRecording
/// (late: the pass already decided), with the producer, the path (current or alternate frame data) and the switch; every change of the alternate frame data or its
/// switch (DAT_06832568 slot 19: + 0x28, + 0x134 bit 0); per 1,800 registrations a summary by producer and path.
namespace K2Census {
bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_K2_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
struct FrameEntry {
    u64 frame{};
    u64 resets{}, begins_since_reset{};
    u64 begins{}, regs{}; ///< totals
    u64 begin_caller{}, reset_caller{}; ///< the last BeginRecording / reset call sites (ghidra addresses)
};
std::mutex mutex;
std::array<FrameEntry, 8> frames{};
std::map<std::string, u64> by_path;
u64 registrations = 0, late = 0, last_alt = ~0ull, begins = 0, begins_alt = 0, begins_current = 0, last_begin_frame = 0, begin_frame_changes = 0;
std::map<u64, u32> late_logged; ///< per producer, the late registrations logged in full (20 each)
std::atomic<u32> last_event{0}; ///< the last of: 1 AnimationTick started, 2 query frame data reset, 3 its BeginRecording
std::map<std::string, u64> trico_after; ///< Trico registrations by the last event before them
std::atomic<u64> trico_regs{0};
std::atomic<u32> trace_left{0}; ///< events still to log in the event trace window (opens at the 3000th Trico registration)
/// Logs one ordered task event while the trace window is open (debug: the order of AnimationTick jobs, Gather's lock, the reset and the recording)
std::atomic<u64> trico_ext{0}; ///< the extension whose job registers Trico's query (learned from the first registration)
thread_local u64 t_job_ext = 0;
void Trace(const char* what, u64 x = 0) {
    if (trace_left.load(std::memory_order_relaxed) == 0) {
        return;
    }
    static std::mutex tm;
    static std::FILE* f = nullptr;
    std::scoped_lock lock{tm};
    if (trace_left.load(std::memory_order_relaxed) == 0) {
        return;
    }
    if (f == nullptr) {
        const char* path = std::getenv("TLG_K2_TRACE_FILE");
        f = std::fopen(path != nullptr ? path : "k2_trace.txt", "w");
    }
    if (f != nullptr) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(f, "%lld t%lu %s %#llx\n", static_cast<long long>(us), GetCurrentThreadId(), what, static_cast<unsigned long long>(x));
        if (trace_left.fetch_sub(1, std::memory_order_relaxed) == 1) {
            std::fclose(f);
            f = nullptr;
        }
    }
}
thread_local std::string t_chain; ///< the call chain at the entry of Trico's contact producer (017d3f40), set by the mid hook K2_TricoChain
std::map<std::string, std::pair<u64, u64>> chains; ///< that chain -> (on time, late) registrations of 0x17d57e1
u32 last_switch = ~0u;
FrameEntry& Entry(u64 frame) { // (mutex held)
    for (auto& e : frames) {
        if (e.frame == frame) {
            return e;
        }
    }
    for (auto& e : frames) {
        if (e.frame == 0) {
            e.frame = frame;
            return e;
        }
    }
    frames[0] = {frame};
    return frames[0];
}
u64 Global(u64 ghidra) {
    return ImageBase() + ghidra - 0x1000000;
}
void Switch(u64& alt, u32& bit) {
    const u64 registry = Rd<u64>(Global(0x6832568), 0);
    const u64 slot = IsHeapPointer(registry) ? Rd<u64>(registry, 0x98) : 0;
    alt = IsHeapPointer(slot) ? Rd<u64>(slot, 0x28) : 0;
    bit = IsHeapPointer(slot) ? (Rd<u8>(slot, 0x134) & 1u) : 0xffu;
}
u64 Current() {
    const u64 manager = Rd<u64>(Global(0x69a1b40), 0);
    return IsHeapPointer(manager) ? Rd<u64>(manager, 0x58 + u64{Rd<u32>(manager, 0x88)} * 8) : 0;
}
void NoteSwitch(const char* where) { // (mutex held)
    u64 alt = 0;
    u32 bit = 0;
    Switch(alt, bit);
    if (alt != last_alt || bit != last_switch) {
        TLG_LOG(CP, Warn, "K2 census: switch at {}: alternate frame data {:#x} -> {:#x}, bit {} -> {} (current {:#x})", where, last_alt, alt, last_switch, bit, Current());
        last_alt = alt, last_switch = bit;
    }
}
void Registered(char table, u64 table_base, u64 group, u64 ret) {
    const u64 frame = table_base - 0x31e30;
    if (!IsHeapPointer(frame)) {
        return;
    }
    std::scoped_lock lock{mutex};
    NoteSwitch("registration");
    u64 alt = 0;
    u32 bit = 0;
    Switch(alt, bit);
    const u64 current = Current();
    const char* path = frame == current ? "current" : frame == alt ? "alternate" : "other";
    FrameEntry& e = Entry(frame);
    const u64 producer = ret - ImageBase() + 0x1000000;
    ++registrations;
    ++e.regs;
    ++by_path[fmt::format("{} {:#x} {}{}", table, producer, path, e.begins_since_reset != 0 ? " LATE" : "")];
    if (e.begins_since_reset != 0 && late_logged[producer]++ < 20) {
        TLG_LOG(CP, Warn, "K2 census: LATE registration table {} producer {:#x} into {} frame data {:#x} (state {}, begins since its reset {}, group active {}), switch bit {}",
                table, producer, path, frame, Rd<u32>(frame, 0x31ef8), e.begins_since_reset,
                IsHeapPointer(group) && Rd<u32>(group, 0x18) != 0 && Rd<u32>(group, 0x30) != 0 ? 1 : 0, bit);
    }
    if (e.begins_since_reset != 0) {
        ++late;
    }
    if (producer == 0x17d57e1) {
        if (trico_ext.load(std::memory_order_relaxed) == 0 && t_job_ext != 0) {
            trico_ext.store(t_job_ext, std::memory_order_relaxed);
        }
        if (trico_regs.fetch_add(1, std::memory_order_relaxed) == 3000) {
            trace_left.store(400, std::memory_order_relaxed);
        }
        Trace(e.begins_since_reset != 0 ? "Trico registration LATE" : "Trico registration", t_job_ext);
        {
            static std::map<u64, std::pair<u64, u64>> by_ext; // job extension -> (on time, late)
            auto& pe = by_ext[t_job_ext];
            (e.begins_since_reset != 0 ? pe.second : pe.first)++;
            if ((pe.first + pe.second) % 3000 == 1) {
                std::string sum;
                const u64 slot19 = Rd<u64>(Rd<u64>(ImageBase() + 0x6832568 - 0x1000000, 0), 0x98);
                for (const auto& [x, v] : by_ext) {
                    bool locked_list = false;
                    for (u32 i = 0; IsHeapPointer(slot19) && i < Rd<u32>(slot19, 0x60) && i < 64; ++i) {
                        locked_list |= Rd<u64>(Rd<u64>(slot19, 0x58), i * 8) == x;
                    }
                    sum += fmt::format("[ext {:#x}: on time {}, late {}, in Gather's lock list {}] ", x, v.first, v.second, locked_list);
                }
                TLG_LOG(CP, Warn, "K2 census: 0x17d57e1 registrations by job extension: {}", sum);
            }
        }
        static const char* names[] = {"none", "AnimationTick start", "reset", "BeginRecording"};
        const u32 ev = last_event.load(std::memory_order_relaxed);
        if (++trico_after[names[ev < 4 ? ev : 0]] % 2000 == 1) {
            std::string sum;
            for (const auto& [k, v] : trico_after) {
                sum += fmt::format("[after {}: {}] ", k, v);
            }
            TLG_LOG(CP, Warn, "K2 census: Trico registrations by last event: {}", sum);
        }
        auto& c = chains[t_chain.empty() ? std::string("?") : t_chain];
        (e.begins_since_reset != 0 ? c.second : c.first)++;
        if ((c.first + c.second) % 2000 == 1) {
            TLG_LOG(CP, Warn, "K2 census: Trico producer chain {}: on time {}, late {}", t_chain, c.first, c.second);
        }
    }
    if (registrations % 1800 == 0) {
        std::string summary;
        for (const auto& [k, v] : by_path) {
            summary += fmt::format("[{} x{}] ", k, v);
        }
        TLG_LOG(CP, Warn, "K2 census: {} registrations, {} late: {}", registrations, late, summary);
    }
}
void Reset(u64 frame, u64 ret) {
    if (!IsHeapPointer(frame)) {
        return;
    }
    std::scoped_lock lock{mutex};
    FrameEntry& e = Entry(frame);
    if (ret - ImageBase() + 0x1000000 == 0x1253293) {
        last_event.store(2, std::memory_order_relaxed); // the query frame data's reset (DelayPrepareTick)
        Trace("DelayPrepareTick: reset (then unlock)");
    }
    ++e.resets;
    e.reset_caller = ret - ImageBase() + 0x1000000;
    e.begins_since_reset = 0;
}
void Began(u64 frame, u64 recording, u64 ret) {
    if (!IsHeapPointer(frame)) {
        return;
    }
    std::scoped_lock lock{mutex};
    NoteSwitch("BeginRecording");
    FrameEntry& e = Entry(frame);
    ++e.begins_since_reset;
    ++e.begins;
    if (recording == 1) {
        last_event.store(3, std::memory_order_relaxed); // the query frame data's BeginRecording (01255570 passes 1)
        Trace("Frame: BeginRecording");
    }
    e.begin_caller = ret - ImageBase() + 0x1000000;
    u64 alt = 0;
    u32 bit = 0;
    Switch(alt, bit);
    ++begins;
    begins_alt += frame == alt ? 1 : 0;
    begins_current += frame == Current() ? 1 : 0;
    begin_frame_changes += frame != last_begin_frame ? 1 : 0;
    last_begin_frame = frame;
    if (begins % 1800 == 0) {
        std::string per;
        for (const auto& f : frames) {
            if (f.frame != 0) {
                per += fmt::format("[{:#x}: begins {} (by {:#x}), resets {} (by {:#x}), registrations {}, state {}] ", f.frame, f.begins, f.begin_caller, f.resets,
                                   f.reset_caller, f.regs, Rd<u32>(f.frame, 0x31ef8));
            }
        }
        TLG_LOG(CP, Warn, "K2 census: {} BeginRecordings: frame data = alternate {}, = current {}, frame data changed {} times; {} registrations, {} late; {}", begins,
                begins_alt, begins_current, begin_frame_changes, registrations, late, per);
    }
    if (e.begins_since_reset > 1) {
        TLG_LOG(CP, Warn, "K2 census: BeginRecording {} on frame data {:#x} without a reset since the last one (arg {})", e.begins_since_reset, frame, recording);
    }
}
/// SR2 (static-race-pass-2026-11-28.md suspect 2): a task that registers into the delayed query table C with no graph edge to DelayPrepareTick started. Counted by
/// where it falls in the delayed query cycle: after this cycle's reset (its registrations would be on time) or between the last BeginRecording and the reset (the
/// reset would drop them). It needs no registration: the task runs every cycle.
std::map<std::string, std::pair<u64, u64>> task_order; ///< task -> (after the reset, before it)
void TaskStarted(const char* name) {
    std::scoped_lock lock{mutex};
    u64 alt = 0;
    u32 bit = 0;
    Switch(alt, bit);
    if (!IsHeapPointer(alt)) {
        return;
    }
    const FrameEntry& e = Entry(alt);
    if (e.resets == 0) {
        return; // before the first cycle
    }
    auto& c = task_order[name];
    (e.begins_since_reset != 0 ? c.second : c.first)++;
    if ((c.first + c.second) % 1800 == 0) {
        std::string sum;
        for (const auto& [k, v] : task_order) {
            sum += fmt::format("[{}: after the reset {}, before it {}] ", k, v.first, v.second);
        }
        TLG_LOG(CP, Warn, "K2 census: SR2 task order in the delayed query cycle: {}", sum);
    }
}
} // namespace K2Census
u64 PS4_SYSV_ABI Sr2PointTracker(u64, u64, u64, u64, u64, u64, u64) {
    if (K2Census::On()) {
        Guarded([&]() -> u64 { K2Census::TaskStarted("PointTrackerManagerTick"); return 0; });
    }
    return 0;
}
u64 PS4_SYSV_ABI Sr2TricoAnimPost(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g) {
    if (K2Census::On()) {
        Guarded([&]() -> u64 { K2Census::TaskStarted("TricoPhysicsExtTick_AnimationPostPhysicsTick"); return 0; });
    }
    // A15 Trico: the task body is ours (native_physics_trico.cpp); this address takes one hook, so the census note above stays here
    return NativePhysicsTrico::AnimPost(a, b, c, d, e, f, g, 0);
}

/// Mid hook at the entry of 017d3f40 (Trico's contact producer): the return addresses up the frame-pointer chain (game functions keep rbp), as ghidra addresses
u64 PS4_SYSV_ABI K2TricoChain(Core::GuestHooks::MidContext* c) {
    if (!K2Census::On()) {
        return 0;
    }
    Guarded([&]() -> u64 {
        const u64 base = ImageBase();
        auto ghidra = [base](u64 a) { return a - base + 0x1000000; };
        std::string chain = fmt::format("{:#x}", ghidra(Rd<u64>(c->rsp, 0)));
        u64 rbp = c->rbp;
        for (u32 i = 0; i < 10 && rbp >= c->rsp && rbp < c->rsp + (4ull << 20) && (rbp & 7) == 0; ++i) { // a frame of this thread's stack
            const u64 ra = Rd<u64>(rbp, 8);
            if (ra < base || ra > base + 0x4000000) {
                break;
            }
            chain += fmt::format(" < {:#x}", ghidra(ra));
            rbp = Rd<u64>(rbp, 0);
        }
        K2Census::t_chain = chain;
        return 0;
    });
    return 0;
}

/// Mid hook at the entry of 015a0160 (the task execute above Trico's producer): its object, to match against the task list (debug, K2 census)
/// api-contract.md "K2 root, step 4" (fix A, default since 2026-11-19). Each cycle: DelayPrepareTick resets the query frame data (then unlocks),
/// DelayPostPhysicsComputeGather locks the extensions on its lock list (+ 0x8c; only the boy's), DelayPostPhysicsComputeFrame (01255570, NoSync) records. The
/// next Task:AnimationTick runs one job per CharacterAnimationExt (slot 9, 015a0160); the soldiers' jobs register readback queries (0x17d57e1) and are not locked.
/// On PS4 at 30 fps the recording waits on the render long enough that those jobs run first (91 % in time); above that the recording runs first, the next reset
/// drops the queries and a pass with pending groups is skipped. The recording now waits until every unlocked extension that registered a query in the last
/// AnimationTick generation has run in the next one; locked ones run after the reset by the engine's own rule and are never waited for. 50 ms bound.
/// Issue 78: the game's job scheduler, as its own enqueue call names it (hook K2_Enqueue, first argument). A backend wait that holds one of the
/// game's workers keeps the pool awake through the scheduler's "work available" semaphore (its handle at + 0x1a8), the one the game's enqueue
/// signals. Switch TLG_VKB_SCHEDULER_WAKE=0: the wait without the wake (the old behaviour).
namespace SchedulerWake {
std::atomic<u64> scheduler{0};
std::atomic<u64> c_posts{0};
std::atomic<u64> c_no_scheduler{0}, c_no_signal{0}, c_refused{0}; ///< wakes not given: no enqueue seen yet / the loader gave no signal / no handle or the semaphore refused
bool On() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_SCHEDULER_WAKE");
        return e == nullptr || std::strcmp(e, "0") != 0;
    }();
    return on;
}
void Post() {
    if (NewEngine::On()) { // (our scheduler: its threads do not sleep on that semaphore)
        NewEngine::Workers::Told();
        c_posts.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 s = scheduler.load(std::memory_order_relaxed);
    const auto signal = TlgGameSema::signal.load(std::memory_order_relaxed);
    if (s == 0) {
        c_no_scheduler.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (signal == nullptr) {
        c_no_signal.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 handle = Rd<u64>(s, 0x1a8);
    // the loader's signal checks the handle: an unknown one is refused (no semaphore is touched) and counted here
    if (handle == 0 || handle > 0xffffffffull || signal(static_cast<u32>(handle), 1) != 0) {
        c_refused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    c_posts.fetch_add(1, std::memory_order_relaxed);
}
} // namespace SchedulerWake

/// When the next AnimationTick becomes ready (debug, TLG_VKB_TASK_READY_CENSUS=1, fix A cost): the task manager's enqueue (01e4ac30, K2_Enqueue) of the
/// AnimationTick task object (vtable 026e9080, execute +0x28 = 01d0ded0) against its start (K2_AnimationTick) and against the start of fix A's wait. Each such
/// enqueue is also written to a timeline capture as a zero-length guest span (id 900) on the enqueuing thread, and its call chain is counted. The first
/// 200,000 enqueues are counted by the object's vtable (do tasks pass through this enqueue at all).
namespace TaskReady {
bool On() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_TASK_READY_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
constexpr u64 AnimationTickVtable = 0x26e9080;
std::atomic<u64> wait_start_ns{0}; ///< FrameTimeline clock: fix A's current wait started (0: none)
std::atomic<u64> last_enqueue_ns{0};
std::mutex mutex;
std::map<u64, u64> by_vtable;            ///< (mutex)
std::map<std::string, u64> chains;       ///< (mutex)
u64 enqueues = 0, starts = 0, starts_in_wait = 0, sum_enqueue_to_start = 0, sum_wait_to_enqueue = 0, sum_wait_to_start = 0, enqueued_before_wait = 0; ///< (mutex)
} // namespace TaskReady

/// K2 proper fix (2026-11-27, default; api-contract.md "K2 root, step 7"). The engine already orders readback-group producers against the query recording with its
/// own query lock list (slot 19 + 0x58 / + 0x60): DelayPrepareTick (012530a0) clears it after its reset (017287c0) and refills it with the extensions of one object
/// group (+ 0x30); Gather (01254880) sets ext + 0x4c |= 2 and locks ext + 0x8c for each; AnimationTick (01d0ded0) then gives that extension's job the sync word + 0x8c,
/// and the worker loop (01e4c420) defers a job whose sync word is set until DelayPrepareTick unlocks it after the next reset. So a listed character always registers
/// its readback groups between the reset and the recording, and nothing waits. The engine lists only the boy (on the PS4 at 30 fps the soldiers' jobs mostly ran
/// before the recording anyway). We also list every character animation extension whose job registered a group, right after 017287c0 cleared the list (mid hook
/// at 012532a0, r12 = slot 19), through the engine's own append (01729ac0). Old paths: TLG_LEGACY_ANIM_QUERY_WAIT=1 = fix A (the recording waits),
/// TLG_VKB_QUERY_CARRY=1 = fix B (late groups carried a cycle; issue 1).
/// Each tracked extension holds one reference of ours (so it cannot be freed between its registration and our append); once it has not registered for
/// ReleaseAfter cycles (despawned, or no longer querying) it is dropped and our reference released the engine's way (01cd54c0, its deferred release).
namespace LockList {
bool On() {
    static const bool on = [] {
        const char* wait = std::getenv("TLG_LEGACY_ANIM_QUERY_WAIT");
        const char* carry = std::getenv("TLG_VKB_QUERY_CARRY");
        return !(wait != nullptr && wait[0] == '1') && !(carry != nullptr && carry[0] == '1');
    }();
    return on;
}
constexpr u32 NoRefCount = 0xdeadc0de;
constexpr u64 ReleaseAfter = 240;
thread_local u64 t_ext = 0; ///< the character animation extension whose AnimationTick job runs on this thread
struct Tracked {
    u64 ext;
    u64 last_cycle; ///< the last lock list cycle in which its job registered a group
};
std::mutex mutex;
std::vector<Tracked> producers; ///< (mutex) each holding one reference of ours
u64 cycle = 0;                  ///< (mutex) DelayPrepareTick refills seen
std::atomic<u64> c_appended{0}, c_released{0}, c_skipped_flag{0};

void Registered() {
    const u64 ext = t_ext;
    if (ext == 0) {
        return;
    }
    std::scoped_lock lock{mutex};
    for (auto& t : producers) {
        if (t.ext == ext) {
            t.last_cycle = cycle;
            return;
        }
    }
    if (Rd<u32>(ext, 8) != NoRefCount) {
        reinterpret_cast<std::atomic<u32>*>(ext + 8)->fetch_add(1); // our reference
    }
    producers.push_back({ext, cycle});
}

void Release(u64 ext) { // (mutex held) the engine's release of one reference from a worker thread (as 017287c0 does without the main-thread flag)
    if (Rd<u32>(ext, 8) == NoRefCount) {
        return;
    }
    if (reinterpret_cast<std::atomic<u32>*>(ext + 8)->fetch_sub(1) == 1) {
        using DeferredRelease = void(PS4_SYSV_ABI*)(u64 object);
        static const auto deferred = reinterpret_cast<DeferredRelease>(ImageBase() + 0x1cd54c0 - 0x1000000);
        deferred(ext);
    }
    c_released.fetch_add(1, std::memory_order_relaxed);
}

void AfterListCleared(u64 slot19) {
    std::scoped_lock lock{mutex};
    ++cycle;
    for (size_t i = 0; i < producers.size();) {
        if (cycle - producers[i].last_cycle > ReleaseAfter) {
            Release(producers[i].ext);
            producers[i] = producers.back();
            producers.pop_back();
        } else {
            ++i;
        }
    }
    if ((Rd<u32>(slot19, 0x134) & 1) != 0) {
        c_skipped_flag.fetch_add(1, std::memory_order_relaxed); // the engine builds no list in this state either
        return;
    }
    using Append = void(PS4_SYSV_ABI*)(u64 list, u64 element_ptr);
    static const auto append = reinterpret_cast<Append>(ImageBase() + 0x1729ac0 - 0x1000000);
    for (const auto& t : producers) {
        bool listed = false;
        for (u32 i = 0; i < Rd<u32>(slot19, 0x60) && !listed; ++i) {
            listed = Rd<u64>(Rd<u64>(slot19, 0x58), 8ull * i) == t.ext;
        }
        if (listed) {
            continue;
        }
        // Issue 37: only bit 0x40 (the query order). DelayPrepareTick also sets 0x4 on what it lists, and with it AnimPostPhysics
        // (01caa360) skips the post-physics step so DelayAnimPostPhysicsTick runs it late. For a soldier that late step corrects
        // a ragdoll that already simulated this frame: dead soldiers spin or freeze, armour flies off. Its step stays in
        // PostPhysicsTick now (AnimPost in native_physics_delay.cpp skips entries without 0x4). TLG_LEGACY_SOLDIER_LATE_STEP=1 = 0x44 as before.
        static const bool late_step = [] { const char* e = std::getenv("TLG_LEGACY_SOLDIER_LATE_STEP"); return e != nullptr && e[0] == '1'; }();
        *reinterpret_cast<u32*>(t.ext + 0x4c) |= late_step ? 0x44u : 0x40u; // 017287c0 clears these bits
        u64 element = t.ext;
        append(slot19 + 0x58, reinterpret_cast<u64>(&element)); // the engine's own append: grows the array, takes the list's reference
        c_appended.fetch_add(1, std::memory_order_relaxed);
    }
    if (cycle % 6000 == 0) {
        TLG_LOG(CP, Info, "K2 lock list: {} cycles, {} extensions listed by us, {} appends, {} released, {} cycles with the no-list flag", cycle, producers.size(),
                c_appended.load(), c_released.load(), c_skipped_flag.load());
    }
}
} // namespace LockList

/// Mid hook at 012532a0 in DelayPrepareTick, right after 017287c0 cleared the query lock list (r12 = slot 19): K2 lock list (default)
u64 PS4_SYSV_ABI LockListRefill(Core::GuestHooks::MidContext* c) {
    Guarded([&]() -> u64 { Core::NativeSystems::Sr2EdgeCycle(); return 0; });
    if (LockList::On() && IsHeapPointer(c->r12)) {
        Guarded([&]() -> u64 { LockList::AfterListCleared(c->r12); return 0; });
    }
    return 0;
}

namespace AnimQueryOrder {
/// Fix A (2026-11-19): the recording waits for the next AnimationTick's unlocked query producers. Since 2026-11-27 an old path (TLG_LEGACY_ANIM_QUERY_WAIT=1):
/// the lock list (LockList, above) gives the same order without the wait. Cost of fix A: with soldiers in the scene it waits ~3.4 ms nearly every frame.
bool On() {
    static const bool on = [] {
        const char* wait = std::getenv("TLG_LEGACY_ANIM_QUERY_WAIT");
        const char* carry = std::getenv("TLG_VKB_QUERY_CARRY");
        return wait != nullptr && wait[0] == '1' && !(carry != nullptr && carry[0] == '1');
    }();
    return on;
}
std::mutex mutex;
std::condition_variable cv;
u64 generation = 0;       ///< AnimationTick executions (mutex)
u64 reset_generation = 0; ///< the generation at the last query frame data reset (mutex)
u64 released_generation = 0; ///< debug: the last generation whose AnimationTick released its job groups (mutex)
struct Ext {
    u64 producer_generation{}; ///< the last generation in which this extension's job registered a query
    u64 done_generation{};     ///< the last generation whose job of this extension finished
    u64 started_generation{};  ///< debug: the last generation whose job started
    u32 started_thread{};      ///< debug
};
std::unordered_map<u64, Ext> exts; ///< by extension object (mutex)
thread_local u64 t_ext = 0, t_ext_generation = 0;
std::atomic<u64> c_waits{0}, c_waited_us{0}, c_timeouts{0}, c_no_wait{0};

/// Fix A's wait in parts (debug, TLG_VKB_ANIM_WAIT_TIMES=1): for each recording that waits, from the wait's start (t0) to
/// (1) the start of the AnimationTick it waits for (0 when it had already started), (2) the first start of a producer's job in it (queue),
/// (3) the last producer job's end (run), (4) the wake. Producers: extensions that registered a query in the last generation (the soldiers).
/// Also each producer job's own run time. Means logged every 600 waits.
bool TimesOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_ANIM_WAIT_TIMES"); return e != nullptr && e[0] == '1'; }();
    return on;
}
using Clock = std::chrono::steady_clock;
struct WaitWindow {
    bool active = false, tick_seen = false, start_seen = false, done_seen = false;
    u64 target = 0;
    Clock::time_point t0, tick, first_start, last_done;
};
WaitWindow window; ///< (mutex)
struct WaitSums {
    u64 n = 0, tick_before = 0, to_tick = 0, queue = 0, run = 0, tail = 0, total = 0, jobs = 0, job_us = 0, max_total = 0;
};
WaitSums sums;                                     ///< (mutex)
std::unordered_map<u64, Clock::time_point> job_t0; ///< producer job start by extension (mutex)
u64 Us(Clock::time_point a, Clock::time_point b) { // b - a, 0 when negative
    return b > a ? static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(b - a).count()) : 0;
}

void AnimationTickStarted() {
    std::scoped_lock lock{mutex};
    ++generation;
    if (window.active && !window.tick_seen && generation >= window.target) {
        window.tick_seen = true;
        window.tick = Clock::now();
    }
}
void ExtJobStarted(u64 ext) {
    std::scoped_lock lock{mutex};
    t_ext = ext, t_ext_generation = generation;
    exts[ext].started_generation = generation;
    exts[ext].started_thread = static_cast<u32>(GetCurrentThreadId());
    if (TimesOn()) {
        const auto now = Clock::now();
        job_t0[ext] = now;
        if (window.active && !window.start_seen && generation == window.target && exts[ext].producer_generation + 1 >= window.target) {
            window.start_seen = true;
            window.first_start = now;
        }
    }
}
void ExtJobDone(u64 ext) {
    {
        std::scoped_lock lock{mutex};
        Ext& e = exts[ext];
        e.done_generation = std::max(e.done_generation, t_ext == ext ? t_ext_generation : generation);
        if (TimesOn() && e.producer_generation + 4 >= generation) {
            const auto now = Clock::now();
            if (const auto it = job_t0.find(ext); it != job_t0.end()) {
                ++sums.jobs;
                sums.job_us += Us(it->second, now);
            }
            if (window.active && e.done_generation >= window.target && e.producer_generation + 1 >= window.target) {
                window.done_seen = true;
                window.last_done = now;
            }
        }
    }
    t_ext = 0;
    cv.notify_all();
}
void QueryRegistered() {
    if (t_ext == 0) {
        return;
    }
    std::scoped_lock lock{mutex};
    exts[t_ext].producer_generation = t_ext_generation;
}
void QueryReset() {
    std::scoped_lock lock{mutex};
    reset_generation = generation;
}
void BeforeRecording() {
    std::unique_lock lock{mutex};
    const u64 target = reset_generation + 1; // the AnimationTick that follows this cycle's reset
    std::erase_if(exts, [&](const auto& kv) { return kv.second.producer_generation + 4 < target && kv.second.done_generation + 4 < target; }); // gone or idle extensions
    const auto ready = [&] {
        bool any = false; // an unlocked extension registered a query in the last generation: only then is there a job to wait for
        for (const auto& [obj, e] : exts) {
            any |= e.producer_generation + 1 >= target && Rd<u32>(obj, 0x8c) == 0;
        }
        if (!any) {
            return true;
        }
        if (generation < target) {
            return false;
        }
        if (generation > target) {
            return true; // the next AnimationTick already ran past this cycle: a producer that skipped it (suspended, out of range) is not coming
        }
        for (const auto& [obj, e] : exts) {
            // an extension DelayPostPhysicsComputeGather locked (+ 0x8c, its lock list) runs only after DelayPrepareTick's reset: the engine's own order, never waited for
            if (e.producer_generation + 1 >= target && e.done_generation < target && Rd<u32>(obj, 0x8c) == 0) {
                return false; // an unlocked producer of the last generation has not run in this one yet
            }
        }
        return true;
    };
    if (ready()) {
        c_no_wait.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    if (TaskReady::On()) {
        TaskReady::wait_start_ns.store(Core::FrameTimeline::Now(), std::memory_order_relaxed);
    }
    if (TimesOn()) {
        window = {};
        window.active = true;
        window.target = target;
        window.t0 = t0;
        if (generation >= target) {
            window.tick_seen = true;
            window.tick = t0;
            ++sums.tick_before;
        }
    }
    bool ok = false;
    if (SchedulerWake::On()) {
        // Issue 78: this worker waits for work of the game's next task cycle, but the game's scheduler counts it as busy and expects every busy
        // worker to come back to its job loop soon and signal. Until one does, the scheduler may sleep on with its cycle already finished, or
        // leave a queued task unrun, and the next cycle (the AnimationTick waited for) cannot start: only the 50 ms limit ended that. So the
        // wait keeps the pool awake as the game's own enqueue does: every 0.5 ms one count on the scheduler's "work available" semaphore. An
        // idle worker wakes, runs what is queued, and going idle again wakes the scheduler. The 50 ms limit stays as a safety net.
        const auto end = t0 + std::chrono::milliseconds(50);
        while (true) {
            ok = cv.wait_until(lock, std::min(end, std::chrono::steady_clock::now() + std::chrono::microseconds(500)), ready);
            if (ok || std::chrono::steady_clock::now() >= end) {
                break;
            }
            lock.unlock();
            SchedulerWake::Post();
            lock.lock();
        }
    } else {
        ok = cv.wait_for(lock, std::chrono::milliseconds(50), ready);
    }
    c_waits.fetch_add(1, std::memory_order_relaxed);
    c_waited_us.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    if (TaskReady::On()) {
        TaskReady::wait_start_ns.store(0, std::memory_order_relaxed);
    }
    if (TimesOn() && window.active) {
        const auto wake = Clock::now();
        const auto tick = window.tick_seen ? std::max(window.tick, t0) : wake;
        ++sums.n;
        sums.to_tick += Us(t0, tick);
        if (window.start_seen) {
            sums.queue += Us(tick, window.first_start);
        }
        if (window.start_seen && window.done_seen) {
            sums.run += Us(std::max(window.first_start, tick), window.last_done);
            sums.tail += Us(window.last_done, wake);
        }
        const u64 total = Us(t0, wake);
        sums.total += total;
        sums.max_total = std::max(sums.max_total, total);
        window.active = false;
        if (sums.n % 600 == 0) {
            const double n = static_cast<double>(sums.n);
            TLG_LOG(CP, Warn,
                    "anim wait times: {} waits (next AnimationTick already started at the wait: {}), mean us: wait {:.0f} (max {}) = until AnimationTick starts {:.0f} + "
                    "until a soldier job starts {:.0f} + soldier jobs running {:.0f} + after the last job {:.0f}; soldier job run time mean {:.0f} us ({} jobs); "
                    "recordings without a wait {}",
                    sums.n, sums.tick_before, sums.total / n, sums.max_total, sums.to_tick / n, sums.queue / n, sums.run / n, sums.tail / n,
                    sums.jobs != 0 ? static_cast<double>(sums.job_us) / static_cast<double>(sums.jobs) : 0.0, sums.jobs, c_no_wait.load());
        }
    }
    if (!ok) {
        if (c_timeouts.fetch_add(1, std::memory_order_relaxed) < 12) {
            std::string pending;
            for (const auto& [obj, e] : exts) {
                if (e.producer_generation + 1 >= target && e.done_generation < target && Rd<u32>(obj, 0x8c) == 0) {
                    pending += fmt::format(" {:#x} (produced {}, done {}, started {} on thread {}; +0x4c {:#x} +0x54 {} +0x8c {:#x} +0x90 {:#x})", obj, e.producer_generation, e.done_generation, e.started_generation, e.started_thread,
                                           Rd<u32>(obj, 0x4c), Rd<u32>(obj, 0x54), Rd<u32>(obj, 0x8c), Rd<u32>(obj, 0x90));
                }
            }
            TLG_LOG(CP, Warn, "anim query order: timeout on thread {}: generation {} (released {}), target {}, pending producers:{}", GetCurrentThreadId(), generation, released_generation, target, pending);
        }
    }
    if (const u64 n = c_waits.load(std::memory_order_relaxed) + c_no_wait.load(std::memory_order_relaxed); n % 1800 == 0) {
        TLG_LOG(CP, Warn, "anim query order: {} recordings, {} waited ({} us total), {} timed out; scheduler wakes {} (not given: no scheduler {}, no signal {}, refused {})", n,
                c_waits.load(), c_waited_us.load(), c_timeouts.load(), SchedulerWake::c_posts.load(), SchedulerWake::c_no_scheduler.load(),
                SchedulerWake::c_no_signal.load(), SchedulerWake::c_refused.load());
    }
}
} // namespace AnimQueryOrder

/// K2 fix B (2026-11-21, api-contract.md K2 step 6): readback groups registered into the query frame data (registry slot 19 + 0x28) after its recording are kept
/// for the next recording instead of being dropped by the next reset. The soldiers' animation jobs register after the recording above 30 fps (the K2 race): on the
/// PS4 at 30 fps 91 % came in time, the rest were dropped; now none is dropped, the late ones are recorded one cycle later, and nothing waits.
/// Table B (frame data + 0x31e60: array, + 0x31e68 count, + 0x31e6c capacity, + 0x31e74 lock word): each entry holds one reference of its group. The carry moves
/// entries out before FrameData_Reset (so the reset does not release them) and back after it (the table owns the same references again): no reference changes.
namespace QueryCarry {
/// OFF by default since 2026-11-23 (the cause of issue 1: late groups recorded a cycle out of phase); TLG_VKB_QUERY_CARRY=1 turns it on (and the lock list off)
bool On() {
    return !AnimQueryOrder::On() && !LockList::On();
}
constexpr u32 MaxCarried = 256;
constexpr u32 DeadRef = 0xdeadc0de; ///< the engine's "no reference counting" mark in a group's + 8
std::mutex mutex;
u64 query_frame = 0;      ///< the query frame data seen at the last reset (mutex)
bool recorded = false;    ///< a recording of query_frame ran since the last reset (mutex)
u32 recorded_count = 0;   ///< table B's count when that recording started (mutex)
std::vector<u64> parked;  ///< entries taken out before the reset, put back after it (mutex)
bool carried_last = false; ///< the last cycle put entries back: the next recording removes duplicates (mutex)
std::atomic<u64> c_cycles{0}, c_carried{0}, c_cycles_with_carry{0}, c_no_recording{0}, c_duplicates{0}, c_overflow{0}, c_capped{0};

/// BeginRecording of a frame data that records, its table lock held: remove entries that name the same group twice (a carried group its producer
/// registered again in time), then note the count the recording sees
void AtRecording(u64 frame) {
    std::scoped_lock lock{mutex};
    if (frame != query_frame || query_frame == 0) {
        return;
    }
    const u64 array = Rd<u64>(frame, 0x31e60);
    u32 count = Rd<u32>(frame, 0x31e68);
    if (carried_last && IsHeapPointer(array) && count > 1) {
        std::unordered_set<u64> seen;
        u32 out = 0;
        for (u32 i = 0; i < count; ++i) {
            const u64 group = Rd<u64>(array, i * 8);
            if (group != 0 && !seen.insert(group).second) {
                // the other entry keeps its reference, so this release never ends the group
                auto* const ref = reinterpret_cast<std::atomic<u32>*>(group + 8);
                if (ref->load(std::memory_order_relaxed) != DeadRef) {
                    ref->fetch_sub(1, std::memory_order_acq_rel);
                }
                c_duplicates.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            *reinterpret_cast<u64*>(array + static_cast<u64>(out) * 8) = group;
            ++out;
        }
        for (u32 i = out; i < count; ++i) {
            *reinterpret_cast<u64*>(array + static_cast<u64>(i) * 8) = 0;
        }
        count = out;
        *reinterpret_cast<u32*>(frame + 0x31e68) = count;
    }
    carried_last = false;
    recorded = true;
    recorded_count = count;
}

/// FrameData_Reset of the query frame data (DelayPrepareTick 012530a0, the call returning to 01253293): take the entries added after the recording out
void BeforeReset(u64 frame) {
    if (!IsHeapPointer(frame)) {
        return;
    }
    const GroupTableLock table(frame);
    std::scoped_lock lock{mutex};
    if (const u64 n = c_cycles.fetch_add(1, std::memory_order_relaxed) + 1; n % 1800 == 0) {
        TLG_LOG(CP, Warn, "query carry: {} cycles, {} with late groups, {} groups carried, {} without a recording, {} duplicates removed, {} capped, {} overflow", n,
                c_cycles_with_carry.load(), c_carried.load(), c_no_recording.load(), c_duplicates.load(), c_capped.load(), c_overflow.load());
    }
    parked.clear();
    const bool same = frame == query_frame;
    query_frame = frame;
    if (!same || !recorded) {
        // no recording of this table since the last reset (start, a new table, a paused step): the engine's own drop
        c_no_recording.fetch_add(1, std::memory_order_relaxed);
        recorded = false;
        return;
    }
    recorded = false;
    const u64 array = Rd<u64>(frame, 0x31e60);
    const u32 count = Rd<u32>(frame, 0x31e68);
    if (!IsHeapPointer(array) || count <= recorded_count) {
        return;
    }
    for (u32 i = recorded_count; i < count; ++i) {
        const u64 group = Rd<u64>(array, static_cast<u64>(i) * 8);
        if (group == 0) {
            continue;
        }
        if (parked.size() >= MaxCarried) {
            c_capped.fetch_add(1, std::memory_order_relaxed); // left in the table: the reset releases it (the engine's drop)
            continue;
        }
        parked.push_back(group);
        *reinterpret_cast<u64*>(array + static_cast<u64>(i) * 8) = 0; // the reset skips empty entries: the reference stays with us
    }
}

/// Right after that reset (its next call, 012770b0, returning to 01253298): put the parked entries back
void AfterReset() {
    u64 frame = 0;
    {
        std::scoped_lock lock{mutex};
        if (parked.empty() || !IsHeapPointer(query_frame)) {
            parked.clear();
            return;
        }
        frame = query_frame;
    }
    const GroupTableLock table(frame); // the table's lock first, then ours: the order of BeforeReset and AtRecording
    std::scoped_lock lock{mutex};
    if (frame != query_frame) {
        parked.clear();
        return;
    }
    const u64 array = Rd<u64>(query_frame, 0x31e60);
    u32 count = Rd<u32>(query_frame, 0x31e68);
    const u32 capacity = Rd<u32>(query_frame, 0x31e6c);
    u32 put = 0;
    for (const u64 group : parked) {
        if (!IsHeapPointer(array) || count >= capacity) {
            c_overflow.fetch_add(1, std::memory_order_relaxed); // never expected: the table keeps its capacity across the reset; the reference stays (a leak, counted)
            continue;
        }
        *reinterpret_cast<u64*>(array + static_cast<u64>(count) * 8) = group;
        ++count, ++put;
    }
    *reinterpret_cast<u32*>(query_frame + 0x31e68) = count;
    c_carried.fetch_add(put, std::memory_order_relaxed);
    c_cycles_with_carry.fetch_add(put != 0 ? 1 : 0, std::memory_order_relaxed);
    carried_last = put != 0;
    parked.clear();
}
} // namespace QueryCarry

/// Call hook at 012770b0: called right after DelayPrepareTick's reset of the query frame data (return 01253298); the carry puts its groups back
u64 PS4_SYSV_ABI QueryCarryAfterReset(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a0, (void)a1, (void)a2, (void)a3, (void)a4, (void)a5;
    if (QueryCarry::On() && ret - ImageBase() + 0x1000000 == 0x1253298) {
        Guarded([&]() -> u64 { QueryCarry::AfterReset(); return 0; });
    }
    return 0;
}

/// Right after the scheduler ran a job's callback: the end of an AnimationTick module job (callback 01caa310, its object at job + 0x40)
void AnimJobEnded(u64 job) {
    if (LockList::On()) {
        LockList::t_ext = 0; // a job ended on this thread
    }
    if (!AnimQueryOrder::On() || AnimQueryOrder::t_ext == 0 || !IsHeapPointer(job)) {
        return;
    }
    if (Rd<u64>(job, 8) - ImageBase() + 0x1000000 == 0x1caa310) {
        AnimQueryOrder::ExtJobDone(AnimQueryOrder::t_ext); // the extension whose slot 9 this thread ran in this job
    } else {
        AnimQueryOrder::t_ext = 0; // slot 9 ran outside an AnimationTick job on this thread
    }
}
/// Mid hooks 01e4bb59 and 01e4bb95 (r12 = the job), in the engine's own job run (TLG_FRAME_OFF=jobs, or the old engine frame)
u64 PS4_SYSV_ABI AnimJobDone(Core::GuestHooks::MidContext* c) {
    AnimJobEnded(c->r12);
    return 0;
}
/// Call hook at the scheduler's group release (01e4bd50): from AnimationTick's end (return 0x1d0efa9) its job groups are released (debug for fix A)
u64 PS4_SYSV_ABI AnimGroupRelease(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a0, (void)a1, (void)a2, (void)a3, (void)a4, (void)a5;
    if (AnimQueryOrder::On() && ret - ImageBase() + 0x1000000 == 0x1d0efa9) {
        std::scoped_lock lock{AnimQueryOrder::mutex};
        AnimQueryOrder::released_generation = AnimQueryOrder::generation;
    }
    return 0;
}
/// Call hook at DelayPostPhysicsComputeGather's execute (01254880): it locks each listed extension (+0x8c = 1) until DelayPrepareTick unlocks it (debug trace)
u64 PS4_SYSV_ABI K2Gather(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a0, (void)a1, (void)a2, (void)a3, (void)a4, (void)a5, (void)ret;
    if (K2Census::On()) {
        K2Census::Trace("Gather start (locks extensions)");
        Guarded([&]() -> u64 {
            static std::atomic<u64> n{0};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k % 600 != 300 && k % 600 != 0) {
                return 0;
            }
            const u64 slot19 = Rd<u64>(Rd<u64>(ImageBase() + 0x6832568 - 0x1000000, 0), 0x98);
            if (!IsHeapPointer(slot19)) {
                return 0;
            }
            const u32 count = Rd<u32>(slot19, 0x60), unlock_count = Rd<u32>(slot19, 0x108);
            const u64 trico = K2Census::trico_ext.load(std::memory_order_relaxed);
            std::string list;
            bool has = false;
            for (u32 i = 0; i < count && i < 64; ++i) {
                const u64 e = Rd<u64>(Rd<u64>(slot19, 0x58), i * 8);
                has |= e == trico;
                list += fmt::format(" {:#x}", e);
            }
            bool has_unlock = false;
            for (u32 i = 0; i < unlock_count && i < 256; ++i) {
                has_unlock |= Rd<u64>(Rd<u64>(slot19, 0x100), i * 8) == trico;
            }
            TLG_LOG(CP, Warn, "K2 census: Gather #{}: flags +0x134 {:#x}, lock list {} (Trico {:#x} in it: {}), unlock list {} (Trico in it: {}):{}", k, Rd<u32>(slot19, 0x134), count, trico,
                    has, unlock_count, has_unlock, list);
            return 0;
        });
    }
    return 0;
}
/// Mid hook at the entry of DelayPostPhysicsComputeFrame's execute (01255570): wait for the next AnimationTick's query producers (fix A)
u64 PS4_SYSV_ABI AnimQueryRecording(Core::GuestHooks::MidContext* c) {
    (void)c;
    if (K2Census::On()) {
        K2Census::Trace("Frame start");
    }
    if (AnimQueryOrder::On()) {
        AnimQueryOrder::BeforeRecording();
    }
    return 0;
}

u64 PS4_SYSV_ABI K2TaskObject(Core::GuestHooks::MidContext* c) {
    if (LockList::On() && IsHeapPointer(c->rdi) && Rd<u64>(c->rdi, 0) - ImageBase() + 0x1000000 == 0x26d54b8) {
        LockList::t_ext = c->rdi;
    }
    if (AnimQueryOrder::On() && IsHeapPointer(c->rdi) && Rd<u64>(c->rdi, 0) - ImageBase() + 0x1000000 == 0x26d54b8) {
        AnimQueryOrder::ExtJobStarted(c->rdi); // a character animation extension's AnimationTick job (slot 9) starts on this thread
    }
    if (K2Census::On() && IsHeapPointer(c->rdi) && Rd<u64>(c->rdi, 0) - ImageBase() + 0x1000000 == 0x26d54b8) {
        K2Census::t_job_ext = c->rdi;
        if (c->rdi == K2Census::trico_ext.load(std::memory_order_relaxed)) {
            K2Census::Trace("Trico's AnimationTick job start (lock word)", Rd<u32>(c->rdi, 0x8c));
        }
    }
    if (!K2Census::On()) {
        return 0;
    }
    static std::atomic<u32> logged{0};
    static std::atomic<u64> last{0};
    if (c->rdi != last.exchange(c->rdi) && logged.fetch_add(1) < 8) {
        std::string words;
        const u64 scheduler = Rd<u64>(ImageBase() + 0x69f2b40 - 0x1000000, 0);
        if (IsHeapPointer(scheduler)) {
            const u64 vt = Rd<u64>(scheduler, 0);
            words += fmt::format(" scheduler {:#x} vtable {:#x} +0x70 -> {:#x}", scheduler, vt - ImageBase() + 0x1000000, Rd<u64>(vt, 0x70) - ImageBase() + 0x1000000);
        }
        for (u32 o = 8; o < 0x60 && IsHeapPointer(c->rdi); o += 8) {
            words += fmt::format(" +{:#x}={:#x}", o, Rd<u64>(c->rdi, o));
        }
        const std::pair<const char*, u64> regs[] = {{"rbx", c->rbx}, {"r12", c->r12}, {"r13", c->r13}, {"r14", c->r14}, {"r15", c->r15}};
        for (const auto& [rn, rv] : regs) {
            if (IsHeapPointer(rv) && (rv & 7) == 0) {
                const u64 fn = Rd<u64>(rv, 8);
                if (fn >= ImageBase() && fn < ImageBase() + 0x4000000) {
                    words += fmt::format(" | {} job? parent {:#x} callback {:#x} [6] {:#x}", rn, Rd<u64>(rv, 0), fn - ImageBase() + 0x1000000, Rd<u64>(rv, 0x30));
                }
            }
        }
        TLG_LOG(CP, Warn, "K2 census: 015a0160 runs on object {:#x} (vtable {:#x}), caller args rsi {:#x} rdx {:#x};{}", c->rdi,
                IsHeapPointer(c->rdi) ? Rd<u64>(c->rdi, 0) - ImageBase() + 0x1000000 : 0, c->rsi, c->rdx, words);
    }
    return 0;
}

/// Mid hook at the entry of RenderDev::WaitRender (01c4efb0, device vtable 026e6e68 + 0x48: waits once on s_condWaitRender while the render thread's busy flag
/// DAT_0689eed5 is set, i.e. until ps4render has finished recording the frame it took). Debug census (TLG_VKB_WAITRENDER_CENSUS=1, issue 1 / fix A cost):
/// the call chain (return address, then the rbp chain) of every call, counted per chain, with how many calls found the render busy (those block).
u64 PS4_SYSV_ABI WaitRenderChain(Core::GuestHooks::MidContext* c) {
    // Default since 2026-11-27: worker index 1 of Engine_WorkerThreadMain (01e4c420, its only caller) waits for ps4render before every job, a PS4 core share
    // (ps4render pinned to core 0, workers 0-3 share cores 0-3); no data is guarded. The wait returns at once (continues at the lone `ret` at 01c4efa0). TLG_LEGACY_WORKER_WAITRENDER=1: the engine's wait.
    static const bool skip = [] { const char* e = std::getenv("TLG_LEGACY_WORKER_WAITRENDER"); return e == nullptr || e[0] != '1'; }();
    if (skip) {
        return ImageBase() + 0x1c4efa0 - 0x1000000;
    }
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_WAITRENDER_CENSUS"); return e != nullptr && e[0] == '1'; }();
    if (!on) {
        return 0;
    }
    Guarded([&]() -> u64 {
        const u64 base = ImageBase();
        const auto ghidra = [&](u64 a) { return a >= base && a < base + 0x4000000 ? a - base + 0x1000000 : a; };
        std::string chain = fmt::format("{:#x}", ghidra(Rd<u64>(c->rsp, 0)));
        u64 rbp = c->rbp;
        for (u32 i = 0; i < 10 && rbp >= c->rsp && rbp < c->rsp + (4ull << 20) && (rbp & 7) == 0; ++i) {
            const u64 ra = Rd<u64>(rbp, 8);
            if (ra < base || ra > base + 0x4000000) {
                break;
            }
            chain += fmt::format(" < {:#x}", ghidra(ra));
            rbp = Rd<u64>(rbp, 0);
        }
        const bool busy = Rd<u8>(base + 0x689eed5 - 0x1000000, 0) != 0;
        static std::mutex m;
        static std::map<std::string, std::pair<u64, u64>> seen; // chain -> (calls, calls that found the render busy)
        static u64 calls = 0;
        std::scoped_lock lock{m};
        auto& s = seen[chain + fmt::format(" (thread {})", GetCurrentThreadId())];
        ++s.first;
        s.second += busy ? 1 : 0;
        if (++calls % 50000 == 0) {
            std::string out;
            for (const auto& [k, v] : seen) {
                out += fmt::format("\n   [{} calls, {} busy] {}", v.first, v.second, k);
            }
            TLG_LOG(CP, Warn, "wait render census: {} calls{}", calls, out);
        }
        return 0;
    });
    return 0;
}

/// Mid hook at the entry of the task manager's enqueue (01e4ac30, vtable 026ebcc0 + 0x70): who enqueues a CharacterAnimationExt job (debug, K2 census)
u64 PS4_SYSV_ABI K2Enqueue(Core::GuestHooks::MidContext* c) {
    if (TaskReady::On() && IsHeapPointer(c->rsi)) {
        Guarded([&]() -> u64 {
            const u64 base = ImageBase();
            const auto ghidra = [&](u64 a) { return a >= base && a < base + 0x4000000 ? a - base + 0x1000000 : 0; };
            // the enqueued object is a job (+ 8 its callback): it runs AnimationTick when one of its words points at the AnimationTick task object
            const u64 vt = ghidra(Rd<u64>(c->rsi, 8));
            bool tick = false;
            for (u64 o = 0x10; o <= 0x80 && !tick; o += 8) {
                const u64 p = Rd<u64>(c->rsi, o);
                tick = IsHeapPointer(p) && (p & 7) == 0 && ghidra(Rd<u64>(p, 0)) == TaskReady::AnimationTickVtable;
            }
            std::string chain;
            if (tick) {
                const u64 now = Core::FrameTimeline::Now();
                TaskReady::last_enqueue_ns.store(now, std::memory_order_relaxed);
                Core::FrameTimeline::Record(Core::FrameTimeline::GuestSpan, 900ull << 48, now, now); // "AnimationTick enqueued" on this thread
                chain = fmt::format("{:#x}", ghidra(Rd<u64>(c->rsp, 0)));
                u64 rbp = c->rbp;
                for (u32 i = 0; i < 10 && rbp >= c->rsp && rbp < c->rsp + (4ull << 20) && (rbp & 7) == 0; ++i) {
                    const u64 ra = Rd<u64>(rbp, 8);
                    if (ra < base || ra > base + 0x4000000) {
                        break;
                    }
                    chain += fmt::format(" < {:#x}", ghidra(ra));
                    rbp = Rd<u64>(rbp, 0);
                }
            }
            std::scoped_lock lock{TaskReady::mutex};
            static u64 total = 0;
            if (++total <= 200000) {
                ++TaskReady::by_vtable[vt];
                if (total == 200000) {
                    std::vector<std::pair<u64, u64>> v(TaskReady::by_vtable.begin(), TaskReady::by_vtable.end());
                    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
                    std::string out;
                    for (size_t i = 0; i < v.size() && i < 25; ++i) {
                        out += fmt::format(" [callback {:#x} x{}]", v[i].first, v[i].second);
                    }
                    TLG_LOG(CP, Warn, "task ready census: the first 200000 enqueues by job callback ({} kinds):{}", v.size(), out);
                }
            }
            if (tick) {
                ++TaskReady::enqueues;
                ++TaskReady::chains[chain + fmt::format(" (thread {})", GetCurrentThreadId())];
            }
            return 0;
        });
    }
    if (!K2Census::On() || !IsHeapPointer(c->rsi) || Rd<u64>(c->rsi, 0) - ImageBase() + 0x1000000 != 0x26d54b8) {
        return 0;
    }
    Guarded([&]() -> u64 {
        const u64 base = ImageBase();
        std::string chain = fmt::format("{:#x}", Rd<u64>(c->rsp, 0) - base + 0x1000000);
        u64 rbp = c->rbp;
        for (u32 i = 0; i < 10 && rbp >= c->rsp && rbp < c->rsp + (4ull << 20) && (rbp & 7) == 0; ++i) {
            const u64 ra = Rd<u64>(rbp, 8);
            if (ra < base || ra > base + 0x4000000) {
                break;
            }
            chain += fmt::format(" < {:#x}", ra - base + 0x1000000);
            rbp = Rd<u64>(rbp, 0);
        }
        static std::mutex m;
        static std::map<std::string, u64> seen;
        std::scoped_lock lock{m};
        if (seen[chain]++ % 1000 == 0) {
            TLG_LOG(CP, Warn, "K2 census: CharacterAnimationExt {:#x} enqueued by {} (x{})", c->rsi, chain, seen[chain]);
        }
        return 0;
    });
    return 0;
}

/// Call hook at AnimationTick's execute (01d0ded0): marks its start for the K2 census (debug)
u64 PS4_SYSV_ABI K2AnimationTick(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a0, (void)a1, (void)a2, (void)a3, (void)a4, (void)a5, (void)ret;
    if (TaskReady::On()) {
        const u64 start = Core::FrameTimeline::Now();
        const u64 enq = TaskReady::last_enqueue_ns.load(std::memory_order_relaxed);
        const u64 wait = TaskReady::wait_start_ns.load(std::memory_order_relaxed);
        std::scoped_lock lock{TaskReady::mutex};
        ++TaskReady::starts;
        if (enq != 0 && start >= enq) {
            TaskReady::sum_enqueue_to_start += start - enq;
        }
        if (wait != 0 && start >= wait) {
            ++TaskReady::starts_in_wait;
            TaskReady::sum_wait_to_start += start - wait;
            if (enq >= wait) {
                TaskReady::sum_wait_to_enqueue += enq - wait;
            } else {
                ++TaskReady::enqueued_before_wait;
            }
        }
        if (TaskReady::starts % 600 == 0) {
            const double n = static_cast<double>(TaskReady::starts), w = std::max<double>(1.0, static_cast<double>(TaskReady::starts_in_wait));
            std::string top;
            std::vector<std::pair<std::string, u64>> v(TaskReady::chains.begin(), TaskReady::chains.end());
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < v.size() && i < 6; ++i) {
                top += fmt::format("\n   [{}] {}", v[i].second, v[i].first);
            }
            TLG_LOG(CP, Warn,
                    "task ready census: {} AnimationTick starts, {} enqueues; mean enqueue -> start {:.0f} us; during fix A's wait ({} starts): wait start -> start {:.0f} us = "
                    "wait start -> enqueue {:.0f} us (enqueued before the wait began: {}) + the rest; enqueue chains:{}",
                    TaskReady::starts, TaskReady::enqueues, TaskReady::sum_enqueue_to_start / n / 1000.0, TaskReady::starts_in_wait,
                    TaskReady::sum_wait_to_start / w / 1000.0, TaskReady::sum_wait_to_enqueue / w / 1000.0, TaskReady::enqueued_before_wait, top);
        }
    }
    if (AnimQueryOrder::On()) {
        AnimQueryOrder::AnimationTickStarted();
    }
    if (K2Census::On()) {
        K2Census::last_event.store(1, std::memory_order_relaxed);
        K2Census::Trace("AnimationTick start");
    }
    return 0;
}

u64 PS4_SYSV_ABI K2RegisterB(u64 table_base, u64 group, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a2, (void)a3, (void)a4, (void)a5;
    if (LockList::On()) {
        Guarded([&]() -> u64 { LockList::Registered(); return 0; });
    }
    if (AnimQueryOrder::On()) {
        AnimQueryOrder::QueryRegistered();
    }
    if (K2Census::On()) {
        Guarded([&]() -> u64 { K2Census::Registered('B', table_base, group, ret); return 0; });
    }
    return 0;
}
/// Open item Q1 (LG1 sentinels, open-items.md): SetPredication 0247e4a0 / BeginPredication 02481610 / EndPredication 024816b0 are not followed: a predicated draw
/// or dispatch always runs. Any call is logged with its caller and the scene (user/log/open_items_hits.txt).
u64 PS4_SYSV_ABI OpenItemPredication(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a2, (void)a3, (void)a4, (void)a5;
    Guarded([&]() -> u64 {
        Core::RareEvents::OpenItem("Q1", fmt::format("predication call from {:#x} (args {:#x} {:#x}): predicated draws are always drawn", ret - ImageBase() + 0x1000000, a0, a1));
        return 0;
    });
    return 0;
}
/// Open item N94b: at Fur_MapReadGpuResults (01e64c90, rdi = the fur object): the fur code writes its results with plain stores into two buffers' memory, the
/// object's + 0x470 / + 0x480 (Fur_ApplyGpuResults 015b0f70) and [+ 0x38] + 0x2c0 / + 0x2c8 (this function's memcpy). If we draw one of them from our own device
/// copy, those writes never reach the GPU (stale fur). Logged per buffer once it is seen with a device copy.
u64 PS4_SYSV_ABI OpenItemFurResults(u64 fur, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a1, (void)a2, (void)a3, (void)a4, (void)a5, (void)ret;
    if (!IsHeapPointer(fur)) {
        return 0;
    }
    Guarded([&]() -> u64 {
        const auto memory_of = [](u64 b) -> u64 {
            const bool own = Rd<u64>(b, 0x38) == 0 || Rd<u32>(b, 0x40) - 1u < 2u;
            const u64 cell = own ? b + 0x50 : Rd<u64>(Rd<u64>(b, 0x38), 0x20) + 0x30;
            return IsHeapPointer(cell) ? Rd<u64>(cell, 0) : 0;
        };
        const u64 owner = Rd<u64>(fur, 0x38);
        const std::array<std::pair<const char*, u64>, 4> buffers{{{"+0x470 (Fur_ApplyGpuResults)", Rd<u64>(fur, 0x470)},
                                                                  {"+0x480 (Fur_ApplyGpuResults)", Rd<u64>(fur, 0x480)},
                                                                  {"[+0x38]+0x2c0 (Fur_MapReadGpuResults)", IsHeapPointer(owner) ? Rd<u64>(owner, 0x2c0) : 0},
                                                                  {"[+0x38]+0x2c8 (Fur_MapReadGpuResults)", IsHeapPointer(owner) ? Rd<u64>(owner, 0x2c8) : 0}}};
        static std::mutex m;
        static std::set<u64> logged;
        for (const auto& [what, b] : buffers) {
            if (!IsHeapPointer(b)) {
                continue;
            }
            const u64 memory = memory_of(b);
            const u64 size = std::max<u64>(Rd<u32>(b, 0x58), 16);
            if (memory == 0 || !Core::Vkb::BufferHasDeviceCopy(memory, size)) {
                continue;
            }
            {
                std::scoped_lock lock{m};
                if (!logged.insert(b).second) {
                    continue;
                }
            }
            Core::RareEvents::OpenItem("N94b", fmt::format("fur object {:#x}: buffer {} {:#x} (memory {:#x}, {} bytes) is drawn from our device copy; the fur code's plain writes "
                                                           "into its memory do not reach the GPU",
                                                           fur, what, b, memory, size));
        }
        return 0;
    });
    return 0;
}
/// Table A (FrameData_AddReadbackGroupA 01ce5a10, base = frame data + 0x31e30 like B and C): census only (debug, TLG_K2_CENSUS=1), no lock-list learning
/// (static race pass 2026-11-28, suspect 1: table A was never counted)
u64 PS4_SYSV_ABI K2RegisterA(u64 table_base, u64 group, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a2, (void)a3, (void)a4, (void)a5;
    if (K2Census::On()) {
        Guarded([&]() -> u64 { K2Census::Registered('A', table_base, group, ret); return 0; });
    }
    return 0;
}
u64 PS4_SYSV_ABI K2RegisterC(u64 table_base, u64 group, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a2, (void)a3, (void)a4, (void)a5;
    if (LockList::On()) {
        Guarded([&]() -> u64 { LockList::Registered(); return 0; });
    }
    if (AnimQueryOrder::On()) {
        AnimQueryOrder::QueryRegistered();
    }
    if (K2Census::On()) {
        // table C is at + 0x31e48: its base passed here is frame data + 0x31e30 like B's (FrameData_AddReadbackGroupC takes the same block); checked by the path
        Guarded([&]() -> u64 { K2Census::Registered('C', table_base, group, ret); return 0; });
    }
    return 0;
}
u64 PS4_SYSV_ABI K2FrameReset(u64 frame, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a1, (void)a2, (void)a3, (void)a4, (void)a5;
    if (AnimQueryOrder::On() && ret - ImageBase() + 0x1000000 == 0x1253293) {
        AnimQueryOrder::QueryReset(); // the world step (DelayPostPhysicsComputeGather) resets the query frame data
    }
    if (QueryCarry::On() && ret - ImageBase() + 0x1000000 == 0x1253293) {
        Guarded([&]() -> u64 { QueryCarry::BeforeReset(frame); return 0; });
    }
    if (K2Census::On()) {
        Guarded([&]() -> u64 { K2Census::Reset(frame, ret); return 0; });
    }
    return 0;
}

u64 PS4_SYSV_ABI RecordingWrites(u64 device, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)a1, (void)a2, (void)a3, (void)a4, (void)a5, (void)ret, (void)caller_rsp;
    if (K2Census::On()) {
        Guarded([&]() -> u64 { K2Census::Began(a1, a2 & 0xff, ret); return 0; });
    }
    if (Core::Vkb::On() && Core::Vkb::Aa::FgInputsWanted() && IsHeapPointer(a1)) { // F2b: frame generation takes the cut without an AA too
        // api-contract.md K4: the engine's camera cut for the frame this BeginRecording starts. FrameData + 0x31ea8 is 1 when Scene_CullViews saw a cut request
        // (render manager + 0xf80) **or a zero game step** (+ 0x31eac, the step, is 0.0 then), 2 when RenderFrame re-made the targets. RenderScene clears its history
        // on any of them; above 30 fps zero-step frames come in normal play (about 1 in 10, run k4_spears2), where the image does not move: our AA resets only on a cut
        // request (flag with a non-zero step) or new targets (2)
        const u32 cut_flag = Rd<u32>(a1, 0x31ea8);
        Core::Vkb::Aa::NoteFrameCut(cut_flag == 2 || (cut_flag == 1 && Rd<float>(a1, 0x31eac) != 0.0f));
    }
    if ((a2 & 0xff) != 0) {
        g_recordings_since_read.fetch_add(1, std::memory_order_relaxed); // K1 check: a BeginRecording that records (AabbReadCheck)
        if (IsHeapPointer(device) && IsHeapPointer(a1)) {
            g_aabb_count_buffer.store(Rd<u64>(device, 0x27a8), std::memory_order_relaxed);
            g_rec_frame.store(a1, std::memory_order_relaxed);
            const GroupTableLock lock(a1); // BeginRecording takes this lock itself after its entry (our hook point)
            if (QueryCarry::On()) {
                QueryCarry::AtRecording(a1);
            }
            g_rec_groups.store(Rd<u32>(a1, 0x31e68), std::memory_order_relaxed);
            g_rec_groups_at_dispatch.store(Rd<u32>(a1, 0x31e68), std::memory_order_relaxed);
            g_rec_active.store(ActiveGroups(a1), std::memory_order_relaxed);
        }
    }
    if (Core::Vkb::On() && Core::Vkb::ContractCensusOn()) { // api-contract.md Y6 (debug): BeginRecording returns at once when its third argument is 0
        Core::Vkb::ContractNote(fmt::format("Y6 BeginRecording called, record flag {}, frameData+0x31e50 {}", a2 & 0xff, IsHeapPointer(a1) ? Rd<u32>(a1, 0x31e50) : 0xffffffffu));
    }
    if (!IsHeapPointer(device)) {
        return 0;
    }
    NativeDevice::DrainDeferredFrees(); // the frees the engine asked for some frames ago (was reached through the writer announcements' frame start until 2026-11-20)
    InstallUnmapSlot();
    // TLG_RECORDING_RING=1 (memory-ownership-plan writer table): the two buffers BeginRecording fills by plain stores (+0x2830 through AsyncMap, which returns the V# address,
    // and +0x26e0) are one buffer each; the async dispatches of the frame read them through their views. Rename for the call: the memory pointer, the buffer's V# and the
    // V# of every view of it point at a fresh frame-ring block, the original runs, then the memory pointer is put back (the V#s keep the block until the next frame).
    static const bool ring_on = [] { const char* e = std::getenv("TLG_RECORDING_RING"); return e == nullptr || e[0] != '0'; }(); // LEGACY(recording_ring): default on since 2026-11-11 (review notes A3), =0 old path
    static const u64 original = Core::GuestHooks::OriginalEntry("RecordingWrites");
    if (!ring_on || original == 0) {
        return 0;
    }
    struct Renamed {
        u64 buffer, memory;
    };
    std::array<Renamed, 2> renamed{};
    static std::atomic<u64> calls{0}, buffers_renamed{0}, views_renamed{0}, views_skipped{0}, declined{0}, alloc_failed{0};
    Guarded([&]() -> u64 {
        const VAddr base = ImageBase();
        const u64 holder = Rd<u64>(base + 0x6b03558 - 0x1000000, 0);
        const u64 allocator = holder != 0 ? Rd<u64>(holder, 0x10238) : 0;
        if (allocator == 0) {
            declined.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        static const u64 alloc_original = Core::GuestHooks::OriginalEntry("AllocFrameGarlic");
        const u64 alloc_entry = alloc_original != 0 ? alloc_original : base + 0x2476350 - 0x1000000;
        u32 k = 0;
        for (const u64 field : {u64{0x2830}, u64{0x26e0}}) {
            const u64 buffer = Rd<u64>(device, field);
            if (!IsHeapPointer(buffer) || Rd<u32>(buffer, 0x124) != 1) {
                declined.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 memory = Rd<u64>(buffer, 0x30);
            const u32 width = Rd<u32>(buffer, 0x180);
            if (memory == 0 || width == 0 || width > (1u << 22)) {
                declined.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 block = LockedFrameAlloc(alloc_entry, allocator, width, 0x100);
            if (block == 0) {
                alloc_failed.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            static std::mutex offsets_mutex;
            static std::map<std::pair<u64, u64>, u64> offsets; // (object, V# word) -> the V#'s offset into the buffer, learned while it still points into the buffer's own memory
            const auto point = [&](u64 object, u64 word0) {
                // a V# at object + word0: keep its offset into the buffer, move its base onto the block. The V# keeps the previous frame's block until here, so the offset is remembered.
                const u64 address = static_cast<u64>(Rd<u32>(object, word0)) | (static_cast<u64>(Rd<u32>(object, word0 + 4) & 0xfffu) << 32);
                u64 offset = 0;
                {
                    std::scoped_lock lock{offsets_mutex};
                    const auto it = offsets.find({object, word0});
                    if (it != offsets.end()) {
                        offset = it->second;
                    } else if (address >= memory && address < memory + width) {
                        offset = address - memory;
                        offsets.emplace(std::make_pair(object, word0), offset);
                    } else {
                        return false;
                    }
                }
                const u64 moved = block + offset;
                Wr<u32>(object, word0, static_cast<u32>(moved));
                Wr<u32>(object, word0 + 4, (Rd<u32>(object, word0 + 4) & ~0xfffu) | (static_cast<u32>(moved >> 32) & 0xfffu));
                return true;
            };
            static std::mutex views_mutex;
            static std::unordered_map<u64, std::pair<std::vector<u64>, std::vector<u64>>> views_of; // buffer -> (SRVs, UAVs), found once
            std::pair<std::vector<u64>, std::vector<u64>> views;
            {
                std::scoped_lock lock{views_mutex};
                auto& cached = views_of[buffer];
                if (cached.first.empty() && cached.second.empty()) {
                    NativeDevice::ViewsOf(buffer, cached.first, cached.second);
                }
                views = cached;
            }
            point(buffer, 0x60);
            for (const u64 view : views.first) {
                (point(view, 0x78) ? views_renamed : views_skipped).fetch_add(1, std::memory_order_relaxed);
            }
            for (const u64 view : views.second) {
                (point(view, 0x74) ? views_renamed : views_skipped).fetch_add(1, std::memory_order_relaxed);
            }
            Wr<u64>(buffer, 0x30, block);
            renamed[k++] = {buffer, memory};
            buffers_renamed.fetch_add(1, std::memory_order_relaxed);
        }
        return 0;
    });
    reinterpret_cast<GuestFunction6>(original)(device, a1, a2, a3, a4, a5);
    Guarded([&]() -> u64 {
        for (const Renamed& r : renamed) {
            if (r.buffer != 0) {
                Wr<u64>(r.buffer, 0x30, r.memory);
            }
        }
        return 0;
    });
    const u64 n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 255) == 1) {
        Core::DebugServer::Publish("recording_ring", {{"calls", n}, {"buffers_renamed", buffers_renamed.load()}, {"views_renamed", views_renamed.load()},
                                                      {"views_outside_the_buffer", views_skipped.load()}, {"declined", declined.load()}, {"ring_allocation_failed", alloc_failed.load()}});
    }
    return 0x8000000000000000ull;
}

/// N5c: `JsDeviceContext::Unmap(context, resource, subresource)` is an empty function in the engine (one `ret`, `0x2480f80`) that cannot be displaced by a hook. Its slot
/// in the device context's table (`0x26fe200`) is replaced by this function (installed once, when the first Map is seen, after the image is relocated): it tells the
/// update audit that the writes into the memory the thread's Map of this resource handed out are finished.

u64 PS4_SYSV_ABI UnmapSlot(u64 ctx, u64 resource, u64 subresource) {
    (void)ctx, (void)subresource;
    if (t_tex_map.pointer != 0 && t_tex_map.resource == resource) {
        TakePendingTextureMap(); // issue 259: the CPU is done with the texture Map's block
    }
    if (t_dyn_map.resource != 0 && t_dyn_map.resource == resource) {
        Core::Vkb::DynamicCheck(t_dyn_map.memory, t_dyn_map.bytes, true);
        Core::Vkb::DynamicUnmapped(t_dyn_map.memory, t_dyn_map.bytes); // R3b: the in-place Map's writes into our device buffer
        t_dyn_map = {};
        ::tlg_ptrtrace_pending_caller = 0;
    }
    return 0;
}

void InstallUnmapSlot() {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) {
        return;
    }
    const VAddr base = ImageBase();
    if (base == 0) {
        done.store(false);
        return;
    }
    auto* slot = reinterpret_cast<u64*>(base + 0x26fe200 - 0x1000000);
    if (*slot != base + 0x2480f80 - 0x1000000) {
        TLG_LOG(CP, Error, "native updates: the Unmap slot holds {:#x}, expected {:#x}: not installed", *slot, base + 0x2480f80 - 0x1000000);
        return;
    }
#ifdef _WIN32
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(u64), PAGE_READWRITE, &old_protect)) { // the table is read only after relocation
        TLG_LOG(CP, Error, "native updates: cannot make the Unmap slot writable");
        return;
    }
    *slot = reinterpret_cast<u64>(&UnmapSlot);
    VirtualProtect(slot, sizeof(u64), old_protect, &old_protect);
#else
    if (!WriteProtectedSlot(slot, reinterpret_cast<u64>(&UnmapSlot))) { // the table is read only after relocation
        TLG_LOG(CP, Error, "native updates: cannot make the Unmap slot writable");
        return;
    }
#endif
    LOG_INFO(Core, "native updates: the Unmap slot of the device context is replaced");
}

u64 PS4_SYSV_ABI TagMap(u64 ctx, u64 resource, u64 subresource, u64 type, u64 a4, u64 size, u64 ret, u64 caller_rsp) {
    static const bool map_census = [] { const char* e = std::getenv("TLG_VKB_MAP_CENSUS"); return e != nullptr && e[0] == '1'; }();
    if (MapCopyLateCheck()) [[unlikely]] {
        t_map_caller = ret - ImageBase() + 0x1000000;
    }
    if (type == 1 && Core::Vkb::On() && Core::Vkb::R3dTraceSize() != 0 && ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, 0x124) == 1) {
        Core::Vkb::R3dTraceMapRead(Rd<u64>(resource, 0x30), Rd<u32>(resource, 0x180), ret - ImageBase() + 0x1000000); // debug R3d trace
    }
    if (Core::Vkb::On() && Core::Vkb::ContractCensusOn() && ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0) {
        // pointer trace (debug, 2026-11-19): every Map call site by kind, usage and type, so each caller's use of the pointer can be read (does it escape the Unmap?)
        const u32 kind = Rd<u32>(resource, 0x124);
        Core::Vkb::ContractNote(fmt::format("P Map caller {:#x} kind {} usage {} type {}", ret - ImageBase() + 0x1000000, kind,
                                            Core::NativeResources::ResourceUsage(resource), type));
    }
    if (Core::Vkb::On() && Core::Vkb::ContractCensusOn() && type == 1 && ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0) {
        // tier-2 gap pass (debug): a Map(READ) whose data the GPU wrote only into our Vulkan object (not into the engine memory the CPU reads): a texture that is not
        // a staging one (Map READ of a texture hands out its memory, line pass 0247f990), or a buffer that lives in our device memory (UAV / dynamic)
        const u32 kind = Rd<u32>(resource, 0x124);
        const u64 caller = ret - ImageBase() + 0x1000000;
        if (kind >= 2 && kind <= 4 && TextureUsage(resource) != 3) {
            Core::Vkb::ContractNote(fmt::format("T2 Map READ of a non-staging texture (kind {}, usage {}, caller {:#x})", kind, TextureUsage(resource), caller));
        } else if (kind == 1 && Core::Vkb::BufferOnDevice(Rd<u64>(resource, 0x30), Rd<u32>(resource, 0x180))) {
            Core::Vkb::ContractNote(fmt::format("T2 Map READ of a buffer in our device memory (caller {:#x})", caller));
        } else if (kind == 1) {
            Core::Vkb::ContractNote(fmt::format("T2 Map READ of a buffer in engine memory (caller {:#x})", caller));
        }
    }
    if ((map_census || Core::Vkb::DynamicDeviceOn()) && Core::Vkb::On() && ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, 0x124) == 1) {
        InstallUnmapSlot(); // R3b: the Unmap is where an in-place Map's writes are finished
        if (t_dyn_map.resource != 0) {
            if (Core::Vkb::ContractCensusOn()) { // pointer trace (debug): an in-place Map that never reached an Unmap (a devirtualized caller: the engine's Unmap is empty)
                Core::Vkb::ContractNote(fmt::format("P in-place Map taken at the next Map, no Unmap (caller {:#x})", t_dyn_map.caller));
            }
            Core::Vkb::DynamicUnmapped(t_dyn_map.memory, t_dyn_map.bytes); // the Map before had no Unmap on this thread: its writes are taken now
            t_dyn_map = {};
            ::tlg_ptrtrace_pending_caller = 0;
        }
        // R3b census: the engine's Map runs here; the pointer it hands out is the buffer's own memory (in place) or another block (the frame ring)
        static const u64 original_map = Core::GuestHooks::OriginalEntry("Map");
        const u64 out_map = Rd<u64>(caller_rsp, 0);
        if (original_map != 0 && out_map != 0 && (out_map & 7) == 0) {
            if (Rd<u32>(resource, 0x184) == 2) {
                Core::Vkb::DynamicCheck(Rd<u64>(resource, 0x30), Rd<u32>(resource, 0x180), false); // R3b check: written since its last Unmap?
            }
            const u64 result = reinterpret_cast<GuestMap7>(original_map)(ctx, resource, subresource, type, a4, size, out_map);
            const u64 pointer = Rd<u64>(out_map, 0), memory = Rd<u64>(resource, 0x30), bytes = Rd<u32>(resource, 0x180);
            if (Core::Picks::On(Core::Picks::Check) && ret - ImageBase() + 0x1000000 == 0x1c4594d) [[unlikely]] {
                Core::Picks::NoteUpload(resource, Rd<u64>(out_map, 0), size & 0xffffffff);
            }
            const bool in_place = pointer >= memory && pointer < memory + std::max<u64>(bytes, 1);
            Core::Vkb::NoteBufferMap(Rd<u32>(resource, 0x184), static_cast<u32>(type), in_place, bytes);
            if (in_place && type != 1 && Core::Vkb::DynamicDeviceOn() && Rd<u32>(resource, 0x184) == 2) {
                t_dyn_map = {resource, memory, bytes, ret - ImageBase() + 0x1000000};
                if (Core::Vkb::ContractCensusOn()) {
                    Core::Vkb::ContractNote(fmt::format("P in-place Map (caller {:#x})", ret - ImageBase() + 0x1000000));
                    ::tlg_ptrtrace_pending_caller = ret - ImageBase() + 0x1000000;
                }
            }
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    // F2.2 (TLG_F2_STORE=1): which Maps are announced: by resource kind, map type and the path taken (0 buffer, announced at Unmap; 1 texture, native upload record; 2 texture, record refused;
    // 3 not handled here: the guest function runs and nothing is announced)
    // note 42, debug only (TLG_STAGING_LOG=1, old renderer): the values the CPU reads from the 16x16 R32F staging texture, as a reference for the backend's readback
    static const bool staging_log = [] { const char* e = std::getenv("TLG_STAGING_LOG"); return e != nullptr && e[0] == '1'; }();
    if (staging_log && !Core::Vkb::On() && ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, 0x124) >= 2 && Rd<u32>(resource, 0x124) <= 4 && type == 1 &&
        Rd<u32>(resource, 0x19c) == 3) {
        static const u64 original_map = Core::GuestHooks::OriginalEntry("Map");
        const u64 out_map = Rd<u64>(caller_rsp, 0);
        if (original_map != 0 && out_map != 0 && (out_map & 7) == 0) {
            const u64 result = reinterpret_cast<GuestMap7>(original_map)(ctx, resource, subresource, type, a4, size, out_map);
            static std::mutex m;
            static std::map<u64, u32> seen; // by width, height and format
            const u32 w = Rd<u32>(resource, 0x180), h = Rd<u32>(resource, 0x184), format = Rd<u32>(resource, 0x190);
            u32 k = 0;
            {
                std::scoped_lock lock{m};
                k = seen[u64{w} << 40 | u64{h} << 20 | format]++;
            }
            const u64 pointer = Rd<u64>(out_map, 0);
            const u32 row_pitch = Rd<u32>(out_map, 8);
            if (pointer != 0 && k % 200 == 0 && k < 2000 && w <= 512 && h <= 512) { // as 32-bit floats (the readers' formats are 4 bytes a texel)
                float lo = 1e30f, hi = -1e30f, sum = 0;
                u32 zeros = 0;
                for (u32 y = 0; y < h; ++y) {
                    for (u32 x = 0; x < w; ++x) {
                        const float f = Rd<float>(pointer, u64{y} * row_pitch + x * 4);
                        lo = std::min(lo, f), hi = std::max(hi, f), sum += f, zeros += f == 0.0f ? 1 : 0;
                    }
                }
                LOG_WARNING(Render_Vulkan, "staging reference {}: {}x{} format {} pitch {} min {} max {} mean {} zeros {}", k, w, h, format, row_pitch, lo, hi, sum / float(w * h), zeros);
            }
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    if (Core::Vkb::On() && ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, 0x124) >= 2 && Rd<u32>(resource, 0x124) <= 4 && (type == 1 || type == 3) &&
        TextureUsage(resource) == 3) {
        // note 42: a staging texture mapped for reading (the CPU's auto-exposure reads a 16x16 R32F luminance texture this way every frame). The engine's Map runs and hands
        // out the texture's memory and row pitch; the result of our copy into it is written there before the caller reads it
        static const u64 original_map = Core::GuestHooks::OriginalEntry("Map");
        const u64 out_map = Rd<u64>(caller_rsp, 0);
        if (original_map != 0 && out_map != 0 && (out_map & 7) == 0) {
            const u64 result = reinterpret_cast<GuestMap7>(original_map)(ctx, resource, subresource, type, a4, size, out_map);
            const u64 pointer = Rd<u64>(out_map, 0);
            const u32 row_pitch = Rd<u32>(out_map, 8), depth_pitch = Rd<u32>(out_map, 0xc); // the engine's mapped subresource: pointer, row pitch, depth pitch
            if (pointer != 0) {
                Core::Vkb::StagingView view;
                if (type == 1 && Core::Picks::On(Core::Picks::DirectRead) && Core::Vkb::StagingRead(Rd<u64>(resource, 0x10), static_cast<u32>(subresource), nullptr, row_pitch, depth_pitch, &view)) {
                    const u64 data = reinterpret_cast<u64>(view.data); // (read only: the caller gets our copy itself; the texture's own memory keeps older bytes)
                    std::memcpy(reinterpret_cast<void*>(out_map), &data, 8);
                    Core::Picks::reads_direct.fetch_add(1, std::memory_order_relaxed);
                } else {
                    (void)Core::Vkb::StagingRead(Rd<u64>(resource, 0x10), static_cast<u32>(subresource), reinterpret_cast<u8*>(pointer), row_pitch, depth_pitch);
                    Core::Picks::reads_copied.fetch_add(1, std::memory_order_relaxed);
                }
                if (Core::Picks::On(Core::Picks::Check)) [[unlikely]] {
                    Core::Picks::NoteReader(ret - ImageBase() + 0x1000000, Rd<u32>(resource, 0x180), Rd<u32>(resource, 0x184), row_pitch, view.same_thread, view.same_layout, view.data != nullptr);
                }
            }
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    if (Core::Vkb::On() && Core::Vkb::TextureMapsOn() && ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, 0x124) >= 2 &&
        Rd<u32>(resource, 0x124) <= 4 && (type == 2 || type == 3 || type == 4)) {
        // issue 259: a Map of a texture for writing hands out a linear block (row and depth pitch from
        // the surface info) and records a GPU copy of that block into the texture in the game's command buffer (the old engine runs it; the new engine never does). The
        // game fills small dynamic textures this way every frame (the water height maps the wetness pass reads: without them every vertex under the water's rest
        // height turned wet). The engine's function runs; the block is copied into our image when the CPU is done with it (TakePendingTextureMap).
        static const u64 original_map = Core::GuestHooks::OriginalEntry("Map");
        const u64 out_map = Rd<u64>(caller_rsp, 0);
        if (original_map != 0 && out_map != 0 && (out_map & 7) == 0) {
            TakePendingTextureMap(); // an earlier texture Map of this thread is complete
            const u64 result = reinterpret_cast<GuestMap7>(original_map)(ctx, resource, subresource, type, a4, size, out_map);
            const u64 pointer = Rd<u64>(out_map, 0);
            if (static_cast<u32>(result) == 0 && pointer != 0) {
                t_tex_map = {resource, Rd<u64>(resource, 0x10), pointer, static_cast<u32>(subresource), Rd<u32>(out_map, 8), Rd<u32>(out_map, 0xc), Rd<u32>(resource, 0x180),
                             Rd<u32>(resource, 0x124) == 2 ? 1u : Rd<u32>(resource, 0x184)}; // (a 1D texture has no height)
            } else {
                Core::Vkb::NoteTextureMapNoPointer();
            }
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    if (ctx != 0 && IsHeapPointer(resource) && (resource & 7) == 0 && Rd<u32>(resource, 0x124) == 1) {
        // a Map of a buffer: the game's function runs here and its result is returned
        static const u64 original_map = Core::GuestHooks::OriginalEntry("Map");
        const u64 out_map = Rd<u64>(caller_rsp, 0);
        if (original_map != 0 && out_map != 0 && (out_map & 7) == 0) {
            // native-v3-writers (TLG_MAP_RING=1): the game's Map writes a buffer in place when the buffer was last used (stamp [resource + 0x2c]) three or more frames ago, else into frame ring memory with
            // a GPU ordered copy at the Unmap. Dynamic shader resource / vertex buffers that the draw and dispatch bind code never stamps (frame minus stamp 12 or more in 100 % of their Maps, callers
            // 0x1c4594d, 0x1c446f0, 0x1c55885 and more) are always written in place while the raster thread may still read them. Stamping a WRITE_DISCARD buffer as used now sends it down the ring path.
            static const bool map_ring = [] { const char* e = std::getenv("TLG_MAP_RING"); return e == nullptr || e[0] != '0'; }(); // LEGACY(map_ring): default on since 2026-11-11 (review notes A3), =0 old path
            if (map_ring && type == 4) {
                Wr<u32>(resource, 0x2c, Rd<u32>(ctx, 0x47ac));
            }
            const bool versions = Core::HookDiff::DiffShadow(); // note 164: odd while the Map runs, even again after it
            if (versions) {
                Core::HookDiff::BumpVersion(Rd<u64>(resource, 0x10));
            }
            const u64 result = reinterpret_cast<GuestMap7>(original_map)(ctx, resource, subresource, type, a4, size, out_map);
            if (versions) {
                Core::HookDiff::BumpVersion(Rd<u64>(resource, 0x10));
            }
            if (Core::Picks::On(Core::Picks::Check) && ret - ImageBase() + 0x1000000 == 0x1c4594d) [[unlikely]] {
                Core::Picks::NoteUpload(resource, Rd<u64>(out_map, 0), size & 0xffffffff);
            }
            Core::NativeDevice::NoteMapped(Rd<u64>(resource, 0x10), Rd<u64>(out_map, 0), Rd<u32>(out_map, 8), static_cast<u32>(type));
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    const s32 mode = Core::NativeConfig::MapNative;
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (mode == 0 || ctx == 0 || !valid(resource) || subresource != 0 || (type != 2 && type != 3 && type != 4) ||
        Rd<u32>(resource, 0x124) != 3) {
        return 0;
    }
    static const u64 original = Core::GuestHooks::OriginalEntry("Map");
    const u64 out = Rd<u64>(caller_rsp, 0);
    if (original == 0 || out == 0 || (out & 7) != 0) {
        return 0;
    }
    auto& live = Live();
    constexpr u32 TagDwords = 2 + VideoCore::NativeTagPayloadDwords - 1;
    // a tag in front of the function's packets: a placeholder record the game's packets stay valid for until the real one is known
    const u64 placeholder = TakeSeq();
    {
        auto& slot = Slot(placeholder);
        slot.seq.store(0, std::memory_order_release);
        slot.check_count = 0;
        slot.count = 0;
        slot.kind = 3;
        slot.caller = ret;
        slot.flags = SpecialPipeline;
        slot.seq.store(placeholder, std::memory_order_release);
    }
    u32 words[TagDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8);
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (3u << 8);
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &placeholder, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    const u64 writer = ctx + 0x47c0;
    if (!WriteDwords(ctx, words, TagDwords)) {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const u64 tag_address = Rd<u64>(writer, 0x10) - TagDwords * sizeof(u32);
    const u64 base_before = Rd<u64>(writer, 0x0);
    const u64 value = 0x8000000000000000ull | (reinterpret_cast<GuestMap7>(original)(ctx, resource, subresource, type, a4, size, out) & 0x7fffffffffffffffull);
    live.map_tried.fetch_add(1, std::memory_order_relaxed);
    const u64 span_begin = tag_address + TagDwords * sizeof(u32);
    const u64 span_end = Rd<u64>(writer, 0x10);
    const u64 scratch = Rd<u64>(out, 0);
    if (Rd<u64>(writer, 0x0) != base_before || span_end < span_begin + 2 * sizeof(u32) || span_end > Rd<u64>(writer, 0x8) ||
        scratch == 0 || scratch != Rd<u64>(resource, 0x170)) {
        live.map_refused.fetch_add(1, std::memory_order_relaxed);
        return value;
    }
    const u64 seq = Guarded([&] { return MakeMapUploadRecord(ctx, resource, scratch, ret); });
    if (seq == 0 || Slot(seq).flags != 0) {
        live.map_refused.fetch_add(1, std::memory_order_relaxed);
        return value;
    }
    const bool exec = mode >= 2 && ExecEligibleCompute(ctx, seq, ret);
    std::memcpy(&words[9], &seq, sizeof(u64));
    if (exec) {
        words[2] |= ExecFlag;
    }
    std::memcpy(reinterpret_cast<void*>(tag_address), words, sizeof(words));
    live.map_patched.fetch_add(1, std::memory_order_relaxed);
    if (exec) {
        u32 remaining = static_cast<u32>((span_end - span_begin) / sizeof(u32));
        u64 at = span_begin;
        while (remaining != 0) {
            u32 count = std::min<u32>(remaining, 0x4001);
            if (remaining - count == 1) {
                --count;
            }
            Wr<u32>(at, 0, 0xC0000000u | ((count - 2) << 16) | (0x10u << 8));
            at += count * sizeof(u32);
            remaining -= count;
        }
        live.map_exec.fetch_add(1, std::memory_order_relaxed);
        live.compute_exec.fetch_add(1, std::memory_order_relaxed);
        compute_drawn.fetch_add(1, std::memory_order_relaxed);
    }
    return value;
}

/// JsDeviceContext::ExCsDepthCopy(context, destination, source): the depth surface and its HTILE surface copied as raw
/// dwords with the device's copy shader, two dispatches (the buffer copy of CsCopyBufferDwords), with event and scratch
/// label fences in between. With execution: two copy records, the fields the function sets at its end, nothing else.
u64 PS4_SYSV_ABI TagExCsDepthCopy(u64 ctx, u64 destination, u64 source, u64 a3, u64 a4, u64 a5, u64 ret) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    if (ctx == 0 || !valid(destination) ||
        !valid(source) || destination == source || (Rd<u8>(ctx, 0x13009) & 1) != 0) {
        return 0;
    }
    if (Vkb::On()) [[unlikely]] {
        // V3c: our depth image copied (the console's raw copy of the depth and HTILE memory is not needed: our depth targets are images); the fields the function leaves
        Core::Vkb::WorkCensus::Note("depth_copy", ret); // D2 census (debug)
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work
        Core::Vkb::CopyTextureAll(Rd<u64>(destination, 0x10), Rd<u64>(source, 0x10));
        Wr<u64>(ctx, 0x20f8, 0);
        Wr<u64>(ctx, 0x2478, 0);
        Wr<u64>(ctx, 0x43f8, 0);
        Wr<u32>(ctx, 0x278, 0x8000);
        Wr<u32>(destination, 0x144, Rd<u32>(source, 0x144));
        Wr<u32>(destination, 0x158, Rd<u32>(source, 0x158));
        Wr<u8>(destination, 0x15c, Rd<u8>(source, 0x15c));
        Wr<u32>(destination, 0x178, Rd<u32>(source, 0x178));
        Wr<u32>(destination, 0x17c, Rd<u32>(source, 0x17c));
        return 1;
    }
    const std::array<u64, 2> surfaces{0x30, 0x48};
    std::array<u64, 2> seqs{};
    for (u32 i = 0; i < 2; ++i) {
        const u64 bytes = Rd<u64>(destination, surfaces[i] + 8);
        const u64 to = Rd<u64>(destination, surfaces[i]);
        const u64 from = Rd<u64>(source, surfaces[i]);
        if (bytes == 0 || bytes > (1ull << 30) || to == 0 || from == 0) {
            return 0;
        }
        seqs[i] = Guarded([&] { return MakeCopyRecord(ctx, to, from, bytes, ret); });
        if (seqs[i] == 0 || Slot(seqs[i]).flags != 0 || RecordRingFull(seqs[i])) {
            return 0;
        }
    }
    constexpr u32 TagDwords = 2 + VideoCore::NativeTagPayloadDwords - 1;
    u32 words[2 * TagDwords];
    for (u32 i = 0; i < 2; ++i) {
        u32* tag = &words[i * TagDwords];
        tag[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8);
        tag[1] = VideoCore::NativeTagMagic;
        tag[2] = static_cast<u32>(Other) | (3u << 8) | ExecFlag;
        std::memset(&tag[3], 0, 3 * sizeof(u64));
        std::memcpy(&tag[9], &seqs[i], sizeof(u64));
        tag[11] = 0;
        tag[12] = 0;
    }
    if (!WriteDwords(ctx, words, 2 * TagDwords)) {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    tags_written.fetch_add(2, std::memory_order_relaxed);
    Live().compute_tags.fetch_add(2, std::memory_order_relaxed);
    Live().compute_exec.fetch_add(2, std::memory_order_relaxed);
    compute_drawn.fetch_add(2, std::memory_order_relaxed);
    // what the function leaves behind: the compute mode, three cleared engine caches and the destination's state copied
    // from the source
    Wr<u64>(ctx, 0x20f8, 0);
    Wr<u64>(ctx, 0x2478, 0);
    Wr<u64>(ctx, 0x43f8, 0);
    Wr<u32>(ctx, 0x278, 0x8000);
    Wr<u32>(destination, 0x144, Rd<u32>(source, 0x144));
    Wr<u32>(destination, 0x158, Rd<u32>(source, 0x158));
    Wr<u8>(destination, 0x15c, Rd<u8>(source, 0x15c));
    Wr<u32>(destination, 0x178, Rd<u32>(source, 0x178));
    Wr<u32>(destination, 0x17c, Rd<u32>(source, 0x17c));
    return 1;
}

u64 PS4_SYSV_ABI TagCsCopyHandler(u64 writer, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return TagCsCopy(writer, a1, a2, a3 & 0xffffffff, ret);
}
bool ExecEligibleAsc(u64 seq, u64 caller) {
    if (Slot(seq).flags != 0 || RecordRingFull(seq)) {
        return false;
    }
    return true;
}

/// What the game's PrepareDispatch of the compute context and the constant update engine flush leave in the engine's
/// objects besides command packets: last-use stamps, the two fields of a buffer view the engine rewrites, the append /
/// consume counter range and the constant buffer cache.
void AscSideEffects(u64 jcc, u64 x, u64 y, u64 z) {
    const u64 cs_obj = Rd<u64>(jcc, 0x1d10);
    const u64 offs = cs_obj + 0x130;
    const u32 stamp = Rd<u32>(jcc, 0x22fc);
    Wr<u32>(cs_obj, 0x2c, stamp);
    for (u32 mask = Rd<u32>(cs_obj, 0xe0), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            const u64 buffer = Rd<u64>(jcc, 0x21f8 + index * 8);
            Wr<u64>(jcc, 0x2278 + index * 8, Rd<u64>(buffer, 0x160));
            Wr<u32>(buffer, 0x2c, stamp);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, 0xf0), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, 0x1d18 + index * 8);
            if (const u32 kind = Rd<u32>(view, 0x44); kind == 0xb || kind == 1) {
                Wr<u32>(view, 0x84, (Rd<u32>(view, 0x84) & 0xc7ffffffu) | 0x18000000u);
                Wr<u32>(view, 0x7c, (Rd<u32>(view, 0x7c) & 0xffff0fffu) | 0xb000u);
            }
            Wr<u32>(view, 0x2c, stamp);
            Wr<u32>(Rd<u64>(view, 0x30), 0x2c, stamp);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, 0x100), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, 0x2118 + index * 8);
            if (Rd<u32>(view, 0x44) == 1 && (Rd<u8>(view, 0x50) & 2) != 0) {
                Wr<u32>(jcc, 0x2158 + index * 4, 0xffffffffu);
                Wr<u32>(view, 0x84, index);
                if (Rd<u8>(offs, 0xd) != 0xff) {
                    Wr<u32>(jcc, 0x1940, Rd<u32>(jcc, 0x22f8) << 16 | 0x10);
                }
            }
            Wr<u32>(Rd<u64>(view, 0x30), 0x2c, stamp);
        }
    }
    Wr<u32>(jcc, 0x34, Rd<u32>(jcc, 0x34) + 1);
    Wr<u32>(jcc, 0x3c, Rd<u32>(jcc, 0x3c) + static_cast<u32>(x) * static_cast<u32>(y) * static_cast<u32>(z));
}

/// Dispatch of the async compute context: PrepareDispatch, the constant update engine flush and the dispatch packet.
/// With execution the record replaces all of it (the packets are only written when the game's own path runs).
u64 TagAsc(u64 jcc, u64 x, u64 y, u64 z, u64 ret, bool allow_exec = true) {
    if (jcc == 0 || x == 0 || y == 0 || z == 0 ||
        ((Core::NativeConfig::DrawClasses >> Other) & 1) == 0) {
        return 0;
    }
    if (Vkb::On() && allow_exec) [[unlikely]] {
        Core::Vkb::WorkCensus::Note("dispatch_async", ret); // D2 census (debug)
        Vkb::async_dispatches.fetch_add(1, std::memory_order_relaxed);
        Vkb::Publish();
        Vkb::NoteShader(3, Rd<u64>(jcc, 0x1d10), 0x28);
        if (Rd<u8>(jcc, 0x1c7c) != 0) {
            TakePendingMapCopies(); // issue 85
            const Core::Vkb::QueueScope queue_scope{AsyncQueueOf(jcc)}; // issue 74: the async compute context's work
            Core::Vkb::Compute::DispatchAsync(jcc, static_cast<u32>(x), static_cast<u32>(y), static_cast<u32>(z)); // V3a part 2: before the side effects (they clear the counter inits)
        }
        AscSideEffects(jcc, x, y, z);
        return 1;
    }
    if (NativeRegistry::enabled.load(std::memory_order_relaxed)) {
        Guarded([&] { ObserveAscContext(jcc); return u64{0}; });
    }
    static thread_local NativeRegistry::DrawResources asc_resources;
    NativeRegistry::DrawResources* v2 = nullptr;
    if (NativeRegistry::enabled.load(std::memory_order_relaxed)) {
        asc_resources = {};
        v2 = &asc_resources;
    }
    v2_collect = v2;
    const u64 seq = Guarded([&] { return MakeAscRecord(jcc, x, y, z, ret); });
    v2_collect = nullptr;
    if (v2 != nullptr && seq != 0) {
        v2->seq = seq;
        NativeRegistry::StoreDraw(*v2);
    }
    if (seq == 0) {
        {
            static std::mutex mutex;
            static std::map<std::pair<u64, u32>, u64> reasons; ///< caller, source line -> dispatches
            static u64 last_report_ms = 0;
            std::lock_guard lock{mutex};
            ++reasons[{ret - ImageBase() + 0x1000000, asc_fail}];
            const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (now - last_report_ms >= 5000) {
                last_report_ms = now;
                for (const auto& [key, count] : reasons) {
                    LOG_INFO(Core, "async dispatch without record per 5 s: caller {:#x} check at line {}: {} dispatches", key.first, key.second, count);
                }
                reasons.clear();
            }
        }
        asc_no_record.fetch_add(1, std::memory_order_relaxed);
        Live().asc_no_record.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    constexpr u32 TagDwords = 2 + VideoCore::NativeTagPayloadDwords - 1;
    std::array<u32, TagDwords * 9> words;
    const auto write_tag = [&](u32* tag, u32 kind, u64 tag_seq) {
        tag[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
        tag[1] = VideoCore::NativeTagMagic;
        tag[2] = static_cast<u32>(Other) | (kind << 8);
        std::memset(&tag[3], 0, 3 * sizeof(u64));
        std::memcpy(&tag[9], &tag_seq, sizeof(u64));
        tag[11] = 0;
        tag[12] = 0;
    };
    const bool exec = allow_exec && ExecEligibleAsc(seq, ret);
    u32 word_count = 0;
    if (exec) {
        // counters the game initializes with DMA packets: GDS fill records, in front of the dispatch
        const u32 counter_base = Rd<u32>(jcc, 0x22f8);
        for (u32 k = 0; k < asc_counter_init_count; ++k) {
            const u64 fill_seq = TakeSeq();
            auto& fill = Slot(fill_seq);
            fill.seq.store(0, std::memory_order_release);
            fill.check_count = 0;
            fill.count = 0;
            fill.kind = 8;
            fill.flags = 0;
            fill.caller = ret;
            fill.a1 = 1;
            fill.a2 = asc_counter_inits[k].value;
            fill.args_addr = counter_base + asc_counter_inits[k].index * 4ull;
            fill.seq.store(fill_seq, std::memory_order_release);
            write_tag(&words[word_count], 8, fill_seq);
            words[word_count + 2] |= ExecFlag;
            word_count += TagDwords;
        }
    }
    write_tag(&words[word_count], 3, seq);
    if (exec) {
        words[word_count + 2] |= ExecFlag;
    }
    word_count += TagDwords;
    if (!WriteDwordsAt(jcc + 0x60, words.data(), word_count)) {
        tags_failed.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    tags_written.fetch_add(1, std::memory_order_relaxed);
    if (!exec) {
        asc_packet_path.fetch_add(1, std::memory_order_relaxed);
        Live().asc_packet.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    {
        static std::atomic<u32> exec_log{0};
        if (const u32 n = exec_log.fetch_add(1); n < 1500 && (n < 40 || ret - ImageBase() + 0x1000000 != 0x2471253)) {
            const u64 cs_obj = Rd<u64>(jcc, 0x1d10);
            LOG_INFO(Core, "asc exec #{}: site {:#x} jcc {:#x} shader {:#x} groups {}x{}x{} masks s{:#x} cb{:#x} srv{:#x} uav{:#x}", n,
                     ret - ImageBase() + 0x1000000, jcc, Rd<u64>(cs_obj, 0x120), x, y, z, Rd<u32>(cs_obj, 0xe4), Rd<u32>(cs_obj, 0xe0),
                     Rd<u32>(cs_obj, 0xf0), Rd<u32>(cs_obj, 0x100));
        }
    }
    AscSideEffects(jcc, x, y, z);
    asc_drawn.fetch_add(1, std::memory_order_relaxed);
    Live().asc_exec.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// True when the `size` dwords at `source` are all the same (a fill with a pattern of equal dwords is a fill with one value).
bool SourceDwordsEqual(u64 source, u32 size) {
    if (source < 0x200000 || size == 0 || size > 64) {
        return false;
    }
    const u32 first = Rd<u32>(source, 0);
    for (u32 k = 1; k < size; ++k) {
        if (Rd<u32>(source, k * 4) != first) {
            return false;
        }
    }
    return true;
}

/// FUN_02485c00(context, destination, dwords, source, source dwords): the SDK's compute copy with wrap, a shader that
/// writes destination[i] = source[i mod size]. Every call of the game has a source of one dword: a buffer fill. With
/// execution it is a fill operation of the command processor (record kind 6); any other size keeps the game's path.
u64 PS4_SYSV_ABI TagFill(u64 ctx, u64 destination, u64 count_arg, u64 source, u64 size_arg, u64 a5, u64 ret) {
    const u32 count = static_cast<u32>(count_arg);
    const u32 size = static_cast<u32>(size_arg);
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue}; // issue 74: the device context's work (its fills)
    if (Vkb::On() && ctx != 0) [[unlikely]] {
        // note 50: ClearRenderTargetView's own fills (the target's memory when it has no CMASK, or its CMASK) come after our Vulkan clear of the same view at the
        // function's entry: the PS4 implementation of a clear we already did. Nothing of ours reads that memory (note 49 census), so they are dropped.
        // note 67: the same for ClearDepthStencilView: its HTILE clear (FUN_02487e40, the fill at 0x248801b) fills the depth target's HTILE memory after our Vulkan
        // depth clear of the view; our depth targets are images, nothing of ours reads that memory (D2 census).
        const u64 site = ret >= ImageBase() ? ret - ImageBase() + 0x1000000 : 0;
        if (site == 0x248801b && Core::NativeDevice::InsideOurDepthClear()) {
            Vkb::fills_of_cleared_depth_dropped.fetch_add(1, std::memory_order_relaxed);
            Core::Vkb::WorkCensus::Note("fill_dropped_htile", ret, static_cast<u64>(count) * 4); // D2 census (debug)
            if (Core::Vkb::FillReadersOn()) {
                Core::Vkb::FillReadersTarget(destination, static_cast<u64>(count) * 4, ret, "dropped clear fill (HTILE)");
            }
            return 1;
        }
        if ((site == 0x248366e || site == 0x2485949) && Core::NativeDevice::InsideOurColorClear()) {
            Vkb::fills_of_cleared_targets_dropped.fetch_add(1, std::memory_order_relaxed);
            Core::Vkb::WorkCensus::Note("fill_dropped_clear", ret, static_cast<u64>(count) * 4); // D2 census (debug)
            if (Core::Vkb::FillReadersOn()) {
                Core::Vkb::FillReadersTarget(destination, static_cast<u64>(count) * 4, ret, site == 0x248366e ? "dropped clear fill (memory)" : "dropped clear fill (CMASK)");
            }
            return 1;
        }
        // V3c for buffers: a fill with one value is our fill in the frame stream; any other pattern keeps the engine's path (its packets go unread, counted)
        if (size != 0 && size <= 64 && count != 0 && source != 0 && destination != 0 && (destination & 3) == 0 && SourceDwordsEqual(source, size)) {
            Core::Vkb::WorkCensus::Note("fill_one_value", ret, static_cast<u64>(count) * 4); // D2 census (debug)
            TakePendingMapCopies(); // issue 85
            (void)Core::Vkb::FillBuffer(destination, static_cast<u64>(count) * 4, Rd<u32>(source, 0));
            return 1;
        }
        TakePendingMapCopies(); // issue 85
        // V5c: a pattern of more dwords: written once and doubled (the source is read by the GPU at its place in the stream, as the engine's shader did)
        if (Core::Vkb::FillReadersOn() && size != 0 && size <= 64 && count != 0) {
            Core::Vkb::FillReadersTarget(destination, static_cast<u64>(count) * 4, ret, "pattern fill"); // note 49 census: the engine's caller
        }
        if (size != 0 && size <= 64 && count != 0 && source >= 0x200000 && destination != 0 && (destination & 3) == 0 &&
            Core::Vkb::FillPattern(destination, static_cast<u64>(count) * 4, source, size)) {
            Core::Vkb::WorkCensus::Note("fill_pattern", ret, static_cast<u64>(count) * 4); // D2 census (debug)
            return 1;
        }
        Vkb::fills_kept.fetch_add(1, std::memory_order_relaxed);
        Core::Vkb::WorkCensus::Note("fill_kept_engine", ret, static_cast<u64>(count) * 4); // D2 census (debug)
        return 0;
    }
    if (ctx == 0 || size == 0 || size > 64 || count == 0 || count > (64u << 20) / 4 || source == 0 || destination == 0 ||
        (Rd<u8>(ctx, 0xe849) & 1) != 0 || (destination & 3) != 0 || !SourceDwordsEqual(source, size)) {
        if (ctx != 0 && size >= 2 && size <= 64 && count != 0 && count <= (64u << 20) / 4 && source != 0 && destination != 0 &&
            (destination & 3) == 0 && (Rd<u8>(ctx, 0xe849) & 1) == 0) {
            const u64 writer = ctx;
            if (const u64 seq = Guarded([&] { return MakeFillPatternRecord(writer, destination, count, source, size, ret); });
                seq != 0) {
                u32 words[2 + VideoCore::NativeTagPayloadDwords];
                words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
                words[1] = VideoCore::NativeTagMagic;
                words[2] = static_cast<u32>(Other) | (3u << 8);
                std::memset(&words[3], 0, 3 * sizeof(u64));
                std::memcpy(&words[9], &seq, sizeof(u64));
                words[11] = 0;
                words[12] = 0;
                const bool exec = ExecEligibleCompute(writer - 0x47c0, seq, ret);
                if (exec) {
                    words[2] |= ExecFlag;
                }
                if (WriteDwordsAt(writer, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
                    tags_written.fetch_add(1, std::memory_order_relaxed);
                    Live().compute_tags.fetch_add(1, std::memory_order_relaxed);
                    if (exec) {
                        Live().compute_exec.fetch_add(1, std::memory_order_relaxed);
                        compute_drawn.fetch_add(1, std::memory_order_relaxed);
                        return 1;
                    }
                    return 0;
                }
            }
        }
        if (ctx != 0) {
            static std::mutex mutex;
            static std::map<std::tuple<u32, u32, u32, u64>, u32> shapes; ///< count, size, flag, caller -> calls
            static u64 last_ms = 0;
            std::lock_guard lock{mutex};
            ++shapes[{count, size, static_cast<u32>(Rd<u8>(ctx, 0xe849) & 1), ret - ImageBase() + 0x1000000}];
            if (source >= 0x200000 && size >= 2) {
                static std::atomic<u32> value_logs{0};
                if (value_logs.fetch_add(1) < 6) {
                    LOG_INFO(Core, "fill/copy source of {} dwords: {:#x} {:#x}", size, Rd<u32>(source, 0), Rd<u32>(source, 4));
                }
            }
            const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (now - last_ms >= 5000) {
                last_ms = now;
                for (const auto& [key, calls] : shapes) {
                    LOG_INFO(Core, "fill/copy on the packet path per 5 s: dwords {} source dwords {} post-draw flag {} caller {:#x}: {} calls",
                             std::get<0>(key), std::get<1>(key), std::get<2>(key), std::get<3>(key), calls);
                }
                shapes.clear();
            }
        }
        return 0;
    }
    const u64 seq = TakeSeq();
    auto& slot = Slot(seq);
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.count = 0;
    slot.kind = 6;
    slot.flags = 0;
    slot.caller = ret;
    slot.a1 = count;
    slot.a2 = Rd<u32>(source, 0); // the value the shader would read
    slot.args_addr = destination;
    FlightRecordMade(seq, slot.kind, slot.caller); // L1
    slot.seq.store(seq, std::memory_order_release);
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (6u << 8) | ExecFlag;
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    if (!WriteDwordsAt(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        return 0;
    }
    tags_written.fetch_add(1, std::memory_order_relaxed);
    Live().fill_exec.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// FUN_0247b920(context, mode): the draw context's mode switch between graphics (0) and compute (0x8000) work. The game's
/// function writes a barrier (an end-of-shader event, a wait on a scratch label, a cache flush), three context registers that
/// keep their default value (0) in these two modes, and sets the engine fields below. The raster thread runs in order, so with
/// execution only the fields are set. The other modes (dispatch draw, tessellation and geometry stage sets) are never used by
/// the game; the call then runs the game's own function.
u64 PS4_SYSV_ABI TagModeSwitch(u64 ctx, u64 mode, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0) {
        return 0;
    }
    const u32 current = Rd<u32>(ctx, 0x278);
    const u32 wanted = static_cast<u32>(mode);
    if (current == wanted) {
        return 1; // the game's function returns at once
    }
    if ((current != 0 && current != 0x8000) || (wanted != 0 && wanted != 0x8000)) {
        static std::mutex mutex;
        static std::map<std::tuple<u32, u32, u64>, u32> refused; ///< current, wanted, caller -> calls
        static u64 last_ms = 0;
        std::lock_guard lock{mutex};
        ++refused[{current, wanted, a5 == 0 ? ret - ImageBase() + 0x1000000 : 0}];
        const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - last_ms >= 5000) {
            last_ms = now;
            for (const auto& [key, calls] : refused) {
                LOG_INFO(Core, "mode switch left to the game per 5 s: from {:#x} to {:#x} caller {:#x}: {} calls", std::get<0>(key), std::get<1>(key),
                         std::get<2>(key), calls);
            }
            refused.clear();
        }
        return 0;
    }
    if (Rd<u8>(ctx, 0x47a4) != 0 || Rd<u32>(ctx, 0x130dc) != Rd<u32>(ctx, 0x130d8)) {
        Wr<u32>(ctx, 0x130dc, Rd<u32>(ctx, 0x130d8));
        Wr<u8>(ctx, 0x47a4, 0);
    }
    Wr<u32>(ctx, 0x4acc, wanted);
    Wr<u8>(ctx, 0x47b4, 1);
    Wr<u32>(ctx, 0x278, wanted);
    Live().mode_switch_exec.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// FUN_024712d0(async compute context): a barrier inside the queue. It writes a scratch label, releases it at the end of
/// the pipe, waits for it and rewrites it; the label is local to the function. The raster thread runs the queue's work in
/// order, so with execution the barrier is not needed.
u64 PS4_SYSV_ABI TagAscBarrier(u64 jcc, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (jcc == 0) {
        return 0;
    }
    Live().asc_barrier_exec.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// SDK helpers that write packets of their own into the draw context's command buffer: the handler runs the game's
/// function and looks at what it wrote (cursor before and after).
struct EmitStat {
    const char* name;
    std::atomic<u64> calls{0}, dwords{0}, packets{0}, draws{0}, split{0}, stripped{0};
};
EmitStat emit_stats[6] = {{"ResTransition"}, {"RenderTargetEliminate"}, {"ClearQuad"}, {"CopyResource"}, {"ExCsDepthCopy"}, {"HtileClear"}};

void ReportEmitStats() {
    static std::atomic<u64> last{0};
    const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    u64 expected = last.load();
    if (now - expected < 5000 || !last.compare_exchange_strong(expected, now)) {
        return;
    }
    for (auto& stat : emit_stats) {
        if (const u64 calls = stat.calls.exchange(0)) {
            LOG_INFO(Core, "sdk helper packets per 5 s: {}: {} calls, {} dwords, {} packets, {} draws, {} left a buffer, {} stripped",
                     stat.name, calls, stat.dwords.exchange(0), stat.packets.exchange(0), stat.draws.exchange(0),
                     stat.split.exchange(0), stat.stripped.exchange(0));
        }
    }
}


/// Replaces the packets a helper wrote by NOP packets, packet by packet merged into runs: the memory stays as it was (tables
/// and labels the engine still points to are untouched), only the first two dwords of a run change. Our own tag packets stay.
bool StripPackets(u64 begin, u64 end) {
    u64 run_start = 0;
    const auto flush = [&](u64 run_end) {
        if (run_start == 0) {
            return;
        }
        const u64 dwords = (run_end - run_start) / 4;
        if (dwords >= 2 && dwords - 2 < 0x4000) {
            Wr<u32>(run_start, 0, 0xC0000000u | (static_cast<u32>(dwords - 2) << 16) | (0x10u << 8));
            if (dwords >= 2) {
                Wr<u32>(run_start, 4, 0);
            }
        }
        run_start = 0;
    };
    for (u64 at = begin; at < end;) {
        const u32 header = Rd<u32>(at, 0);
        if ((header >> 30) != 3) {
            return false;
        }
        const u64 size = (((header >> 16) & 0x3fff) + 2) * 4ull;
        const bool is_tag = ((header >> 8) & 0xff) == 0x10 && ((header >> 16) & 0x3fff) != 0 &&
                            Rd<u32>(at, 4) == static_cast<u32>(VideoCore::NativeTagMagic);
        if (is_tag) {
            flush(at);
        } else if (run_start == 0) {
            run_start = at;
        }
        at += size;
    }
    flush(end);
    return true;
}

/// `dcb` is the address of the command buffer structure (end at +8, cursor at +0x10) the function writes to.
u64 RunAndMeasure(EmitStat& stat, const char* hook_name, u64 dcb, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5,
                  u32 strip_bit = 0, u64 strip_from = 0) {
    static std::atomic<u64> originals[8]{};
    const u64 index = &stat - emit_stats;
    u64 original = originals[index].load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry(hook_name);
        originals[index].store(original, std::memory_order_relaxed);
    }
    if (original == 0 || dcb == 0) {
        return 0;
    }
    const u64 end_before = Rd<u64>(dcb, 8);
    const u64 cursor_before = Rd<u64>(dcb, 0x10);
    {
        // note 76 side census (debug): the engine context is the command buffer's owner (dcb = ctx + 0x47c0)
        Core::Vkb::SideCensus::Scope side{hook_name, dcb > 0x47c0 ? dcb - 0x47c0 : 0, {a0, a1, a2, a3, a4, a5}};
        reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, a4, a5);
    }
    stat.calls.fetch_add(1, std::memory_order_relaxed);
    const u64 end_after = Rd<u64>(dcb, 8);
    const u64 cursor_after = Rd<u64>(dcb, 0x10);
    if (end_after != end_before || cursor_after < cursor_before || cursor_after - cursor_before > (1u << 20)) {
        stat.split.fetch_add(1, std::memory_order_relaxed);
    } else {
        stat.dwords.fetch_add((cursor_after - cursor_before) / 4, std::memory_order_relaxed);
        u64 draws = 0, packets = 0, at = cursor_before;
        while (at < cursor_after) {
            const u32 header = Rd<u32>(at, 0);
            if ((header >> 30) != 3) {
                break;
            }
            ++packets;
            const u32 opcode = (header >> 8) & 0xff;
            draws += (opcode == 0x2d || opcode == 0x27 || opcode == 0x2c || opcode == 0x15);
            at += ((header >> 16) & 0x3fff) * 4 + 8;
        }
        stat.packets.fetch_add(packets, std::memory_order_relaxed);
        stat.draws.fetch_add(draws, std::memory_order_relaxed);
        if (strip_bit != 0 && (Core::NativeConfig::SdkStrip & strip_bit) != 0 &&
            packets != 0 &&
            at == cursor_after && StripPackets(strip_from != 0 ? strip_from : cursor_before, cursor_after)) {
            stat.stripped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ReportEmitStats();
    return 1;
}

/// FUN_02479db0(context, resource): the game's per-resource tracking before a resource is read or written (called from
/// draws, dispatches and copies). With execution it is the native tracking; resources with a depth transition or a second
/// resource keep the game's function (whose depth quads are stripped, see MeasureTargetEliminate).
u64 PS4_SYSV_ABI TagTrackResource(u64 ctx, u64 resource, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0 || !IsHeapPointer(resource) || (resource & 7) != 0) {
        return 0;
    }
    const auto game = GameTrackFunction();
    if (reinterpret_cast<u64>(game) == image_base.load(std::memory_order_relaxed) + 0x2479db0 - 0x1000000) {
        return 0; // the original entry is not available
    }
    Core::Vkb::WorkCensus::Note("transition", ret); // D2 census (debug)
    TrackResource(ctx, resource, game);
    return 1;
}
u64 PS4_SYSV_ABI MeasureTargetEliminate(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx != 0 && Core::Vkb::SkipEnginePs4()) { // note 76: packets only (decompression of a target nothing of ours keeps compressed)
        Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::TargetEliminate);
        return 1;
    }
    Core::Vkb::WorkCensus::Note("target_eliminate", ret); // D2 census (debug)
    Core::Vkb::WorkCensus::Scope scope{"TargetEliminate"};
    return ctx ? RunAndMeasure(emit_stats[1], "Fn247c680", ctx + 0x47c0, ctx, a1, a2, a3, a4, a5, 1) : 0;
}
/// Where the depth / stencil clear of the render layer (FUN_024860c0) began writing packets: the register setup it writes
/// before the SDK helpers it calls (clear quad, HTILE clear) is part of the clear.
struct ClearPrelude {
    u64 dcb{};
    u64 begin{};
};
thread_local ClearPrelude clear_prelude;

u64 PS4_SYSV_ABI NoteClearDsv(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, float depth) { // depth: xmm0 (the hook hands the xmm registers on)
    if (ctx != 0 && !Core::Vkb::SkipEnginePs4()) {
        clear_prelude = {ctx + 0x47c0, Rd<u64>(ctx, 0x47d0)};
    }
    if (ctx != 0 && Vkb::On() && Core::Vkb::WorkCensus::On()) { // D2 census (debug): the engine's ClearDepthStencilView runs here, in its scope
        Core::Vkb::WorkCensus::Note("clear_dsv", ret);
        static const u64 original = Core::GuestHooks::OriginalEntry("ClearDSV");
        if (original != 0) {
            Core::Vkb::WorkCensus::Scope scope{"ClearDepthStencilView"};
            reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, float)>(original)(ctx, a1, a2, a3, a4, a5, depth); // issue 66: with the clear depth
            return 1;
        }
    }
    return 0;
}

/// The start of the clear's own packets for a helper that begins writing at `begin` in `dcb` (== `begin` when the helper is not
/// part of a clear or the packets in between are anything but register state). `values` receives the last value written to
/// the clear registers (render control, stencil / depth clear value, depth control) in the prelude.
u64 TakeClearPrelude(u64 dcb, u64 begin, std::array<std::pair<u32, u32>, 4>* values = nullptr) {
    const ClearPrelude prelude = std::exchange(clear_prelude, {});
    if (prelude.dcb != dcb || prelude.begin == 0 || prelude.begin > begin || begin - prelude.begin > 4096 || (prelude.begin & 3) != 0) {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 8) {
            LOG_INFO(Core, "clear prelude not used: noted dcb {:#x} begin {:#x}, helper dcb {:#x} begin {:#x}", prelude.dcb, prelude.begin, dcb, begin);
        }
        return begin;
    }
    std::array<std::pair<u32, u32>, 4> found{{{0x0, ~0u}, {0xa, ~0u}, {0xb, ~0u}, {0x200, ~0u}}};
    for (u64 at = prelude.begin; at < begin;) {
        const u32 header = Rd<u32>(at, 0);
        if ((header >> 30) != 3) {
            return begin;
        }
        const u32 opcode = (header >> 8) & 0xff;
        const u32 size = (((header >> 16) & 0x3fff) + 2) * 4;
        if (opcode == 0x69) {
            const u32 offset = Rd<u32>(at, 4);
            for (u32 k = 0; k + 2 < size / 4; ++k) {
                for (auto& entry : found) {
                    if (entry.first == offset + k) {
                        entry.second = Rd<u32>(at, 8 + k * 4);
                    }
                }
            }
        } else if (opcode == 0x10) {
            if (size > 8 && (Rd<u32>(at, 4) == VideoCore::NativeTagMagic)) {
                return begin; // one of our own records
            }
        } else if (opcode != 0x2f && opcode != 0x28 && opcode != 0x58 && opcode != 0x46) {
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1) < 8) {
                LOG_INFO(Core, "clear prelude has packet {:#x} ({} dwords) at +{} dwords: not folded", opcode, size / 4, (at - prelude.begin) / 4);
            }
            return begin;
        }
        at += size;
    }
    if (values != nullptr) {
        *values = found;
    }
    return prelude.begin;
}

/// The SDK's depth / stencil clear quad (FUN_024879c0(command buffer, depth target)). The game's function runs; its
/// packets (state, embedded vertex shader, the quad) are replaced by one depth clear record carrying the target's
/// registers, except for the two register writes that end the function (color target mask, depth render control).
bool ConvertClearQuad(u64 target, u64 start, u64 begin, u64 end, u64 caller, const std::array<std::pair<u32, u32>, 4>& prelude_values) {
    constexpr u32 TagDwords = 2 + VideoCore::NativeTagPayloadDwords - 1;
    const u64 total = (end - start) / 4;
    if (total < TagDwords + 6 || (Rd<u32>(target, 0) & 3) == 0) {
        return false;
    }
    u64 tag_end_is_boundary = 0;
    u64 last_two[2] = {0, 0};
    bool target_registers = false;
    u64 at = start;
    while (at < end) {
        const u32 header = Rd<u32>(at, 0);
        if ((header >> 30) != 3) {
            return false;
        }
        if (at == start + TagDwords * 4) {
            tag_end_is_boundary = 1;
        }
        if (header == 0xc0086900u && Rd<u32>(at, 4) == 0x10 && at >= begin) {
            target_registers = true;
        }
        last_two[0] = last_two[1];
        last_two[1] = at;
        at += (((header >> 16) & 0x3fff) + 2) * 4ull;
    }
    (void)tag_end_is_boundary;
    if (at != end || !target_registers || last_two[0] == 0 ||
        Rd<u32>(last_two[0], 0) != 0xc0016900u || Rd<u32>(last_two[0], 4) != 0x8e || Rd<u32>(last_two[0], 8) != 0xf ||
        Rd<u32>(last_two[1], 0) != 0xc0016900u || Rd<u32>(last_two[1], 4) != 0 || last_two[0] + 12 != last_two[1] ||
        last_two[1] + 12 != end || last_two[0] < start + TagDwords * 4) {
        return false;
    }
    // the two tail writes (color target mask, depth render control) are applied by the record itself
    const u64 middle = (end - start) / 4 - TagDwords;
    if (middle == 1) {
        return false;
    }
    const u64 seq = TakeSeq();
    if (RecordRingFull(seq)) {
        return false;
    }
    auto& slot = Slot(seq);
    slot.seq.store(0, std::memory_order_release);
    slot.check_count = 0;
    slot.kind = 7;
    slot.flags = 0;
    slot.a1 = 3;
    slot.caller = caller;
    u32 n = 0;
    for (u32 k = 0; k < 8; ++k) {
        slot.regs[n++] = {ContextBase + 0x10 + k, Rd<u32>(target, k * 4)};
    }
    slot.regs[n++] = {ContextBase + 0xf, Rd<u32>(target, 0x2c)};
    slot.regs[n++] = {ContextBase + 0x2, Rd<u32>(target, 0x20)};
    slot.regs[n++] = {ContextBase + 0x5, Rd<u32>(target, 0x24)};
    slot.regs[n++] = {ContextBase + 0x2af, Rd<u32>(target, 0x28)};
    for (const auto& [reg, value] : prelude_values) {
        if (value != ~0u) {
            slot.regs[n++] = {ContextBase + reg, value}; // what the clear's setup wrote for the clear
        }
    }
    slot.count = n;
    slot.cb_extent = {};
    slot.cb_extent_mask = 0;
    slot.db_extent = Rd<u32>(target, 0x30);
    Core::NativeTargetDesc::DepthClearCall depth_call;
    if (Core::NativeTargetDesc::RegOnlyShadowOn() || Core::NativeTargetDesc::RegFreeOn()) {
        // E7b Task 2: the arguments of the ClearDepthStencilView call against what the clear's setup wrote into the clear registers (prelude values 1: stencil clear, 2: depth clear); E7c: they are
        // the clear values of the record
        Core::NativeDevice::ClearRecord call;
        if (Core::NativeDevice::CurrentDepthClear(call)) {
            u32 depth_bits = 0;
            std::memcpy(&depth_bits, &call.value[0], sizeof(depth_bits));
            Core::NativeTargetDesc::NoteDepthClearCall(depth_bits, call.stencil, call.flags, prelude_values[2].second, prelude_values[1].second);
            depth_call = {true, depth_bits, call.stencil, call.flags};
        }
    }
    slot.native_targets = Core::NativeTargetDesc::UseOn() ? Core::NativeTargetDesc::PrepareDepthClear(target, depth_call.valid ? &depth_call : nullptr) : nullptr; // E7 (TLG_TARGET_DESC_USE)
    slot.native_targets_seq = seq;
    FlightRecordMade(seq, slot.kind, slot.caller); // L1
    slot.seq.store(seq, std::memory_order_release);
    u32 words[TagDwords];
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8);
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(Other) | (7u << 8) | ExecFlag;
    std::memset(&words[3], 0, 3 * sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    for (u32 k = 0; k < TagDwords; ++k) {
        Wr<u32>(start, k * 4, words[k]);
    }
    if (middle >= 2) {
        const u64 run = start + TagDwords * 4;
        Wr<u32>(run, 0, 0xC0000000u | (static_cast<u32>(middle - 2) << 16) | (0x10u << 8));
        Wr<u32>(run, 4, 0);
    }
    return true;
}

u64 PS4_SYSV_ABI MeasureClearQuad(u64 dcb, u64 target, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (dcb == 0) {
        return 0;
    }
    if (Core::Vkb::SkipEnginePs4()) { // note 76: packets only
        Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::ClearQuad);
        return 1;
    }
    const u64 begin = Rd<u64>(dcb, 0x10);
    const u64 end_marker = Rd<u64>(dcb, 8);
    std::array<std::pair<u32, u32>, 4> prelude_values{{{0x0, ~0u}, {0xa, ~0u}, {0xb, ~0u}, {0x200, ~0u}}};
    const u64 start = TakeClearPrelude(dcb, begin, &prelude_values);
    Core::Vkb::WorkCensus::Note("clear_quad", ret); // D2 census (debug)
    std::optional<Core::Vkb::WorkCensus::Scope> scope;
    scope.emplace("ClearQuad");
    const u64 result = RunAndMeasure(emit_stats[2], "ClearQuad", dcb, dcb, target, a2, a3, a4, a5);
    scope.reset();
    const u64 end = Rd<u64>(dcb, 0x10);
    if (result != 0 && Rd<u64>(dcb, 8) == end_marker && end > begin && IsHeapPointer(target) &&
        (ConvertClearQuad(target, start, begin, end, ret, prelude_values) ||
         (start != begin && ConvertClearQuad(target, begin, begin, end, ret, {{{0x0, ~0u}, {0xa, ~0u}, {0xb, ~0u}, {0x200, ~0u}}})))) {
        emit_stats[2].stripped.fetch_add(1, std::memory_order_relaxed);
        Live().clear_exec.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

/// FUN_02487e40(command buffer, depth target, value): the clear of a depth target's HTILE surface. The fill itself is a native
/// record (FUN_02485c00); the event and the scratch label fence around it are of no use to the command processor.
u64 PS4_SYSV_ABI MeasureHtileClear(u64 dcb, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (dcb == 0) {
        return 0;
    }
    if (Core::Vkb::SkipEnginePs4()) { // note 76: packets and a fill of HTILE memory nothing of ours reads
        Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::HtileClear);
        return 1;
    }
    const u64 begin = Rd<u64>(dcb, 0x10);
    const u64 start = TakeClearPrelude(dcb, begin);
    Core::Vkb::WorkCensus::Note("htile_clear", ret); // D2 census (debug)
    Core::Vkb::WorkCensus::Scope scope{"HtileClear"};
    return RunAndMeasure(emit_stats[5], "HtileClear", dcb, dcb, a1, a2, a3, a4, a5, 4, start);
}
u64 PS4_SYSV_ABI MeasureCopyResource(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0) {
        return 0;
    }
    static std::mutex mutex;
    static std::map<std::tuple<u32, u32, u64>, u32> shapes; ///< dimension, format, caller -> calls
    static std::atomic<u64> last_report{0};
    if (IsHeapPointer(a1)) {
        std::lock_guard lock{mutex};
        const u32 dimension = Rd<u32>(a1, 0x124);
        ++shapes[{dimension, dimension == 2 ? Rd<u32>(a1, 0x18c) : (dimension == 3 || dimension == 4) ? Rd<u32>(a1, 0x190) : 0,
                  ret - ImageBase() + 0x1000000}];
        const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now - last_report.load() >= 5000) {
            last_report.store(now);
            for (const auto& [key, calls] : shapes) {
                LOG_INFO(Core, "CopyResource per 5 s: dimension {} format {} caller {:#x}: {} calls", std::get<0>(key), std::get<1>(key),
                         std::get<2>(key), calls);
            }
            shapes.clear();
        }
    }
    return RunAndMeasure(emit_stats[3], "CopyResource", ctx + 0x47c0, ctx, a1, a2, a3, a4, a5);
}
u64 PS4_SYSV_ABI MeasureExCsDepthCopy(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return ctx ? RunAndMeasure(emit_stats[4], "ExCsDepthCopy", ctx + 0x47c0, ctx, a1, a2, a3, a4, a5) : 0;
}

u64 PS4_SYSV_ABI TagAscDispatch(u64 jcc, u64 x, u64 y, u64 z, u64 a4, u64 a5, u64 ret) {
    NativeSiteGen::CensusDispatch(ret, generator_issuing);
    return TagAsc(jcc, x & 0xffffffff, y & 0xffffffff, z & 0xffffffff, ret);
}
u64 PS4_SYSV_ABI TagAscDispatchRecordOnly(u64 jcc, u64 x, u64 y, u64 z, u64 a4, u64 a5, u64 ret) {
    return TagAsc(jcc, x & 0xffffffff, y & 0xffffffff, z & 0xffffffff, ret, false);
}

u64 PS4_SYSV_ABI TagDispatch(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    NativeSiteGen::CensusDispatch(ret, generator_issuing);
    return TagCompute(ctx, a1, a2, a3, ret, true);
}
/// The fenced dispatch wrapper adds an in-stream scratch label that the dispatch writes at its end and a wait on it: a
/// command processor stall that only orders the dispatch against later commands. The raster thread runs everything in
/// order, so with execution the wait and its label are not needed (game-visible fences are other packets).
u64 PS4_SYSV_ABI TagDispatchFenced(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    NativeSiteGen::CensusDispatch(ret, generator_issuing);
    return TagCompute(ctx, a1, a2, a3, ret, true);
}
u64 PS4_SYSV_ABI TagIndirect(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return Tag(ctx, a1, a2, a3, ret, 2, true);
}
/// PrepareDraw(ctx, 0, 1): its callers are the draw functions (hooked at their own entry) and one inlined copy of the auto
/// draw in a render pass function, which is where this hook acts.
/// The hook's work for the inlined auto draw at 0x1c727a7 (the decal loop): the tag, which takes the draw over (result with bit 63: PrepareDraw returns false, the caller does not draw), or the
/// note and 0 (the game's PrepareDraw runs). A verify pass of the decal generator sees the engine loop's draw here.
u64 InlineAutoPrepare(u64 ctx, u32 count, u64 ret) {
    if (ctx != 0 && InlineAutoDrawTagged(count)) {
        const u32 instances = Rd<u32>(ctx, 0x4724);
        inline_instances = instances;
        const u64 result = Tag(ctx, count, 0, 0, ret, 1, true, true);
        inline_instances = 0;
        if (result != 0) {
            return result;
        }
    }
    return PrepareNote(ctx, 0, 1, 0, 0, 0, ret);
}
u64 PS4_SYSV_ABI PrepareDrawHook(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    if (ctx != 0 && base != 0 && ret - base + 0x1000000 == 0x1c727a7) {
        // the vertex count sits in the caller's frame ([rsp + 0x108], stored just before the call)
        const u32 count = Rd<u32>(caller_rsp, 0x108);
        if (InlineAutoDrawTagged(count)) {
            return InlineAutoPrepare(ctx, count, ret);
        }
    }
    return PrepareNote(ctx, a1, a2, a3, a4, a5, ret);
}

/// The constant update engine's flush before a draw packet (CUE + 0x0 as argument).
u64 PS4_SYSV_ABI CueFlushHook(u64 cue, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (skip_cue_flush) {
        skip_cue_flush = false;
        return 1;
    }
    return 0;
}

u64 PS4_SYSV_ABI TagAuto(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (NativePassLoops::engine_recording) { // A5b verify: the engine's draw
        if (NativePassLoops::EngineDraw(ctx, 1, a1 & 0xffffffffu, a2 & 0xffffffffu, 0)) {
            return 1ull << 63;
        }
    }
    return Tag(ctx, a1, a2, a3, ret, 1, true, false, a4, a5);
}

u64 PS4_SYSV_ABI ProbeIndexed(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return Probe(ctx, a1, a2, a3, ret, 0);
}
u64 PS4_SYSV_ABI ProbeAuto(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return Probe(ctx, a1, a2, a3, ret, 1);
}
u64 PS4_SYSV_ABI ProbeIndirect(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    return Probe(ctx, a1, a2, a3, ret, 2);
}

} // namespace

namespace {
/// CPU frame map C2/C4 (cpu-frame-map-plan.md): who creates and destroys the engine's buffers and textures. `TLG_LIFE_CENSUS=1` (default off, counters only):
/// count by (calling thread, kind, caller address as a Ghidra address); published as `life_census` in /stats. kind 0 = buffer created, 1 = buffer destroyed, 2 = texture initialized.
std::mutex life_mutex;
std::map<std::tuple<std::string, u32, u64>, u64> life_counts;
std::atomic<u64> life_last_publish_ms{0};
struct Born {
    u64 caller;
    s64 frame;
    u32 size;
};
std::unordered_map<u64, Born> life_born; // object -> who made it (under life_mutex)
struct DeathKey {
    u64 caller;
    u32 age_class; // 0..3 = age, 4 = over 3, 5 = never stamped
    u32 size_class; // log2 of the width, 0 when unknown
    bool operator<(const DeathKey& o) const { return std::tie(caller, age_class, size_class) < std::tie(o.caller, o.age_class, o.size_class); }
};
struct DeathStat {
    u64 count{0};
    u64 lifetime_frames_sum{0};
    s64 lifetime_min{INT64_MAX};
    s64 lifetime_max{INT64_MIN};
};
std::map<DeathKey, DeathStat> life_deaths;
std::unordered_map<u64, u64> life_dead; // deleted object -> creator (kept, capped)
std::map<std::pair<u64, bool>, u64> life_stale; // (creator, address reused) -> stale binds
s64 LifeGameFrame() {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    if (base == 0) {
        return 0;
    }
    return Guarded([&]() -> u64 {
        const u64 holder = Rd<u64>(base + 0x6b03558 - 0x1000000, 0);
        return holder != 0 ? static_cast<u64>(Rd<s64>(holder, 0x10240)) : 0;
    });
}
bool LifeCensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LIFE_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
void NoteLife(u32 kind, u64 ret) {
    if (!LifeCensusOn()) {
        return;
    }
    const VAddr base = image_base.load(std::memory_order_relaxed);
    const u64 caller = base != 0 ? ret - base + 0x1000000 : ret;
    const std::string thread = Common::GetCurrentThreadName();
    std::scoped_lock lock{life_mutex};
    ++life_counts[{thread, kind, caller}];
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - life_last_publish_ms.load(std::memory_order_relaxed) > 1000) {
        life_last_publish_ms.store(now, std::memory_order_relaxed);
        nlohmann::json out = nlohmann::json::array();
        for (const auto& [key, count] : life_counts) {
            out.push_back({{"thread", std::get<0>(key)}, {"kind", std::get<1>(key) == 0 ? "buffer_created" : std::get<1>(key) == 1 ? "buffer_destroyed" : "texture_initialized"},
                           {"caller", fmt::format("{:#x}", std::get<2>(key))}, {"count", count}});
        }
        Core::DebugServer::Publish("life_census", std::move(out));
    }
}
} // namespace

void LifeDeleted(u64 object, s64 age) {
    if (!LifeCensusOn()) {
        return;
    }
    const s64 frame = LifeGameFrame();
    std::scoped_lock lock{life_mutex};
    const auto it = life_born.find(object);
    if (it == life_born.end()) {
        return;
    }
    const Born born = it->second;
    life_born.erase(it);
    if (life_dead.size() > 400000) {
        life_dead.clear();
    }
    life_dead[object] = born.caller;
    const u32 age_class = age < 0 ? 5 : age > 3 ? 4 : static_cast<u32>(age);
    u32 size_class = 0;
    for (u32 v = born.size; v > 1; v >>= 1) {
        ++size_class;
    }
    DeathStat& d = life_deaths[{born.caller, age_class, size_class}];
    const s64 life = frame - born.frame;
    ++d.count;
    d.lifetime_frames_sum += static_cast<u64>(std::max<s64>(life, 0));
    d.lifetime_min = std::min(d.lifetime_min, life);
    d.lifetime_max = std::max(d.lifetime_max, life);
    nlohmann::json out = nlohmann::json::array();
    for (const auto& [key, stat] : life_deaths) {
        out.push_back({{"creator", fmt::format("{:#x}", key.caller)},
                       {"age_at_delete", key.age_class == 5 ? "never_stamped" : key.age_class == 4 ? "over_3" : std::to_string(key.age_class)},
                       {"size_log2", key.size_class},
                       {"count", stat.count},
                       {"lifetime_game_frames_avg", stat.count ? static_cast<double>(stat.lifetime_frames_sum) / static_cast<double>(stat.count) : 0.0},
                       {"lifetime_min", stat.lifetime_min},
                       {"lifetime_max", stat.lifetime_max}});
    }
    static std::atomic<u64> last{0};
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - last.load(std::memory_order_relaxed) > 1000) {
        last.store(now, std::memory_order_relaxed);
        Core::DebugServer::Publish("life_deaths", std::move(out));
    }
}

void LifeStaleBind(u64 dead_object, bool address_found_other) {
    if (!LifeCensusOn()) {
        return;
    }
    std::scoped_lock lock{life_mutex};
    const auto it = life_dead.find(dead_object);
    const u64 creator = it != life_dead.end() ? it->second : 0;
    ++life_stale[{creator, address_found_other}];
    static std::atomic<u64> last{0};
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - last.load(std::memory_order_relaxed) > 1000) {
        last.store(now, std::memory_order_relaxed);
        nlohmann::json out = nlohmann::json::array();
        for (const auto& [key, count] : life_stale) {
            out.push_back({{"creator", key.first == 0 ? std::string("unknown_or_not_noted") : fmt::format("{:#x}", key.first)}, {"address_now_holds_another_live_buffer", key.second}, {"stale_binds", count}});
        }
        Core::DebugServer::Publish("life_stale_binds", std::move(out));
    }
}

void LifeBound(u64 object, u64 id, bool by_plan_handle) {
    if (!LifeCensusOn() || object == 0) {
        return;
    }
    static std::atomic<u64> registry_dead{0}, registry_alive{0}, dead_by_handle{0}, dead_by_address{0};
    {
        NativeDevice::Object table;
        const bool alive = NativeDevice::Lookup(id, table) && table.alive;
        (alive ? registry_alive : registry_dead).fetch_add(1, std::memory_order_relaxed);
        if (!alive) {
            LifeStaleBind(object, false);
            (by_plan_handle ? dead_by_handle : dead_by_address).fetch_add(1, std::memory_order_relaxed);
        }
    }
    static std::atomic<u64> by_age[7]{}; // 0..3 = age, 4 = over 3, 5 = never stamped, 6 = stamp ahead of the frame
    static std::atomic<u64> last{0};
    const s64 frame = LifeGameFrame();
    const u32 raw = Guarded([&]() -> u64 { return Rd<u32>(object, 0x2c); });
    const s64 age = frame - static_cast<s64>(raw);
    const u32 cls = raw == 0xffffffffu ? 5u : age < 0 ? 6u : age > 3 ? 4u : static_cast<u32>(age);
    by_age[cls].fetch_add(1, std::memory_order_relaxed);
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - last.load(std::memory_order_relaxed) > 1000) {
        last.store(now, std::memory_order_relaxed);
        Core::DebugServer::Publish("life_binds", {{"stamp_age_0", by_age[0].load()}, {"stamp_age_1", by_age[1].load()}, {"stamp_age_2", by_age[2].load()}, {"stamp_age_3", by_age[3].load()},
                                                  {"stamp_age_over_3", by_age[4].load()}, {"never_stamped", by_age[5].load()}, {"stamp_ahead_of_frame", by_age[6].load()},
                                                  {"bound_registry_entry_object_alive", registry_alive.load()}, {"bound_registry_entry_object_dead_in_the_device_table", registry_dead.load()},
                                                  {"dead_entry_found_through_the_plan_handle", dead_by_handle.load()}, {"dead_entry_found_through_the_address_lookup", dead_by_address.load()}});
    }
}

/// JsDevice::CreateBuffer(device, description, initial data, out): the buffer is complete when the original returns.
u64 PS4_SYSV_ABI ResourceBufferCreated(u64 device, u64 description, u64 initial, u64 out, u64 a4, u64 a5, u64 ret) {
    static std::atomic<u64> original_entry{0};
    u64 original = original_entry.load(std::memory_order_relaxed);
    if (original == 0) {
        original = Core::GuestHooks::OriginalEntry("ResourceBufferCreate");
        original_entry.store(original, std::memory_order_relaxed);
    }
    if (original == 0) {
        return 0;
    }
    // A18 step 3 level 5: an immutable buffer (description + 4 usage 1) without initial data, CPU access (+ 0xc), UAV bind (+ 8 bit 0x80) or external memory
    // (misc + 0x10 bit 0x80000) gets an address of our range: the file reads that fill it go to host memory and into its device buffer
    if (Core::A18::NoGuestLevel() >= 5 && description != 0 && initial == 0 && Rd<u32>(description, 4) == 1 && Rd<u32>(description, 0xc) == 0 &&
        (Rd<u32>(description, 8) & 0x80) == 0 && (Rd<u32>(description, 0x10) & 0x80000) == 0) {
        Core::A18::SetPhantomBufferNext(true);
        Core::A18::CountReason(10);
    }
    reinterpret_cast<GuestFunction6>(original)(device, description, initial, out, a4, a5);
    Core::A18::SetPhantomBufferNext(false);
    NoteLife(0, ret);
    if (out != 0) {
        const u64 created = Guarded([&] { return Rd<u64>(out, 0); });
        if (LifeCensusOn() && created != 0) {
            const VAddr base = image_base.load(std::memory_order_relaxed);
            const u32 size = Guarded([&]() -> u64 { return Rd<u32>(created, 0x180); });
            const s64 frame = LifeGameFrame();
            std::scoped_lock lock{life_mutex};
            if (life_born.size() < 400000) {
                life_born[created] = {base != 0 ? ret - base + 0x1000000 : ret, frame, size};
            }
        }
        NativeResources::NoteBufferObject(created);
        if (created != 0 && description != 0) { // A18 step 3 census (TLG_A18_CENSUS=1): the buffer's memory filed by its description
            Guarded([&]() -> u64 {
                const u64 key = 0xb000000000ull | u64{Rd<u32>(description, 4) & 0xf} << 32 | u64{Rd<u32>(description, 0xc) != 0} << 28 | u64{initial != 0} << 24 |
                                u64{Rd<u32>(description, 8) & 0xfff} << 12 | (Rd<u32>(description, 0x10) & 0xfff);
                Core::A18::CensusRetag(Rd<u64>(created, 0x30), key);
                return 0;
            });
        }
        Guarded([&]() -> u64 { NativeDevice::NoteResource(created); return 0; }); // B1
        NativeRegistry::NoteBufferCreated(created);
        if (Core::Vkb::CbInPlaceOn()) { // note 98: the per-object constant buffer pool's creation sites (FrameData_BuildBatches, FrameData_AddRenderable, Engine_RegisterModules)
            const VAddr base = image_base.load(std::memory_order_relaxed);
            const u64 site = base != 0 ? ret - base + 0x1000000 : 0;
            if (site == 0x1e066ec || site == 0x1e0769a || site == 0x1cfafdf) {
                Core::Vkb::NotePoolConstantBuffer(created);
            }
        }
    }
    return 1;
}

/// JsTexture initialization (this, description, initial data): the object is read later.
u64 PS4_SYSV_ABI ResourceTextureInit(u64 object, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    NoteLife(2, ret);
    NativeResources::NoteTextureObject(object);
    NativeRegistry::NoteTextureInitializing(object);
    return 0;
}

namespace {
/// F2.2: the last engine GPU memory allocation (`AllocGarlicMemory`) of this thread: address and size. The 1D and 3D texture creation functions allocate their memory with one call and
/// then fill it from the initial data, so the size of the announcement after the creation is the size of that allocation.
thread_local u64 t_last_garlic_address = 0;
thread_local u64 t_last_garlic_size = 0;
} // namespace

/// N5b: the same, but with the update audit on the function runs here and the memory it cleared or filled (initial data, or a memset to zero) is announced after it
/// returns: the texture memory pointer is at object + 0x30 and its size at object + 0x38 (set by the allocation inside the initialization).
template <u32 Kind>
u64 PS4_SYSV_ABI ResourceTextureInitAnnounced(u64 object, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    NativeResources::NoteTextureObject(object);
    NativeRegistry::NoteTextureInitializing(object);
    static constexpr const char* Names[3] = {"ResourceTexture1D", "ResourceTexture2D", "ResourceTexture3D"};
    const u64 original = Core::GuestHooks::OriginalEntry(Names[Kind]);
    if (original == 0) {
        return 0;
    }
    if constexpr (Kind != 1) {
        // the 1D and 3D hooks sit on the creation functions (device, description, initial data, out), not on the object's initialization: the texture is `*out` after the call
        if (Core::A18::NoGuestOn() && Core::A18::FileTexture()) {
            Core::A18::CountReason(6);
            // level 3 (piece 3): a 3D file texture (JsTexture3D_Initialize 0x02476850: description a1 = width, height, depth, mips, format, usage, bind
            // + 0x18, cpu, misc + 0x20; memory from one JsDevice_AllocGpuMemory, never zero-filled) without initial data, UAV bind (0x80 / 0x20) or external
            // memory (misc 0x80000 / 0x20000) gets an address of our range; the loader's payload read then fills our volume image as for the 2D ones
            if (Kind == 2 && Core::A18::NoGuestLevel() >= 3 && a2 == 0 && a1 != 0 && (Rd<u32>(a1, 0x18) & 0xa0) == 0 && (Rd<u32>(a1, 0x20) & 0xa0000) == 0) {
                Core::A18::SetPhantomNext(true);
                Core::A18::CountReason(8);
            }
        }
        t_last_garlic_address = 0;
        const u64 created_result = reinterpret_cast<GuestFunction6>(original)(object, a1, a2, a3, a4, a5);
        Core::A18::SetPhantomNext(false);
        Guarded([&]() -> u64 {
            const u64 texture = a3 != 0 ? Rd<u64>(a3, 0) : 0;
            NativeDevice::NoteTextureCreated(texture); // note 114 (before its initial data is announced)
            const u64 memory = texture != 0 ? Rd<u64>(texture, 0x30) : 0;
            if (memory != 0 && memory == t_last_garlic_address && t_last_garlic_size != 0) {
                Core::TextureVersion::Bump(Rd<u64>(texture, 0x10)); // note 100
            }
            return 0;
        });
        return 0x8000000000000000ull | (created_result & 0x7fffffffffffffffull);
    }
    // A18 step 2: a file texture without the UAV flag that is a plain 2D texture (description a1: one layer + 0xc, one sample + 0x14, no UAV bind + 0x20 bit 0x80,
    // not a cube / external memory + 0x28 bits 0x4 / 0x80000; no initial data a2) gets an address that owns no memory (native_a18_phantom.cpp)
    // level 2 (piece 2): 2D arrays and cubes too (the payload holds every layer in the guest layout, which the payload upload copies as it would from memory)
    if (Core::A18::NoGuestOn() && Core::A18::FileTexture()) {
        Core::A18::CountStage(2);
        if (a1 != 0) {
            const u32 layers = Rd<u32>(a1, 0xc), misc = Rd<u32>(a1, 0x28);
            const bool array = layers != 1, cube = (misc & 0x4) != 0, samples = Rd<u32>(a1, 0x14) != 1, uav = (Rd<u32>(a1, 0x20) & 0x80) != 0,
                       external = (misc & 0x80000) != 0, initial = a2 != 0;
            const bool level2 = Core::A18::NoGuestLevel() >= 2;
            for (const auto& [why, reason] : std::initializer_list<std::pair<bool, int>>{{array, 0}, {cube, 1}, {samples, 2}, {uav, 3}, {external, 4}, {initial, 5}}) {
                if (why) {
                    Core::A18::CountReason(reason);
                }
            }
            if (!samples && !uav && !external && !initial && (level2 || (!array && !cube))) {
                Core::A18::SetPhantomNext(true);
                Core::A18::CountStage(3);
                if (array || cube) {
                    Core::A18::CountReason(7);
                }
            }
        }
    }
    // level 4 (step 3 piece 1): a render or depth target (bind + 0x20 bits 0x20 / 0x40) the CPU never touches (usage + 0x1c default, CPU access + 0x24 none,
    // no initial data, not external memory): its main surface gets an address of our range (our image is the only copy; the GPU makes its contents)
    if (Core::A18::NoGuestLevel() >= 4 && !Core::A18::FileTexture() && a2 == 0 && a1 != 0 &&
        (Rd<u32>(a1, 0x20) & (Core::A18::NoGuestLevel() >= 6 ? (0x20 | 0x40 | 0x80) : (0x20 | 0x40))) != 0 && // level 6: GPU-written (UAV) textures too
        Rd<u32>(a1, 0x1c) == 0 && Rd<u32>(a1, 0x24) == 0 && (Rd<u32>(a1, 0x28) & 0x80000) == 0) {
        Core::A18::SetPhantomTargetNext(true);
        Core::A18::CountReason(9);
    }
    const u64 result = reinterpret_cast<GuestFunction6>(original)(object, a1, a2, a3, a4, a5);
    Core::A18::SetPhantomNext(false);
    Core::A18::SetPhantomTargetNext(false);
    Guarded([&]() -> u64 {
        NativeDevice::NoteTextureCreated(object); // note 114 (before its initial data is announced)
        const u64 memory = Rd<u64>(object, 0x30);
        const u64 size = Rd<u64>(object, 0x38);
        if (memory != 0 && size != 0 && size <= (1ull << 32)) {
            Core::TextureVersion::Bump(Rd<u64>(object, 0x10)); // note 100
        }
        return 0;
    });
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

u64 PS4_SYSV_ABI ResourceBufferDestroyed(u64 object, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    NoteLife(1, ret);
    NativeResources::NoteBufferDestroyed(object);
    NativeRegistry::NoteBufferDestroyed(object);
    return 0;
}

/// Deleting destructor of a buffer object (FUN_0246dc80, vtable slot 1; the hook on 0x246db40 never fires, CPU frame map section 8). Runs on the render thread in the game's delayed-delete tick
/// (JsSwapChain_BeginFrame), just before the block goes back to Gomalloc: the immutable registry forgets the object here, so no later bind is served from a dead entry.
/// TLG_UNREGISTER_ON_DELETE=0 turns it off (A/B). Counters in /stats `unregister_at_delete`.
u64 PS4_SYSV_ABI ResourceBufferDeleted(u64 object, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static const bool on = [] { const char* e = std::getenv("TLG_UNREGISTER_ON_DELETE"); return e == nullptr || std::atoi(e) != 0; }();
    static std::atomic<u64> calls{0}, had_entry{0};
    const u64 n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (on && object != 0) {
        if (NativeResources::NoteBufferDestroyed(object)) {
            had_entry.fetch_add(1, std::memory_order_relaxed);
        }
        NativeRegistry::NoteBufferDestroyed(object);
    }
    if ((n & 255) == 1) {
        Core::DebugServer::Publish("unregister_at_delete", nlohmann::json{{"enabled", on}, {"destructor_calls", n}, {"calls_with_an_immutable_entry", had_entry.load(std::memory_order_relaxed)}});
    }
    return 0; // the original runs
}

/// FUN_0247e510(device context): the scratch barrier unit as a function (see SweepSyncPackets): nothing to write.
u64 PS4_SYSV_ABI SkipWaitComputeDone(u64 ctx, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0) {
        return 0;
    }
    Live().barrier_calls_skipped.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// Constant update engine entry points of the engine's GNM layer (FUN_0249fe90 setConstantBuffer, FUN_0249fa60 setBuffer, FUN_0249f630 setTexture,
/// FUN_024a0a10 user resource table): which call site gives a shader which resource (native registry, call census).
template <u32 Kind>
u64 PS4_SYSV_ABI CueCall(u64 cue, u64 stage, u64 slot, u64 descriptor, u64 a4, u64 a5, u64 ret) {
    if (!NativeRegistry::enabled.load(std::memory_order_relaxed)) {
        return 0;
    }
    Guarded([&] {
        const u64 caller = ret - ImageBase() + 0x1000000;
        if (Kind == 3) {
            // (cue, stage, table pointer, dwords)
            NativeRegistry::NoteCueCall(Kind, caller, static_cast<u32>(stage), 0, slot, descriptor);
            return u64{0};
        }
        if (descriptor == 0) {
            return u64{0};
        }
        const u32 d0 = Rd<u32>(descriptor, 0), d1 = Rd<u32>(descriptor, 4), d2 = Rd<u32>(descriptor, 8);
        if (Kind == 2) {
            NativeRegistry::NoteCueCall(Kind, caller, static_cast<u32>(stage), static_cast<u32>(slot), (u64{d0} | (u64{d1 & 0xff} << 32)) << 8, 0);
        } else {
            const u64 stride = (d1 >> 16) & 0x3fff;
            NativeRegistry::NoteCueCall(Kind, caller, static_cast<u32>(stage), static_cast<u32>(slot), u64{d0} | (u64{d1 & 0xfff} << 32), stride != 0 ? stride * d2 : d2);
        }
        return u64{0};
    });
    return 0;
}

/// FUN_01c92f30(render device, device context, primitive, helper): the per-primitive resource binding of the Z / G-buffer / forward passes. Only notes the render device.
u64 PS4_SYSV_ABI PrimitiveBind(u64 render_device, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (NativeRegistry::enabled.load(std::memory_order_relaxed) && render_device != 0) {
        NativeRegistry::SetRenderDevice(render_device);
    }
    return 0;
}

/// Note 106 bound (debug, TLG_VKB_PASS_TIMES=1): each engine pass function (Z, G-buffer, forward, decal) runs inside its hook, timed from entry to exit on the calling thread,
/// with the draws and dispatches taken while it ran. What a rewrite of a pass's submission could remove at most. /stats key pass_times (cumulative).
bool PassTimesOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_PASS_TIMES"); return e != nullptr && e[0] == '1'; }();
    return on;
}
struct PassStat {
    std::atomic<u64> calls{0}, ns{0}, draws{0}, dispatches{0};
};
PassStat g_pass_stats[4];
constexpr const char* PassNames[4] = {"zpass", "gbuffer", "forward", "decal"};
template <typename Run>
u64 MeasurePass(u32 pass, Run&& run) {
    const u64 d0 = Vkb::draws.load(std::memory_order_relaxed) + Vkb::inline_draws.load(std::memory_order_relaxed);
    const u64 x0 = Vkb::dispatches.load(std::memory_order_relaxed) + Vkb::indirect_dispatches.load(std::memory_order_relaxed);
    const auto t0 = std::chrono::steady_clock::now();
    const u64 result = run();
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    PassStat& s = g_pass_stats[pass];
    const u64 n = s.calls.fetch_add(1, std::memory_order_relaxed) + 1;
    s.ns.fetch_add(ns, std::memory_order_relaxed);
    s.draws.fetch_add(Vkb::draws.load(std::memory_order_relaxed) + Vkb::inline_draws.load(std::memory_order_relaxed) - d0, std::memory_order_relaxed);
    s.dispatches.fetch_add(Vkb::dispatches.load(std::memory_order_relaxed) + Vkb::indirect_dispatches.load(std::memory_order_relaxed) - x0, std::memory_order_relaxed);
    if ((n & 63) == 1) {
        nlohmann::json out = nlohmann::json::object();
        for (u32 i = 0; i < 4; ++i) {
            out[PassNames[i]] = {{"calls", g_pass_stats[i].calls.load()}, {"ms", static_cast<double>(g_pass_stats[i].ns.load()) / 1e6},
                                 {"draws", g_pass_stats[i].draws.load()}, {"dispatches", g_pass_stats[i].dispatches.load()}};
        }
        Core::DebugServer::Publish("pass_times", std::move(out));
    }
    return result;
}
template <typename Run>
u64 TimedPass(u32 pass, Run&& run) {
    return 0x8000000000000000ull | (MeasurePass(pass, run) & 0x7fffffffffffffffull);
}
using GuestFn7 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
using GuestFn9 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64);

/// RenderDev_DrawZPass(render device, pass description): the cascade generator takes the pass over when it can; otherwise the engine's loop runs.
u64 RunZPassHook(u64 render_device, u64 desc, u64 a2, u64 a3, u64 a4, u64 a5) {
    if (NativeZPassGen::Enabled()) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("DrawZPass");
        // R7 step A: the generator's cascade passes in record mode too (its draws reach our handler directly), batched per pass
        static const bool record_mode_gen = [] { const char* e = std::getenv("TLG_VKB_RECORD"); return e == nullptr || e[0] != '0'; }();
        const u32 gen_view = static_cast<u32>(Rd<u64>(desc, 8));
        const bool mark = record_mode_gen && (gen_view == 1 || gen_view == 2);
        if (mark) {
            Core::Vkb::Graphics::SetDepthPass(true);
        }
        const bool handled = NativeZPassGen::HandlePass(render_device, desc, loop_entry);
        if (mark) {
            Core::Vkb::Graphics::SetDepthPass(false);
            Core::Vkb::Graphics::FlushBatch();
        }
        if (handled) {
            return 1;
        }
    }
    if (const int test = Vkb::ZPassTest(); test != 0) {
        const u32 view = static_cast<u32>(Rd<u64>(desc, 8));
        if (view == 1 || view == 2) {
            if (test == 1) {
                return 0x8000000000000000ull;
            }
            static const u64 original = Core::GuestHooks::OriginalEntry("DrawZPass");
            Vkb::t_drop_draws = true;
            reinterpret_cast<GuestDraw6>(original)(render_device, desc, a2, a3, a4, a5);
            Vkb::t_drop_draws = false;
            return 0x8000000000000000ull;
        }
    }
    static const bool record_mode = [] { const char* e = std::getenv("TLG_VKB_RECORD"); return e == nullptr || e[0] != '0'; }(); // scene on the GPU R3: the cascades
    if (static const bool depth_census = [] { const char* e = std::getenv("TLG_VKB_DEPTH_CENSUS"); return e != nullptr && e[0] == '1'; }(); depth_census || record_mode || NativeZPassGen::R7CensusOn()) {
        const u32 view = static_cast<u32>(Rd<u64>(desc, 8));
        if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawZPass"); (view == 1 || view == 2) && original != 0) { // note 109 census
            if (NativeZPassGen::R7CensusOn()) {
                NativeZPassGen::R7Predict(render_device, desc);
            }
            Core::Vkb::Graphics::SetDepthPass(true);
            reinterpret_cast<GuestDraw6>(original)(render_device, desc, a2, a3, a4, a5);
            Core::Vkb::Graphics::SetDepthPass(false);
            if (NativeZPassGen::R7CensusOn()) {
                NativeZPassGen::R7Finish();
            }
            Core::Vkb::Graphics::FlushBatch(); // R3b: the pass's batch
            return 0x8000000000000000ull;
        }
    }
    if (NativeZPassGen::ZPassCensusOn()) { // note 107 census: the pass scanned read only, then the engine's loop runs and is counted
        if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawZPass"); original != 0) {
            NativeZPassGen::ZPassCensus(render_device, desc, [&] {
                const u64 d0 = Vkb::draws.load(std::memory_order_relaxed) + Vkb::inline_draws.load(std::memory_order_relaxed);
                const auto t0 = std::chrono::steady_clock::now();
                reinterpret_cast<GuestDraw6>(original)(render_device, desc, a2, a3, a4, a5);
                return std::pair<u64, u64>{Vkb::draws.load(std::memory_order_relaxed) + Vkb::inline_draws.load(std::memory_order_relaxed) - d0,
                                           static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count())};
            });
            return 0x8000000000000000ull;
        }
    }
    return 0;
}

u64 PS4_SYSV_ABI ZPassEnter(u64 render_device, u64 desc, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (!PassTimesOn()) {
        return RunZPassHook(render_device, desc, a2, a3, a4, a5);
    }
    // Include generated and recorded cascades, including the end-of-pass batch flush.
    return MeasurePass(0, [&]() -> u64 {
        const u64 handled = RunZPassHook(render_device, desc, a2, a3, a4, a5);
        if (handled != 0) {
            return handled;
        }
        static const u64 original = Core::GuestHooks::OriginalEntry("DrawZPass");
        if (original == 0) {
            return 0;
        }
        const u64 result = reinterpret_cast<GuestDraw6>(original)(render_device, desc, a2, a3, a4, a5);
        return result | 0x8000000000000000ull;
    });
}

/// C4: the scene's per object constant slots. `FUN_01e05330(float, frameData, ...)` takes the next slot of a ring (`DAT_069b1630`, three groups of 8192 slot objects, the group
/// in `DAT_069b1678`; the consumed count is `frameData + 0x31ea4`) and writes the object's constants straight into the slot's buffer memory (`slot + 0x130` is the D3D buffer,
/// its `+0x30` the memory, 0x130 bytes, the stamp at `+0xd0` is the write the update audit saw first), with no Map in between. The buffers' memory is one block, 0x140 bytes apart
/// and descending. (Its announcement to the old update audit was deleted on 2026-11-20, backend note 102; the slot ring below uses the same globals.)
namespace {
constexpr u64 SceneSlotRingGhidra = 0x69b1630, SceneSlotGroupGhidra = 0x69b1678;
} // namespace

// ---- TLG_SLOT_RING=1 (memory-ownership-plan 0b, slot groups at the root) ------------------------------------------------------------------------------------------------
// The scene's per object constant slots (three groups of 8192 slot buffers, 0x130 bytes) are written in place by FUN_01e05330 and FUN_01e07330 on the thread that fills the frame
// data; a group comes back after 3 frames, while the raster thread (game two frames ahead) may still read it. Instead of waiting at the group switch (the removed TLG_SLOT_GATE), each slot
// the call took is copied, after the call, into a fresh block of the frame ring and the slot buffer's descriptor points there (as TLG_LIGHT_RING does for the lights): the draw
// recorded later binds the block, and the next frame's write into the slot's own memory touches nothing a frame in flight reads.
// Check (slot_blocks.h, off by default): the slots copied are compared with their memory again before the next call and at the group switch; a difference means a write after the
// copy (lost to the draw). It was the only reader of the copies on the CPU, and the reason they were kept in normal memory (issue 81).
namespace {
bool SlotRingOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_SLOT_RING"); return e == nullptr || e[0] != '0'; }(); // LEGACY(slot_ring): default on since 2026-11-11 (review notes A3), =0 old path
    return on;
}
struct SlotCopy {
    u64 memory, block;
    u32 size, slot;
};
std::mutex g_slot_ring_mutex;
std::vector<SlotCopy> g_slot_copies; ///< slots copied since the last check (under g_slot_ring_mutex)
std::atomic<bool> g_slot_copies_any{false}; ///< the list is not empty
std::atomic<u64> c_sr_calls{0}, c_sr_slots{0}, c_sr_bytes{0}, c_sr_skipped{0}, c_sr_alloc_failed{0}, c_sr_checked{0}, c_sr_changed{0}, c_sr_group_reset{0};

void SlotRingCheck(const char* where) {
    if (!g_slot_copies_any.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<SlotCopy> copies;
    {
        std::scoped_lock lock{g_slot_ring_mutex};
        copies.swap(g_slot_copies);
        g_slot_copies_any.store(false, std::memory_order_relaxed);
    }
    if (!Core::SlotBlocks::check.load(std::memory_order_relaxed)) {
        return; // (just switched off: what was noted before is dropped)
    }
    for (const SlotCopy& c : copies) {
        c_sr_checked.fetch_add(1, std::memory_order_relaxed);
        const u8* now = reinterpret_cast<const u8*>(c.memory);
        const u8* then = reinterpret_cast<const u8*>(c.block);
        if (std::memcmp(now, then, c.size) == 0) {
            continue;
        }
        c_sr_changed.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<u32> examples{0};
        if (examples.fetch_add(1, std::memory_order_relaxed) < 24) {
            u32 off = 0;
            while (off < c.size && now[off] == then[off]) {
                ++off;
            }
            Core::RareEvents::Note("slot_ring_written_after_copy", fmt::format("slot {} memory {:#x}: first differing byte at +{:#x} (checked {})", c.slot, c.memory, off, where));
        }
    }
}

/// The blocks in graphics memory are cut out of 64 KB pieces of the frame ring: the engine's allocator takes at least 0x440 bytes more than asked for, every time, and one lock and one
/// engine call each. A new frame starts a new piece (the allocator's frame index at + 8, 0 to 2, moves at the frame's end; the engine's frame counter at device + 0x10240), so no block is older
/// in the ring than one allocated by itself. The workers that fill the next frame's data take them while the render thread may still end the frame before: such a block counts to that earlier
/// frame, as the light, skin and recording redirects' do. Its bytes are only written again after a whole lap of the ring (64 MB; the frames in flight held at most 28 MB in the heaviest save).
struct SlotPiece {
    u64 at = 0, end = 0, allocator = 0;
    u32 index = 0, frame = 0;
};
thread_local SlotPiece t_slot_piece{};
std::atomic<u64> c_sr_pieces{0};
u64 SlotBlock(u64 alloc_entry, u64 device, u64 allocator, u32 size) {
    constexpr u64 PieceBytes = 64 * 1024, Line = 64;
    SlotPiece& p = t_slot_piece;
    const u32 index = Rd<u32>(allocator, 8), frame = Rd<u32>(device, 0x10240);
    const u64 need = (size + Line - 1) & ~(Line - 1);
    if (p.at + need > p.end || p.allocator != allocator || p.index != index || p.frame != frame) {
        const u64 piece = LockedFrameAlloc(alloc_entry, allocator, PieceBytes, Line);
        if (piece == 0) {
            p = {};
            return 0;
        }
        p = {piece, piece + PieceBytes, allocator, index, frame};
        c_sr_pieces.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 block = p.at;
    p.at += need;
    return block;
}

void SlotRingCopy(u32 group, u32 first, u32 upto) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    if (base == 0 || group >= 3 || upto <= first || upto > 8192) {
        return;
    }
    Guarded([&]() -> u64 {
        const u64 holder = Rd<u64>(base + 0x6b03558 - 0x1000000, 0);
        const u64 allocator = holder != 0 ? Rd<u64>(holder, 0x10238) : 0;
        if (allocator == 0) {
            return 0;
        }
        static const u64 alloc_original = Core::GuestHooks::OriginalEntry("AllocFrameGarlic");
        const u64 alloc_entry = alloc_original != 0 ? alloc_original : base + 0x2476350 - 0x1000000;
        const u64 ring = Rd<u64>(base + SceneSlotRingGhidra - 0x1000000, static_cast<u64>(group) * 0x18);
        if (!IsHeapPointer(ring)) {
            return 0;
        }
        const bool check = Core::SlotBlocks::check.load(std::memory_order_relaxed), host_side = !Core::Vkb::On() || !Core::SlotBlocks::vram.load(std::memory_order_relaxed); // (the old engine: one block each, as before)
        std::vector<SlotCopy> made; // (check only)
        u64 slots = 0, bytes = 0;
        for (u32 i = first; i < upto; ++i) {
            const u64 slot = Rd<u64>(ring, static_cast<u64>(i) * 8);
            const u64 buffer = IsHeapPointer(slot) ? Rd<u64>(slot, 0x130) : 0;
            if (!IsHeapPointer(buffer)) {
                c_sr_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 memory = Rd<u64>(buffer, 0x30);
            const u32 size = Rd<u32>(buffer, 0x180);
            if (memory == 0 || size == 0 || size > 0x1000) {
                c_sr_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            t_host_side_alloc = host_side;
            const u64 block = host_side ? LockedFrameAlloc(alloc_entry, allocator, size, 0x10) : SlotBlock(alloc_entry, holder, allocator, size);
            t_host_side_alloc = false;
            if (block == 0) {
                c_sr_alloc_failed.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            std::memcpy(reinterpret_cast<void*>(block), reinterpret_cast<const void*>(memory), size);
            Wr<u32>(buffer, 0x60, static_cast<u32>(block));
            Wr<u32>(buffer, 0x64, static_cast<u32>(block >> 32) & 0xfffu | 0x100000u);
            Wr<u32>(buffer, 0x6c, 0x20077facu);
            Wr<u32>(buffer, 0x68, (size + 0xfu) >> 4);
            const s64 version = reinterpret_cast<std::atomic<s64>*>(holder + 0x302a0)->fetch_add(1);
            Wr<s64>(buffer, 0x160, version);
            ++slots, bytes += size;
            if (check) {
                made.push_back({memory, block, size, i});
            }
        }
        c_sr_slots.fetch_add(slots, std::memory_order_relaxed);
        c_sr_bytes.fetch_add(bytes, std::memory_order_relaxed);
        if (!made.empty()) {
            std::scoped_lock lock{g_slot_ring_mutex};
            if (g_slot_copies.size() < 20000) {
                g_slot_copies.insert(g_slot_copies.end(), made.begin(), made.end());
            }
            g_slot_copies_any.store(true, std::memory_order_release);
        }
        return 0;
    });
    const u64 n = c_sr_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & 1023) == 1) {
        Core::DebugServer::Publish("slot_ring", {{"calls", n}, {"slots_copied", c_sr_slots.load()}, {"bytes_copied", c_sr_bytes.load()}, {"skipped", c_sr_skipped.load()},
                                                 {"ring_allocation_failed", c_sr_alloc_failed.load()}, {"slots_checked", c_sr_checked.load()},
                                                 {"slots_written_after_the_copy", c_sr_changed.load()}, {"group_resets_seen", c_sr_group_reset.load()}});
    }
}

/// LEGACY(TLG_LEGACY_ENGINE_CALL_ARGS): =1 runs the two slot writers with their six register arguments only (the state before 2026-12-25, issue 61).
bool SlotRingLegacyArgs() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_CALL_ARGS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

/// Runs the slot writer `name` itself (`run(its address)` makes the call) and copies the slots it took (count at frame data + 0x31ea4, same group);
/// false: the original runs as usual
template <typename Run>
bool SlotRingRun(const char* name, u64 frame, Run&& run) {
    if (!SlotRingOn() || !IsHeapPointer(frame)) {
        return false;
    }
    const u64 original = Core::GuestHooks::OriginalEntry(name);
    const VAddr base = image_base.load(std::memory_order_relaxed);
    if (original == 0 || base == 0) {
        return false;
    }
    SlotRingCheck("next call");
    const u32 group = Rd<u32>(base + SceneSlotGroupGhidra - 0x1000000, 0);
    const u32 before = Rd<u32>(frame, 0x31ea4);
    run(original);
    const u32 after = Rd<u32>(frame, 0x31ea4);
    const u32 group_after = Rd<u32>(base + SceneSlotGroupGhidra - 0x1000000, 0);
    if (group_after != group || after < before) {
        c_sr_group_reset.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    SlotRingCopy(group, before, after);
    return true;
}
} // namespace

namespace {
std::atomic<u64> c_again_runs{0}, c_again_blocks{0}, c_again_different{0};
} // namespace
/// slot_blocks.h, `again`: a repeated moment does not write its slots again, so without this its blocks stay where they were when it was first drawn. All three groups (which one the
/// moment belongs to does not matter): a slot whose block still holds its bytes gets a new block; any other is left alone and counted.
void SlotBlocksAgain(u64 frame) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    if (!Core::SlotBlocks::again.exchange(false, std::memory_order_relaxed) || !SlotRingOn() || base == 0 || !IsHeapPointer(frame)) {
        return;
    }
    const u32 count = std::min<u32>(Rd<u32>(frame, 0x31ea4), 8192);
    for (u32 group = 0; group < 3; ++group) {
        const u64 ring = Rd<u64>(base + SceneSlotRingGhidra - 0x1000000, static_cast<u64>(group) * 0x18);
        for (u32 i = 0; IsHeapPointer(ring) && i < count; ++i) {
            const u64 slot = Rd<u64>(ring, static_cast<u64>(i) * 8), buffer = IsHeapPointer(slot) ? Rd<u64>(slot, 0x130) : 0;
            if (!IsHeapPointer(buffer)) {
                continue;
            }
            const u64 memory = Rd<u64>(buffer, 0x30), block = static_cast<u64>(Rd<u32>(buffer, 0x60)) | static_cast<u64>(Rd<u32>(buffer, 0x64) & 0xffu) << 32;
            const u32 size = Rd<u32>(buffer, 0x180);
            if (memory == 0 || block == 0 || block == memory || size == 0 || size > 0x1000) {
                continue;
            }
            if (std::memcmp(reinterpret_cast<const void*>(memory), reinterpret_cast<const void*>(block), size) != 0) {
                c_again_different.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            SlotRingCopy(group, i, i + 1);
            c_again_blocks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    c_again_runs.fetch_add(1, std::memory_order_relaxed);
}
nlohmann::json SlotBlocksReport() {
    return {{"pieces", c_sr_pieces.load()}, {"check", Core::SlotBlocks::check.load()}, {"vram", Core::SlotBlocks::vram.load()}, {"slots_copied", c_sr_slots.load()}, {"bytes_copied", c_sr_bytes.load()},
            {"ring_allocation_failed", c_sr_alloc_failed.load()}, {"slots_checked", c_sr_checked.load()}, {"slots_written_after_the_copy", c_sr_changed.load()},
            {"again_runs", c_again_runs.load()}, {"again_blocks", c_again_blocks.load()}, {"again_different", c_again_different.load()}};
}

/// Mid hook at 0x1d18266 (`FUN_01d169b0`, inside `group = (group + 1) % 3`: rax holds the old group, the store comes 17 bytes later; 0x1d1827d was refused, a call follows after 4 bytes):
/// the slot ring's check at the group switch (the old `TLG_SLOT_GATE` wait that stood here is gone: the slot ring copies the slots instead).
u64 PS4_SYSV_ABI SceneGroupAdvanceHook(Core::GuestHooks::MidContext* ctx) {
    (void)ctx;
    if (SlotRingOn()) {
        SlotRingCheck("group switch");
    }
    return 0;
}

/// A1 level 2: our BuildBatches (native_scene_draw.cpp) run inside the same slot ring copy as the engine's 0x01e05330 under its hook.
void SlotRingAround(u64 frame, void (*body)(void*), void* ctx) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    if (!SlotRingOn() || !IsHeapPointer(frame) || base == 0) {
        body(ctx);
        return;
    }
    SlotRingCheck("next call");
    const u32 group = Rd<u32>(base + SceneSlotGroupGhidra - 0x1000000, 0);
    const u32 before = Rd<u32>(frame, 0x31ea4);
    body(ctx);
    const u32 after = Rd<u32>(frame, 0x31ea4);
    const u32 group_after = Rd<u32>(base + SceneSlotGroupGhidra - 0x1000000, 0);
    if (group_after != group || after < before) {
        c_sr_group_reset.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    SlotRingCopy(group, before, after);
}

/// The ring copy of slots `first` to `upto` - 1, on any thread (the new engine's portions; the slots are given out already)
void SlotRingRange(u64 frame, u32 first, u32 upto) {
    const VAddr base = image_base.load(std::memory_order_relaxed);
    if (upto <= first || !SlotRingOn() || !IsHeapPointer(frame) || base == 0) {
        return;
    }
    SlotRingCopy(Rd<u32>(base + SceneSlotGroupGhidra - 0x1000000, 0), first, upto);
}
void SlotRingNextCall() {
    if (SlotRingOn()) {
        SlotRingCheck("next call");
    }
}

u64 PS4_SYSV_ABI SceneSlotWrites(u64 frame, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret, u64 caller_rsp) {
    (void)ret;
    if (SlotRingRun("SceneSlotWrites", frame, [&](u64 original) {
            if (SlotRingLegacyArgs()) {
                reinterpret_cast<GuestDraw6>(original)(frame, a1, a2, a3, a4, a5);
                return;
            }
            const float distance = *reinterpret_cast<const float*>(caller_rsp - 224); // xmm0, saved by the call stub (native_hooks.cpp EmitCallStub)
            reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, float)>(original)(frame, a1, a2, a3, a4, a5, distance);
        })) {
        return 0x8000000000000000ull;
    }
    return 0;
}

/// L3: `FUN_01e07330(frame data, kind, flag, a4, object, matrix source, a7)` is the second writer of the scene slot ring: for `kind != 0x14` it takes the next slot (count at `[frame data + 0x31ea4]`)
/// and stores 0x8c bytes of matrix products straight into the slot's buffer memory, with no Map. Announced here, before the function runs, with the same one slot lookahead as the hook of
/// `FUN_01e05330` (before this hook it was only announced one frame late, by the next call of that function or by the frame start flush).
namespace {
thread_local std::vector<std::array<u64, 6>>* t_matrix_call_log = nullptr;
} // namespace
/// A1 level 2 check: the calls of 0x01e07330 on this thread are logged into `log` while it is set (nullptr ends it).
void SetMatrixCallLog(std::vector<std::array<u64, 6>>* log) {
    t_matrix_call_log = log;
}

u64 PS4_SYSV_ABI SceneSlotWritesMatrices(u64 frame, u64 kind, u64 a1, u64 a2, u64 a3, u64 a4, u64 ret, u64 caller_rsp) {
    if (t_matrix_call_log != nullptr) {
        t_matrix_call_log->push_back({frame, kind, a1, a2, a3, a4});
    }
    (void)ret;
    static std::atomic<u64> calls{0}, slot_calls{0};
    const u64 n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((kind & 0xffffffffull) != 0x14) {
        slot_calls.fetch_add(1, std::memory_order_relaxed);
    }
    if ((n & 255) == 1) {
        Core::DebugServer::Publish("scene_slot_matrix_writer", {{"calls", n}, {"calls_that_take_a_slot", slot_calls.load()}, {"note", "FUN_01e07330, announced before it runs (L3)"}});
    }
    if ((kind & 0xffffffffull) != 0x14 && SlotRingRun("SceneSlotWritesMatrices", frame, [&](u64 original) {
            if (SlotRingLegacyArgs()) {
                reinterpret_cast<GuestDraw6>(original)(frame, kind, a1, a2, a3, a4);
                return;
            }
            const u64 start = *reinterpret_cast<const u64*>(caller_rsp); // the seventh argument (the first vertex) lies on the caller's stack
            reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(original)(frame, kind, a1, a2, a3, a4, start);
        })) {
        return 0x8000000000000000ull;
    }
    return 0;
}

/// Note 81 (the tint bug): the engine streams level data straight into resource memory through its file layer (a class over libSceFios2; Ghidra 2026-11-16):
///   `FUN_01f45db0(fs, fh, buf, len)`            synchronous read: `sceFiosFHReadSync(0, fh, buf, len)`, the bytes are there when it returns
///   `FUN_01f45e20(fs, fh, offset, buf, len)`    asynchronous read: `sceFiosFHPread(attr, fh, buf, len, offset)`, attr = {callback FUN_01f461f0, context fs,
///                                               user tag (+0x1c) fh}; Fios copies the bytes in later on its own thread
///   `FUN_01f461f0(fs, op, event, error)`        the completion callback (event 1: done; it deletes the op)
/// A texture copied before its read finished keeps the old bytes (the probe volumes of the lighting pass: magenta / green / red ambient light). When a read ends,
/// every texture over its range gets its contents again (Core::Vkb::MemoryLoaded): one event per read, no memory tracking.
namespace FileLoads {
struct Pending {
    u32 fh;
    u64 buf, len, ns;
};
std::mutex mutex;
std::vector<Pending> pending;
std::atomic<u64> c_sync{0}, c_async{0}, c_done{0}, c_done_single{0}, c_done_scanned{0}, c_done_unmatched{0}, c_done_error{0}, c_textures{0}, c_dropped{0};
std::atomic<s32> scan_offset{-1}; ///< where the op keeps its buffer, relative to its attributes (found at run time, logged once)
std::atomic<u64> c_gnf_payload_reads{0};
/// A18 step 3: an async read into address-less memory goes to a host buffer (keyed by its pointer, the buffer the read was given); its completion hands the
/// bytes to the backend for the address-less range (under `mutex`)
struct Redirect {
    u64 phantom;
    std::unique_ptr<std::vector<u8>> host;
};
std::unordered_map<u64, Redirect> redirects;
void Loaded(u64 buf, u64 len, bool gnf_payload = false) {
    c_textures.fetch_add(Core::Vkb::MemoryLoaded(buf, len, gnf_payload), std::memory_order_relaxed);
    static std::atomic<u32> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) % 32 == 0) { // /stats key file_loads
        Core::DebugServer::Publish("file_loads", nlohmann::json{{"sync_reads", c_sync.load()}, {"async_reads", c_async.load()}, {"async_done", c_done.load()},
                                                                {"done_single", c_done_single.load()}, {"done_scanned", c_done_scanned.load()},
                                                                {"done_unmatched", c_done_unmatched.load()}, {"done_with_error", c_done_error.load()},
                                                                {"pending_dropped", c_dropped.load()}, {"texture_uploads", c_textures.load()},
                                                                {"buffer_at_attr_offset", scan_offset.load()},
                                                                {"gnf_payload_reads", c_gnf_payload_reads.load()}});
    }
}
} // namespace FileLoads

/// A18 step 2: call hook at JsTex_CreateResourceFromGnmTexture 0x02495f20 (device, GNF header, ..., out, flags r8): from the file loader's call (return 0x01c984c3) with
/// flags without the UAV bit (0x80), the creation runs marked as a file texture (the 2D initialization then decides).
u64 PS4_SYSV_ABI A18FileTexture(u64 a0, u64 a1, u64 a2, u64 a3, u64 flags, u64 a5, u64 ret) {
    if (Core::A18::NoGuestOn()) {
        Core::A18::CountStage(0);
    }
    if (!Core::A18::NoGuestOn() || ret != ImageBase() + (0x01c984c3 - 0x1000000) || (flags & 0x80) != 0) {
        return 0;
    }
    static const u64 original = Core::GuestHooks::OriginalEntry("A18FileTexture");
    if (original == 0) {
        return 0;
    }
    Core::A18::CountStage(1);
    Core::A18::SetFileTexture(true);
    const u64 result = reinterpret_cast<GuestFunction6>(original)(a0, a1, a2, a3, flags, a5);
    Core::A18::SetFileTexture(false);
    return (1ull << 63) | (result & 0x7fffffffffffffffull);
}
/// A18 step 2: mid hook at 0x0249877b in JsTexture2D_Initialize (rax = the texture, its memory + 0x30): the zero fill (memset at 0x02498784) of an address-less
/// texture is skipped (rbx = 0 as the code before the call sets it).
u64 PS4_SYSV_ABI A18SkipZeroFill(Core::GuestHooks::MidContext* c) {
    if (!Core::A18::IsPhantom(Rd<u64>(c->rax, 0x30))) {
        return 0;
    }
    c->rbx = 0;
    Core::A18::CountMemsetSkipped();
    return ImageBase() + (0x02498789 - 0x1000000);
}
/// A18 step 2: mid hook at 0x01c98527, the argument setup of the loader's payload read (0x01c98536, file vtable + 0x18: file r12, rbx, the texture's memory rdx,
/// bytes ecx; the size is kept at [rbp - 0x298] for the check after): for an address-less texture the file is read into a host buffer, our image gets its
/// contents from it, and the registers and the size slot are as after the call (rax the read's result), continuing at 0x01c98539.
u64 PS4_SYSV_ABI A18PayloadRead(Core::GuestHooks::MidContext* c) {
    if (!Core::A18::IsPhantom(c->rdx)) {
        // issue 193: a light grid (a 3D texture with the UAV flag) keeps its memory and is created before this read. Its image can already have been copied
        // from the unfilled memory, so the end of the read hands it its contents (Core::Vkb::VolumeFileRead). Every other texture: the engine's own call.
        const u64 memory = c->rdx, size = c->rcx & 0xffffffffull;
        if (!Core::Vkb::On()) {
            return 0;
        }
        static const u32 delay_ms = [] { const char* e = std::getenv("TLG_VKB_VOLUME_READ_DELAY_MS"); return e != nullptr ? static_cast<u32>(std::strtoul(e, nullptr, 10)) : 0u; }();
        if (delay_ms != 0) { // debug: a slow disk, to show a copy made before the read
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        }
        c->rdi = c->r12;
        c->rsi = c->rbx;
        c->rcx = size;
        *reinterpret_cast<u64*>(c->rbp - 0x298) = size;
        c->rax = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Rd<u64>(Rd<u64>(c->rdi, 0), 0x18))(c->rdi, c->rsi, memory, size);
        if (c->rax == size) {
            Core::Vkb::VolumeFileRead(memory, size);
        }
        return ImageBase() + (0x01c98539 - 0x1000000);
    }
    const u64 bytes = c->rcx & 0xffffffffull;
    c->rdi = c->r12;
    c->rsi = c->rbx;
    c->rcx = bytes;
    *reinterpret_cast<u64*>(c->rbp - 0x298) = bytes;
    std::vector<u8> host(static_cast<size_t>(bytes));
    const u64 read = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Rd<u64>(Rd<u64>(c->rdi, 0), 0x18))(c->rdi, c->rsi, reinterpret_cast<u64>(host.data()), bytes);
    c->rax = read;
    const bool whole = read == bytes;
    Core::A18::CountPayload(read, whole);
    if (!whole) {
        TLG_RARE("a18_payload_short", "a texture file gave {} of {} bytes", read, bytes);
    }
    if (read != 0 && read <= bytes) { // a short file: what it has, the rest zero (as the engine's zero filled memory would hold)
        Core::Vkb::MemoryLoaded(c->rdx, bytes, true, host.data());
    }
    return ImageBase() + (0x01c98539 - 0x1000000);
}

/// A18 step 3: mid hook at 0x01e2026d in Asset_LoadCdatBuffer 0x01e20000: after the file read into a new index buffer whose size was rounded up to 4 bytes, the
/// engine writes a zero word at its end ([r14 + 0x30] + 2 * (([rbp - 0x1050] >> 1) - 1), 0x01e2027b). For an address-less buffer the zero goes into its device
/// buffer; the code continues at 0x01e20281 (rax / rcx as the engine leaves them; nothing after reads them).
u64 PS4_SYSV_ABI A18PadWord(Core::GuestHooks::MidContext* c) {
    const u64 memory = Rd<u64>(c->r14, 0x30);
    if (!Core::A18::IsPhantom(memory)) {
        return 0;
    }
    const u32 index = (Rd<u32>(c->rbp - 0x1050, 0) >> 1) - 1;
    const u16 zero = 0;
    Core::Vkb::MemoryLoaded(memory + 2ull * index, 2, false, reinterpret_cast<const u8*>(&zero));
    c->rax = memory;
    c->rcx = index;
    return ImageBase() + (0x01e20281 - 0x1000000);
}

u64 PS4_SYSV_ABI FileReadSync(u64 fs, u64 fh, u64 buf, u64 len, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry("FileReadSync");
    if (!Core::Vkb::On() || original == 0) {
        return 0;
    }
    if (Core::A18::IsPhantom(buf) && len != 0) { // A18 step 3: a read into address-less memory goes to a host buffer, its bytes to the backend
        std::vector<u8> host(static_cast<size_t>(len));
        const u64 got = reinterpret_cast<GuestFunction6>(original)(fs, fh, reinterpret_cast<u64>(host.data()), len, a4, a5);
        FileLoads::c_sync.fetch_add(1, std::memory_order_relaxed);
        Core::A18::CountRedirectedRead(false, got);
        if (got != 0 && got <= len) {
            Core::Vkb::MemoryLoaded(buf, got, false, host.data());
        }
        return 0x8000000000000000ull | (got & 0x7fffffffffffffffull);
    }
    const u64 result = reinterpret_cast<GuestFunction6>(original)(fs, fh, buf, len, a4, a5);
    FileLoads::c_sync.fetch_add(1, std::memory_order_relaxed);
    if (buf != 0 && result != 0) {
        // This return site is after the GNF texel read, rather than the header read.
        constexpr u64 GnfPayloadReturn = 0x01c98539 - 0x1000000;
        const bool gnf = result == len && ret == ImageBase() + GnfPayloadReturn;
        if (gnf) {
            FileLoads::c_gnf_payload_reads.fetch_add(1, std::memory_order_relaxed);
        }
        static const bool stage_gnf = [] {
            const char* mode = std::getenv("TLG_VKB_A18_GNF_STAGING");
            return mode != nullptr && mode[0] == '1';
        }();
        FileLoads::Loaded(buf, std::min(result, len), gnf && stage_gnf);
    }
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

u64 PS4_SYSV_ABI FileReadAsync(u64 fs, u64 fh, u64 offset, u64 buf, u64 len, u64 a5, u64 ret) {
    (void)fs, (void)offset, (void)a5, (void)ret;
    if (!Core::Vkb::On() || buf == 0 || len == 0) {
        return 0; // the original runs
    }
    if (Core::A18::IsPhantom(buf)) { // A18 step 3: the read goes to a host buffer, handed to the backend at its completion
        static const u64 original = Core::GuestHooks::OriginalEntry("FileReadAsync");
        if (original != 0) {
            auto host = std::make_unique<std::vector<u8>>(static_cast<size_t>(len));
            const u64 host_ptr = reinterpret_cast<u64>(host->data());
            {
                std::scoped_lock lock{FileLoads::mutex};
                FileLoads::redirects[host_ptr] = {buf, std::move(host)};
                FileLoads::pending.push_back({static_cast<u32>(fh), host_ptr, len, Core::FrameTimeline::Now()});
            }
            FileLoads::c_async.fetch_add(1, std::memory_order_relaxed);
            Core::A18::CountRedirectedRead(true, len);
            const u64 result = reinterpret_cast<GuestFunction6>(original)(fs, fh, offset, host_ptr, len, a5);
            return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
        }
    }
    FileLoads::c_async.fetch_add(1, std::memory_order_relaxed);
    const u64 now = Core::FrameTimeline::Now();
    std::scoped_lock lock{FileLoads::mutex};
    auto& p = FileLoads::pending;
    // a read that never reported back (an error path) leaves after 30 s
    // (issue 66: not a redirected one: its bytes sit in our host buffer and only its completion hands them on)
    std::erase_if(p, [&](const FileLoads::Pending& e) {
        const bool old = now - e.ns > 30'000'000'000ull && !FileLoads::redirects.contains(e.buf);
        if (old) {
            FileLoads::c_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        return old;
    });
    p.push_back({static_cast<u32>(fh), buf, len, now});
    return 0; // recorded before the read starts: its completion can come before the original returns
}

u64 PS4_SYSV_ABI FileReadDone(u64 fs, u64 op, u64 event, u64 error, u64 a4, u64 a5, u64 ret) {
    (void)fs, (void)a4, (void)a5, (void)ret;
    if (!Core::Vkb::On() || static_cast<u32>(event) != 1) {
        return 0; // the original runs
    }
    using GetAttr = u64(PS4_SYSV_ABI*)(u64);
    static const GetAttr get_attr = reinterpret_cast<GetAttr>(ImageBase() + 0x24bebe8 - 0x1000000); // sceFiosOpGetAttr (import stub)
    const u64 attr = get_attr(static_cast<u32>(op));
    if (attr == 0) {
        return 0;
    }
    const u32 fh = Rd<u32>(attr, 0x1c);
    FileLoads::c_done.fetch_add(1, std::memory_order_relaxed);
    if (static_cast<s32>(error) != 0) {
        FileLoads::c_done_error.fetch_add(1, std::memory_order_relaxed);
    }
    std::vector<std::pair<u64, u64>> ranges;
    {
        std::scoped_lock lock{FileLoads::mutex};
        auto& p = FileLoads::pending;
        std::vector<size_t> same;
        for (size_t i = 0; i < p.size(); ++i) {
            if (p[i].fh == fh) {
                same.push_back(i);
            }
        }
        size_t hit = ~size_t{0};
        if (same.size() == 1) {
            hit = same[0];
            FileLoads::c_done_single.fetch_add(1, std::memory_order_relaxed);
        } else if (same.size() > 1) {
            // several reads in flight on this file: the op keeps its buffer pointer next to its attributes; find which pending buffer it is
            const s32 known = FileLoads::scan_offset.load(std::memory_order_relaxed);
            for (s32 off = known >= 0 ? known : 0; off < 0x200 && hit == ~size_t{0}; off += 8) {
                const u64 v = Rd<u64>(attr, static_cast<u64>(off));
                for (const size_t i : same) {
                    if (p[i].buf == v) {
                        hit = i;
                        if (known < 0) {
                            FileLoads::scan_offset.store(off, std::memory_order_relaxed);
                            LOG_INFO(Core, "note 81: a Fios op keeps its read buffer at its attributes + {:#x}", off);
                        }
                        break;
                    }
                }
                if (known >= 0) {
                    break;
                }
            }
            if (hit != ~size_t{0}) {
                FileLoads::c_done_scanned.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (hit != ~size_t{0}) {
            ranges.push_back({p[hit].buf, p[hit].len});
            p.erase(p.begin() + static_cast<std::ptrdiff_t>(hit));
        } else {
            // not identified: every read in flight on the file counts as loaded (an extra upload at most); they stay pending for their own completion
            FileLoads::c_done_unmatched.fetch_add(1, std::memory_order_relaxed);
            for (const size_t i : same) {
                ranges.push_back({p[i].buf, p[i].len});
            }
        }
    }
    // A18 step 3: a range that is a redirected read's host buffer: its bytes go to the address-less range it was meant for (the host buffer is freed when the
    // read itself is the one that finished, i.e. its pending entry is gone)
    std::vector<std::pair<u64, std::unique_ptr<std::vector<u8>>>> done_hosts;
    std::vector<std::pair<u64, u64>> plain;
    {
        std::scoped_lock lock{FileLoads::mutex};
        for (const auto& [buf, len] : ranges) {
            const auto it = FileLoads::redirects.find(buf);
            if (it == FileLoads::redirects.end()) {
                plain.push_back({buf, len});
                continue;
            }
            const bool still_pending = std::any_of(FileLoads::pending.begin(), FileLoads::pending.end(), [&](const FileLoads::Pending& e) { return e.buf == buf; });
            if (still_pending) {
                continue; // (an unmatched completion of another read on the file: this one's bytes are not known to be there yet)
            }
            done_hosts.push_back({it->second.phantom, std::move(it->second.host)});
            FileLoads::redirects.erase(it);
        }
    }
    if (static_cast<s32>(error) != 0) {
        return 0; // review B2: a failed read brought no data (the engine marks its file state failed, 01f461f0): nothing is uploaded; the pending entry is gone
    }
    for (const auto& [phantom, host] : done_hosts) {
        Core::Vkb::MemoryLoaded(phantom, host->size(), false, host->data());
    }
    for (const auto& [buf, len] : plain) {
        FileLoads::Loaded(buf, len);
    }
    return 0; // the original runs (it deletes the op)
}

/// L3: `FUN_02480f90(context, resource, subresource, box, data)` is JsDeviceContext::UpdateSubresource. A buffer is rewritten through the frame ring (class R); a texture (`[resource + 0x124]`
/// not 1) is tiled and copied into its own memory (`[resource + 0x30]`, `[resource + 0x38]` bytes) with no Map and no other announcement. The whole texture memory is announced (writer 6)
/// and the calls are counted (`/stats` key `texture_updates`: calls, bytes, the call sites by return address, the sizes).
u64 PS4_SYSV_ABI TextureUpdateSubresource(u64 context, u64 resource, u64 subresource, u64 box, u64 data, u64 a5, u64 ret) {
    (void)a5;
    if (Core::Vkb::On() && IsHeapPointer(resource)) [[unlikely]] {
        // V2f: a non-constant buffer is written in its own memory; when it is ours in device memory those bytes are copied in (after the engine's copy, which runs here)
        if (static const u64 original = Core::GuestHooks::OriginalEntry("TextureUpdateSubresource"); original != 0 && Rd<u32>(resource, 0x124) == 1 && (Rd<u32>(resource, 0x188) & 0x4) == 0) {
            Core::Vkb::WorkCensus::Note("update_buffer", ret); // D2 census (debug)
            Core::Vkb::WorkCensus::Scope scope{"UpdateSubresource"};
            reinterpret_cast<GuestFunction6>(original)(context, resource, subresource, box, data, 0);
            const u64 memory = Rd<u64>(resource, 0x30);
            const u32 width = Rd<u32>(resource, 0x180);
            u64 left = 0, right = width;
            if (box != 0) {
                left = Rd<u32>(box, 0), right = std::min<u64>(Rd<u32>(box, 12), width);
            }
            if (memory != 0 && right > left) {
                Core::Vkb::SetCpuWriteKind(1);
                Core::Vkb::BufferCpuWritten(memory + left, right - left);
                Core::Vkb::SetCpuWriteKind(2);
            }
            return 1ull << 63;
        }
        if (static const u64 original = Core::GuestHooks::OriginalEntry("TextureUpdateSubresource"); original != 0 && Rd<u32>(resource, 0x124) != 1) {
            Core::Vkb::WorkCensus::Note("update_texture", ret, static_cast<u64>(Rd<u32>(resource, 0x180)) * Rd<u32>(resource, 0x184)); // D2 census (debug): bytes = texels of the top level
            Core::Vkb::WorkCensus::Scope scope{"UpdateSubresource"};
            reinterpret_cast<GuestFunction6>(original)(context, resource, subresource, box, data, 0);
            Core::Vkb::TextureCpuWritten(Rd<u64>(resource, 0x10), static_cast<u32>(subresource)); // V2e / review A3: that subresource of our image gets the contents again
            return 1ull << 63;
        }
        return 0;
    }
    return 0; // a constant buffer: the engine's function runs (its new version is a frame-ring block the draws find through the buffer, R7)
}

/// N2: `FUN_024721a0(context, resource, subresource, box, data)` is JsComputeContext::UpdateSubresource, the compute context's twin of the function above: a constant buffer gets a new version
/// in the frame ring (or in the context's command buffer) by a plain memcpy that nothing announced (found by the writer probe of the ring mirror shadow, 2026-11-08). The original runs here, then the
/// copy is announced (writer 3).
u64 PS4_SYSV_ABI ComputeUpdateSubresource(u64 context, u64 resource, u64 subresource, u64 box, u64 data, u64 a5, u64 ret) {
    (void)a5, (void)ret;
    if (Core::Vkb::On() && IsHeapPointer(resource)) [[unlikely]] {
        // V2f: a non-constant buffer is written in its own memory; when it is ours in device memory those bytes are copied in (after the engine's copy, which runs here)
        if (static const u64 original = Core::GuestHooks::OriginalEntry("ComputeUpdateSubresource"); original != 0 && Rd<u32>(resource, 0x124) == 1 && (Rd<u32>(resource, 0x188) & 0x4) == 0) {
            Core::Vkb::WorkCensus::Note("update_buffer", ret); // D2 census (debug)
            Core::Vkb::WorkCensus::Scope scope{"UpdateSubresource"};
            reinterpret_cast<GuestFunction6>(original)(context, resource, subresource, box, data, 0);
            const u64 memory = Rd<u64>(resource, 0x30);
            const u32 width = Rd<u32>(resource, 0x180);
            u64 left = 0, right = width;
            if (box != 0) {
                left = Rd<u32>(box, 0), right = std::min<u64>(Rd<u32>(box, 12), width);
            }
            if (memory != 0 && right > left) {
                Core::Vkb::SetCpuWriteKind(1);
                Core::Vkb::BufferCpuWritten(memory + left, right - left);
                Core::Vkb::SetCpuWriteKind(2);
            }
            return 1ull << 63;
        }
        if (static const u64 original = Core::GuestHooks::OriginalEntry("ComputeUpdateSubresource"); original != 0 && Rd<u32>(resource, 0x124) != 1) {
            Core::Vkb::WorkCensus::Note("update_texture", ret, static_cast<u64>(Rd<u32>(resource, 0x180)) * Rd<u32>(resource, 0x184)); // D2 census (debug): bytes = texels of the top level
            Core::Vkb::WorkCensus::Scope scope{"UpdateSubresource"};
            reinterpret_cast<GuestFunction6>(original)(context, resource, subresource, box, data, 0);
            Core::Vkb::TextureCpuWritten(Rd<u64>(resource, 0x10), static_cast<u32>(subresource)); // V2e / review A3: that subresource of our image gets the contents again
            return 1ull << 63;
        }
        return 0;
    }
    // (TLG_TRIMS 4096) a plain constant buffer is written by our code, in an order that waits for nothing (native_render_scene.cpp). Every caller of the engine's function comes here.
    if (Core::Trims::On(Core::Trims::Copies) && subresource == 0 && NativeRenderScene::PlainConstantsWrite(context, resource, data)) {
        return 1ull << 63;
    }
    return 0; // a constant buffer: the engine's function runs
}

/// C4: the engine's GPU memory allocators (`FUN_02475f90` AllocateGarlicMemory(device, size, alignment, type), `FUN_02476730` AllocateOnionMemory(device, size, alignment), JsDevice.cpp):
/// whatever the engine allocates is initialized by the CPU right after (shader code and headers at shader creation, resource contents): the range is announced as written at the
/// allocation (writer 5, creation) so the writes that follow are not unannounced. Runs the original; does nothing more unless the update audit or the uploads are on.
template <u32 Which>
u64 PS4_SYSV_ABI GpuAlloc(u64 device, u64 size, u64 alignment, u64 type, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry(Which == 0 ? "AllocGarlicMemory" : "AllocOnionMemory");
    (void)ret;
    if (original == 0) {
        return 0;
    }
    if constexpr (Which == 0) {
        // A18 step 2: the texture's memory is an address of our range, nothing allocated (the engine's live allocation count + 0x10098 still counts it)
        // level 5: an immutable buffer without initial data: memory of our own arena (host memory we own, imported into Vulkan), not the PS4 block
        if (Core::A18::NoGuestOn() && Core::A18::TakePhantomBuffer(ret - ImageBase() + 0x1000000)) {
            if (const u64 own = Core::A18::ArenaAlloc(size & 0xffffffffull, alignment & 0xffffffffull); own != 0) {
                std::atomic_ref<u64>(*reinterpret_cast<u64*>(device + 0x10098)).fetch_add(1);
                t_last_garlic_address = own;
                t_last_garlic_size = size & 0xffffffffull;
                return (1ull << 63) | own;
            }
        }
        if (Core::A18::NoGuestOn() && (Core::A18::TakePhantomNext() || Core::A18::TakePhantomTarget(ret - ImageBase() + 0x1000000))) {
            Core::A18::CountStage(4);
            if (const u64 phantom = Core::A18::PhantomAlloc(size & 0xffffffffull, alignment & 0xffffffffull); phantom != 0) {
                std::atomic_ref<u64>(*reinterpret_cast<u64*>(device + 0x10098)).fetch_add(1);
                t_last_garlic_address = phantom;
                t_last_garlic_size = size & 0xffffffffull;
                return (1ull << 63) | phantom;
            }
        }
    }
    // level 6: every other texture / buffer allocation (garlic or onion) takes memory of our arena: out of the PS4 block, CPU and GPU see it as before
    // level 7: every engine GPU allocation (the device ring, context heaps, queries, shader code too): the PS4 GPU heaps are no longer used
    if ((Core::A18::NoGuestLevel() >= 6 && Core::A18::ArenaSite(ret - ImageBase() + 0x1000000)) || (Core::A18::NoGuestLevel() >= 7 && Core::A18::Level7Site(ret - ImageBase() + 0x1000000))) {
        if (const u64 own = Core::A18::ArenaAlloc(size & 0xffffffffull, alignment & 0xffffffffull); own != 0) {
            Core::A18::CountArenaSite(Which);
            std::atomic_ref<u64>(*reinterpret_cast<u64*>(device + (Which == 0 ? 0x10098 : 0x100a8))).fetch_add(1);
            if constexpr (Which == 0) {
                t_last_garlic_address = own;
                t_last_garlic_size = size & 0xffffffffull;
            }
            return (1ull << 63) | own;
        }
    }
    const u64 result = reinterpret_cast<GuestDraw6>(original)(device, size, alignment, type, a4, a5);
    Core::A18::CensusAlloc(Which, ret - ImageBase() + 0x1000000, result, size & 0xffffffffull, type); // A18 step 3 census (TLG_A18_CENSUS=1)
    if constexpr (Which == 0) {
        t_last_garlic_address = result;
        t_last_garlic_size = size & 0xffffffffull;
    }
    return (1ull << 63) | result; // skip the guest function (it ran), return its result
}

/// B7 probe: a mid function hook (mode "mid") at `0x01c606f0` inside `RenderScene`, the first instruction of the body of the loop over the scene's small async jobs (list at [rdi],
/// 24 byte entries addressed by r14d: object pointer, a state / count dword, ...). It changes nothing and returns 0; it only counts the visits per frame and keeps the first
/// entries it sees, to check that the site is the loop body (about 116 visits per frame) before a generator replaces the loop.
u64 PS4_SYSV_ABI MidProbeB7(Core::GuestHooks::MidContext* ctx) {
    static std::atomic<u64> hits{0}, frame_hits{0}, last_frame{~0ull}, max_per_frame{0}, frames_seen{0};
    static std::atomic<u32> min_index{~0u}, max_index{0};
    static std::mutex samples_mutex;
    static std::vector<nlohmann::json> samples;
    const u64 frame = Core::DebugServer::PresentCount();
    const u64 previous = last_frame.exchange(frame);
    if (previous != frame) {
        const u64 count = frame_hits.exchange(0);
        if (previous != ~0ull) {
            frames_seen.fetch_add(1, std::memory_order_relaxed);
            u64 max = max_per_frame.load(std::memory_order_relaxed);
            while (count > max && !max_per_frame.compare_exchange_weak(max, count)) {
            }
            nlohmann::json out;
            out["visits_total"] = hits.load();
            out["visits_in_the_last_frame"] = count;
            out["most_visits_in_a_frame"] = max_per_frame.load();
            out["frames_seen"] = frames_seen.load();
            out["entry_index_range"] = {min_index.load(), max_index.load()};
            {
                std::scoped_lock lock{samples_mutex};
                out["first_entries"] = samples;
            }
            Core::DebugServer::Publish("b7_probe", std::move(out));
        }
    }
    ++frame_hits;
    ++hits;
    const u32 index = static_cast<u32>(ctx->r14);
    u32 low = min_index.load(std::memory_order_relaxed);
    while (index < low && !min_index.compare_exchange_weak(low, index)) {
    }
    u32 high = max_index.load(std::memory_order_relaxed);
    while (index > high && !max_index.compare_exchange_weak(high, index)) {
    }
    if (hits.load(std::memory_order_relaxed) <= 24) {
        nlohmann::json sample;
        Guarded([&]() -> u64 {
            const u64 list = Rd<u64>(ctx->rdi, 0);
            const u64 entry = list + static_cast<u64>(static_cast<s64>(static_cast<s32>(index))) * 24;
            sample["index"] = index;
            sample["entry"] = fmt::format("{:#x}", entry);
            sample["object"] = fmt::format("{:#x}", Rd<u64>(entry, 0));
            sample["state_dword"] = Rd<u32>(entry, 8);
            sample["dword_c"] = Rd<u32>(entry, 12);
            sample["rsp"] = fmt::format("{:#x}", ctx->rsp);
            sample["rbx"] = fmt::format("{:#x}", ctx->rbx);
            sample["r13"] = fmt::format("{:#x}", ctx->r13);
            sample["r15"] = fmt::format("{:#x}", ctx->r15);
            const u64 context = ctx->r13;
            const u64 vtable = Rd<u64>(context, 0);
            sample["context"] = fmt::format("{:#x}", context);
            for (const u32 slot : {0x28u, 0x38u, 0x58u, 0xd0u}) {
                sample[fmt::format("vfn_{:#x}_ghidra", slot)] = fmt::format("{:#x}", Rd<u64>(vtable, slot) - ImageBase() + 0x1000000);
            }
            return 0;
        });
        std::scoped_lock lock{samples_mutex};
        samples.push_back(std::move(sample));
    }
    return 0;
}

/// B1: names of the engine's shader programs. The shader loader (`FUN_01c872e0`) builds, per shader class, a description (index at +8, file name at +0x10, entry point at +0x18, the
/// variants' defines at +0x20) and compiles it with one of three functions (`FUN_01c8e930`, `FUN_01c8ef20`, `FUN_01c8f500`, one per family); the shader objects land in the table at
/// `*DAT_0689eed8 + 0x1008` (0x10 bytes per entry, the object first). The hook runs the original and then reads the entries that are new: their program address (object + 0xb8) gets the
/// class name. Published as `/stats` key `shader_names`.
struct ShaderName {
    u64 program{};      ///< code address >> 8, the figure the dispatch census lists
    u32 id{};           ///< the object's unique id (+0x10)
    u32 tag{};          ///< class tag (+0x18)
    u32 family{};
    u32 klass_index{};
    std::string file, entry, defines, first_resource;
};
std::mutex shader_names_mutex;
std::vector<ShaderName> shader_names;
std::set<u32> shader_names_seen_ids;

std::string ReadCString(u64 address, size_t limit) {
    std::string out;
    if (!IsHeapPointer(address) && address < ImageBase()) {
        return out;
    }
    for (size_t i = 0; i < limit; ++i) {
        const u8 c = Rd<u8>(address, i);
        if (c == 0) {
            break;
        }
        out.push_back(c >= 0x20 && c < 0x7f ? static_cast<char>(c) : '?');
    }
    return out;
}

void PublishShaderNames();
template <u32 Family>
u64 PS4_SYSV_ABI ShaderClassCompile(u64 klass, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry(Family == 1 ? "ShaderClassCompile1" : Family == 2 ? "ShaderClassCompile2" : "ShaderClassCompile3");
    if (original == 0) {
        return 0;
    }
    // the compile function frees what it is given: read the class first
    std::string file, entry, defines;
    u32 index = 0;
    Guarded([&]() -> u64 {
        file = ReadCString(Rd<u64>(klass, 0x10), 96);
        entry = ReadCString(Rd<u64>(klass, 0x18), 96);
        if (const u64 variants = Rd<u64>(klass, 0x20); variants != 0) {
            for (u32 i = 0; i < 32; ++i) {
                const std::string name = ReadCString(Rd<u64>(variants, i * 16), 48);
                if (name.empty()) {
                    break;
                }
                defines += (defines.empty() ? "" : " ") + name;
                if (const std::string value = ReadCString(Rd<u64>(variants, i * 16 + 8), 32); !value.empty()) {
                    defines += "=" + value;
                }
            }
        }
        index = Rd<u32>(klass, 8);
        return 0;
    });
    reinterpret_cast<GuestDraw6>(original)(klass, a1, a2, a3, a4, a5);
    Guarded([&]() -> u64 {
        const u64 device = Rd<u64>(ImageBase() + (0x0689eed8 - 0x1000000), 0);
        if (!IsHeapPointer(device)) {
            return 0;
        }
        std::scoped_lock lock{shader_names_mutex};
        // the shader manager is the render device + 0x3e8; its three tables of 0x10 byte entries: 79, 114 and 135 shader classes
        constexpr u32 TableOffset = Family == 1 ? 0x3e8 + 0x10 : Family == 2 ? 0x3e8 + 0x500 : 0x3e8 + 0xc20;
        constexpr u32 TableEntries = Family == 1 ? 79 : Family == 2 ? 114 : 135;
        for (u32 i = 0; i < TableEntries; ++i) {
            const u64 object = Rd<u64>(device + TableOffset, i * 16);
            if (!IsHeapPointer(object)) {
                continue;
            }
            const u32 id = Rd<u32>(object, 0x10), tag = Rd<u32>(object, 0x18);
            const u64 code = Rd<u64>(object, 0xb8);
            if (code == 0 || (tag & 0xff) < 0xb || (tag & 0xff) > 0xd || !shader_names_seen_ids.insert(id).second) { // 0xb vertex, 0xc pixel, 0xd compute
                continue;
            }
            ShaderName n;
            n.program = code >> 8;
            n.id = id;
            n.tag = tag;
            n.family = Family;
            n.klass_index = index;
            n.file = file;
            n.entry = entry;
            n.defines = defines;
            n.first_resource = ReadCString(Rd<u64>(object, 0xa8), 40);
            shader_names.push_back(std::move(n));
        }
        return 0;
    });
    PublishShaderNames();
    return 1;
}

/// The system shader sets (`FUN_01c8fa50`, `FUN_01c8fbc0`: two names, a cache key, the three outputs at param_4[1], [3], [5]: vertex, pixel and embedded compute shader objects)
/// are loaded from `data_trico/ps4_shader_cache/system/<set>_<name>_<kind>_<key>.sb`. The two names and the key name every shader the call creates.
template <u32 Which>
u64 PS4_SYSV_ABI ShaderCacheLoad(u64 name1, u64 name2, u64 entry, u64 outputs, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry(Which == 0 ? "ShaderCacheLoad0" : "ShaderCacheLoad1");
    if (original == 0) {
        return 0;
    }
    std::string first, second;
    u32 key = 0;
    Guarded([&]() -> u64 {
        first = ReadCString(name1, 64);
        second = ReadCString(name2, 64);
        key = Rd<u32>(entry, 8);
        return 0;
    });
    const u64 result = reinterpret_cast<GuestDraw6>(original)(name1, name2, entry, outputs, a4, a5);
    Guarded([&]() -> u64 {
        std::scoped_lock lock{shader_names_mutex};
        for (u32 slot = 1; slot <= 5; slot += 2) {
            const u64 object = Rd<u64>(outputs, slot * 8);
            if (!IsHeapPointer(object)) {
                continue;
            }
            const u32 id = Rd<u32>(object, 0x10), tag = Rd<u32>(object, 0x18);
            const u64 code = Rd<u64>(object, 0xb8);
            if (code == 0 || !shader_names_seen_ids.insert(id).second) {
                continue;
            }
            ShaderName n;
            n.program = code >> 8;
            n.id = id;
            n.tag = tag;
            n.family = 10 + Which;
            n.klass_index = key;
            n.file = first;
            n.entry = second;
            n.defines = slot == 1 ? "vs" : slot == 3 ? "ps" : "cs";
            n.first_resource = ReadCString(Rd<u64>(object, 0xa8), 40);
            shader_names.push_back(std::move(n));
        }
        return 0;
    });
    PublishShaderNames();
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

void PublishShaderNames() {
    std::scoped_lock lock{shader_names_mutex};
    nlohmann::json list = nlohmann::json::array();
    for (const auto& n : shader_names) {
        list.push_back({{"program", fmt::format("{:#x}", n.program)}, {"id", n.id}, {"tag", fmt::format("{:#x}", n.tag)}, {"family", n.family}, {"class_index", n.klass_index},
                        {"file", n.file}, {"entry", n.entry}, {"defines", n.defines}, {"first_resource", n.first_resource}});
    }
    Core::DebugServer::Publish("shader_names", {{"count", shader_names.size()}, {"shaders", std::move(list)}});
}

bool IsShaderEntry(u64 program, const char* file, const char* entry) {
    std::scoped_lock lock{shader_names_mutex};
    for (const auto& n : shader_names) {
        if (n.program == program && n.file == file && n.entry == entry) {
            return true;
        }
    }
    return false;
}

/// N6.4: `FUN_01ee4e50(inner, instance group, view type)` binds an instance group for a depth / G-buffer batch. It copies the group's instance data (`memcpy` of `uploader[2]` bytes from
/// `uploader[1]` into `uploader[idx + 3]`, idx = the dword at `uploader + 0x28`, the double buffer toggled by the function) with no Map in between: the write is announced here, before the
/// function runs (writer 7 of the update list). The uploader is `*(group + 0xf0)`, null for a group without per frame data.
u64 PS4_SYSV_ABI InstanceGroupBind(u64 inner, u64 group, u64 view, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)inner, (void)view, (void)a3, (void)a4, (void)a5, (void)ret;
    if (!IsHeapPointer(group)) {
        return 0;
    }
    Guarded([&]() -> u64 {
        const u64 uploader = Rd<u64>(group, 0xf0);
        if (!IsHeapPointer(uploader)) {
            return 0;
        }
        const s32 index = Rd<s32>(uploader, 0x28);
        const s32 bytes = Rd<s32>(uploader, 0x10);
        if ((index & ~1) != 0 || bytes <= 0) {
            return 0;
        }
        return 0;
    });
    return 0;
}

/// N6.6: RenderDev_DrawGBufferPrimitives(render device, mode, list, a3, flags, query mode, param 7 on the stack): the G-buffer generator takes the pass over when it can.
u64 PS4_SYSV_ABI GBufferEnter(u64 render_device, u64 mode, u64 list, u64 a3, u64 flags, u64 query_mode, u64 ret, u64 caller_rsp) {
    (void)ret;
    const u64 param7 = Rd<u8>(caller_rsp, 0);
    if (NativeZPassGen::GBufferEnabled()) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("DrawGBufferPrimitives");
        if (NativeZPassGen::HandleGBuffer(render_device, mode, list, a3, flags, query_mode, param7, loop_entry)) {
            return 1;
        }
    }
    if (PassTimesOn()) {
        if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawGBufferPrimitives"); original != 0) {
            const u64 stack0 = Rd<u64>(caller_rsp, 0);
            return TimedPass(1, [&] { return reinterpret_cast<GuestFn7>(original)(render_device, mode, list, a3, flags, query_mode, stack0); });
        }
    }
    return 0;
}

/// N6.7: RenderDev_DrawForwardPass(render device, a2, a3, list, mode): the forward generator takes the pass over when it can.
u64 PS4_SYSV_ABI ForwardEnter(u64 render_device, u64 a1, u64 a2, u64 list, u64 mode, u64 a5, u64 ret) {
    (void)a5, (void)ret;
    if (NativeZPassGen::ForwardEnabled()) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("DrawForwardPass");
        if (NativeZPassGen::HandleForward(render_device, a1, a2, list, mode, loop_entry)) {
            return 1;
        }
    }
    if (PassTimesOn()) {
        if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawForwardPass"); original != 0) {
            return TimedPass(2, [&] { return reinterpret_cast<GuestDraw6>(original)(render_device, a1, a2, list, mode, a5); });
        }
    }
    return 0;
}

/// A7: the decal pass loop `FUN_01c71680(render device, view, a3, a4, desc, flags, type, width, height)`: the last three arguments are on the stack.
u64 PS4_SYSV_ABI DecalEnter(u64 render_device, u64 view, u64 a3, u64 a4, u64 desc, u64 flags, u64 ret, u64 caller_rsp) {
    (void)ret;
    if (NativeZPassGen::DecalEnabled()) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("DrawDecalPass");
        if (NativeZPassGen::HandleDecal(render_device, view, a3, a4, desc, static_cast<u32>(flags), Rd<s32>(caller_rsp, 0), Rd<u32>(caller_rsp, 8), Rd<u32>(caller_rsp, 0x10), loop_entry)) {
            return 1;
        }
    }
    if (PassTimesOn()) {
        if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawDecalPass"); original != 0) {
            const u64 s0 = Rd<u64>(caller_rsp, 0), s1 = Rd<u64>(caller_rsp, 8), s2 = Rd<u64>(caller_rsp, 0x10);
            return TimedPass(3, [&] { return reinterpret_cast<GuestFn9>(original)(render_device, view, a3, a4, desc, flags, s0, s1, s2); });
        }
    }
    return 0;
}

/// Issue 78: the hook at the game's enqueue first notes the job scheduler (its first argument) for SchedulerWake, then runs its census handler.
u64 PS4_SYSV_ABI SchedulerEnqueue(Core::GuestHooks::MidContext* c) {
    if (SchedulerWake::scheduler.load(std::memory_order_relaxed) != c->rdi && IsHeapPointer(c->rdi)) {
        SchedulerWake::scheduler.store(c->rdi, std::memory_order_relaxed);
    }
    if (NativeFrame::PostJob(c->rdi, c->rsi)) {
        return ImageBase() + (0x01e4a891 - 0x1000000); // (a lone `ret`: the job is not posted on the game's rings)
    }
    return K2Enqueue(c);
}

u64 FindHandler(const std::string& name) {
    if (name == "forward_enter") {
        return reinterpret_cast<u64>(&ForwardEnter);
    }
    if (name == "shader_cache_load_0") {
        return reinterpret_cast<u64>(&ShaderCacheLoad<0>);
    }
    if (name == "shader_cache_load_1") {
        return reinterpret_cast<u64>(&ShaderCacheLoad<1>);
    }
    if (const u64 site_handler = NativeSiteGen::FindHandler(std::string(name).c_str()); site_handler != 0) {
        return site_handler;
    }
    if (name == "render_frame_lights") { // A4a (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderFrame::LightRecords);
    }
    if (name == "render_frame_queries") { // A4k
        return reinterpret_cast<u64>(&NativeRenderFrame::QueryResults);
    }
    if (name == "render_frame_env") { // A4j
        return reinterpret_cast<u64>(&NativeRenderFrame::EnvPingPong);
    }
    if (name == "render_frame_compute_list") { // A4i
        return reinterpret_cast<u64>(&NativeRenderFrame::ComputeList);
    }
    if (name == "extra_frames") { // decoupling prototype: the render thread's gap after SubmitAndFlip
        return reinterpret_cast<u64>(&NativeRenderFrame::ExtraFrames);
    }
    if (name == "render_frame_atlas") { // A4h
        return reinterpret_cast<u64>(&NativeRenderFrame::ShadowAtlas);
    }
    if (name == "render_frame_exposure") { // A4g
        return reinterpret_cast<u64>(&NativeRenderFrame::AutoExposure);
    }
    if (name == "render_frame_jobs") { // A4f
        return reinterpret_cast<u64>(&NativeRenderFrame::RenderJobs);
    }
    if (name == "render_frame_views") { // A4e
        return reinterpret_cast<u64>(&NativeRenderFrame::ViewScan);
    }
    if (name == "render_frame_dynamic") { // A4d
        return reinterpret_cast<u64>(&NativeRenderFrame::DynamicResources);
    }
    if (name == "render_frame_secondary") { // A4c
        return reinterpret_cast<u64>(&NativeRenderFrame::SecondaryViews);
    }
    if (name == "render_frame_motion") { // A4b
        return reinterpret_cast<u64>(&NativeRenderFrame::MotionHistory);
    }
    if (const u64 h = NativePhysics::FindHandler(name.c_str()); h != 0) { // A15
        return h;
    }
    if (const u64 h = NativePhysicsDelay::FindHandler(name.c_str()); h != 0) { // A15 delayed tasks
        return h;
    }
    if (const u64 h = NativePhysicsTrico::FindHandler(name.c_str()); h != 0) { // A15 Trico
        return h;
    }
    if (const u64 h = NativeScenePrepare::FindHandler(name.c_str()); h != 0) { // A1b / A1c
        return h;
    }
    if (const u64 h = NativePassLoops::FindHandler(name.c_str()); h != 0) { // A5b
        return h;
    }
    if (name == "render_frame_dyntex") { // A4 rest
        return reinterpret_cast<u64>(&NativeRenderFrame::DynamicTextures);
    }
    if (name == "render_frame_label_a") { // A4 rest
        return reinterpret_cast<u64>(&NativeRenderFrame::LabelBeforeJobs);
    }
    if (name == "render_frame_label_b") { // A4 rest
        return reinterpret_cast<u64>(&NativeRenderFrame::LabelInstancesWait);
    }
    if (name == "render_scene_ids") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::ObjectIdBuffers);
    }
    if (name == "render_scene_s1") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::CascadeShadows);
    }
    if (name == "render_scene_s2") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::SceneSetup);
    }
    if (name == "render_scene_s3") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::LightRecords);
    }
    if (name == "render_scene_s4") { // A6b (engine ownership plan): S4 also ends S3's verify (same address)
        return reinterpret_cast<u64>(&NativeRenderScene::SceneRecords);
    }
    if (name == "render_scene_s4_probe_mapped") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::SceneRecordsProbeMapped);
    }
    if (name == "render_scene_s4_items_mapped") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::SceneRecordsItemsMapped);
    }
    if (name == "render_scene_s5") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::GBufferFirst);
    }
    if (name == "render_scene_s6") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::GBufferSecond);
    }
    if (name == "render_scene_s7") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::DeferredDecals);
    }
    if (name == "render_scene_s8_start") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::CascadeConstantsStart);
    }
    if (name == "render_scene_s8_end") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::AsyncLabel);
    }
    if (name == "render_scene_s10a") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::ParticleSetup);
    }
    if (name == "render_scene_s11") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::ShadowMasks);
    }
    if (name == "render_scene_s12") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::Sky);
    }
    if (name == "render_scene_s12_end") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::LightCull);
    }
    if (name == "render_scene_s14") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::DeferredLighting);
    }
    if (name == "render_scene_s15") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::AmbientOcclusion);
    }
    if (name == "render_scene_s16") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::ForwardPasses);
    }
    if (name == "render_scene_s17a") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::FogConstants);
    }
    if (name == "render_scene_s18a") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::FogApply);
    }
    if (name == "render_scene_s18b") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::LateDecals);
    }
    if (name == "render_scene_s19") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::Transparents);
    }
    if (name == "render_scene_s20") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::TemporalResolve);
    }
    if (name == "render_scene_s21") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::LateCallbacks);
    }
    if (name == "render_scene_s22") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::BentNormals);
    }
    if (name == "render_scene_s23") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::PostFilters);
    }
    if (name == "render_scene_s24") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::FinalAa);
    }
    if (name == "render_scene_s25") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::FinalCopy);
    }
    if (name == "render_scene_s26") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::OverlayItems);
    }
    if (name == "render_scene_s27") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::OverlayLists);
    }
    if (name == "render_scene_s28") { // A6b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeRenderScene::UiSprites);
    }
    if (name == "frame_rotate") { // A8 (engine ownership plan)
        return reinterpret_cast<u64>(&NativeFrameStart::FrameRotate);
    }
    if (name == "begin_recording_b1") { // A8b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeBeginRecording::FrameStart);
    }
    if (name == "begin_recording_b2") { // A8b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeBeginRecording::RayGroup);
    }
    if (name == "begin_recording_b3") { // A8b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeBeginRecording::BoxGroup);
    }
    if (name == "begin_recording_b3_probe") { // A8b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeBeginRecording::BoxProbe);
    }
    if (name == "begin_recording_b3_end") { // A8b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeBeginRecording::ItemGroup);
    }
    if (name == "begin_recording_b5") { // A8b (engine ownership plan)
        return reinterpret_cast<u64>(&NativeBeginRecording::Finish);
    }
    if (const u64 post_handler = NativePostEffects::FindHandler(std::string(name).c_str()); post_handler != 0) { // A10 (engine ownership plan)
        return post_handler;
    }
    if (const u64 readback_handler = NativeReadbacks::FindHandler(std::string(name).c_str()); readback_handler != 0) { // A11 (engine ownership plan)
        return readback_handler;
    }
    if (const u64 animation_handler = NativeAnimation::FindHandler(std::string(name).c_str()); animation_handler != 0) { // A12 (engine ownership plan)
        return animation_handler;
    }
    if (const u64 scripts_handler = NativeScripts::FindHandler(std::string(name).c_str()); scripts_handler != 0) { // A13 (engine ownership plan)
        return scripts_handler;
    }
    if (const u64 ai_handler = NativeAi::FindHandler(std::string(name).c_str()); ai_handler != 0) { // A14 (engine ownership plan)
        return ai_handler;
    }
    if (const u64 frame_handler = NativeFrame::FindHandler(std::string(name).c_str()); frame_handler != 0) { // A16 (engine ownership plan)
        return frame_handler;
    }
    if (const u64 new_engine_handler = NewEngine::FindHandler(std::string(name).c_str()); new_engine_handler != 0) { // the new engine for the game step
        return new_engine_handler;
    }
    if (const u64 scene_prep_handler = NativeScenePrep::FindHandler(std::string(name).c_str()); scene_prep_handler != 0) { // A9 / A2 / A3 (engine ownership plan)
        return scene_prep_handler;
    }
    if (const u64 memory_handler = NativeMemory::FindHandler(std::string(name).c_str()); memory_handler != 0) { // A17a (engine ownership plan)
        return memory_handler;
    }
    if (const u64 loading_handler = NativeLoading::FindHandler(std::string(name).c_str()); loading_handler != 0) { // A17b (engine ownership plan)
        return loading_handler;
    }
    if (const u64 sound_handler = NativeSound::FindHandler(std::string(name).c_str()); sound_handler != 0) { // A17c (engine ownership plan)
        return sound_handler;
    }
    if (const u64 world_handler = NativeWorld::FindHandler(std::string(name).c_str()); world_handler != 0) { // A17d (engine ownership plan)
        return world_handler;
    }
    if (name == "job_loop_top") {
        return reinterpret_cast<u64>(&NativeJobGen::JobLoopTop);
    }
    if (name == "fg_motion_blur") { // F2b G6: the game's motion blur halved while frame generation runs
        return reinterpret_cast<u64>(&::Core::Vkb::Aa::FgMotionBlur);
    }
    if (const u64 time_handler = NativeGameTime::FindHandler(name.c_str()); time_handler != 0) {
        return time_handler;
    }
    if (const u64 dump_handler = NativeLuaDump::FindHandler(name.c_str()); dump_handler != 0) {
        return dump_handler;
    }
    if (name == "mid_probe_b7") {
        return reinterpret_cast<u64>(&MidProbeB7);
    }
    if (name == "b11_clear_rtv") {
        return reinterpret_cast<u64>(&NativeDevice::ClearRtvEnter);
    }
    if (name == "b11_clear_dsv") {
        return reinterpret_cast<u64>(&NativeDevice::ClearDsvEnter);
    }
    if (name == "alloc_garlic_memory") {
        return reinterpret_cast<u64>(&GpuAlloc<0>);
    }
    if (name == "alloc_onion_memory") {
        return reinterpret_cast<u64>(&GpuAlloc<1>);
    }
    if (name == "shader_class_compile_1") {
        return reinterpret_cast<u64>(&ShaderClassCompile<1>);
    }
    if (name == "shader_class_compile_2") {
        return reinterpret_cast<u64>(&ShaderClassCompile<2>);
    }
    if (name == "shader_class_compile_3") {
        return reinterpret_cast<u64>(&ShaderClassCompile<3>);
    }
    if (name == "decal_enter") {
        return reinterpret_cast<u64>(&DecalEnter);
    }
    if (name == "gbuffer_enter") {
        return reinterpret_cast<u64>(&GBufferEnter);
    }
    if (name == "instance_group_bind") {
        return reinterpret_cast<u64>(&InstanceGroupBind);
    }
    if (name == "scene_slot_writes") {
        return reinterpret_cast<u64>(&SceneSlotWrites);
    }
    if (name == "scene_slot_writes_matrices") {
        return reinterpret_cast<u64>(&SceneSlotWritesMatrices);
    }
    if (name == "texture_update_subresource") {
        return reinterpret_cast<u64>(&TextureUpdateSubresource);
    }
    if (name == "compute_update_subresource") {
        return reinterpret_cast<u64>(&ComputeUpdateSubresource);
    }
    if (name == "zpass_enter") {
        return reinterpret_cast<u64>(&ZPassEnter);
    }
    if (name == "primitive_bind") {
        return reinterpret_cast<u64>(&PrimitiveBind);
    }
    if (name == "cue_set_constant_buffer") {
        return reinterpret_cast<u64>(&CueCall<0>);
    }
    if (name == "cue_set_buffer") {
        return reinterpret_cast<u64>(&CueCall<1>);
    }
    if (name == "cue_set_texture") {
        return reinterpret_cast<u64>(&CueCall<2>);
    }
    if (name == "cue_set_user_table") {
        return reinterpret_cast<u64>(&CueCall<3>);
    }
    if (name == "skip_wait_compute_done") {
        return reinterpret_cast<u64>(&SkipWaitComputeDone);
    }
    if (name == "resource_buffer_created") {
        return reinterpret_cast<u64>(&ResourceBufferCreated);
    }
    if (name == "resource_texture_init_1d") {
        return reinterpret_cast<u64>(&ResourceTextureInitAnnounced<0>);
    }
    if (name == "resource_texture_init_2d") {
        return reinterpret_cast<u64>(&ResourceTextureInitAnnounced<1>);
    }
    if (name == "a18_file_texture") { // A18 step 2 (native_a18_phantom.cpp)
        return reinterpret_cast<u64>(&A18FileTexture);
    }
    if (name == "a18_skip_zero_fill") {
        return reinterpret_cast<u64>(&A18SkipZeroFill);
    }
    if (name == "a18_payload_read") {
        return reinterpret_cast<u64>(&A18PayloadRead);
    }
    if (name == "a18_pad_word") {
        return reinterpret_cast<u64>(&A18PadWord);
    }
    if (name == "resource_texture_init_3d") {
        return reinterpret_cast<u64>(&ResourceTextureInitAnnounced<2>);
    }
    if (name == "resource_texture_init") {
        return reinterpret_cast<u64>(&ResourceTextureInit);
    }
    if (name == "resource_buffer_destroyed") {
        return reinterpret_cast<u64>(&ResourceBufferDestroyed);
    }
    if (name == "resource_buffer_deleted") {
        return reinterpret_cast<u64>(&ResourceBufferDeleted);
    }
    if (name == "native_view_srv") {
        return reinterpret_cast<u64>(&NativeDevice::ViewCreatedSrv);
    }
    if (name == "native_view_uav") {
        return reinterpret_cast<u64>(&NativeDevice::ViewCreatedUav);
    }
    if (name == "native_view_rtv") {
        return reinterpret_cast<u64>(&NativeDevice::ViewCreatedRtv);
    }
    if (name == "native_view_dsv") {
        return reinterpret_cast<u64>(&NativeDevice::ViewCreatedDsv);
    }
    if (name == "native_scene_group_advance") {
        return reinterpret_cast<u64>(&SceneGroupAdvanceHook);
    }
    if (name == "vkb_occlusion_begin") {
        return reinterpret_cast<u64>(&Core::Vkb::OcclusionBeginHook);
    }
    if (name == "vkb_occlusion_end") {
        return reinterpret_cast<u64>(&Core::Vkb::OcclusionEndHook);
    }
    if (name == "native_gomalloc_alloc") {
        return reinterpret_cast<u64>(&NativeDevice::GomallocAlloc);
    }
    if (name == "native_material_pressure") {
        return reinterpret_cast<u64>(&NativeDevice::MaterialPressureProbe);
    }
    if (name == "native_material_move") {
        return reinterpret_cast<u64>(&NativeDevice::MaterialMoveProbe);
    }
    if (name == "native_gomalloc_stats") {
        return reinterpret_cast<u64>(&NativeDevice::GomallocStats);
    }
    if (name == "native_begin_frame_tick") {
        return reinterpret_cast<u64>(&NativeDevice::BeginFrameTick);
    }
    if (name == "native_gomalloc_free") {
        return reinterpret_cast<u64>(&NativeDevice::GomallocFree);
    }
    if (name == "native_delay_delete") {
        return reinterpret_cast<u64>(&NativeDevice::DelayDelete);
    }
    if (name == "draw_probe_indexed") {
        return reinterpret_cast<u64>(&ProbeIndexed);
    }
    if (name == "draw_probe_auto") {
        return reinterpret_cast<u64>(&ProbeAuto);
    }
    if (name == "tag_cs_copy") {
        return reinterpret_cast<u64>(&TagCsCopyHandler);
    }
    if (name == "tag_mode_switch") {
        return reinterpret_cast<u64>(&TagModeSwitch);
    }
    if (name == "tag_asc_barrier") {
        return reinterpret_cast<u64>(&TagAscBarrier);
    }
    if (name == "tag_track_resource") {
        return reinterpret_cast<u64>(&TagTrackResource);
    }
    if (name == "measure_target_eliminate") {
        return reinterpret_cast<u64>(&MeasureTargetEliminate);
    }
    if (name == "measure_clear_quad") {
        return reinterpret_cast<u64>(&MeasureClearQuad);
    }
    if (name == "measure_copy_resource") {
        return reinterpret_cast<u64>(&MeasureCopyResource);
    }
    if (name == "measure_excs_depth_copy") {
        return reinterpret_cast<u64>(&MeasureExCsDepthCopy);
    }
    if (name == "tag_dispatch_indirect") {
        return reinterpret_cast<u64>(&TagDispatchIndirect);
    }
    if (name == "tag_asc_copy_resource") {
        return reinterpret_cast<u64>(&TagAscCopyResource);
    }
    if (name == "tag_asc_counter_readback") {
        return reinterpret_cast<u64>(&TagAscCounterReadback);
    }
    if (name == "note_c_gbuf_variant") {
        return reinterpret_cast<u64>(&NoteCGbufVariant);
    }
    if (name == "sr2_point_tracker") {
        return reinterpret_cast<u64>(&Sr2PointTracker);
    }
    if (name == "sr2_trico_anim_post") {
        return reinterpret_cast<u64>(&Sr2TricoAnimPost);
    }
    if (name == "open_item_predication") {
        return reinterpret_cast<u64>(&OpenItemPredication);
    }
    if (name == "open_item_fur_results") {
        return reinterpret_cast<u64>(&OpenItemFurResults);
    }
    if (name == "k2_register_a") {
        return reinterpret_cast<u64>(&K2RegisterA);
    }
    if (name == "k2_register_b") {
        return reinterpret_cast<u64>(&K2RegisterB);
    }
    if (name == "k2_register_c") {
        return reinterpret_cast<u64>(&K2RegisterC);
    }
    if (name == "anim_job_done") {
        return reinterpret_cast<u64>(&AnimJobDone);
    }
    if (name == "k2_gather") {
        return reinterpret_cast<u64>(&K2Gather);
    }
    if (name == "anim_group_release") {
        return reinterpret_cast<u64>(&AnimGroupRelease);
    }
    if (name == "anim_query_recording") {
        return reinterpret_cast<u64>(&AnimQueryRecording);
    }
    if (name == "wait_render_chain") {
        return reinterpret_cast<u64>(&WaitRenderChain);
    }
    if (name == "lock_list_refill") {
        return reinterpret_cast<u64>(&LockListRefill);
    }
    if (name == "k2_animation_tick") {
        return reinterpret_cast<u64>(&K2AnimationTick);
    }
    if (name == "k2_enqueue") {
        return reinterpret_cast<u64>(&SchedulerEnqueue); // K2Enqueue after the scheduler is noted (issue 78)
    }
    if (name == "k2_task_object") {
        return reinterpret_cast<u64>(&K2TaskObject);
    }
    if (name == "k2_trico_chain") {
        return reinterpret_cast<u64>(&K2TricoChain);
    }
    if (name == "k2_frame_reset") {
        return reinterpret_cast<u64>(&K2FrameReset);
    }
    if (name == "query_carry_after_reset") {
        return reinterpret_cast<u64>(&QueryCarryAfterReset);
    }
    if (name == "tag_copy_structure_count") {
        return reinterpret_cast<u64>(&TagCopyStructureCount);
    }
    if (name == "tag_device_begin") {
        return reinterpret_cast<u64>(&TagDeviceBegin);
    }
    if (name == "skip_resource_limits") {
        return reinterpret_cast<u64>(&SkipResourceLimits);
    }
    if (name == "tag_asc_begin") {
        return reinterpret_cast<u64>(&TagAscBegin);
    }
    if (name == "note_clear_dsv") {
        return reinterpret_cast<u64>(&NoteClearDsv);
    }
    if (name == "tag_asc_cs_copy") {
        return reinterpret_cast<u64>(&TagAscCsCopy);
    }
    if (name == "recording_writes") {
        return reinterpret_cast<u64>(&RecordingWrites);
    }
    if (name == "light_writes") {
        return reinterpret_cast<u64>(&LightWrites);
    }
    if (name == "render_data_create_guard") {
        return reinterpret_cast<u64>(&RenderDataCreateGuard);
    }
    if (name == "instance_loop") {
        return reinterpret_cast<u64>(&InstanceLoop);
    }
    if (name == "wet_sim") {
        return reinterpret_cast<u64>(&WetSim);
    }
    if (name == "skin_writes") {
        return reinterpret_cast<u64>(&SkinWrites);
    }
    if (name == "tag_map") {
        return reinterpret_cast<u64>(&TagMap);
    }
    if (name == "tag_copy_resource") {
        return reinterpret_cast<u64>(&TagCopyResource);
    }
    if (name == "tag_excs_depth_copy") {
        return reinterpret_cast<u64>(&TagExCsDepthCopy);
    }
    if (name == "measure_htile_clear") {
        return reinterpret_cast<u64>(&MeasureHtileClear);
    }
    if (name == "tag_fill") {
        return reinterpret_cast<u64>(&TagFill);
    }
    if (name == "tag_prepare_draw") {
        return reinterpret_cast<u64>(&PrepareDrawHook);
    }
    if (name == "tag_cue_flush") {
        return reinterpret_cast<u64>(&CueFlushHook);
    }
    if (name == "tag_asc_dispatch_record_only") {
        return reinterpret_cast<u64>(&TagAscDispatchRecordOnly);
    }
    if (name == "tag_asc_dispatch") {
        return reinterpret_cast<u64>(&TagAscDispatch);
    }
    if (name == "tag_dispatch") {
        return reinterpret_cast<u64>(&TagDispatch);
    }
    if (name == "tag_dispatch_fenced") {
        return reinterpret_cast<u64>(&TagDispatchFenced);
    }
    if (name == "tag_indirect") {
        return reinterpret_cast<u64>(&TagIndirect);
    }
    if (name == "prepare_note") {
        return reinterpret_cast<u64>(&PrepareNote);
    }
    if (name == "draw_probe_indirect") {
        return reinterpret_cast<u64>(&ProbeIndirect);
    }
    if (name == "file_read_sync") {
        return reinterpret_cast<u64>(&FileReadSync);
    }
    if (name == "file_read_async") {
        return reinterpret_cast<u64>(&FileReadAsync);
    }
    if (name == "file_read_done") {
        return reinterpret_cast<u64>(&FileReadDone);
    }
    if (name == "dyn_texture_fill") {
        return reinterpret_cast<u64>(&DynTextureFill);
    }
    if (name == "ring_discover") {
        return reinterpret_cast<u64>(&RingDiscover);
    }
    if (name == "span_job") {
        return reinterpret_cast<u64>(&JobSpanEnter);
    }
    if (name == "sched_poll") {
        return reinterpret_cast<u64>(&SchedPoll);
    }
    if (name == "sched_dispatch") {
        return reinterpret_cast<u64>(&SchedDispatch);
    }
    if (name == "wait_render_probe") {
        return reinterpret_cast<u64>(&WaitRenderProbe);
    }
    if (name == "tag_indexed") {
        return reinterpret_cast<u64>(&TagIndexed);
    }
    if (name == "tag_auto") {
        return reinterpret_cast<u64>(&TagAuto);
    }
    if (name == "staging_worker_window") {
        return reinterpret_cast<u64>(&StagingWorkerWindow);
    }
    if (name == "asyncmap_note") {
        return reinterpret_cast<u64>(&NoteAsyncMap);
    }
    if (name == "probe_face_copy") {
        return reinterpret_cast<u64>(&ProbeFaceCopy);
    }
    if (name == "aabb_read_check") {
        return reinterpret_cast<u64>(&AabbReadCheck);
    }
    if (name == "aabb_read_start") {
        return reinterpret_cast<u64>(&AabbReadStart);
    }
    if (name == "texture_move") {
        return reinterpret_cast<u64>(&TextureMove);
    }
    if (name == "tag_fence") {
        return reinterpret_cast<u64>(&TagFenceSignal);
    }
    if (name == "fence_unit_release") {
        return reinterpret_cast<u64>(&FenceUnitRelease);
    }
    if (name == "fence_signal_release") {
        return reinterpret_cast<u64>(&FenceSignalRelease);
    }
    if (name == "asc_fenced_end") {
        return reinterpret_cast<u64>(&AscFencedEnd);
    }
    if (name == "compute_submit_release") {
        return reinterpret_cast<u64>(&ComputeSubmitRelease);
    }
    if (name == "compute_submit_end") {
        return reinterpret_cast<u64>(&ComputeSubmitEnd);
    }
    if (name == "flip_frame_fence") {
        return reinterpret_cast<u64>(&FlipFrameFence);
    }
    if (name == "flip_interrupt") {
        return reinterpret_cast<u64>(&FlipInterrupt);
    }
    if (name == "render_frame_fence_a") {
        return reinterpret_cast<u64>(&RenderFrameFenceA);
    }
    if (name == "render_frame_fence_b") {
        return reinterpret_cast<u64>(&RenderFrameFenceB);
    }
    {
        using C = Core::GuestHooks::MidContext;
        if (name == "inline_wait_r14_10") {
            return reinterpret_cast<u64>(&InlineWait<&C::r14, &C::rsi, &C::rdx, 0x10>);
        }
    }
    if (name == "tag_dma_copy") {
        return reinterpret_cast<u64>(&TagDmaCopy);
    }
    if (name == "inline_fence_a") {
        return reinterpret_cast<u64>(&InlineFenceA);
    }
    if (name == "inline_fence_b") {
        return reinterpret_cast<u64>(&InlineFenceB);
    }
    if (name == "inline_fence_c") {
        return reinterpret_cast<u64>(&InlineFenceC);
    }
    if (name == "tag_asc_wait") {
        return reinterpret_cast<u64>(&TagAscWaitFence);
    }
    return 0;
}

LiveCounters& Live() {
    static LiveCounters counters;
    return counters;
}

namespace {
void PrepareBuffer(u64 begin, u64 end, u32 depth) {
    for (u64 at = begin; at < end;) {
        const u32 header = Rd<u32>(at, 0);
        if ((header >> 30) != 3) {
            break;
        }
        const u64 size = (((header >> 16) & 0x3fff) + 2) * 4ull;
        if (at + size > end) {
            break;
        }
        const u32 opcode = (header >> 8) & 0xff;
        if (opcode == 0x3f && size == 16 && depth < 2) {
            // an indirect buffer: the game's command buffer behind a ring window or a call (async queues, small state buffers)
            const u64 target = Rd<u32>(at, 4) | static_cast<u64>(Rd<u32>(at, 8) & 0xffff) << 32;
            const u64 dwords = Rd<u32>(at, 12) & 0xfffff;
            if (IsGuestAddress(target) && (target & 3) == 0 && dwords != 0 && dwords <= (1u << 20)) {
                PrepareBuffer(target, target + dwords * sizeof(u32), depth + 1);
            }
        } else if (opcode == 0x47 || opcode == 0x49 || opcode == 0x3c || opcode == 0x37 || opcode == 0x46 || opcode == 0x69 || opcode == 0x50) {
            if (const u32 kind = ConvertSyncPacket(at)) {
                CountSyncConverted(kind, Live().sync_converted_submit);
            }
        }
        at += size;
    }
}
} // namespace

void PrepareSubmittedBuffer(const u32* dcb, u32 dwords) {
    if (dcb == nullptr) {
        return;
    }
    PrepareBuffer(reinterpret_cast<u64>(dcb), reinterpret_cast<u64>(dcb) + dwords * sizeof(u32), 0);
}

u32 RestoreSyncTag(const u32* tag, std::array<u32, 8>& packet, bool count_execution) {
    const u32 count = (tag[0] >> 16) & 0x3fff;
    const u32 magic = tag[1];
    u32 kind = SyncNone;
    u32 opcode = 0;
    if (magic == QueryMagic && count == 1) {
        packet = {0xC0016900u, 1u, tag[2]};
        kind = SyncQuery;
        opcode = 0x69;
    } else if (magic == EventMagic && count == 2) {
        packet = {0xC0024600u, 0x139u, tag[2], tag[3]};
        kind = SyncEvent;
        opcode = 0x46;
    }
    if (kind != SyncNone && count_execution) {
        Live().sync_exec[kind].fetch_add(1, std::memory_order_relaxed);
    }
    return opcode;
}

u32 ReadSyncTag(const u32* tag, Core::NativeSync::SyncRecord& record, bool count_execution) {
    if (const u32 opcode = Core::NativeSync::Typed::ReadTypedTag(tag, record)) {
        if (count_execution) {
            const u32 kind = opcode == 0x47 ? SyncEop : opcode == 0x49 ? SyncRelease : opcode == 0x3c ? SyncWait : opcode == 0x37 ? SyncWrite : SyncDma;
            Live().sync_exec[kind].fetch_add(1, std::memory_order_relaxed);
        }
        return opcode;
    }
    // the occlusion query event and register tags: the words of the packet they stand for
    record.opcode = RestoreSyncTag(tag, record.words, count_execution);
    return record.opcode;
}

std::string DescribeEntry(const void* header) {
    const u64 address = reinterpret_cast<u64>(header);
    const u32 meta = Rd<u32>(address, 8);
    const u32 kind = (meta >> 8) & 0xff;
    const u64 seq = Rd<u64>(address, 9 * sizeof(u32));
    const char* mode = (meta & VideoCore::NativeTagExecFlag) == 0       ? "packets-follow"
                       : (meta & VideoCore::NativeTagFollowFlag) != 0 ? "at-draw-packet"
                                                                      : "record";
    const char* name = "UNKNOWN";
    switch (kind) {
    case 0: name = "DRAW_INDEXED"; break;
    case 1: name = "DRAW_AUTO"; break;
    case 2: name = "DRAW_INDIRECT"; break;
    case 3: name = "DISPATCH"; break;
    case 4: name = "FAST_CLEAR_ELIMINATE"; break;
    case 6: name = "FILL"; break;
    case 7: name = "DEPTH_CLEAR"; break;
    case 8: name = "GDS_FILL"; break;
    case 9: name = "GDS_READBACK"; break;
    case 10: name = "COPY"; break;
    case 11: name = "DISPATCH_INDIRECT"; break;
    case 12: name = "STATE_TEMPLATE"; break;
    default: break;
    }
    std::string text = fmt::format("ENTRY {} seq={} {} class={}", name, seq, mode, meta & 0xff);
    if (kind == 12) {
        if (const u64 pointer = Rd<u64>(address, 12); pointer != 0) {
            text += fmt::format(" writes={}", reinterpret_cast<const StateTemplate*>(pointer)->writes.size());
        }
        return text;
    }
    if (seq == 0) {
        return text + " no-record";
    }
    const auto& slot = Slot(seq);
    if (slot.seq.load(std::memory_order_acquire) != seq) {
        return text + " record-gone";
    }
    const auto find = [&](u32 index, u32& value) {
        for (u32 i = 0; i < slot.count; ++i) {
            if (slot.regs[i].index == index) {
                value = slot.regs[i].value;
                return true;
            }
        }
        return false;
    };
    const VAddr image = image_base.load(std::memory_order_relaxed);
    text += fmt::format(" caller={:#x}", image != 0 && slot.caller >= image ? slot.caller - image + 0x1000000 : slot.caller);
    switch (kind) {
    case 0:
    case 1:
    case 2: {
        if (kind == 2) {
            text += fmt::format(" args={:#x}+{}", slot.args_addr, slot.a2);
        } else if (slot.a1 == UnknownDrawCount) {
            text += fmt::format(" count=? first={}", slot.a2);
        } else {
            text += fmt::format(" count={} first={}", slot.a1, slot.a2);
        }
        text += fmt::format(" vs={:#x} ps={:#x} keys={:#x}/{:#x}/{:#x}", slot.vs_gnm, slot.ps_gnm, Rd<u64>(address, 12), Rd<u64>(address, 20),
                            Rd<u64>(address, 28));
        for (u32 target = 0; target < 8; ++target) {
            if (u32 base; find(ContextBase + 0x318 + 0xf * target, base) && base != 0) {
                text += fmt::format(" rt{}={:#x}", target, u64{base} << 8);
            }
        }
        if (u32 base; find(ContextBase + 0x14, base) && base != 0) {
            text += fmt::format(" z={:#x}", u64{base} << 8);
        }
        text += fmt::format(" fixed={} special={:#x}", slot.fixed != nullptr, slot.flags);
        break;
    }
    case 3:
    case 11: {
        if (u32 x, y, z; find(ComputeRegisterBase + 1, x) && find(ComputeRegisterBase + 2, y) && find(ComputeRegisterBase + 3, z)) {
            text += fmt::format(" groups={}x{}x{}", x, y, z);
        }
        if (kind == 11) {
            text += fmt::format(" args={:#x}+{}", slot.args_addr, slot.a2);
        }
        if (slot.copy_bytes != 0) {
            text += fmt::format(" as-copy dst={:#x} src={:#x} bytes={}", slot.copy_destination, slot.copy_source, slot.copy_bytes);
        } else if (slot.fill_dwords != 0) {
            text += fmt::format(" as-fill dst={:#x} bytes={} pattern-dwords={} first={:#x}", slot.fill_destination, slot.fill_bytes, slot.fill_dwords,
                                slot.fill_pattern[0]);
        }
        break;
    }
    case 4:
        break;
    case 6:
    case 8:
        text += fmt::format(" dst={:#x}{} dwords={} value={:#x}", slot.args_addr, kind == 8 ? "(gds)" : "", slot.a1, slot.a2);
        break;
    case 9:
        text += fmt::format(" dst={:#x} gds={:#x} dwords={} dst_usage={}", slot.args_addr, slot.a2, slot.a1, static_cast<s32>(slot.dst_usage));
        break;
    case 10:
        text += fmt::format(" dst={:#x} src={:#x} bytes={} dst_usage={}", slot.args_addr, slot.extra_addr, slot.a1, static_cast<s32>(slot.dst_usage));
        break;
    case 7:
        if (u32 base; find(ContextBase + 0x14, base)) {
            text += fmt::format(" z={:#x}", u64{base} << 8);
        }
        break;
    default:
        break;
    }
    return text;
}

u64 EngineDevice() {
    return ResolveDevice().device;
}

u64 ShadowBuildRecord(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    return ShadowBuildRecordImpl(ctx, kind, a1, a2, a3);
}

u32 CompareRecords(u64 seq_a, u64 seq_b, std::vector<std::string>& differences) {
    return CompareRecordsImpl(seq_a, seq_b, differences);
}

bool IsGuarded() {
    return guard_active;
}

bool GuardedCall(void (*fn)(void*), void* argument) {
    struct Pack {
        void (*fn)(void*);
        void* argument;
    } pack{fn, argument};
    bool faulted = false;
    RunGuarded(
        [](void* p) -> u64 {
            auto* pack = static_cast<Pack*>(p);
            pack->fn(pack->argument);
            return 0;
        },
        &pack, &faulted);
    return !faulted;
}

namespace {
std::atomic<u64> issue_ticks[2][3]; // [indexed, indirect][calls, tag ticks, original draw ticks]
std::atomic<u64> issue_taken_by_tag[2];
u64 IssueNow() {
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return static_cast<u64>(value.QuadPart);
}
bool IssueCensus() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_GEN_CENSUS");
        return e != nullptr && *e != 0 && *e != '0';
    }();
    return on;
}
} // namespace

void UserDataCensusRead(u64& scan_ticks, u64& fill_ticks, u64& tables, u64& slots) {
    scan_ticks = um_ticks[0].load();
    fill_ticks = um_ticks[1].load();
    tables = um_ticks[2].load();
    slots = um_ticks[3].load();
}

void InputTableAuditRead(nlohmann::json& out) {
    InputAuditRead(out);
}

void DrawSiteCensusRead(nlohmann::json& out) {
    struct Row {
        u32 site;
        u64 draws, generated, executed, packet_path;
        u32 kinds;
    };
    std::vector<Row> rows;
    u64 total = 0, generated = 0;
    for (const auto& e : site_table) {
        const u32 site = e.site.load(std::memory_order_acquire);
        if (site != 0) {
            rows.push_back({site, e.draws.load(), e.generated.load(), e.executed.load(), e.packet_path.load(), e.kinds.load()});
            total += rows.back().draws;
            generated += rows.back().generated;
        }
    }
    std::ranges::sort(rows, [](const Row& a, const Row& b) { return a.draws > b.draws; });
    out["total_draws"] = total;
    out["generated_draws"] = generated;
    out["not_generated_draws"] = total - generated;
    nlohmann::json list = nlohmann::json::array();
    for (const auto& r : rows) {
        const Class cls = Classify(ImageBase() + (r.site - 0x1000000));
        list.push_back({{"ghidra_site", fmt::format("{:#x}", r.site)}, {"class", ClassNames[cls]}, {"draws", r.draws}, {"generated", r.generated}, {"executed_natively", r.executed},
                        {"packet_path", r.packet_path}, {"kinds_bitmask", r.kinds}});
    }
    out["sites"] = std::move(list);
}

void NativeListRead(nlohmann::json& out) {
    if (L6Timers::On()) {
        out["l6_timers_ms_total"] = {{"issue_indexed_draw", g_l6_draw_ns.load() / 1e6}, {"issue_indexed_draw_calls", g_l6_draw_n.load()},
                                     {"issue_dispatch", g_l6_dispatch_ns.load() / 1e6}, {"issue_dispatch_calls", g_l6_dispatch_n.load()},
                                     {"tag", g_l6_tag_ns.load() / 1e6}, {"tag_calls", g_l6_tag_n.load()}, {"make_record", g_l6_make_ns.load() / 1e6},
                                     {"make_record_calls", g_l6_make_n.load()}};
    }
    out["enabled"] = NativeListOn();
    out["records_with_a_state"] = nl_records.load();
    out["state_taken_from_a_package"] = nl_used.load();
    out["packages_made_at_first_sight"] = nl_first.load();
    out["package_table_full"] = nl_table_full.load();
    out["draws_taken_with_lazy_registers"] = lazy_taken.load();
    out["lazy_declined_for_a_register_in_a_hashed_group"] = lazy_declined.load();
    out["lazy_registers_materialized"] = lazy_materialized.load();
    out["render_data_guard"] = {{"calls_from_the_instancing_loop", render_data_guard_calls.load()}, {"stopped_no_element_size", render_data_guard_stopped[0].load()}, {"stopped_view_without_format", render_data_guard_stopped[1].load()}};
}

void MergeCensusRead(std::array<u64, 6>& values) {
    values = {merge_draws.load(), merge_same_as_previous.load(), merge_same_as_last16.load(), merge_first_half_same_as_previous.load(), merge_registers_same_as_previous.load(), 0};
}

void RecordCacheCensusRead(u64& lookups, u64& hits_1m, u64& hits_64k) {
    lookups = record_cache_lookups.load();
    hits_1m = record_cache_hits_big.load();
    hits_64k = record_cache_hits_small.load();
}

void MakeRecordCensusRead(std::array<u64, 6>& ticks, u64& calls) {
    for (u32 i = 0; i < 6; ++i) {
        ticks[i] = mr_phase_ticks[i].load();
    }
    calls = mr_phase_calls.load();
}

void TagCensusRead(std::array<u64, 5>& ticks, u64& calls) {
    for (u32 i = 0; i < 5; ++i) {
        ticks[i] = tag_phase_ticks[i].load();
    }
    calls = tag_phase_calls.load();
}

void IssueCensusRead(u32 kind, u64& calls, u64& tag_ticks, u64& original_ticks, u64& taken_by_tag) {
    calls = issue_ticks[kind][0].load();
    tag_ticks = issue_ticks[kind][1].load();
    original_ticks = issue_ticks[kind][2].load();
    taken_by_tag = issue_taken_by_tag[kind].load();
}

namespace {
// ---- Native at the source S2a (`TLG_NDD=1`, shadow; documents/tlg/native plan/native-at-the-source-notes.md note 4) --------------------------------------------------------------
// The native draw description (NDD) of a generator's draw, built from the device context and the engine's objects before the old hook runs: the shaders, the fixed state, per
// stage the engine slots the shader reads (static per shader object: its input table and the engine's used-slot masks) with each object's engine id, view id and descriptor
// words, the vertex and index buffers, the draw arguments. No PS4 registers, no user data words, no descriptor tables. Compared with the record the hook then makes.
namespace Ndd {

u32 Mode() noexcept {
    static const u32 mode = [] {
        const char* e = std::getenv("TLG_NDD");
        return e != nullptr ? static_cast<u32>(std::atoi(e)) : 0u;
    }();
    return mode;
}

struct Binding {
    u8 stage, kind;
    u16 slot, offset;   ///< offset: the input's user data register (immediate) or 0xffff (a table entry)
    u8 table_sgpr, entry_dwords;
    u16 dwords;
    u64 id, view_id;
    u32 words[8];
};

enum Refuse : u32 { RfNone = 0, RfOtherStage, RfVsVariant, RfDispatchDraw, RfNoShader, RfUnknownInput, RfFetchMissing, RfIndexType, RfBadObject, RfOverflow, RfCompute, RfFaulted, RfCount };
constexpr const char* RefuseNames[RfCount] = {"none", "other_stage_bound", "vs_variant", "dispatch_draw", "no_shader", "unknown_input_type", "fetch_object_missing", "index_type", "bad_object",
                                              "bindings_overflow", "compute_input_in_draw", "faulted"};

struct Draw {
    u32 kind{};
    u64 a1{}, a2{}, a3{};
    const VkbVulkan::FixedState* fixed{};
    u64 fetch_address{};
    u64 global_table{};
    bool eud{};
    u32 binding_count{};
    std::array<Binding, MaxRecordBindings> bindings{};
    u32 geometry_count{};
    std::array<u64, MaxGeometryIds> geometry{};
    u32 refuse{};
    u32 index_type{};
    u64 index_base{};
    std::array<std::array<u8, 16>, 2> ud_pointer{};
    u32 vertex_sgpr{0xff};
    u32 vertex_count{};
    std::array<std::array<u32, 4>, NddShadow::MaxVertexElements> vertex_words{};
};

thread_local Draw t_draw;
thread_local u64 t_ndd_ctx = 0; ///< the context of the draw being described (S2b key)

/// A pointer the record builder would take (heap, aligned), with no side effect on the builder's flags
inline bool ObjOk(u64 pointer) {
    return pointer == 0 || (IsHeapPointer(pointer) && (pointer & 7) == 0);
}

/// The engine id and view id of a descriptor's object, as the record builder names them (SetLastDescriptorObject)
void Ids(u64 object, bool sampler, u64& id, u64& view_id) {
    u64 resource = object;
    view_id = 0;
    if (!sampler) {
        const u32 tag = Rd<u32>(object, 0x18);
        if (tag >= 22 && tag <= 25) {
            resource = Rd<u64>(object, 0x30);
            if (!ObjOk(resource)) {
                resource = 0;
            }
            view_id = Rd<u64>(object, 0x10);
        }
    }
    id = resource != 0 ? Rd<u64>(resource, 0x10) : 0;
}

void AddGeometry(Draw& d, u64 object) {
    u64 id = 0, view_id = 0;
    Ids(object, false, id, view_id);
    if (id == 0 || d.geometry_count >= MaxGeometryIds) {
        return;
    }
    for (u32 i = 0; i < d.geometry_count; ++i) {
        if (d.geometry[i] == id) {
            return;
        }
    }
    d.geometry[d.geometry_count++] = id;
}

/// One engine slot of a stage: the object there (none: no binding, as the record lists only bound objects)
void AddSlot(Draw& d, u32 stage, u32 type, u32 slot, u32 offset, u32 table_sgpr, u32 entry_dwords, u64 ctx) {
    const bool resource = type == 0 || type == 19;
    const bool sampler = type == 1 || type == 21;
    const u64 table = resource ? Ctx::ShaderResourceTable(stage) : sampler ? Ctx::SamplerTable(stage) : Ctx::ConstantBufferTable(stage);
    const u64 object = Rd<u64>(ctx, table + slot * 8);
    if (!ObjOk(object)) {
        d.refuse = RfBadObject;
        return;
    }
    if (object == 0) {
        return;
    }
    if (d.binding_count >= MaxRecordBindings) {
        d.refuse = RfOverflow;
        return;
    }
    Binding& b = d.bindings[d.binding_count++];
    b = {};
    b.stage = static_cast<u8>(stage);
    b.slot = static_cast<u16>(slot);
    b.offset = static_cast<u16>(offset);
    b.table_sgpr = static_cast<u8>(table_sgpr);
    b.entry_dwords = static_cast<u8>(entry_dwords);
    if (resource) {
        const u32 view_kind = Rd<u32>(object, 0x44);
        const bool buffer = view_kind == 1 || view_kind == 0xb;
        b.kind = buffer ? 1 : 2;
        b.dwords = buffer ? 4 : 8;
        std::memcpy(b.words, reinterpret_cast<const void*>(object + (buffer ? 0x78 : 0x58)), b.dwords * 4);
    } else if (sampler) {
        b.kind = 3;
        b.dwords = 4;
        std::memcpy(b.words, reinterpret_cast<const void*>(object + 0x64), 16);
        if (Core::NativeImageDesc::Decides()) {
            u32 derived[4];
            if (Core::NativeImageDesc::DeriveSampler(object, b.words, derived)) {
                std::memcpy(b.words, derived, sizeof(derived));
            }
        }
    } else {
        b.kind = 1;
        b.dwords = 4;
        std::memcpy(b.words, reinterpret_cast<const void*>(object + 0x60), 16);
    }
    Ids(object, sampler, b.id, b.view_id);
}

/// The inputs of one stage from its shader's input table (static per shader object) and the engine's used-slot masks
void Stage(Draw& d, u64 ctx, u32 stage, u64 shader, u64 gnm, u64 inputs_offset) {
    const u32 count = Rd<u8>(gnm, 3);
    const u64 block = shader + 0x30;
    for (u32 i = 0; i < count && i < 40 && d.refuse == RfNone; ++i) {
        const u64 e = gnm + inputs_offset + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot = Rd<u8>(e, 1);
        const u32 start = Rd<u8>(e, 2);
        if ((type == 18 || type == 23 || type == 26 || type == 27 || type == 19 || type == 21 || type == 22) && start < 15 && stage < 2) {
            d.ud_pointer[stage][start] = static_cast<u8>(type);
            d.ud_pointer[stage][start + 1] = static_cast<u8>(type);
        }
        switch (type) {
        case 0:
        case 1:
        case 2:
            AddSlot(d, stage, type, slot, start, 0xff, 0, ctx);
            break;
        case 18: {
            const u64 fetch_obj = Rd<u64>(ctx, Ctx::InputLayout) != 0 ? Rd<u64>(block, 0xe0) : 0;
            d.fetch_address = fetch_obj != 0 ? Rd<u64>(fetch_obj, 0x30) : 0;
            if (fetch_obj == 0) {
                d.refuse = RfFetchMissing;
            }
            break;
        }
        case 26:
            d.global_table = Rd<u64>(ctx, 0x12f30);
            break;
        case 27:
            d.eud = true;
            break;
        case 23: {
            const u64 layout = stage == 0 ? Rd<u64>(ctx, Ctx::InputLayout) : 0;
            const u32 elements = layout ? Rd<u32>(layout, Layout::ElementCount) : 0;
            if (layout == 0 || elements == 0 || elements > 32 || start >= 15) {
                d.refuse = RfUnknownInput;
                break;
            }
            const VAddr image = image_base.load(std::memory_order_relaxed);
            const u64 format_table = image + 0x6b035a0 - 0x1000000;
            const u64 empty_descriptor = image + 0x25380a0 - 0x1000000;
            d.vertex_sgpr = start;
            d.vertex_count = std::min<u32>(elements, NddShadow::MaxVertexElements);
            for (u32 k = 0; k < elements; ++k) {
                const u64 element = layout + Layout::Elements + k * Layout::ElementStride;
                const u32 vertex_slot = Rd<u32>(element, 8);
                const u64 buffer = vertex_slot < 32 ? Rd<u64>(ctx, Ctx::VertexBufferSlots + vertex_slot * 8) : 0;
                if (buffer != 0) {
                    AddGeometry(d, buffer);
                }
                if (k >= NddShadow::MaxVertexElements) {
                    continue;
                }
                // the V# of the element, as the hook builds the vertex table (SynthesizeUserData, input type 23)
                u32* v = d.vertex_words[k].data();
                if (buffer == 0 || vertex_slot >= 32) {
                    for (u32 w = 0; w < 4; ++w) {
                        v[w] = Rd<u32>(empty_descriptor, w * 4);
                    }
                    continue;
                }
                const u32 stride = Rd<u32>(ctx, Ctx::VertexStrides + vertex_slot * 4);
                const u64 address = u64(Rd<u32>(ctx, Ctx::VertexOffsets + vertex_slot * 4)) + Rd<u32>(element, 12) + Rd<u64>(buffer, 0x30);
                const u32 format = Rd<u32>(format_table, Rd<u32>(element, 4) * 4);
                u32 extra = 0;
                if ((format & 0x800) < 0x800 && ((format & 0xff) - 1) < 0xe) {
                    const u32 shifted = (format & 0xf) << 15;
                    if ((format & 0xf00) == 0x700) {
                        extra = shifted;
                    }
                    if ((format & 0xfe) != 6) {
                        extra = shifted;
                    }
                }
                v[0] = static_cast<u32>(address);
                v[1] = (stride & 0x3fff) << 16 | static_cast<u32>(address >> 32) & 0xfff;
                v[2] = stride != 0 ? Rd<u32>(buffer, 0x180) / stride : 0;
                v[3] = (format >> 12 & 0xfff) | extra | (format & 0x700) << 4 | 0x20000000;
            }
            break;
        }
        case 19:
        case 21:
        case 22: {
            const auto used = EngineUsedSlots(block, type);
            const u32 limit = type == 19 ? 128u : 16u;
            const u32 entry = type == 19 ? 8u : 4u;
            for (u32 s = 0; s < limit && d.refuse == RfNone; ++s) {
                if (((used[s >> 6] >> (s & 63)) & 1) != 0) {
                    AddSlot(d, stage, type, s, 0xffff, start, entry, ctx);
                }
            }
            break;
        }
        case 4:
        case 25:
            d.refuse = RfCompute;
            break;
        default:
            d.refuse = RfUnknownInput;
            break;
        }
    }
}

void Capture(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    Draw& d = t_draw;
    t_ndd_ctx = ctx;
    d.kind = kind;
    d.a1 = a1;
    d.a2 = a2;
    d.a3 = a3;
    d.refuse = RfNone;
    d.binding_count = 0;
    d.geometry_count = 0;
    d.fetch_address = 0;
    d.global_table = 0;
    d.eud = false;
    d.fixed = nullptr;
    d.ud_pointer = {};
    d.vertex_sgpr = 0xff;
    d.vertex_count = 0;
    const bool ok = Guarded([&] {
        if ((Rd<u64>(ctx, 0x4678) | Rd<u64>(ctx, 0x4680) | Rd<u64>(ctx, 0x4688)) != 0) {
            d.refuse = RfOtherStage;
            return u64{1};
        }
        if (Rd<u32>(ctx, 0x130c8) == 0x200) {
            d.refuse = RfDispatchDraw;
            return u64{1};
        }
        const u64 vs = Rd<u64>(ctx, Ctx::VertexShader);
        const u64 ps = Rd<u64>(ctx, Ctx::PixelShader);
        if (!ObjOk(vs) || !ObjOk(ps)) {
            d.refuse = RfBadObject;
            return u64{1};
        }
        const u64 vs_gnm = vs != 0 ? Rd<u64>(vs, 0x120) : 0;
        if (vs_gnm == 0) {
            d.refuse = RfNoShader;
            return u64{1};
        }
        if (Rd<u64>(vs, 0x420) != 0) {
            d.refuse = RfVsVariant;
            return u64{1};
        }
        d.fixed = Fixed::Build(ctx, ResolveDevice());
        Stage(d, ctx, 0, vs, vs_gnm, 0x28);
        if (ps != 0) {
            if (const u64 ps_gnm = Rd<u64>(ps, 0x120); ps_gnm != 0 && d.refuse == RfNone) {
                Stage(d, ctx, 1, ps, ps_gnm, 0x3c);
            }
        }
        if (const u64 view = Rd<u64>(ctx, Ctx::CurrentIndexBuffer); view != 0 && ObjOk(view)) {
            AddGeometry(d, view);
            d.index_base = (Rd<u32>(view, 0x60) & 0xfffffffeu) | (u64{Rd<u32>(view, 0x64) & 0xff} << 32);
        } else {
            d.index_base = 0;
        }
        d.index_type = Rd<u32>(ctx, 0x64);
        if (Rd<u32>(ctx, 0x60) != 0x39) {
            d.refuse = RfIndexType;
        }
        return u64{1};
    }) != 0;
    if (!ok) {
        d.refuse = RfFaulted;
    }
}

// ---- S2b: the description's identity and its moving constants, kept by record number for the raster thread
constexpr u32 ShadowSlots = 16384;
std::unique_ptr<NddShadow[]> g_shadow;
std::once_flag g_shadow_once;
std::atomic<u64> g_keys{0}, g_key_ns{0};

thread_local u64 t_ndd_site = 0; ///< S3: the generator's call site (Ghidra address), part of the key (the draw class comes from it)

/// The description's key, moving constants and vertex table into `s` (no number yet)
void MakeShadow(NddShadow& s, u64 ctx) {
    const Draw& d = t_draw;
    const auto& frame_ring = VideoCore::UntrackedRing::Get();
    u64 key = 0xcbf29ce484222325ull;
    const auto mix = [&key](u64 v) { key = (key ^ v) * 0x100000001b3ull; key ^= key >> 29; };
    const u64 vs = Rd<u64>(ctx, Ctx::VertexShader);
    const u64 ps = Rd<u64>(ctx, Ctx::PixelShader);
    mix(vs != 0 ? Rd<u64>(vs, 0x10) : 0);
    mix(ps != 0 ? Rd<u64>(ps, 0x10) : 0);
    mix(Rd<u64>(ctx, Ctx::InputLayout));
    mix(reinterpret_cast<u64>(d.fixed));
    mix(d.fetch_address);
    mix(d.global_table);
    mix(d.kind);
    mix(t_ndd_site);
    mix(d.a3); // (the base vertex goes into the vertex shader's user data: constant within a key)
    const u32 targets = std::min<u32>(Rd<u32>(ctx, Ctx::RenderTargetCount), 8);
    mix(targets);
    for (u32 i = 0; i < targets; ++i) {
        const u64 view = Rd<u64>(ctx, Ctx::RenderTargets + i * 8);
        mix(view != 0 && ObjOk(view) ? Rd<u64>(view, 0x10) : 0);
    }
    const u64 depth = Rd<u64>(ctx, Ctx::DepthStencilView);
    mix(depth != 0 && ObjOk(depth) ? Rd<u64>(depth, 0x10) : 0);
    s.moving_count = 0;
    s.moving_overflow = false;
    for (u32 i = 0; i < d.binding_count; ++i) {
        const Binding& b = d.bindings[i];
        mix(u64{b.stage} | u64{b.kind} << 8 | u64{b.offset} << 16 | u64{b.slot} << 32 | u64{b.dwords} << 48);
        mix(b.id);
        mix(b.view_id);
        bool moving = false;
        if (b.kind == 1 && frame_ring.Active()) {
            const u64 address = u64{b.words[0]} | (u64{b.words[1] & 0xfff} << 32);
            const u32 stride = (b.words[1] >> 16) & 0x3fff;
            const u32 size = stride != 0 ? stride * b.words[2] : b.words[2];
            if (address >= frame_ring.Start() && address < frame_ring.End()) {
                moving = true;
                mix(0x52494e47ull);
                mix(size);
                if (s.moving_count < NddShadow::MaxMoving) {
                    s.moving_address[s.moving_count] = address;
                    s.moving_size[s.moving_count] = size;
                    ++s.moving_count;
                } else {
                    s.moving_overflow = true;
                }
            }
        }
        if (!moving) {
            for (u32 w = 0; w < b.dwords && w < 8; ++w) {
                mix(b.words[w]);
            }
        }
    }
    for (u32 g = 0; g < d.geometry_count; ++g) {
        mix(d.geometry[g]);
    }
    s.key = key | 1;
    s.count = static_cast<u32>(d.a1);
    s.first = static_cast<u32>(d.a2);
    s.ud_pointer = d.ud_pointer;
    s.vertex_sgpr = d.vertex_sgpr;
    s.vertex_count = d.vertex_count;
    s.vertex_words = d.vertex_words;
}

NddShadow& ShadowSlot(u64 seq) {
    std::call_once(g_shadow_once, [] { g_shadow = std::make_unique<NddShadow[]>(ShadowSlots); });
    return g_shadow[seq % ShadowSlots];
}

void Keep(u64 seq, u64 ctx) {
    const u64 t0 = NowNs();
    NddShadow& s = ShadowSlot(seq);
    s.seq = 0;
    MakeShadow(s, ctx);
    s.seq = seq;
    g_keys.fetch_add(1, std::memory_order_relaxed);
    g_key_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
}

// ---- S3 (TLG_NDD=2): the published keys, and the native draw on the hook side
constexpr u32 PublishedSlots = 1u << 20;
std::unique_ptr<std::atomic<u64>[]> g_published = std::make_unique<std::atomic<u64>[]>(PublishedSlots);
std::atomic<u64> g_published_count{0};
enum NddHook : u32 { NhNative = 0, NhNotPublished, NhRefused, NhClassOff, NhPostDraw, NhRingFull, NhTagFailed, NhCount };
constexpr const char* NddHookNames[NhCount] = {"native_draws", "key_not_published_old_path", "description_refused_old_path", "class_off_old_path", "post_draw_flag_old_path",
                                               "record_ring_full_old_path", "MUST_BE_0_tag_write_failed"};
std::array<std::atomic<u64>, NhCount> g_hook{};
std::array<std::atomic<u64>, 8> g_front{};
std::atomic<u64> g_native_ns{0};

bool Published(u64 key) {
    for (u32 probe = 0; probe < 64; ++probe) {
        const u64 at = g_published[(key + probe * 0x9E37ull) & (PublishedSlots - 1)].load(std::memory_order_acquire);
        if (at == key) {
            return true;
        }
        if (at == 0) {
            return false;
        }
    }
    return false;
}

void Publish(u64 key) {
    for (u32 probe = 0; probe < 64; ++probe) {
        auto& slot = g_published[(key + probe * 0x9E37ull) & (PublishedSlots - 1)];
        u64 at = slot.load(std::memory_order_acquire);
        if (at == key) {
            return;
        }
        if (at == 0 && slot.compare_exchange_strong(at, key, std::memory_order_acq_rel)) {
            g_published_count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (at == key) {
            return;
        }
    }
}

/// The draw as a native tag. 0: not taken (the caller takes the old path; the description in t_draw is complete when `Refuse` is none), 1: drawn natively, 2: the tag
/// could not be written (the caller runs the game's own draw function, as the hook does when its tag fails)
u32 TryNative(u64 ctx, u64 count, u64 first, u64 a3, u64 a4, u64 ret) {
    const u64 t0 = NowNs();
    Capture(ctx, 0, count, first, a3);
    if (t_draw.refuse != RfNone) {
        g_hook[NhRefused].fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    thread_local NddShadow shadow;
    MakeShadow(shadow, ctx);
    if (!Published(shadow.key | 1)) {
        g_hook[NhNotPublished].fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const Class cls = Classify(ret);
    if (((Core::NativeConfig::DrawClasses >> cls) & 1) == 0) {
        g_hook[NhClassOff].fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if ((Rd<u8>(ctx, 0x13009) & 1) != 0 || (Rd<u8>(ctx, 0x48de) & 1) != 0) {
        g_hook[NhPostDraw].fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (RecordRingFull(next_seq.load(std::memory_order_relaxed) + 1)) {
        g_hook[NhRingFull].fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    // what the hook does before its record: the frame timeline, the stream probes, the targets' refresh, the game's resource tracking
    FrameTimeline::Hook();
    RefreshTargets(ctx);
    if ((a4 & 0xff) != 0) {
        const u64 vertex_shader = Rd<u64>(ctx, Ctx::VertexShader);
        if (vertex_shader != 0 && Rd<u64>(vertex_shader, 0x420) == 0 && Rd<u64>(ctx, 0x4680) == 0 && Rd<u64>(ctx, 0x4688) == 0 && Rd<u32>(ctx, 0x130c8) != 0x200) {
            RunResourceTracking(ctx);
        }
    }
    // the description's number (a record number: announced uploads and read-back marks key on it), no record
    const u64 seq = TakeSeq();
    {
        auto& slot = Slot(seq);
        slot.seq.store(0, std::memory_order_release);
        slot.caller = ret;
        slot.kind = 0;
        slot.flags = 0;
    }
    NddShadow& kept = ShadowSlot(seq);
    kept.seq = 0;
    kept = shadow;
    kept.key = shadow.key | 1;
    kept.seq = seq;
    u32 words[2 + VideoCore::NativeTagPayloadDwords];
    const u64 k1 = kept.key;
    const u64 k2 = (count & 0xffffffffull) | (first << 32);
    const u64 k3 = a3;
    words[0] = 0xC0000000u | ((VideoCore::NativeTagPayloadDwords - 1) << 16) | (0x10u << 8); // PM4 NOP
    words[1] = VideoCore::NativeTagMagic;
    words[2] = static_cast<u32>(cls) | (NddTagKind << 8) | VideoCore::NativeTagExecFlag;
    std::memcpy(&words[3], &k1, sizeof(u64));
    std::memcpy(&words[5], &k2, sizeof(u64));
    std::memcpy(&words[7], &k3, sizeof(u64));
    std::memcpy(&words[9], &seq, sizeof(u64));
    words[11] = 0;
    words[12] = 0;
    if (!WriteDwords(ctx, words, 2 + VideoCore::NativeTagPayloadDwords - 1)) {
        g_hook[NhTagFailed].fetch_add(1, std::memory_order_relaxed);
        return 2;
    }
    // what the hook does after an executed record: the targets' side effects when they changed, the context's draw counters and stamps
    if (auto& state = ContextStateOf(ctx); state.target_pointers != TargetPointers(ctx)) {
        state.target_pointers = TargetPointers(ctx);
        ApplyTargetSideEffects(ctx);
    }
    exec_drawn.fetch_add(1, std::memory_order_relaxed);
    Live().gfx_tags.fetch_add(1, std::memory_order_relaxed);
    Live().gfx_exec.fetch_add(1, std::memory_order_relaxed);
    ExecSideEffects(ctx, 0, count, first, a3);
    g_hook[NhNative].fetch_add(1, std::memory_order_relaxed);
    g_native_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    return 1;
}

void PublishS3() {
    nlohmann::json hook = nlohmann::json::object(), front = nlohmann::json::object();
    for (u32 i = 0; i < NhCount; ++i) {
        hook[NddHookNames[i]] = g_hook[i].load();
    }
    const u64 n = g_hook[NhNative].load();
    hook["native_us_per_draw"] = n != 0 ? static_cast<double>(g_native_ns.load()) / 1000.0 / static_cast<double>(n) : 0.0;
    static constexpr const char* names[6] = {"native_ops", "MUST_BE_0_no_stored_plan_or_description", "keys_stored", "keys_ineligible", "old_records_without_description", "spare"};
    for (u32 i = 0; i < 5; ++i) {
        front[names[i]] = g_front[i].load();
    }
    Core::DebugServer::Publish("ndd_s3", {{"mode", Mode()}, {"keys_published", g_published_count.load()}, {"hook", hook}, {"front", front}});
}
std::atomic<u64> g_s3_publish_ns{0};
void MaybePublishS3() {
    const u64 now = NowNs();
    u64 last = g_s3_publish_ns.load(std::memory_order_relaxed);
    if (now - last > 2'000'000'000ull && g_s3_publish_ns.compare_exchange_strong(last, now)) {
        PublishS3();
    }
}

// ---- the comparison with the record and the report
enum Diff : u32 { DfBindingsMissing, DfBindingsExtra, DfBindingFields, DfWords, DfIds, DfGeometry, DfFixed, DfArgs, DfIndex, DfRecordSpecial, DfRecordOverflow, DfNoRecord, DfCount };
constexpr const char* DiffNames[DfCount] = {"MUST_BE_0_record_binding_not_in_ndd", "MUST_BE_0_ndd_binding_not_in_record", "MUST_BE_0_binding_place_differs", "MUST_BE_0_words_differ",
                                            "MUST_BE_0_ids_differ", "MUST_BE_0_geometry_ids_differ", "MUST_BE_0_fixed_state_differs", "MUST_BE_0_draw_arguments_differ",
                                            "MUST_BE_0_index_buffer_differs", "record_special_pipeline_ndd_complete", "record_bindings_overflow", "no_record_made"};
std::array<std::atomic<u64>, DfCount> g_diff{};
std::array<std::atomic<u64>, RfCount> g_refuse{};
std::atomic<u64> g_draws{0}, g_compared{0}, g_equal{0}, g_capture_ns{0}, g_bindings{0}, g_eud{0};
std::atomic<u64> g_last_publish_ns{0};
std::atomic<u32> g_logged{0};

bool SameBinding(const Binding& n, const RecordBinding& r, u32& field) {
    if (n.offset != r.offset || n.table_sgpr != r.table_sgpr || n.entry_dwords != r.entry_dwords || n.dwords != r.dwords) {
        field = DfBindingFields;
        return false;
    }
    if (std::memcmp(n.words, r.words, n.dwords * 4) != 0) {
        field = DfWords;
        return false;
    }
    if (n.id != r.id || n.view_id != r.view_id) {
        field = DfIds;
        return false;
    }
    return true;
}

void Publish() {
    nlohmann::json out;
    out["mode"] = Mode();
    out["generator_draws"] = g_draws.load();
    out["compared"] = g_compared.load();
    out["equal"] = g_equal.load();
    const u64 n = g_draws.load();
    out["capture_us_per_draw"] = n != 0 ? static_cast<double>(g_capture_ns.load()) / 1000.0 / static_cast<double>(n) : 0.0;
    out["bindings_per_draw"] = n != 0 ? static_cast<double>(g_bindings.load()) / static_cast<double>(n) : 0.0;
    out["with_extended_user_data"] = g_eud.load();
    out["s2b_keys_kept"] = g_keys.load();
    out["s2b_key_us_per_draw"] = g_keys.load() != 0 ? static_cast<double>(g_key_ns.load()) / 1000.0 / static_cast<double>(g_keys.load()) : 0.0;
    nlohmann::json diffs, refuse;
    for (u32 i = 0; i < DfCount; ++i) {
        diffs[DiffNames[i]] = g_diff[i].load();
    }
    for (u32 i = 1; i < RfCount; ++i) {
        refuse[RefuseNames[i]] = g_refuse[i].load();
    }
    out["differences"] = diffs;
    out["left_to_the_old_path"] = refuse;
    Core::DebugServer::Publish("ndd_s2a", std::move(out));
}

void Compare(u64 seq, u64 capture_ns) {
    const Draw& d = t_draw;
    g_draws.fetch_add(1, std::memory_order_relaxed);
    g_capture_ns.fetch_add(capture_ns, std::memory_order_relaxed);
    g_bindings.fetch_add(d.binding_count, std::memory_order_relaxed);
    if (d.eud) {
        g_eud.fetch_add(1, std::memory_order_relaxed);
    }
    if (d.refuse != RfNone) {
        g_refuse[d.refuse].fetch_add(1, std::memory_order_relaxed);
    } else if (seq == 0) {
        g_diff[DfNoRecord].fetch_add(1, std::memory_order_relaxed);
    } else {
        const NativeRecord& r = Slot(seq);
        g_compared.fetch_add(1, std::memory_order_relaxed);
        std::array<bool, DfCount> diff{};
        if (r.bindings_for != seq || r.bindings_overflow) {
            diff[DfRecordOverflow] = true;
        } else {
            std::array<bool, MaxRecordBindings> matched{};
            for (u32 i = 0; i < r.binding_count; ++i) {
                const RecordBinding& rb = r.bindings[i];
                bool found = false;
                for (u32 k = 0; k < d.binding_count && !found; ++k) {
                    const Binding& nb = d.bindings[k];
                    if (!matched[k] && nb.stage == rb.stage && nb.kind == rb.kind && nb.slot == rb.slot && nb.table_sgpr == rb.table_sgpr) {
                        matched[k] = true;
                        found = true;
                        u32 field = 0;
                        if (!SameBinding(nb, rb, field)) {
                            diff[field] = true;
                        }
                    }
                }
                if (!found) {
                    diff[DfBindingsMissing] = true;
                }
            }
            for (u32 k = 0; k < d.binding_count; ++k) {
                if (!matched[k]) {
                    diff[DfBindingsExtra] = true;
                }
            }
        }
        // the vertex and index buffer ids (as sets)
        bool geometry_same = r.geometry_id_count == d.geometry_count;
        for (u32 i = 0; i < d.geometry_count && geometry_same; ++i) {
            geometry_same = std::find(r.geometry_ids.begin(), r.geometry_ids.begin() + r.geometry_id_count, d.geometry[i]) != r.geometry_ids.begin() + r.geometry_id_count;
        }
        diff[DfGeometry] = !geometry_same;
        diff[DfFixed] = r.fixed != d.fixed;
        if (d.kind == 0) {
            diff[DfArgs] = r.a1 != static_cast<u32>(d.a1) || r.a2 != static_cast<u32>(d.a2) || (r.args.mask & DrawArgs::NumIndices) == 0 || r.args.num_indices != static_cast<u32>(d.a1);
        } else {
            diff[DfArgs] = r.a1 != static_cast<u32>(d.a1) || r.a2 != static_cast<u32>(d.a2);
        }
        if ((r.args.mask & DrawArgs::IndexBase) != 0) {
            diff[DfIndex] = r.args.index_base_lo != static_cast<u32>(d.index_base) || r.args.index_base_hi != static_cast<u32>(d.index_base >> 32) || r.args.index_type != d.index_type;
        }
        diff[DfRecordSpecial] = (r.flags & SpecialPipeline) != 0;
        bool any = false;
        for (u32 i = 0; i < DfCount; ++i) {
            if (diff[i]) {
                g_diff[i].fetch_add(1, std::memory_order_relaxed);
                any |= i < DfRecordSpecial;
                if (i < DfRecordSpecial && g_logged.fetch_add(1, std::memory_order_relaxed) < 24) {
                    TLG_LOG(CP, Warn, "S2a NDD differs from record {} ({}): kind {} bindings ndd {} record {} geometry ndd {} record {} fixed {} / {} flags {:#x} reason {:#x}", seq, DiffNames[i], d.kind,
                            d.binding_count, r.binding_count, d.geometry_count, r.geometry_id_count, static_cast<const void*>(d.fixed), static_cast<const void*>(r.fixed), r.flags, r.reason);
                }
            }
        }
        if (!any) {
            g_equal.fetch_add(1, std::memory_order_relaxed);
            if (t_ndd_ctx != 0) {
                Keep(seq, t_ndd_ctx);
            }
        }
    }
    const u64 now = NowNs();
    u64 last = g_last_publish_ns.load(std::memory_order_relaxed);
    if (now - last > 2'000'000'000ull && g_last_publish_ns.compare_exchange_strong(last, now)) {
        Publish();
    }
}

} // namespace Ndd
} // namespace

bool NddShadowOn() noexcept {
    return Ndd::Mode() == 1;
}

u32 NddMode() noexcept {
    return Ndd::Mode();
}

void NddPublish(u64 key) noexcept {
    Ndd::Publish(key);
}

bool NddPublished(u64 key) noexcept {
    return Ndd::Published(key);
}

void NddConsumed(u64 seq) noexcept {
    NoteConsumed(seq);
}

void NddNoteFront(u32 what) noexcept {
    if (what < Ndd::g_front.size()) {
        Ndd::g_front[what].fetch_add(1, std::memory_order_relaxed);
    }
}

const NddShadow* NddShadowFor(u64 seq) noexcept {
    if (seq == 0 || !Ndd::g_shadow) {
        return nullptr;
    }
    const NddShadow& s = Ndd::g_shadow[seq % Ndd::ShadowSlots];
    return s.seq == seq ? &s : nullptr;
}
namespace {
} // namespace

void IssueIndirectDraw(u64 ctx, u64 buffer, u64 offset, u64 site_ghidra) {
    // the draw a pass loop makes at its call site (return address `site_ghidra`), through the draw hook
    static const u64 original = Core::GuestHooks::OriginalEntry("DrawIndexedIndirect");
    const u64 site = ImageBase() + (site_ghidra - 0x1000000);
    const bool census = IssueCensus();
    const u64 t0 = census ? IssueNow() : 0;
    const bool ndd = Ndd::Mode() == 1;
    const u64 ndd_t0 = ndd ? NowNs() : 0;
    if (ndd) {
        Ndd::Capture(ctx, 2, buffer, offset, 0);
    }
    const u64 ndd_ns = ndd ? NowNs() - ndd_t0 : 0;
    generator_issuing = true;
    const bool taken = TagIndirect(ctx, buffer, offset, 0, 0, 0, site) != 0;
    generator_issuing = false;
    if (ndd) {
        Ndd::Compare(t_tag_seq, ndd_ns);
    }
    const u64 t1 = census ? IssueNow() : 0;
    if (taken || original == 0) {
        if (census) {
            issue_ticks[1][0]++;
            issue_ticks[1][1] += t1 - t0;
            issue_taken_by_tag[1]++;
        }
        return;
    }
    reinterpret_cast<GuestDraw6>(original)(ctx, buffer, offset, 0, 0, 0);
    if (census) {
        issue_ticks[1][0]++;
        issue_ticks[1][1] += t1 - t0;
        issue_ticks[1][2] += IssueNow() - t1;
    }
}

bool IssueWorkerDraw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    return Vkb::TakeDrawWorker(ctx, kind, a1, a2, a3);
}
void HandOverTargets(u64 ctx) {
    Vkb::NoteTargetsHandedOver(ctx);
}
bool IssueWorkerInlineDraw(u64 ctx, u32 count) {
    Vkb::TakeInlineDrawWorker(ctx, count);
    return true;
}
void NoteDrawHandedOver(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    Vkb::NoteDrawNotMade(ctx, kind, a1, a2, a3);
}
void NoteInlineDrawHandedOver(u64 ctx, u32 count, u32 instances) {
    Vkb::NoteInlineDrawNotMade(ctx, count, instances);
}
nlohmann::json WorkerDrawStats() {
    return {{"worker_draws", Vkb::worker_draws.load()}, {"worker_refused", Vkb::worker_refused.load()}};
}
void IssueIndexedDraw(u64 ctx, u64 count, u64 first, u64 site_ghidra, u64 a4, u64 a3) {
    L6Timers::Scope l6_scope{g_l6_draw_ns, g_l6_draw_n};
    // the draw a pass loop makes at its call site (return address `site_ghidra`; a4 is its fifth argument: the depth loop passes 1, the G-buffer loop 0), so the draw hook sees the same call site
    // as for a draw of the engine's own loop: the tag, then the original draw function unless the tag took the draw over
    static const u64 original = Core::GuestHooks::OriginalEntry("DrawIndexedCommon");
    const u64 site = ImageBase() + (site_ghidra - 0x1000000);
    const bool census = IssueCensus();
    const u64 t0 = census ? IssueNow() : 0;
    const bool ndd = Ndd::Mode() == 1;
    const u64 ndd_t0 = ndd ? NowNs() : 0;
    Ndd::t_ndd_site = site_ghidra;
    if (ndd) {
        Ndd::Capture(ctx, 0, count, first, a3);
    }
    const u64 ndd_ns = ndd ? NowNs() - ndd_t0 : 0;
    const bool ndd_real = Ndd::Mode() == 2;
    if (ndd_real) {
        // S3: a published key draws natively; else the old path below, and its description is kept so the front can store the plan of the key
        const u32 native = Ndd::TryNative(ctx, count, first, a3, a4, site);
        Ndd::MaybePublishS3();
        if (native == 1) {
            if (census) {
                issue_ticks[0][0]++;
                issue_ticks[0][1] += IssueNow() - t0;
                issue_taken_by_tag[0]++;
            }
            return;
        }
        if (native == 2) {
            reinterpret_cast<GuestDraw6>(original)(ctx, count, first, a3, a4, 0);
            return;
        }
    }
    generator_issuing = true;
    const bool taken = TagIndexed(ctx, count, first, a3, a4, 0, site) != 0;
    generator_issuing = false;
    if (ndd) {
        Ndd::Compare(t_tag_seq, ndd_ns);
    } else if (ndd_real && t_tag_seq != 0 && Ndd::t_draw.refuse == Ndd::RfNone) {
        Ndd::Keep(t_tag_seq, ctx);
    }
    const u64 t1 = census ? IssueNow() : 0;
    if (taken || original == 0) {
        if (census) {
            issue_ticks[0][0]++;
            issue_ticks[0][1] += t1 - t0;
            issue_taken_by_tag[0]++;
        }
        return;
    }
    reinterpret_cast<GuestDraw6>(original)(ctx, count, first, a3, a4, 0);
    if (census) {
        issue_ticks[0][0]++;
        issue_ticks[0][1] += t1 - t0;
        issue_ticks[0][2] += IssueNow() - t1;
    }
}

bool InlineAutoDrawTagged(u32 count) {
    return image_base.load(std::memory_order_relaxed) != 0 && count != 0 && count < 0x1000000;
}
namespace {
/// FUN_024a4ab0 (the constant update engine's pre draw) and the draw packet: what the inlined auto draw does after a PrepareDraw that returned true (the draw was not taken over).
void InlineAutoDrawTail(u64 ctx, u32 count, u32 instances) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(ImageBase() + (0x24a4ab0 - 0x1000000))(ctx + 0x4aa8);
    u64 cursor = Rd<u64>(ctx, 0x47d0);
    bool ok = true;
    if (static_cast<u32>((Rd<u64>(ctx, 0x47c8) - cursor) >> 2) < 7) {
        const u64 grow = Rd<u64>(ctx, 0x47d8);
        ok = (reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(grow)(ctx + 0x47c0, 7, Rd<u64>(ctx, 0x47e0)) & 0xff) != 0;
        if (ok) {
            cursor = Rd<u64>(ctx, 0x47d0);
        }
    }
    if (ok) {
        // What sceGnmDrawIndexAuto(cmdbuf, 7, count, flags) writes on a base PS4 (flags & 0x1ffffffe is 0 here): a DrawIndexAuto
        // packet (type 3, opcode 0x2d, two body dwords: index count, draw initiator 2) and a 3 dword NOP that fills the 7 dwords.
        u32* packet = reinterpret_cast<u32*>(cursor);
        packet[0] = 0xc0012d00u;
        packet[1] = count;
        packet[2] = 2u;
        packet[3] = 0xc0021000u;
        packet[4] = 0u;
        Wr<u64>(ctx, 0x47d0, Rd<u64>(ctx, 0x47d0) + 0x1c);
    }
    if ((Rd<u8>(ctx, 0x13009) & 1) != 0) {
        const u64 buffer = Rd<u64>(ctx, 0x4aa8);
        u64 at = Rd<u64>(buffer, 0x10);
        bool room = true;
        if (static_cast<u32>((Rd<u64>(buffer, 8) - at) >> 2) < 2) {
            room = (reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Rd<u64>(buffer, 0x18))(buffer, 2, Rd<u64>(buffer, 0x20)) & 0xff) != 0;
            at = Rd<u64>(buffer, 0x10);
        }
        if (room) {
            Wr<u32>(at, 0, 0xc0008500u);
            Wr<u64>(buffer, 0x10, Rd<u64>(buffer, 0x10) + 8);
        }
        Wr<u16>(ctx, 0x13009, 0x100);
    }
    Wr<u32>(ctx, 0x30, Rd<u32>(ctx, 0x30) + 1);
    Wr<u32>(ctx, 0x38, Rd<u32>(ctx, 0x38) + instances * count);
}
} // namespace

void IssueDispatch(u64 ctx, u64 x, u64 y, u64 z, bool fenced, u64 site_ghidra, bool async) {
    L6Timers::Scope l6_scope{g_l6_dispatch_ns, g_l6_dispatch_n};
    static const u64 original_plain = Core::GuestHooks::OriginalEntry("Dispatch_0247e340");
    static const u64 original_fenced = Core::GuestHooks::OriginalEntry("Dispatch_02479810");
    static const u64 original_asc = Core::GuestHooks::OriginalEntry("AscDispatch");
    static const u64 original_asc_fenced = Core::GuestHooks::OriginalEntry("AscDispatchFenced");
    const u64 original = async ? (fenced ? original_asc_fenced : original_asc) : (fenced ? original_fenced : original_plain);
    const u64 site = ImageBase() + (site_ghidra - 0x1000000);
    generator_issuing = true;
    const bool taken = (async ? TagAscDispatch(ctx, x, y, z, 0, 0, site) : fenced ? TagDispatchFenced(ctx, x, y, z, 0, 0, site) : TagDispatch(ctx, x, y, z, 0, 0, site)) != 0;
    generator_issuing = false;
    if (taken || original == 0) {
        return;
    }
    reinterpret_cast<GuestDraw6>(original)(ctx, x, y, z, 0, 0);
}

void IssueDispatchIndirect(u64 ctx, u64 buffer, u64 offset, u64 site_ghidra) {
    static const u64 original = Core::GuestHooks::OriginalEntry("DispatchIndirect");
    const u64 site = ImageBase() + (site_ghidra - 0x1000000);
    generator_issuing = true;
    const bool taken = TagDispatchIndirect(ctx, buffer, offset, 0, 0, 0, site) != 0;
    generator_issuing = false;
    if (taken || original == 0) {
        return;
    }
    reinterpret_cast<GuestDraw6>(original)(ctx, buffer, offset, 0, 0, 0);
}

void IssueInlineAutoDraw(u64 ctx, u32 count, u64 site_ghidra) {
    static const u64 original_prepare = Core::GuestHooks::OriginalEntry("PrepareDraw");
    const u64 site = ImageBase() + (site_ghidra - 0x1000000);
    generator_issuing = true;
    const u64 result = InlineAutoPrepare(ctx, count, site);
    generator_issuing = false;
    if (result != 0 || original_prepare == 0) {
        return; // the tag took the draw over: PrepareDraw returns false
    }
    if ((reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(original_prepare)(ctx, 0, 1) & 0xff) != 0) {
        InlineAutoDrawTail(ctx, count, Rd<u32>(ctx, 0x4724));
    }
}

void BuildUserLayout(u64 ctx, u32 stage, u64 shader, u32 inputs_offset, bool tags, UserLayout& out) {
    BuildUserLayoutImpl(ctx, stage, shader, inputs_offset, tags, out);
}
bool ComputeDescriptorWord(u64 ctx, bool async, u32 kind, u32 slot, u32 word, u32& out) {
    return ComputeDescriptorWordImpl(ctx, async, kind, slot, word, out);
}
void BuildAsyncLayout(u64 jcc, bool tags, UserLayout& out) {
    BuildAsyncLayoutImpl(jcc, tags, out);
}
const VkbVulkan::FixedState* FixedStateOf(u64 ctx) {
    return Fixed::Build(ctx, ResolveDevice());
}
bool VertexElementOf(u64 ctx, u32 element_index, VertexElement& out) {
    const u64 layout = Rd<u64>(ctx, Ctx::InputLayout);
    if (layout == 0 || element_index >= Rd<u32>(layout, Layout::ElementCount) || element_index >= 32) {
        return false;
    }
    const u64 element = layout + Layout::Elements + element_index * Layout::ElementStride;
    const u32 vertex_slot = Rd<u32>(element, 8);
    const u64 buffer = vertex_slot < 32 ? Rd<u64>(ctx, Ctx::VertexBufferSlots + vertex_slot * 8) : 0;
    if (buffer == 0 || !IsHeapPointer(buffer)) {
        return false;
    }
    const VAddr image = image_base.load(std::memory_order_relaxed);
    const u64 format_table = image + 0x6b035a0 - 0x1000000;
    const u32 format = Rd<u32>(format_table, Rd<u32>(element, 4) * 4);
    u32 extra = 0;
    if ((format & 0x800) < 0x800 && ((format & 0xff) - 1) < 0xe) {
        const u32 shifted = (format & 0xf) << 15;
        if ((format & 0xf00) == 0x700 || (format & 0xfe) != 6) {
            extra = shifted;
        }
    }
    const u32 word3 = (format >> 12 & 0xfff) | extra | (format & 0x700) << 4 | 0x20000000;
    const u64 start = u64(Rd<u32>(ctx, Ctx::VertexOffsets + vertex_slot * 4)) + Rd<u32>(element, 12);
    const u64 width = Rd<u32>(buffer, 0x180);
    out.buffer = buffer;
    out.start = start;
    out.address = Rd<u64>(buffer, 0x30) + start;
    out.bytes = width > start ? width - start : 0;
    out.stride = Rd<u32>(ctx, Ctx::VertexStrides + vertex_slot * 4);
    out.num_format = (word3 >> 12) & 7;
    out.data_format = (word3 >> 15) & 0xf;
    return true;
}

u64 FetchObjectOf(u64 ctx, u64 vs) {
    // the fetch shader object belongs to the input layout; without a layout the game binds the shader with no fetch address
    return Rd<u64>(ctx, Ctx::InputLayout) != 0 ? Rd<u64>(vs + 0x30, 0xe0) : 0;
}

VAddr ImageBase() {
    return image_base.load(std::memory_order_relaxed);
}

void SetImageBase(VAddr base) {
    image_base.store(base, std::memory_order_relaxed);
}

u64 NextSeq() {
    return next_seq.load(std::memory_order_acquire);
}

} // namespace Core::NativeDraw

namespace Core::NativeDraw {
void JobCallbackDone(u64 job) {
    AnimJobEnded(job);
}
bool GraphicsLabelFence(u64 address) {
    if (!Core::Vkb::On()) {
        return false;
    }
    VkbGraphicsFence(address, 0x10, false);
    return true;
}
void NoteUnderWaitingCopy(u64 address, u64 bytes, u32 kind) {
    if (!MapCopyLateCheck()) [[likely]] {
        return;
    }
    std::scoped_lock lock{waiting_copies_mutex};
    for (const WaitingCopy& w : waiting_copies) {
        if (address < w.destination + w.bytes && w.destination < address + bytes) {
            c_under_waiting_copy[kind].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}
bool MapCopiesWaiting() {
    return !t_map_copies.empty();
}
void TakeMapCopiesAtSubmit() {
    render_thread.store(ThisThread(), std::memory_order_relaxed);
    if (!t_map_copies.empty()) {
        c_map_copies_at_submit.fetch_add(t_map_copies.size(), std::memory_order_relaxed);
        TakeMapCopiesNow();
    }
    if (MapCopyLateCheck()) [[unlikely]] { // the exact form of the late check for these blocks: on the thread that fills them, nothing may change after the last copy
        for (const auto& [source, c] : t_made_copies) {
            (MapBlockHash(c) == c.hash ? c_blocks_done : c_blocks_filled_late).fetch_add(1, std::memory_order_relaxed);
        }
        t_made_copies.clear();
    }
}
nlohmann::json MapCopyReport() {
    nlohmann::json callers = nlohmann::json::array();
    {
        std::scoped_lock lock{map_callers_mutex};
        std::map<u64, std::array<u64, 3>> by_site; // copies, smallest, largest
        for (const auto& [k, n] : map_callers) {
            auto& s = by_site.try_emplace(k.first, std::array<u64, 3>{0, ~0ull, 0}).first->second;
            s[0] += n, s[1] = std::min(s[1], k.second), s[2] = std::max(s[2], k.second);
        }
        for (const auto& [site, s] : by_site) {
            callers.push_back({{"site", fmt::format("{:08x}", site)}, {"copies", s[0]}, {"bytes", {s[1], s[2]}}});
        }
    }
    return {{"callers", callers}, {"forced_to_run_before_the_fill", c_late_forced.load()}, {"blocks_done_at_their_last_copy", c_blocks_done.load()}, {"blocks_filled_after_their_last_copy", c_blocks_filled_late.load()}, {"written_by_the_processor_while_waiting", c_under_waiting_copy[0].load()}, {"moved_by_another_thread_while_waiting", c_under_waiting_copy[1].load()}, {"made_after_their_map", c_map_copies.load()}, {"of_other_threads_held", c_map_copies_other_thread.load()}, {"first_at_the_submit", c_map_copies_at_submit.load()},
            {"checked_filled_after_the_map", c_map_copies_filled.load()}, {"checked_the_same", c_map_copies_same.load()}};
}
u32 FrameAllocMark() {
    return FrameAllocMarkImpl();
}
void FrameAllocRewind(u32 mark) {
    FrameAllocRewindImpl(mark);
}

} // namespace Core::NativeDraw
