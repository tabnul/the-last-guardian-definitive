// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <utility>

#include "arico/device/device_interface.h"

/// What the hooks need to use the device interface.
///
/// A hook that has a call on the interface makes it through Route, which counts the outcome per call:
///
///     ours = Device::Route(Device::Call::ClearColor, [&] { return Device::Current().ClearColor(...); });
namespace Core::Device {

/// The device behind the interface (vk/vk_device.cpp).
[[nodiscard]] Interface& Current();

/// One name per call of the interface, for the counters.
#define TLG_DEVICE_CALLS(X)                                                                                                                                        \
    X(CreateBuffer) X(CreateTexture) X(CreateView) X(CreateSampler) X(CreateBlendState) X(CreateRasterizerState) X(CreateDepthStencilState)                         \
    X(CreateVertexLayout) X(CreateShader) X(Destroy) X(MapBuffer) X(UnmapBuffer) X(WriteBuffer) X(UpdateTexture) X(WriteTexture) X(ReadTexture)                     \
    X(PrepareReadback) X(ShareBuffer) X(LoadMemory) X(MoveTexture) X(MoveRange) X(ClearColor) X(ClearDepthStencil) X(FillRange) X(FillPattern) X(CopyRange)      \
    X(CopySubresource) X(CopyTexture) X(CopyTextureLayer) X(CopyCounter) X(Draw) X(Dispatch) X(BeginOcclusionQuery) X(EndOcclusionQuery) X(BeginLabelUnit)          \
    X(Signal) X(WriteLabel) X(Wait) X(CopyDma) X(Submit) X(Present)

enum class Call : u8 {
#define X(name) name,
    TLG_DEVICE_CALLS(X)
#undef X
        Count_
};

/// How often each call was made, by outcome. A NotBuilt or Failed count is work that was not done.
struct CallCounts {
    const char* name;
    u64 done, failed, not_built, nothing;
};
[[nodiscard]] CallCounts Counts(Call call);
void Note(Call call, Result result) noexcept;

/// Runs one device call and counts its outcome; true when the call was done.
template <class Function>
bool Route(Call call, Function&& function) {
    const Result result = std::forward<Function>(function)();
    Note(call, result);
    return result == Result::Done;
}

} // namespace Core::Device
