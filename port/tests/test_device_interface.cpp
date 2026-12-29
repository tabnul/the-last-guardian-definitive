// SPDX-License-Identifier: GPL-2.0-or-later
// The device interface: a call an implementation does not have answers NotBuilt, and the header stands on its own.
#include "arico/device/device_interface.h"

#include <cassert>
#include <cstdio>
#include <type_traits>

using namespace Core::Device;

namespace {
struct OnlyClears final : Interface {
    Result ClearColor(QueueId queue, ViewId view, const std::array<float, 4>& color) override {
        assert(queue == GraphicsQueue);
        last_view = view, last_red = color[0];
        return view ? Result::Done : Result::Failed;
    }
    ViewId last_view;
    float last_red{};
};
} // namespace

int main() {
    // ids of different kinds do not mix
    static_assert(!std::is_convertible_v<BufferId, TextureId> && !std::is_convertible_v<u64, ViewId> && !std::is_convertible_v<QueueId, u32>);
    static_assert(static_cast<u32>(MapType::WriteDiscard) == 4 && static_cast<u32>(Usage::Staging) == 3);

    OnlyClears device;
    Interface& calls = device;
    assert(calls.ClearColor(GraphicsQueue, ViewId{7}, {0.5f, 0, 0, 1}) == Result::Done && device.last_view == ViewId{7} && device.last_red == 0.5f);
    assert(calls.ClearColor(GraphicsQueue, {}, {}) == Result::Failed);
    assert(calls.ClearDepthStencil(GraphicsQueue, ViewId{7}, true, false, 1.0f, 0) == Result::NotBuilt);
    assert(calls.CreateBuffer({}) == Result::NotBuilt && calls.Draw(GraphicsQueue, {}, {}) == Result::NotBuilt && calls.Dispatch(QueueId{3}, {}, {}) == Result::NotBuilt);
    assert(calls.Submit(GraphicsQueue, 0) == Result::NotBuilt && calls.Present({}) == Result::NotBuilt && calls.BeginLabelUnit(0x1000) == 0);
    std::puts("device interface: ok");
    return 0;
}
