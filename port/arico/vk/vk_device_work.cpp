// SPDX-License-Identifier: GPL-2.0-or-later
// The work half of Arico's device: clears, fills, copies, queries, the order between queues, submission.
//
// Clears, fills and copies are recorded by vk_transfer.cpp, dispatches by vk_dispatch.cpp, draws by vk_draw.cpp. Queries, labels, fences and submission are the command stream's (native_vkb_stream.cpp).
#include "arico/vk/vk_device.h"

#include "arico/device/device.h"
#include "arico/tracker/native_vkb.h"
#include "arico/vk/native_vkb_compute.h"
#include "arico/vk/vk_dispatch.h"
#include "arico/vk/vk_dispatch_thread.h"
#include "arico/vk/vk_draw.h"
#include "arico/vk/vk_programs.h"
#include "arico/vk/vk_transfer.h"

namespace Core::Device {

Result VulkanDevice::ClearColor(QueueId queue, ViewId view, const std::array<float, 4>& color) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::ClearColor(view, color);
}

Result VulkanDevice::ClearDepthStencil(QueueId queue, ViewId view, bool depth, bool stencil, float depth_value, u8 stencil_value) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::ClearDepthStencil(view, depth, stencil, depth_value, stencil_value);
}

Result VulkanDevice::FillRange(QueueId queue, const MemoryRange& destination, u32 value) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::Fill(destination, value);
}

Result VulkanDevice::FillPattern(QueueId queue, const MemoryRange& destination, const MemoryRange& pattern) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::FillPattern(destination, pattern);
}

Result VulkanDevice::CopyRange(QueueId queue, u64 destination, const MemoryRange& source) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::CopyMemory(destination, source);
}

Result VulkanDevice::CopySubresource(QueueId queue, TextureId destination, u32 destination_subresource, TextureId source, u32 source_subresource) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::CopySubresource(destination, destination_subresource, source, source_subresource);
}

Result VulkanDevice::CopyTexture(QueueId queue, TextureId destination, TextureId source) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::CopyTexture(destination, source);
}

Result VulkanDevice::CopyTextureLayer(QueueId queue, TextureId destination, u32 destination_layer, TextureId source, u32 source_layer, u32 mip) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::CopyLayer(destination, destination_layer, source, source_layer, mip);
}

Result VulkanDevice::CopyCounter(QueueId queue, u64 destination, u32 counter) {
    const Vkb::QueueScope scope{queue.value};
    return Transfer::CopyCounterMemory(destination, {counter * 4ull, sizeof(u32)});
}

Result VulkanDevice::Draw(QueueId queue, const DrawState& state, const DrawArguments& arguments) {
    const Vkb::QueueScope scope{queue.value};
    return Draws::Run(state, arguments);
}

Result VulkanDevice::Dispatch(QueueId queue, const DispatchState& state, const DispatchArguments& arguments) {
    const Vkb::QueueScope scope{queue.value};
    const Dispatches::Program* program = Programs::Dispatch(state.program, &Vkb::Compute::ProgramOf); // the translated shaders are kept by the translator's side
    if (program == nullptr) {
        if (queue != GraphicsQueue) {
            Dispatches::OnlyCounters(state); // its shader is not there
        }
        return Result::Failed;
    }
    const Dispatches::Turn turn = Dispatches::TurnOf(*program, state.compute);
    if (DispatchThread::Take(queue, *program, state, arguments, turn)) {
        return Result::Done;
    }
    return Dispatches::Run(*program, state, arguments, turn);
}

// The two query functions name the graphics queue themselves
Result VulkanDevice::BeginOcclusionQuery(QueueId, u64 result) {
    Vkb::BeginOcclusionQuery(result);
    return Result::Done;
}

Result VulkanDevice::EndOcclusionQuery(QueueId, u64 result) {
    Vkb::EndOcclusionQuery(result);
    return Result::Done;
}

u64 VulkanDevice::BeginLabelUnit(u64 label) {
    Note(Call::BeginLabelUnit, Result::Done); // it answers with a number, so it does not go through Route
    return Vkb::BeginLabelUnit(label);
}

Result VulkanDevice::Signal(QueueId queue, const NativeSync::Fence& fence, u64 unit) {
    Vkb::Fence(fence, queue.value, unit);
    return Result::Done;
}

Result VulkanDevice::WriteLabel(QueueId queue, u64 label, std::span<const u32> words, u64 unit) {
    Vkb::Write(label, words.data(), static_cast<u32>(words.size_bytes()), queue.value, unit);
    return Result::Done;
}

Result VulkanDevice::Wait(QueueId queue, u64 label) {
    Vkb::QueueWait(queue.value, label);
    return Result::Done;
}

Result VulkanDevice::CopyDma(QueueId queue, const NativeSync::DmaCopy& copy) {
    Vkb::Dma(copy, queue.value);
    return Result::Done;
}

Result VulkanDevice::Submit(QueueId queue, u32 pipe) {
    if (queue == GraphicsQueue) {
        Vkb::SubmitGraphics();
    } else {
        Vkb::SubmitCompute(queue.value, pipe);
    }
    PublishCalls();
    return Result::Done;
}

Result VulkanDevice::Present(const NativeFlip::Request& request) {
    Vkb::Flip(request);
    return Result::Done;
}

} // namespace Core::Device
