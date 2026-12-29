// SPDX-License-Identifier: GPL-2.0-or-later
// What the hook side reads from the game's records for a draw or dispatch (arico/device/bindings.cpp), on records built here.
#include "arico/device/bindings.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>

#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_view.h"
#include "arico/device/describe.h"
#include "base/guest_memory.h"

using namespace Core;
using namespace Core::Device;
using namespace Core::Device::Hooks;
using Binding::AsyncContext;
using Binding::GraphicsContext;
using Binding::GraphicsTexture;
using Binding::GraphicsView;

namespace {
/// The records lie in one block, which the test declares to be the game's heap
struct Heap {
    alignas(16) u8 bytes[0x20000]{};
    u64 used = 0;
    template <class T>
    u64 Make() {
        const u64 at = reinterpret_cast<u64>(bytes) + used;
        used += (sizeof(T) + 15) & ~u64{15};
        assert(used <= sizeof(bytes));
        return at;
    }
};
Heap heap;
u64 announced = 0;

template <class V>
void Set(u64 record, size_t offset, V value) {
    std::memcpy(reinterpret_cast<void*>(record + offset), &value, sizeof(value));
}

u64 Buffer(u64 id, u64 memory, u32 bytes) {
    const u64 b = heap.Make<GraphicsTexture>();
    Set(b, offsetof(GraphicsTexture, id), id);
    Set(b, offsetof(GraphicsTexture, memory), memory);
    Set(b, offsetof(GraphicsTexture, width), bytes);
    Set(b, offsetof(GraphicsTexture, buffer_descriptor), static_cast<u32>(memory));
    Set(b, offsetof(GraphicsTexture, buffer_descriptor) + 4, static_cast<u32>(memory >> 32) | 0x00100000u); // the stride stands above the address
    return b;
}
u64 View(u64 id, u64 of, u32 dimension, bool counter = false) {
    const u64 v = heap.Make<GraphicsView>();
    Set(v, offsetof(GraphicsView, id), id);
    Set(v, offsetof(GraphicsView, texture), of);
    Set(v, offsetof(GraphicsView, dimension), dimension);
    Set(v, offsetof(GraphicsView, more_format) + 4, static_cast<u8>(counter ? 2 : 0));
    return v;
}
} // namespace

namespace Core::Device::Bound {
void PartOfBuffer(u64, bool reads, u64, u64 bytes, u64& offset, u64& size) {
    offset = reads ? 0x40 : 0x80;
    size = bytes - offset;
}
} // namespace Core::Device::Bound
namespace Core::Device {
StateId AnnounceSampler(u64 object) {
    announced = object;
    return {77};
}
} // namespace Core::Device

