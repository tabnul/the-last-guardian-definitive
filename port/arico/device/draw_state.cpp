// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/draw_state.h"

#include <cstddef>
#include <iterator>

#include <fmt/format.h>

#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_state.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/render_device.h"
#include "arico/binding/shader_binary.h"
#include "arico/device/work_counters.h"

namespace Core::NativeDraw {

namespace {

using Binding::GraphicsContext;

/// The three state objects of the next draw: the bound ones, or the device's default ones.
struct Objects {
    u64 blend{}, raster{}, depth_stencil{};
    [[nodiscard]] bool Complete() const {
        return blend != 0 && raster != 0 && depth_stencil != 0;
    }
};

Objects ObjectsOf(u64 ctx, u64 device) {
    Objects o{Rd<u64>(ctx, offsetof(GraphicsContext, blend_state)), Rd<u64>(ctx, offsetof(GraphicsContext, rasterizer_state)), Rd<u64>(ctx, offsetof(GraphicsContext, depth_stencil_state))};
    if (o.blend == 0) {
        o.blend = Rd<u64>(device, offsetof(Binding::GraphicsDevice, default_blend_state));
    }
    if (o.raster == 0) {
        o.raster = Rd<u64>(device, offsetof(Binding::GraphicsDevice, default_rasterizer_state));
    }
    if (o.depth_stencil == 0) {
        o.depth_stencil = Rd<u64>(device, offsetof(Binding::GraphicsDevice, default_depth_stencil_state));
    }
    return o;
}

/// Which colours the bound pixel shader writes: four bits a target.
u32 PixelExportMask(u64 ctx) {
    const u64 shader = Rd<u64>(ctx, offsetof(GraphicsContext, pixel_shader));
    const u64 binary = shader != 0 ? Rd<u64>(shader, offsetof(Binding::GraphicsShader, binary)) : 0;
    return binary != 0 ? Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers) + 11 * sizeof(u32)) : 0xfu;
}

/// Word `index` of the bound depth view's description, 0 without a view.
u32 DepthBlock(u64 view, u32 index) {
    return view != 0 ? Rd<u32>(view, offsetof(Binding::DepthTargetView, register_block) + index * sizeof(u32)) : 0;
}

/// Counts the draw that got no state, by reason.
bool Refused(u32 reason) {
    Live().fixed_null[reason].fetch_add(1, std::memory_order_relaxed);
    return false;
}

} // namespace

bool DrawStateKeyOf(u64 ctx, DrawStateKey& key) {
    const DeviceAddresses device = ResolveDevice();
    if (device.topology_table == 0) {
        return Refused(0);
    }
    const Objects objects = ObjectsOf(ctx, device.device);
    if (!objects.Complete()) {
        return Refused(0);
    }
    const u64 depth_view = Rd<u64>(ctx, offsetof(GraphicsContext, depth_view));
    const u32 depth_flags = depth_view != 0 ? Rd<u32>(depth_view, offsetof(Binding::DepthTargetView, flags)) : 0;
    key = {};
    key[0] = objects.blend;
    key[1] = Rd<u64>(objects.blend, offsetof(Binding::GraphicsStateHeader, id));
    key[2] = objects.raster;
    key[3] = Rd<u64>(objects.raster, offsetof(Binding::GraphicsStateHeader, id));
    key[4] = objects.depth_stencil;
    key[5] = Rd<u64>(objects.depth_stencil, offsetof(Binding::GraphicsStateHeader, id));
    key[6] = Rd<u8>(ctx, offsetof(GraphicsContext, stencil_reference)) | u64(Rd<u32>(ctx, offsetof(GraphicsContext, topology))) << 8 |
             u64(Rd<u64>(ctx, offsetof(GraphicsContext, last_target_view)) != 0) << 40 | u64(depth_view != 0) << 41;
    key[7] = depth_flags | u64(PixelExportMask(ctx)) << 32;
    if (depth_view != 0) {
        key[8] = DepthBlock(depth_view, 0) | u64(DepthBlock(depth_view, 1)) << 32;
        key[9] = DepthBlock(depth_view, 2) | u64(DepthBlock(depth_view, 3)) << 32;
        key[10] = DepthBlock(depth_view, 8) | u64(DepthBlock(depth_view, 12)) << 32;
    }
    for (u32 i = 0; i < 4; ++i) {
        key[11 + i] = Rd<u32>(ctx, offsetof(GraphicsContext, blend_factors) + i * sizeof(float));
    }
    for (u32 i = 0; i < 6; ++i) {
        key[15 + i] = Rd<u32>(ctx, offsetof(GraphicsContext, viewports) + i * sizeof(float));
    }
    return true;
}

