// SPDX-License-Identifier: GPL-2.0-or-later
// What the hook side reads from the game's records for a clear or a copy (arico/device/hook_calls.cpp), on records built here and with a device that only writes down.
#include "arico/device/hook_calls.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/texture.h"

using namespace Core;
using namespace Core::Device;

namespace {
struct Recorder final : Interface {
    std::vector<u64> seen;
    float color[4]{}, depth = 0;

    Result ClearColor(QueueId q, ViewId v, const std::array<float, 4>& c) override {
        std::memcpy(color, c.data(), sizeof(color));
        return Seen({q.value, v.value});
    }
    Result ClearDepthStencil(QueueId q, ViewId v, bool d, bool s, float value, u8 stencil) override {
        depth = value;
        return Seen({q.value, v.value, d, s, stencil});
    }
    Result CopySubresource(QueueId q, TextureId d, u32 ds, TextureId s, u32 ss) override { return Seen({q.value, d.value, ds, s.value, ss}); }
    Result CopyTexture(QueueId q, TextureId d, TextureId s) override { return Seen({q.value, d.value, s.value}); }
    Result CopyTextureLayer(QueueId q, TextureId d, u32 dl, TextureId s, u32 sl, u32 mip) override { return Seen({q.value, d.value, dl, s.value, sl, mip}); }
    Result CopyCounter(QueueId q, u64 d, u32 counter) override { return Seen({q.value, d, counter}); }

    Result WriteBuffer(const BufferWrite& w) override { return Seen({w.buffer.value, w.memory.address, w.memory.bytes, static_cast<u64>(w.writer)}); }

    Result Seen(std::vector<u64> v) {
        seen = std::move(v);
        return Result::Done;
    }
} recorder;

/// A record of the game: zeroed memory of its size, fields set by offset
template <class T>
struct Record {
    std::vector<u8> bytes = std::vector<u8>(sizeof(T));
    template <class V>
    Record& Set(size_t offset, V value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
        return *this;
    }
    u64 At() const { return reinterpret_cast<u64>(bytes.data()); }
};
bool Saw(std::vector<u64> expected) {
    return recorder.seen == expected;
}
} // namespace

namespace Core::Device {
Interface& Current() {
    return recorder;
}
} // namespace Core::Device

int main() {
    Record<Binding::GraphicsView> view;
    view.Set(offsetof(Binding::GraphicsView, id), u64{0x1'0000'0007});
    const float color[4]{0.25f, 0.5f, 0.75f, 1.0f};
    assert(Hooks::ClearColor(view.At(), reinterpret_cast<u64>(color)) == Result::Done);
    assert(Saw({0, 0x1'0000'0007}) && std::memcmp(recorder.color, color, sizeof(color)) == 0);

    Hooks::ClearDepthStencil(view.At(), 1, 0.5f, 7);
    assert(Saw({0, 0x1'0000'0007, 1, 0, 7}) && recorder.depth == 0.5f);
    Hooks::ClearDepthStencil(view.At(), 2, 0.0f, 255);
    assert(Saw({0, 0x1'0000'0007, 0, 1, 255}));

    Record<Binding::GraphicsTexture> to, from;
    to.Set(offsetof(Binding::GraphicsTexture, id), u64{11});
    from.Set(offsetof(Binding::GraphicsTexture, id), u64{22});
    Hooks::CopySubresource(QueueId{3}, to.At(), 4, from.At(), 5);
    assert(Saw({3, 11, 4, 22, 5}));
    Hooks::CopyTexture(GraphicsQueue, to.At(), from.At());
    assert(Saw({0, 11, 22}));
    Hooks::CopyTextureLayer(GraphicsQueue, to.At(), 5, from.At(), 2, 1);
    assert(Saw({0, 11, 5, 22, 2, 1}));

    // a store of the game itself: the buffer's id, and the memory it wrote rather than the one the record names
    to.Set(offsetof(Binding::GraphicsTexture, memory), u64{0x5000});
    Hooks::WriteBuffer(to.At(), 0x9000, 160, Writer::Light);
    assert(Saw({11, 0x9000, 160, static_cast<u64>(Writer::Light)}));

    // the counters: the context's range in bytes, the view's slot in counters
    Record<Binding::GpuOutputView> output;
    output.Set(offsetof(Binding::GpuOutputView, counter_slot), u32{3});
    Record<Binding::GraphicsContext> graphics;
    graphics.Set(offsetof(Binding::GraphicsContext, counter_base), u32{0x40});
    Hooks::CopyCounter(graphics.At(), output.At(), 0x1000);
    assert(Saw({0, 0x1000, 0x10 + 3}));
    Record<Binding::AsyncContext> async;
    async.Set(offsetof(Binding::AsyncContext, counter_base), u32{0x80});
    Hooks::CopyAsyncCounter(QueueId{9}, async.At(), output.At(), 0x2000);
    assert(Saw({9, 0x2000, 0x20 + 3}));
    std::puts("hook calls: ok");
    return 0;
}