int main() {
    g_guest_heap.own_low = reinterpret_cast<u64>(heap.bytes);
    g_guest_heap.own_high = g_guest_heap.own_low + sizeof(heap.bytes);
    constexpr u64 Memory = 0x12'3456'7800;
    const u64 context = heap.Make<GraphicsContext>();
    const u64 buffer = Buffer(5, Memory, 0x1000);
    const u64 sampler = heap.Make<GraphicsView>();
    StageStorage storage;

    // An empty context binds nothing
    const SlotUse all[] = {{SlotKind::Constant, 2}, {SlotKind::View, 100}, {SlotKind::View, 3}, {SlotKind::Sampler, 1}, {SlotKind::WriteView, 0}};
    StageBindings s = ReadStage(ComputeTables(context), all, 0xff, storage);
    assert(s.constants.empty() && s.views.empty() && s.samplers.empty() && s.write_views.empty());

    Set(context, offsetof(GraphicsContext, compute_constant_buffers) + 2 * 8, buffer);
    Set(context, offsetof(GraphicsContext, compute_shader_views) + 100 * 8, View(9, 0x1234, 4));
    Set(context, offsetof(GraphicsContext, compute_shader_views) + 3 * 8, View(10, buffer, 0xb));
    Set(context, offsetof(GraphicsContext, compute_shader_views) + 4 * 8, u64{0xdead}); // not named by the shader: never read
    Set(context, offsetof(GraphicsContext, compute_samplers) + 1 * 8, sampler);
    Set(context, offsetof(GraphicsContext, compute_write_views) + 0 * 8, View(11, buffer, 1, true));
    Set(context, offsetof(GraphicsContext, compute_write_views) + 1 * 8, View(12, buffer, 1, true));
    Set(context, offsetof(GraphicsContext, compute_write_views) + 2 * 8, View(13, buffer, 1, false));
    Set(context, offsetof(GraphicsContext, counter_base), u32{0x20});
    for (u32 i = 0; i < 8; ++i) {
        Set(context, offsetof(GraphicsContext, write_view_start_counts) + i * 4, i == 0 ? ~0u : i);
    }
    s = ReadStage(ComputeTables(context), all, 0b111, storage);
    assert(s.constants.size() == 1 && s.constants[0].slot == 2 && s.constants[0].buffer.value == 5);
    assert((s.constants[0].memory == MemoryRange{Memory, 0x1000}));
    assert(s.views.size() == 2);
    assert(s.views[0].slot == 100 && s.views[0].view.value == 9 && s.views[0].memory.bytes == 0); // a texture: the view alone
    assert(s.views[1].view.value == 10 && s.views[1].buffer.value == 5 && s.views[1].offset == 0x40 && s.views[1].size == 0xfc0);
    assert(s.samplers.size() == 1 && s.samplers[0].sampler.value == 77 && announced == sampler);
    // Write views: slot 0 keeps its counter, slot 1 is used for its counter alone, slot 2 has none
    assert(s.write_views.size() == 2);
    assert(s.write_views[0].view.value == 11 && s.write_views[0].offset == 0x80 && s.write_views[0].counter_start == ~0u);
    assert(s.write_views[1].view.value == 12 && s.write_views[1].counter_start == 1 && s.write_views[1].counter == 0x20 / 4 + 1);

    // A view that was deleted while bound, one whose buffer was, and one whose buffer is no object any more: nothing to read, and it says so
    const u64 gone = View(14, buffer, 1), dead_buffer = Buffer(6, Memory, 0x100);
    Set(gone, offsetof(GraphicsView, references), 0xdeadc0deu);
    Set(dead_buffer, offsetof(GraphicsTexture, references), 0xdeadc0deu);
    for (const u64 view : {gone, View(15, dead_buffer, 1), View(16, 0x1234, 1)}) {
        Set(context, offsetof(GraphicsContext, compute_shader_views) + 3 * 8, view);
        s = ReadStage(ComputeTables(context), all, 0, storage);
        assert(s.views[1].ended && s.views[1].memory.bytes == 0 && s.views[1].size == 0);
    }

    // A slot with a value that is no object, and one beyond the table
    Set(context, offsetof(GraphicsContext, compute_constant_buffers), u64{0xdead});
    const SlotUse bad[] = {{SlotKind::Constant, 0}, {SlotKind::Constant, 16}, {SlotKind::View, 4}, {SlotKind::View, 128}};
    s = ReadStage(ComputeTables(context), bad, 0, storage);
    assert(s.constants.empty() && s.views.empty());

    // The stages of a draw have their own tables and no write views
    Set(context, offsetof(GraphicsContext, vertex_constant_buffers) + 2 * 8, buffer);
    Set(context, offsetof(GraphicsContext, pixel_samplers) + 1 * 8, sampler);
    s = ReadStage(VertexTables(context), all, 0xff, storage);
    assert(s.constants.size() == 1 && s.samplers.empty() && s.write_views.empty());
    s = ReadStage(PixelTables(context), all, 0xff, storage);
    assert(s.constants.empty() && s.samplers.size() == 1);

    // What a draw reads beside its stages
    DrawState draw{};
    std::vector<BufferBinding> vertex_buffers;
    assert(ReadInputs(context, draw, vertex_buffers) == 0);
    assert(draw.vertex_buffers.empty() && draw.index_buffer.buffer.value == 0 && draw.targets[0].value == 0 && draw.depth_target.value == 0);
    Set(buffer, offsetof(GraphicsTexture, buffer_descriptor) + 8, u32{0x800});
    Set(context, offsetof(GraphicsContext, vertex_buffers) + 0 * 8, u64{0xdead}); // no object: left out
    Set(context, offsetof(GraphicsContext, vertex_buffers) + 31 * 8, buffer);
    Set(context, offsetof(GraphicsContext, vertex_strides) + 31 * 4, u32{24});
    Set(context, offsetof(GraphicsContext, vertex_offsets) + 31 * 4, u32{0x48});
    Set(context, offsetof(GraphicsContext, index_buffer), buffer);
    Set(context, offsetof(GraphicsContext, index_format), u32{0x39});
    Set(context, offsetof(GraphicsContext, index_type), u32{1});
    Set(context, offsetof(GraphicsContext, target_count), u32{1});
    Set(context, offsetof(GraphicsContext, target_views), View(21, 0x1234, 4));
    Set(context, offsetof(GraphicsContext, target_views) + 8, View(22, 0x1234, 4)); // beyond the count
    Set(context, offsetof(GraphicsContext, last_target_view), View(23, 0x1234, 4)); // outside the count
    Set(context, offsetof(GraphicsContext, depth_view), View(24, 0x1234, 3));
    Set(context, offsetof(GraphicsContext, topology), u32{4});
    Set(context, offsetof(GraphicsContext, stencil_reference), u32{0x81});
    Set(context, offsetof(GraphicsContext, blend_factors) + 4, 0.5f);
    Set(context, offsetof(GraphicsContext, viewports) + 8, 1920.0f);
    assert(ReadInputs(context, draw, vertex_buffers) == 0x800);
    assert(draw.vertex_buffers.size() == 1 && draw.vertex_buffers[0].slot == 31 && draw.vertex_buffers[0].stride == 24 && draw.vertex_buffers[0].offset == 0x48);
    assert((draw.vertex_buffers[0].memory == MemoryRange{Memory, 0x1000}));
    assert(draw.index_buffer.buffer.value == 5 && draw.index_32bit && draw.topology == 4);
    assert(draw.targets[0].value == 21 && draw.targets[1].value == 0 && draw.targets[7].value == 23 && draw.depth_target.value == 24);
    // a vertex shader that reads its vertices itself: no vertex buffers, everything else the same
    assert(ReadInputs(context, draw, vertex_buffers, false) == 0x800 && draw.vertex_buffers.empty() && draw.index_buffer.buffer.value == 5);
    assert(draw.stencil_reference == 0x81 && draw.blend_factor[1] == 0.5f && draw.viewport.width == 1920.0f);
    Set(context, offsetof(GraphicsContext, index_type), u32{2}); // neither of the two types: no index buffer
    assert(ReadInputs(context, draw, vertex_buffers) == 0 && draw.index_buffer.buffer.value == 0 && !draw.index_32bit);

    // The async context has other places and 32 views
    const u64 async = heap.Make<AsyncContext>();
    Set(async, offsetof(AsyncContext, constant_buffers) + 2 * 8, buffer);
    Set(async, offsetof(AsyncContext, compute_inputs) + 3 * 8, View(14, buffer, 1));
    Set(async, offsetof(AsyncContext, compute_outputs), View(15, buffer, 1, true));
    Set(async, offsetof(AsyncContext, counter_base), u32{0x40});
    s = ReadStage(AsyncTables(async), all, 1, storage);
    assert(s.constants.size() == 1 && s.views.size() == 1 && s.views[0].view.value == 14);
    assert(s.write_views.size() == 1 && s.write_views[0].counter_start == 0 && s.write_views[0].counter == 0x10);

    std::puts("stage bindings: ok");
    return 0;
}