bool ReadDrawState(u64 ctx, DrawState& state) {
    const DeviceAddresses device = ResolveDevice();
    const Objects objects = ObjectsOf(ctx, device.device);
    state = {};
    {
        using Binding::BlendState;
        const bool independent = Rd<u8>(objects.blend, offsetof(BlendState, independent)) != 0;
        const bool last_target = Rd<u64>(ctx, offsetof(GraphicsContext, last_target_view)) != 0;
        const u32 exported = PixelExportMask(ctx);
        for (u32 i = 0; i < state.targets.size(); ++i) {
            const u64 from = objects.blend + offsetof(BlendState, targets) + u64(independent ? i : 0) * sizeof(BlendState::Target);
            DrawState::Target& to = state.targets[i];
            to.blended = Rd<u8>(from, offsetof(BlendState::Target, enabled)) != 0;
            to.source = Rd<u32>(from, offsetof(BlendState::Target, source));
            to.destination = Rd<u32>(from, offsetof(BlendState::Target, destination));
            to.operation = Rd<u32>(from, offsetof(BlendState::Target, operation));
            to.source_alpha = Rd<u32>(from, offsetof(BlendState::Target, source_alpha));
            to.destination_alpha = Rd<u32>(from, offsetof(BlendState::Target, destination_alpha));
            to.operation_alpha = Rd<u32>(from, offsetof(BlendState::Target, operation_alpha));
            to.write_mask = last_target && i == 7 ? 0xf : static_cast<u8>(Rd<u8>(from, offsetof(BlendState::Target, write_mask)) & 0xf);
            to.alpha_exported = (exported >> (i * 4) & 8) != 0;
        }
        for (u32 i = 0; i < 4; ++i) {
            state.blend_factors[i] = Rd<float>(ctx, offsetof(GraphicsContext, blend_factors) + i * sizeof(float));
        }
    }
    {
        using Binding::RasterizerState;
        const u32 cull = Rd<u32>(objects.raster, offsetof(RasterizerState, cull));
        state.wireframe = Rd<u32>(objects.raster, offsetof(RasterizerState, fill)) == 2;
        state.cull_front = cull == 2;
        state.cull_back = cull == 3;
        state.front_counter_clockwise = Rd<u8>(objects.raster, offsetof(RasterizerState, front_counter_clockwise)) != 0;
        state.depth_clip = Rd<u8>(objects.raster, offsetof(RasterizerState, depth_clip)) != 0;
        const u32 topology = Rd<u32>(ctx, offsetof(GraphicsContext, topology));
        state.primitive = static_cast<NativePrimitive::Kind>(topology < 10 ? (Rd<u32>(device.topology_table, topology * sizeof(u32)) & 0x3f) : 9u);
        if (state.primitive == NativePrimitive::Kind::None) {
            return Refused(3);
        }
    }
    {
        using Binding::DepthStencilState;
        const u64 from = objects.depth_stencil;
        const u64 depth_view = Rd<u64>(ctx, offsetof(GraphicsContext, depth_view));
        const u32 depth_flags = depth_view != 0 ? Rd<u32>(depth_view, offsetof(Binding::DepthTargetView, flags)) : 0;
        state.depth_test = Rd<u32>(from, offsetof(DepthStencilState, depth_test)) != 0;
        state.depth_write = (Rd<u32>(from, offsetof(DepthStencilState, depth_write)) & 1) != 0;
        state.depth_function = Rd<u32>(from, offsetof(DepthStencilState, depth_function));
        if ((depth_flags & 1) != 0) {
            // a depth view bound for read-only use writes no depth and replaces the comparison with the one the game keeps for it
            // (three bits: 0 never, 1 less, 2 equal, 3 less or equal, 4 greater, 5 not equal, 6 greater or equal, 7 always)
            state.depth_write = false;
            state.depth_function = (Rd<u32>(device.depth_stencil_table, state.depth_function * sizeof(u32)) & 7) + 1;
        }
        const auto face = [&](u64 at) {
            return DrawState::Face{Rd<u32>(at, offsetof(DepthStencilState::Face, fail)), Rd<u32>(at, offsetof(DepthStencilState::Face, depth_fail)),
                                   Rd<u32>(at, offsetof(DepthStencilState::Face, pass)), Rd<u32>(at, offsetof(DepthStencilState::Face, function))};
        };
        state.front = face(from + offsetof(DepthStencilState, front));
        state.back = face(from + offsetof(DepthStencilState, back));
        state.stencil_test = (Rd<u8>(from, offsetof(DepthStencilState, stencil_test)) & 1) != 0;
        state.stencil_read_mask = Rd<u8>(from, offsetof(DepthStencilState, stencil_read_mask));
        state.stencil_write_mask = (depth_flags & 2) != 0 ? 0u : Rd<u8>(from, offsetof(DepthStencilState, stencil_write_mask));
        state.stencil_reference = Rd<u8>(ctx, offsetof(GraphicsContext, stencil_reference));
        // the parts the depth view has: the format bits of its two description words and an address that is not zero
        const bool described = DepthBlock(depth_view, 8) != 0 || DepthBlock(depth_view, 12) != 0;
        state.depth_target = described && DepthBlock(depth_view, 2) != 0 && (DepthBlock(depth_view, 0) & 3) != 0;
        state.stencil_target = described && DepthBlock(depth_view, 3) != 0 && (DepthBlock(depth_view, 1) & 1) != 0;
    }
    for (u32 i = 0; i < state.viewport.size(); ++i) {
        state.viewport[i] = Rd<float>(ctx, offsetof(GraphicsContext, viewports) + i * sizeof(float));
    }
    return true;
}

u64 HdrOutputShader() {
    const u64 device = Binding::GameVariable<u64>(Binding::At::RenderDevice);
    constexpr u64 last = std::size(decltype(Binding::RenderDevice::pixel_shaders){}) - 1;
    return device != 0 ? Rd<u64>(device, offsetof(Binding::RenderDevice, pixel_shaders) + last * sizeof(Binding::ShaderSlot)) : 0;
}

} // namespace Core::NativeDraw
