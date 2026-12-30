// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_device.h"

#include "arico/tracker/native_vkb.h"
#include "arico/tracker/resource_table.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_readback.h"
#include "arico/vk/vk_storage.h"
#include "arico/vk/vk_writes.h"

namespace Core::Device {

namespace {

Result Taken(bool done) {
    return done ? Result::Done : Result::Failed;
}

template <class Description>
Result Keep(const Description& description) {
    if (!description.id) {
        return Result::Failed;
    }
    Tracker::Resources().Put(description);
    return Result::Done;
}

} // namespace

Result VulkanDevice::CreateBuffer(const BufferDescription& buffer) {
    return Keep(buffer) == Result::Done ? Taken(Buffers::Create(buffer)) : Result::Failed;
}

Result VulkanDevice::CreateTexture(const TextureDescription& texture) {
    return Keep(texture) == Result::Done ? Taken(Images::Create(texture)) : Result::Failed;
}

Result VulkanDevice::CreateView(const ViewDescription& view) {
    TextureDescription texture;
    if (!view.buffer && !Tracker::Resources().Get(view.texture.value, texture)) {
        return Result::Failed;
    }
    return Keep(view) == Result::Done ? Taken(Images::CreateView(view, texture)) : Result::Failed;
}

// The state objects have nothing of their own on the card: samplers and pipelines are made from the descriptions by the draw or dispatch that uses them.
Result VulkanDevice::CreateSampler(const SamplerDescription& sampler) {
    return Keep(sampler);
}
Result VulkanDevice::CreateBlendState(const BlendDescription& state) {
    return Keep(state);
}
Result VulkanDevice::CreateRasterizerState(const RasterizerDescription& state) {
    return Keep(state);
}
Result VulkanDevice::CreateDepthStencilState(const DepthStencilDescription& state) {
    return Keep(state);
}
Result VulkanDevice::CreateVertexLayout(const VertexLayoutDescription& layout) {
    return Keep(layout);
}
Result VulkanDevice::CreateShader(const ShaderDescription& shader) {
    return Keep(shader);
}

Result VulkanDevice::Destroy(u64 id) {
    if (Tracker::Resources().Erase(id) == Tracker::ResourceTable::Erased::Resource) {
        Storage::Deleted(id);
    }
    return Result::Done;
}

// The game maps its own memory; the new contents are taken over at the unmap.
Result VulkanDevice::MapBuffer(const BufferMap&) {
    return Result::Done;
}

Result VulkanDevice::UnmapBuffer(const MemoryRange& memory) {
    Writes::Unmapped(memory);
    return Result::Done;
}

Result VulkanDevice::WriteBuffer(const BufferWrite& write) {
    Writes::Buffer(write.memory, write.writer);
    return Result::Done;
}

Result VulkanDevice::UpdateTexture(TextureId texture, u32 subresource) {
    return Taken(Writes::TextureChanged(texture, subresource, {}));
}

Result VulkanDevice::WriteTexture(TextureId texture, u32 subresource, const TextureData& data) {
    return Writes::TextureRows(texture, subresource, data);
}

Result VulkanDevice::ReadTexture(TextureId texture, u32 subresource, u8* out, u32 row_bytes, u32 slice_bytes) {
    return Readback::Read(texture, subresource, out, row_bytes, slice_bytes);
}

Result VulkanDevice::PrepareReadback(TextureId texture, u32 subresource) {
    return Readback::Prepare(texture, subresource);
}

Result VulkanDevice::ShareBuffer(BufferId buffer) {
    Buffers::Share(buffer);
    return Result::Done;
}

Result VulkanDevice::LoadMemory(const MemoryRange& memory, bool texture_file, const u8* data) {
    Writes::FileLoaded(memory, texture_file, data);
    return Result::Done;
}

Result VulkanDevice::MoveTexture(QueueId queue, TextureId to, TextureId from, u32 first_mip) {
    const Vkb::QueueScope queue_scope{queue.value};
    return Writes::TextureMoved(to, from, first_mip);
}

Result VulkanDevice::MoveRange(u64 destination, u64 source, u64 bytes) {
    return Taken(Writes::MoveNow(destination, source, bytes)); // Failed: the old contents are on the card; the game's move then goes on as a copy in the order of the work
}

} // namespace Core::Device
