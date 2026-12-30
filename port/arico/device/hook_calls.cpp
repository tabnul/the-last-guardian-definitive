// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/hook_calls.h"

#include <cstring>

#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/texture.h"

namespace Core::Device::Hooks {

namespace {
template <class T>
T Read(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}

TextureId TextureOf(u64 texture) {
    return TextureId{Read<u64>(texture + offsetof(Binding::GraphicsTexture, id))};
}
ViewId ViewOf(u64 view) {
    return ViewId{Read<u64>(view + offsetof(Binding::GraphicsView, id))};
}
/// The game gives each context a range of the counter memory; a view's slot counts from its start
u32 CounterOf(u32 context_base, u64 write_view) {
    return context_base / 4 + Read<u32>(write_view + offsetof(Binding::GpuOutputView, counter_slot));
}
} // namespace

Result ClearColor(u64 view, u64 color) {
    return Current().ClearColor(GraphicsQueue, ViewOf(view), Read<std::array<float, 4>>(color));
}

Result ClearDepthStencil(u64 view, u32 flags, float depth, u32 stencil) {
    return Current().ClearDepthStencil(GraphicsQueue, ViewOf(view), (flags & 1) != 0, (flags & 2) != 0, depth, static_cast<u8>(stencil));
}

Result CopySubresource(QueueId queue, u64 destination, u32 destination_subresource, u64 source, u32 source_subresource) {
    return Current().CopySubresource(queue, TextureOf(destination), destination_subresource, TextureOf(source), source_subresource);
}

Result CopyTexture(QueueId queue, u64 destination, u64 source) {
    return Current().CopyTexture(queue, TextureOf(destination), TextureOf(source));
}

Result CopyTextureLayer(QueueId queue, u64 destination, u32 destination_layer, u64 source, u32 source_layer, u32 mip) {
    return Current().CopyTextureLayer(queue, TextureOf(destination), destination_layer, TextureOf(source), source_layer, mip);
}

Result CopyCounter(u64 context, u64 write_view, u64 destination) {
    return Current().CopyCounter(GraphicsQueue, destination, CounterOf(Read<u32>(context + offsetof(Binding::GraphicsContext, counter_base)), write_view));
}

Result CopyAsyncCounter(QueueId queue, u64 context, u64 write_view, u64 destination) {
    return Current().CopyCounter(queue, destination, CounterOf(Read<u32>(context + offsetof(Binding::AsyncContext, counter_base)), write_view));
}

Result WriteBuffer(u64 buffer, u64 memory, u64 bytes, Writer writer) {
    return Current().WriteBuffer({.buffer = {Read<u64>(buffer + offsetof(Binding::GraphicsTexture, id))}, .memory = {memory, bytes}, .writer = writer});
}

} // namespace Core::Device::Hooks
