// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the game's own draw and dispatch functions leave in the game's objects (last-use marks, counters, the state of a cleared target), kept because the game reads it back.

#include <array>
#include <bit>
#include <cstring>
#include <string>
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_state.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/shader_binary.h"
#include "arico/binding/native_hooks.h"
#include "arico/diag/native_vkb_work_census.h"
#include "arico/binding/game_image.h"
#include "arico/device/draw_side_effects.h"
#include "arico/device/work_counters.h"

namespace Core::NativeDraw {

using namespace Core::Binding;

namespace {

// ---- hashing -----------------------------------------------------------------------------------------------------
struct Hasher {
    u64 h = 0xcbf29ce484222325ull;
    void Add(u64 v) {
        h ^= v;
        h *= 0x100000001b3ull;
        h ^= h >> 29;
    }
};

thread_local std::array<ContextState, 4> context_states;
thread_local u32 context_state_next;

} // namespace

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

namespace {

/// The game's per-resource tracking. Its own function flushes caches and draws passes that undo the console's colour and mask compression; our images are never compressed,
/// so only what it leaves in the resource counts: no pending uses, and a target in state 1 / 2 (cleared with a fast clear) goes to state 3.
void TrackResource(u64 resource) {
    Live().track_native.fetch_add(1, std::memory_order_relaxed);
    if (Rd<u32>(resource, offsetof(GraphicsTexture, kind)) == 1) {
        return;
    }
    if (Rd<u32>(resource, offsetof(GraphicsTexture, target_uses)) != 0) {
        Wr<u32>(resource, offsetof(GraphicsTexture, target_uses), 0);
    }
    const u32 state = Rd<u32>(resource, offsetof(GraphicsTexture, clear_state));
    if (state == 1 || state == 2) {
        Core::Vkb::WorkCensus::Note("transition_compressed_colour", 0); // D2 census (debug)
        Core::Vkb::NoteEngineCallSkipped(Core::Vkb::EngineCall::FastClearEliminate);
        Live().track_fce.fetch_add(1, std::memory_order_relaxed);
        Wr<u32>(resource, offsetof(GraphicsTexture, clear_state), 3);
    }
}

} // namespace

/// What the game's own preparation of a dispatch leaves in its objects: the last-use stamps of the shader, its constant buffers and views (the delayed delete reads them), and
/// the place of the append / consume counters. (Its tables of descriptors are only read by the game's own dispatch, which does not run any more.)
void ComputeSideEffects(u64 ctx) {
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    const u64 shader = Rd<u64>(ctx, offsetof(GraphicsContext, compute_shader));
    const u32 stamp = Rd<u32>(ctx, offsetof(GraphicsContext, frame_stamp));
    Wr<u32>(shader, offsetof(GraphicsShader, frame_stamp), stamp);
    for (u32 bits = Rd<u32>(shader, offsetof(GraphicsShader, constant_buffers_used)) & 0xffff; bits != 0; bits &= bits - 1) {
        const u32 slot = static_cast<u32>(std::countr_zero(bits));
        if (const u64 buffer = Rd<u64>(ctx, offsetof(GraphicsContext, compute_constant_buffers) + slot * 8); valid(buffer)) {
            Wr<u32>(buffer, offsetof(GraphicsTexture, frame_stamp), stamp);
        }
    }
    for (u32 half = 0; half < 2; ++half) {
        for (u64 bits = Rd<u64>(shader, offsetof(GraphicsShader, views_used) + half * 8); bits != 0; bits &= bits - 1) {
            const u32 slot = half * 64 + static_cast<u32>(std::countr_zero(bits));
            if (const u64 view = Rd<u64>(ctx, offsetof(GraphicsContext, compute_shader_views) + slot * 8); valid(view)) {
                Wr<u32>(view, offsetof(GraphicsView, frame_stamp), stamp);
                if (const u64 texture = Rd<u64>(view, offsetof(GraphicsView, texture)); valid(texture)) {
                    Wr<u32>(texture, offsetof(GraphicsTexture, frame_stamp), stamp);
                }
            }
        }
    }
    for (u32 bits = Rd<u32>(shader, offsetof(GraphicsShader, write_views_used)) & 0xff; bits != 0; bits &= bits - 1) {
        const u32 slot = static_cast<u32>(std::countr_zero(bits));
        if (const u64 view = Rd<u64>(ctx, offsetof(GraphicsContext, compute_write_views) + slot * 8); valid(view)) {
            Wr<u32>(view, offsetof(GraphicsView, frame_stamp), stamp);
            if (Rd<u32>(view, offsetof(GraphicsView, dimension)) == 1) {
                Wr<u32>(view, offsetof(GpuOutputView, counter_slot), slot);
                Wr<u32>(ctx, offsetof(GraphicsContext, counter_range), Rd<u32>(ctx, offsetof(GraphicsContext, counter_base)) << 16 | 0x10);
            }
        }
    }
}

/// Cheap identity of the bound render and depth views (the flags and stamps of a target bind depend on these only).
u64 TargetPointers(u64 ctx) {
    Hasher h;
    const u32 count = Rd<u32>(ctx, offsetof(GraphicsContext, target_count));
    h.Add(count);
    for (u32 slot = 0; slot < 7 && slot < count; ++slot) {
        h.Add(Rd<u64>(ctx, offsetof(GraphicsContext, target_views) + slot * 8));
    }
    h.Add(Rd<u64>(ctx, offsetof(GraphicsContext, last_target_view)));
    h.Add(Rd<u64>(ctx, offsetof(GraphicsContext, depth_view)));
    return h.h | 1;
}

/// What the game's target bind leaves in the resources and views: usage flags and the last-use stamp.
void ApplyTargetSideEffects(u64 ctx) {
    const u32 stamp = Rd<u32>(ctx, offsetof(GraphicsContext, frame_stamp));
    const u32 count = Rd<u32>(ctx, offsetof(GraphicsContext, target_count));
    for (u32 slot = 0; slot < count && slot < 7; ++slot) {
        const u64 view = Rd<u64>(ctx, offsetof(GraphicsContext, target_views) + slot * 8);
        if (view == 0) {
            continue;
        }
        if (const u64 resource = Rd<u64>(view, offsetof(GraphicsView, texture)); resource != 0) {
            if (Rd<u32>(resource, offsetof(GraphicsTexture, clear_state)) == 1) {
                Wr<u32>(resource, offsetof(GraphicsTexture, clear_state), 2);
            }
            Wr<u32>(resource, offsetof(GraphicsTexture, target_uses), Rd<u32>(resource, offsetof(GraphicsTexture, target_uses)) | (0x40u << slot));
        }
        Wr<u32>(view, offsetof(GraphicsView, frame_stamp), stamp);
    }
    if (const u64 dsv = Rd<u64>(ctx, offsetof(GraphicsContext, depth_view)); dsv != 0) {
        if (const u64 resource = Rd<u64>(dsv, offsetof(GraphicsView, texture)); resource != 0) {
            Wr<u32>(resource, offsetof(GraphicsTexture, target_uses), Rd<u32>(resource, offsetof(GraphicsTexture, target_uses)) | 0x4000);
        }
        Wr<u32>(dsv, offsetof(GraphicsView, frame_stamp), stamp);
    }
}

namespace {

/// The copies the game's own preparation of a draw keeps of the first vertex / first instance registers of the vertex stage (stage 2 of a
/// vertex and pixel pipeline), as it leaves them.
void FirstVertexShadows(u64 ctx) {
    constexpr u32 Stage = 2;
    const u64 vertex_shader = Rd<u64>(ctx, offsetof(GraphicsContext, vertex_shader));
    if (vertex_shader == 0) {
        return;
    }
    const u32 vertex_location = Rd<u8>(vertex_shader, offsetof(GraphicsShader, vertex_offset_register));
    const u32 instance_location = Rd<u8>(vertex_shader, offsetof(GraphicsShader, instance_offset_register));
    if (vertex_location == 0) {
        Wr<u32>(ctx, offsetof(GraphicsContext, stage_vertex_register) + Stage * 4, 0);
    } else {
        Wr<u32>(ctx, offsetof(GraphicsContext, stage_first_vertex) + Stage * 4, Rd<u32>(ctx, offsetof(GraphicsContext, first_vertex)));
        Wr<u32>(ctx, offsetof(GraphicsContext, stage_vertex_register) + Stage * 4, vertex_location);
    }
    if (instance_location == 0) {
        Wr<u32>(ctx, offsetof(GraphicsContext, stage_instance_register) + Stage * 4, 0);
    } else {
        Wr<u32>(ctx, offsetof(GraphicsContext, stage_first_instance) + Stage * 4, Rd<u32>(ctx, offsetof(GraphicsContext, first_instance)));
        Wr<u32>(ctx, offsetof(GraphicsContext, stage_instance_register) + Stage * 4, instance_location);
    }
}

} // namespace

/// What the game's own draw functions and their preparation leave in its objects.
void ExecSideEffects(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (kind == 2) {
        Wr<u32>(ctx, offsetof(GraphicsContext, cleared_word), 0);
        const u32 stamp = Rd<u32>(ctx, offsetof(GraphicsContext, frame_stamp));
        for (const u64 object : {Rd<u64>(ctx, offsetof(GraphicsContext, vertex_shader)), Rd<u64>(ctx, offsetof(GraphicsContext, pixel_shader)),
                                 Rd<u64>(ctx, offsetof(GraphicsContext, blend_state)), Rd<u64>(ctx, offsetof(GraphicsContext, rasterizer_state)),
                                 Rd<u64>(ctx, offsetof(GraphicsContext, depth_stencil_state))}) {
            if (object != 0) {
                Wr<u32>(object, offsetof(GraphicsStateHeader, frame_stamp), stamp);
            }
        }
        return;
    }
    if (Rd<u32>(ctx, offsetof(GraphicsContext, instance_count)) != 1) {
        Wr<u32>(ctx, offsetof(GraphicsContext, instance_count), 1);
    }
    Wr<u32>(ctx, offsetof(GraphicsContext, first_vertex), static_cast<u32>(kind == 0 ? a3 : a2));
    Wr<u32>(ctx, offsetof(GraphicsContext, first_instance), 0);
    FirstVertexShadows(ctx);
    Wr<u32>(ctx, offsetof(GraphicsContext, draws), Rd<u32>(ctx, offsetof(GraphicsContext, draws)) + 1);
    Wr<u32>(ctx, offsetof(GraphicsContext, drawn_vertices), Rd<u32>(ctx, offsetof(GraphicsContext, drawn_vertices)) + static_cast<u32>(a1));
    const u32 stamp = Rd<u32>(ctx, offsetof(GraphicsContext, frame_stamp));
    for (const u64 object : {Rd<u64>(ctx, offsetof(GraphicsContext, vertex_shader)), Rd<u64>(ctx, offsetof(GraphicsContext, pixel_shader)),
                             Rd<u64>(ctx, offsetof(GraphicsContext, blend_state)), Rd<u64>(ctx, offsetof(GraphicsContext, rasterizer_state)),
                             Rd<u64>(ctx, offsetof(GraphicsContext, depth_stencil_state))}) {
        if (object != 0) {
            Wr<u32>(object, offsetof(GraphicsStateHeader, frame_stamp), stamp);
        }
    }
    if (const u64 layout = Rd<u64>(ctx, offsetof(GraphicsContext, vertex_layout)); layout != 0) {
        Wr<u32>(layout, offsetof(GraphicsStateHeader, frame_stamp), stamp);
        const u32 elements = Rd<u32>(layout, offsetof(VertexLayoutState, element_count));
        for (u32 e = 0; e < elements && e < 32; ++e) {
            const u32 vertex_slot = Rd<u32>(layout + offsetof(VertexLayoutState, elements) + e * sizeof(VertexLayoutState::Element), offsetof(VertexLayoutState::Element, slot));
            if (const u64 buffer = vertex_slot < 32 ? Rd<u64>(ctx, offsetof(GraphicsContext, vertex_buffers) + vertex_slot * 8) : 0; buffer != 0) {
                Wr<u32>(buffer, offsetof(GraphicsTexture, frame_stamp), stamp);
            }
        }
    }
}

/// What the preparation of a draw itself leaves in the game's objects (the draw function around it does its own counters).
void PrepareDrawSideEffects(u64 ctx) {
    Wr<u32>(ctx, offsetof(GraphicsContext, first_instance), 0);
    FirstVertexShadows(ctx);
    const u32 stamp = Rd<u32>(ctx, offsetof(GraphicsContext, frame_stamp));
    for (const u64 object : {Rd<u64>(ctx, offsetof(GraphicsContext, vertex_shader)), Rd<u64>(ctx, offsetof(GraphicsContext, pixel_shader)), Rd<u64>(ctx, offsetof(GraphicsContext, blend_state)),
                             Rd<u64>(ctx, offsetof(GraphicsContext, rasterizer_state)), Rd<u64>(ctx, offsetof(GraphicsContext, depth_stencil_state))}) {
        if (object != 0) {
            Wr<u32>(object, offsetof(GraphicsStateHeader, frame_stamp), stamp);
        }
    }
    if (const u64 layout = Rd<u64>(ctx, offsetof(GraphicsContext, vertex_layout)); layout != 0) {
        Wr<u32>(layout, offsetof(GraphicsStateHeader, frame_stamp), stamp);
        const u32 elements = Rd<u32>(layout, offsetof(VertexLayoutState, element_count));
        for (u32 e = 0; e < elements && e < 32; ++e) {
            const u32 vertex_slot = Rd<u32>(layout + offsetof(VertexLayoutState, elements) + e * sizeof(VertexLayoutState::Element), offsetof(VertexLayoutState::Element, slot));
            if (const u64 buffer = vertex_slot < 32 ? Rd<u64>(ctx, offsetof(GraphicsContext, vertex_buffers) + vertex_slot * 8) : 0; buffer != 0) {
                Wr<u32>(buffer, offsetof(GraphicsTexture, frame_stamp), stamp);
            }
        }
    }
}

namespace {

/// (context, resource): the game's per-resource tracking before a resource is read or written (called from
/// draws, dispatches and copies).
u64 PS4_SYSV_ABI TagTrackResource(u64 ctx, u64 resource, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (ctx == 0 || !IsHeapPointer(resource) || (resource & 7) != 0) {
        return 1; // no resource: the game's function does nothing then
    }
    Core::Vkb::WorkCensus::Note("transition", ret); // D2 census (debug)
    TrackResource(resource);
    return 1;
}

} // namespace

u64 FindTrackingHandler(const std::string& name) {
    if (name == "tag_track_resource") {
        return reinterpret_cast<u64>(&TagTrackResource);
    }
    return 0;
}

} // namespace Core::NativeDraw
