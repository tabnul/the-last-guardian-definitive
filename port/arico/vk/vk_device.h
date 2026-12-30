// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/device/device_interface.h"

/// Arico's own device: the interface on top of our Vulkan code (native_vkb*). It sees ids, memory ranges and values only, never a game record.
///
/// Its methods live in two files: vk_device_resources.cpp (creation, maps, updates, moves) and vk_device_work.cpp (clears, copies, draws, dispatches, order between queues).
/// It implements every call of the interface.
namespace Core::Device {

class VulkanDevice final : public Interface {
public:
    // ---- resources (vk_device_resources.cpp)
    Result CreateBuffer(const BufferDescription& buffer) override;
    Result CreateTexture(const TextureDescription& texture) override;
    Result CreateView(const ViewDescription& view) override;
    Result CreateSampler(const SamplerDescription& sampler) override;
    Result CreateBlendState(const BlendDescription& state) override;
    Result CreateRasterizerState(const RasterizerDescription& state) override;
    Result CreateDepthStencilState(const DepthStencilDescription& state) override;
    Result CreateVertexLayout(const VertexLayoutDescription& layout) override;
    Result CreateShader(const ShaderDescription& shader) override;
    Result Destroy(u64 id) override;
    Result MapBuffer(const BufferMap& map) override;
    Result UnmapBuffer(const MemoryRange& memory) override;
    Result WriteBuffer(const BufferWrite& write) override;
    Result UpdateTexture(TextureId texture, u32 subresource) override;
    Result WriteTexture(TextureId texture, u32 subresource, const TextureData& data) override;
    Result ReadTexture(TextureId texture, u32 subresource, u8* out, u32 row_bytes, u32 slice_bytes) override;
    Result PrepareReadback(TextureId texture, u32 subresource) override;
    Result ShareBuffer(BufferId buffer) override;
    Result LoadMemory(const MemoryRange& memory, bool texture_file, const u8* data) override;
    Result MoveTexture(QueueId queue, TextureId to, TextureId from, u32 first_mip) override;
    Result MoveRange(u64 destination, u64 source, u64 bytes) override;

    // ---- work (vk_device_work.cpp)
    Result ClearColor(QueueId queue, ViewId view, const std::array<float, 4>& color) override;
    Result ClearDepthStencil(QueueId queue, ViewId view, bool depth, bool stencil, float depth_value, u8 stencil_value) override;
    Result FillRange(QueueId queue, const MemoryRange& destination, u32 value) override;
    Result FillPattern(QueueId queue, const MemoryRange& destination, const MemoryRange& pattern) override;
    Result CopyRange(QueueId queue, u64 destination, const MemoryRange& source) override;
    Result CopySubresource(QueueId queue, TextureId destination, u32 destination_subresource, TextureId source, u32 source_subresource) override;
    Result CopyTexture(QueueId queue, TextureId destination, TextureId source) override;
    Result CopyTextureLayer(QueueId queue, TextureId destination, u32 destination_layer, TextureId source, u32 source_layer, u32 mip) override;
    Result CopyCounter(QueueId queue, u64 destination, u32 counter) override;
    Result Draw(QueueId queue, const DrawState& state, const DrawArguments& arguments) override;
    Result Dispatch(QueueId queue, const DispatchState& state, const DispatchArguments& arguments) override;
    Result BeginOcclusionQuery(QueueId queue, u64 result) override;
    Result EndOcclusionQuery(QueueId queue, u64 result) override;
    u64 BeginLabelUnit(u64 label) override;
    Result Signal(QueueId queue, const NativeSync::Fence& fence, u64 unit) override;
    Result WriteLabel(QueueId queue, u64 label, std::span<const u32> words, u64 unit) override;
    Result Wait(QueueId queue, u64 label) override;
    Result CopyDma(QueueId queue, const NativeSync::DmaCopy& copy) override;
    Result Submit(QueueId queue, u32 pipe) override;
    Result Present(const NativeFlip::Request& request) override;
};

/// Puts the counters of the device calls into /stats ("device_calls"); cheap enough to be called once a submit.
void PublishCalls();

} // namespace Core::Device
