// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/bindings.h"

#include <algorithm>
#include <cstring>

#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_view.h"
#include "arico/device/bound_objects.h"
#include "arico/device/describe.h"
#include "base/guest_memory.h"

namespace Core::Device::Hooks {

using Binding::AsyncContext;
using Binding::GraphicsContext;
using Binding::GraphicsTexture;
using Binding::GraphicsView;

namespace {
constexpr u32 SmallTable = 16, WriteViews = 8;
constexpr u32 PlainBuffer = 1, RawBuffer = 0xb; ///< GraphicsView::dimension of a view of a buffer (the second for reading only)
constexpr u32 KeepCounter = ~0u;
constexpr u32 Deleted = 0xdeadc0de; ///< the use count of an object the game has deleted
constexpr u32 VertexBuffers = 32, LastTarget = 7;
constexpr u32 IndexFormat = 0x39; ///< GraphicsContext::index_format of an index buffer that can be drawn with
constexpr u32 CounterMemory = 64u << 10;
constexpr u64 CounterFlag = offsetof(GraphicsView, more_format) + 4; ///< bit 1: the view has a counter

template <class T>
T Read(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}

/// The object in a slot; zero for an empty slot and for a value that cannot be an object
u64 ObjectIn(u64 table, u32 count, u32 slot) {
    if (table == 0 || slot >= count) {
        return 0;
    }
    const u64 object = Read<u64>(table + slot * sizeof(u64));
    return object != 0 && IsHeapPointer(object) && (object & 7) == 0 ? object : 0;
}

/// A constant buffer: the game moves one to new memory at every write and keeps the current address in its descriptor
BufferBinding Constant(u32 slot, u64 object) {
    const u64 low = Read<u32>(object + offsetof(GraphicsTexture, buffer_descriptor));
    const u64 high = Read<u32>(object + offsetof(GraphicsTexture, buffer_descriptor[1])) & 0xffu;
    return {.slot = slot, .buffer = {Read<u64>(object + offsetof(GraphicsTexture, id))}, .memory = {low | high << 32, Read<u32>(object + offsetof(GraphicsTexture, width))}};
}

ViewBinding View(u32 slot, u64 object, bool write) {
    ViewBinding out{.slot = slot, .view = {Read<u64>(object + offsetof(GraphicsView, id))}};
    const u32 dimension = Read<u32>(object + offsetof(GraphicsView, dimension));
    if (dimension != PlainBuffer && (write || dimension != RawBuffer)) {
        return out;
    }
    const u64 buffer = Read<u64>(object + offsetof(GraphicsView, texture));
    if (buffer == 0) {
        return out;
    }
    // Worker threads can still have a view bound that another thread deletes at this moment. Its memory may hold anything by now.
    if (Read<u32>(object + offsetof(GraphicsView, references)) == Deleted || !IsHeapPointer(buffer) || Read<u32>(buffer + offsetof(GraphicsTexture, references)) == Deleted) {
        out.ended = true;
        return out;
    }
    out.buffer = {Read<u64>(buffer + offsetof(GraphicsTexture, id))};
    out.memory = {Read<u64>(buffer + offsetof(GraphicsTexture, memory)), Read<u32>(buffer + offsetof(GraphicsTexture, width))};
    out.size = out.memory.bytes;
    Bound::PartOfBuffer(object, !write, buffer, out.memory.bytes, out.offset, out.size);
    return out;
}

StageTables ShaderTables(u64 context, u64 constants, u64 views, u64 samplers) {
    return {.constants = context + constants, .views = context + views, .samplers = context + samplers, .view_count = 128};
}
} // namespace

StageTables VertexTables(u64 context) {
    return ShaderTables(context, offsetof(GraphicsContext, vertex_constant_buffers), offsetof(GraphicsContext, vertex_shader_views), offsetof(GraphicsContext, vertex_samplers));
}

StageTables PixelTables(u64 context) {
    return ShaderTables(context, offsetof(GraphicsContext, pixel_constant_buffers), offsetof(GraphicsContext, pixel_shader_views), offsetof(GraphicsContext, pixel_samplers));
}

StageTables ComputeTables(u64 context) {
    StageTables t = ShaderTables(context, offsetof(GraphicsContext, compute_constant_buffers), offsetof(GraphicsContext, compute_shader_views),
                                 offsetof(GraphicsContext, compute_samplers));
    t.write_views = context + offsetof(GraphicsContext, compute_write_views);
    t.counter_starts = context + offsetof(GraphicsContext, write_view_start_counts);
    t.counter_base = Read<u32>(context + offsetof(GraphicsContext, counter_base));
    return t;
}

StageTables AsyncTables(u64 context) {
    StageTables t = ShaderTables(context, offsetof(AsyncContext, constant_buffers), offsetof(AsyncContext, compute_inputs), offsetof(AsyncContext, samplers));
    t.view_count = 32;
    t.write_views = context + offsetof(AsyncContext, compute_outputs);
    t.counter_starts = context + offsetof(AsyncContext, output_start_counts);
    t.counter_base = Read<u32>(context + offsetof(AsyncContext, counter_base));
    return t;
}

StageBindings ReadStage(const StageTables& tables, std::span<const SlotUse> uses, u32 counters, StageStorage& storage) {
    storage.constants.clear();
    storage.views.clear();
    storage.write_views.clear();
    storage.samplers.clear();
    for (const SlotUse use : uses) {
        const u32 slot = use.slot;
        switch (use.kind) {
        case SlotKind::Constant:
            if (const u64 object = ObjectIn(tables.constants, SmallTable, slot); object != 0) {
                storage.constants.push_back(Constant(slot, object));
            }
            break;
        case SlotKind::View:
            if (const u64 object = ObjectIn(tables.views, tables.view_count, slot); object != 0) {
                storage.views.push_back(View(slot, object, false));
            }
            break;
        case SlotKind::WriteView:
            if (const u64 object = ObjectIn(tables.write_views, WriteViews, slot); object != 0) {
                storage.write_views.push_back(View(slot, object, true));
            }
            break;
        case SlotKind::Sampler:
            if (const u64 object = ObjectIn(tables.samplers, SmallTable, slot); object != 0) {
                storage.samplers.push_back({.slot = slot, .sampler = AnnounceSampler(object)});
            }
            break;
        }
    }
    for (u32 slot = 0; slot < WriteViews && tables.counter_starts != 0; ++slot) {
        const u64 object = (counters >> slot & 1) != 0 ? ObjectIn(tables.write_views, WriteViews, slot) : 0;
        if (object == 0 || Read<u32>(object + offsetof(GraphicsView, dimension)) != PlainBuffer || (Read<u8>(object + CounterFlag) & 2) == 0) {
            continue;
        }
        const u32 start = Read<u32>(tables.counter_starts + slot * sizeof(u32));
        if (start == KeepCounter || u64{tables.counter_base} + slot * sizeof(u32) + sizeof(u32) > CounterMemory) {
            continue;
        }
        auto at = std::ranges::find(storage.write_views, slot, &ViewBinding::slot);
        if (at == storage.write_views.end()) { // the counter alone is used
            at = storage.write_views.insert(at, {.slot = slot, .view = {Read<u64>(object + offsetof(GraphicsView, id))}});
        }
        at->counter_start = start;
        at->counter = tables.counter_base / 4 + slot;
    }
    return {.constants = storage.constants, .views = storage.views, .samplers = storage.samplers, .write_views = storage.write_views};
}

BufferBinding ReadBuffer(u64 object) {
    if (object == 0 || !IsHeapPointer(object) || (object & 7) != 0) {
        return {};
    }
    return {.slot = 0,
            .buffer = {Read<u64>(object + offsetof(GraphicsTexture, id))},
            .memory = {Read<u64>(object + offsetof(GraphicsTexture, memory)), Read<u32>(object + offsetof(GraphicsTexture, width))}};
}

u32 ReadInputs(u64 context, DrawState& state, std::vector<BufferBinding>& vertex_buffers, bool with_vertex_buffers) {
    const auto word = [&](size_t offset) { return Read<u32>(context + offset); };
    const auto view_id = [](u64 view) { return ViewId{view != 0 ? Read<u64>(view + offsetof(GraphicsView, id)) : 0}; };
    vertex_buffers.clear();
    for (u32 slot = 0; with_vertex_buffers && slot < VertexBuffers; ++slot) {
        BufferBinding b = ReadBuffer(Read<u64>(context + offsetof(GraphicsContext, vertex_buffers) + slot * sizeof(u64)));
        if (b.buffer.value != 0) {
            b.slot = slot;
            b.stride = word(offsetof(GraphicsContext, vertex_strides) + slot * sizeof(u32));
            b.offset = word(offsetof(GraphicsContext, vertex_offsets) + slot * sizeof(u32));
            vertex_buffers.push_back(b);
        }
    }
    state.vertex_buffers = vertex_buffers;

    u32 indices = 0;
    const u32 index_type = word(offsetof(GraphicsContext, index_type));
    state.index_buffer = {};
    state.index_32bit = index_type == 1;
    if (const u64 buffer = Read<u64>(context + offsetof(GraphicsContext, index_buffer)); word(offsetof(GraphicsContext, index_format)) == IndexFormat && index_type <= 1) {
        state.index_buffer = ReadBuffer(buffer);
        indices = state.index_buffer.buffer.value != 0 ? Read<u32>(buffer + offsetof(GraphicsTexture, buffer_descriptor[2])) : 0;
    }

    state.topology = word(offsetof(GraphicsContext, topology));
    // the context keeps the view of the last target in a place of its own, outside the count
    const u32 targets = std::min(word(offsetof(GraphicsContext, target_count)), LastTarget);
    state.targets = {};
    for (u32 i = 0; i < targets; ++i) {
        state.targets[i] = view_id(Read<u64>(context + offsetof(GraphicsContext, target_views) + i * sizeof(u64)));
    }
    state.targets[LastTarget] = view_id(Read<u64>(context + offsetof(GraphicsContext, last_target_view)));
    state.depth_target = view_id(Read<u64>(context + offsetof(GraphicsContext, depth_view)));

    state.blend_factor = Read<std::array<float, 4>>(context + offsetof(GraphicsContext, blend_factors));
    state.stencil_reference = word(offsetof(GraphicsContext, stencil_reference));
    const auto v = Read<Binding::ViewportRect>(context + offsetof(GraphicsContext, viewports));
    state.viewport = {.x = v.x, .y = v.y, .width = v.width, .height = v.height, .min_depth = v.min_depth, .max_depth = v.max_depth};
    return indices;
}

} // namespace Core::Device::Hooks
