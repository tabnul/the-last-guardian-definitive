// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/draw_hooks.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/device/bindings.h"
#include "arico/device/describe.h"
#include "arico/vk/native_vkb_compute.h"
#include "arico/vk/native_vkb_graphics.h"

namespace Core::Device::Hooks {

namespace {
constexpr u32 GroupCountBytes = 3 * sizeof(u32);

Result DispatchFrom(QueueId queue, u64 context, bool async, const DispatchArguments& arguments) {
    static thread_local std::vector<u32> user_words;
    static thread_local StageStorage storage;
    Vkb::Compute::Choice choice;
    if (!Vkb::Compute::Choose(context, async, arguments.x, arguments.y, arguments.z, arguments.is_indirect, user_words, choice)) {
        if (async && choice.counters != 0) { // its program is still being built: the counters it starts from are written all the same, the draws after it read them
            const DispatchState counters_only{.program = {}, .compute = ReadStage(AsyncTables(context), {}, choice.counters, storage)};
            (void)Current().Dispatch(queue, counters_only, arguments);
        }
        return Result::Done; // nothing to run: left out and counted with its reason there
    }
    DispatchState state{.program = choice.program,
                        .compute = ReadStage(async ? AsyncTables(context) : ComputeTables(context), choice.uses, choice.counters, storage)};
    state.compute.shader = AnnounceShader(choice.shader);
    state.compute.user_words = user_words;
    return Current().Dispatch(queue, state, arguments);
}

u64 Address(u64 at) {
    u64 value;
    std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof(value));
    return value;
}
/// The state object a context has bound, or the device's own when it has none
u64 StateObject(u64 context, size_t bound, u64 device, size_t otherwise) {
    const u64 object = Address(context + bound);
    return object != 0 || device == 0 ? object : Address(device + otherwise);
}
} // namespace

Result Draw(u64 context, u64 device, u32 kind, u64 a1, u64 a2, u64 a3) {
    using Binding::GraphicsContext;
    using Binding::GraphicsDevice;
    static thread_local std::vector<u32> vertex_words, pixel_words;
    static thread_local StageStorage vertex_storage, pixel_storage;
    static thread_local std::vector<BufferBinding> vertex_buffers;
    Vkb::Graphics::Choice choice;
    if (!Vkb::Graphics::Choose(context, kind, vertex_words, pixel_words, choice)) {
        return Result::Done; // nothing to draw: left out and counted with its reason there
    }
    DrawState state{};
    state.program = choice.program;
    state.vertex = ReadStage(VertexTables(context), choice.vertex_uses, 0, vertex_storage);
    state.vertex.shader = AnnounceShader(choice.vertex);
    state.vertex.user_words = vertex_words;
    if (choice.has_pixel) {
        state.pixel = ReadStage(PixelTables(context), choice.pixel_uses, 0, pixel_storage);
        state.pixel.shader = AnnounceShader(choice.pixel);
        state.pixel.user_words = pixel_words;
    }
    const u32 indices = ReadInputs(context, state, vertex_buffers, choice.has_vertex_inputs);
    state.vertex_layout = AnnounceVertexLayout(Address(context + offsetof(GraphicsContext, vertex_layout)));
    state.blend = AnnounceBlendState(StateObject(context, offsetof(GraphicsContext, blend_state), device, offsetof(GraphicsDevice, default_blend_state)));
    state.rasterizer = AnnounceRasterizerState(StateObject(context, offsetof(GraphicsContext, rasterizer_state), device, offsetof(GraphicsDevice, default_rasterizer_state)));
    state.depth_stencil =
        AnnounceDepthStencilState(StateObject(context, offsetof(GraphicsContext, depth_stencil_state), device, offsetof(GraphicsDevice, default_depth_stencil_state)));

    DrawArguments arguments{.kind = static_cast<DrawKind>(kind)};
    s32 instances;
    std::memcpy(&instances, reinterpret_cast<const void*>(context + offsetof(GraphicsContext, instance_count)), sizeof(instances));
    arguments.instances = std::max(static_cast<u32>(instances), 1u);
    if (arguments.kind == DrawKind::IndexedIndirect) {
        const BufferBinding buffer = ReadBuffer(a1);
        arguments.count = indices;
        arguments.indirect = {.buffer = buffer.buffer, .memory = buffer.memory, .offset = static_cast<u32>(a2)};
    } else {
        arguments.count = static_cast<u32>(a1);
        arguments.first = static_cast<u32>(a2);
        arguments.vertex_offset = arguments.kind == DrawKind::Indexed ? static_cast<s32>(a3) : 0;
    }
    return Current().Draw(GraphicsQueue, state, arguments);
}

Result Dispatch(u64 context, u32 x, u32 y, u32 z, u64 arguments) {
    return DispatchFrom(GraphicsQueue, context, false, {.x = x, .y = y, .z = z, .is_indirect = arguments != 0, .indirect = {.buffer = {}, .memory = {arguments, arguments != 0 ? GroupCountBytes : 0}}});
}

Result DispatchAsync(QueueId queue, u64 context, u32 x, u32 y, u32 z) {
    return DispatchFrom(queue, context, true, {.x = x, .y = y, .z = z, .is_indirect = false, .indirect = {}});
}

} // namespace Core::Device::Hooks
