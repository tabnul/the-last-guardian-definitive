// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_readback.h"

#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/diag/native_debug_server.h"
#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/tracker/copy_ring.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_retire.h"
#include "arico/vk/vk_storage.h"
#include "arico/vk/vk_texture_formats.h"

namespace Core::Device::Readback {

namespace {

namespace Stream = Core::Vkb::Stream;
using Stream::Work;
using Tracker::CopyRing;
using Tracker::Extent;

struct Copies {
    struct Memory {
        VkBuffer buffer{};
        VmaAllocation allocation{};
        const u8* data{};
    };
    std::array<Memory, CopyRing::Count> memory;
    CopyRing ring;
    Extent extent;
    u32 texel{};

    ~Copies() {
        for (const Memory& m : memory) {
            if (m.buffer != nullptr) {
                Retire::Later(vk::Buffer{m.buffer}, m.allocation);
            }
        }
    }
};
using Key = std::pair<u64, u32>; // texture, subresource

/// Held while the rings change, never while a job is made or the card is waited for
std::mutex mutex;
std::map<Key, std::shared_ptr<Copies>> rings;
std::atomic<u64> prepared{0}, read{0}, not_ready{0}, no_copy{0}, refused{0}, waited{0};

void Count(std::atomic<u64>& counter) {
    counter.fetch_add(1, std::memory_order_relaxed);
}
Result Refuse(TextureId id, u32 subresource, const std::string& why) {
    Count(refused);
    Core::RareEvents::OpenItem("D4-13", fmt::format("staging texture {:#x} subresource {}: {}, the game reads nothing", id.value, subresource, why));
    return Result::Failed;
}

Copies::Memory Make(u64 bytes) {
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = Vkb::Device::Instance().BufferSharing(), .queueFamilyIndexCount = Vkb::Device::Instance().BufferFamilyCount(), .pQueueFamilyIndices = Vkb::Device::Instance().BufferFamilies()};
    const VmaAllocationCreateInfo want{.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    Copies::Memory made;
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(Vkb::Device::Instance().GetAllocator(), &ci, &want, &made.buffer, &made.allocation, &info) != VK_SUCCESS) {
        return {};
    }
    made.data = static_cast<const u8*>(info.pMappedData);
    return made;
}

} // namespace

Result Prepare(TextureId id, u32 subresource) {
    Storage::Texture texture;
    if (!Storage::TextureOf(id, texture)) {
        return Refuse(id, subresource, "no image");
    }
    const Tracker::Subresource part = Tracker::SubresourceAt(texture.shape, subresource);
    const u32 texel = texture.shape.depth_target ? 0 : Formats::TexelBytes(texture.format); // 0: also compressed
    if (texel == 0) {
        return Refuse(id, subresource, "a read back of " + vk::to_string(texture.format) + " is not made");
    }
    if (!Tracker::Has(texture.shape, part)) {
        return Refuse(id, subresource, "no such part");
    }
    const bool volume = texture.shape.kind == Tracker::TextureShape::Kind::Volume;
    const Extent extent = texture.shape.At(part.mip);
    const u64 bytes = u64{extent.width} * extent.height * extent.depth * texel;

    std::shared_ptr<Copies> copies;
    CopyRing::Next next;
    VkBuffer buffer{};
    {
        const std::scoped_lock lock{mutex};
        std::shared_ptr<Copies>& entry = rings[{id.value, subresource}];
        if (!entry || entry->extent != extent || entry->texel != texel) {
            entry = std::make_shared<Copies>(); // the old ones go when the card and any reader are done with them
            entry->extent = extent, entry->texel = texel;
        }
        copies = entry;
        next = copies->ring.Begin();
        Copies::Memory& memory = copies->memory[next.slot];
        if (memory.buffer == nullptr && (memory = Make(bytes)).buffer == nullptr) {
            return Refuse(id, subresource, "no memory for it");
        }
        buffer = memory.buffer;
    }
    if (next.busy_until != CopyRing::NotRecorded) {
        Count(waited);
        Stream::Wait(next.busy_until); // three copies back: done long ago
    }
    const vk::BufferImageCopy region{.imageSubresource = {vk::ImageAspectFlagBits::eColor, part.mip, volume ? 0u : part.layer, 1},
                                     .imageExtent = {extent.width, extent.height, extent.depth}};
    Stream::NoteBytes(Work::Copy, bytes);
    Stream::DeferSaid(Work::Copy, {Stream::ImageUse(texture.image, false), Stream::BufferUse(vk::Buffer{buffer}, 0, VK_WHOLE_SIZE, true)}, [copies, next, image = texture.image, to = vk::Buffer{buffer}, region](vk::CommandBuffer cmd) {
        Stream::Hazard(cmd, {Stream::ImageUse(image, false)});
        cmd.copyImageToBuffer(image, vk::ImageLayout::eGeneral, to, region);
        const vk::MemoryBarrier2 to_host{.srcStageMask = vk::PipelineStageFlagBits2::eCopy,
                                         .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                                         .dstAccessMask = vk::AccessFlagBits2::eHostRead};
        cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
        const std::scoped_lock lock{mutex};
        copies->ring.Recorded(next.slot, next.serial, Stream::RecordingValue());
    });
    Count(prepared);
    return Result::Done;
}

Result Read(TextureId id, u32 subresource, u8* out, u32 row_bytes, u32 slice_bytes) {
    std::shared_ptr<Copies> copies;
    Copies::Memory memory;
    u64 value = 0;
    {
        const std::scoped_lock lock{mutex};
        const auto it = rings.find({id.value, subresource});
        if (it == rings.end() || out == nullptr) {
            Count(no_copy);
            return Result::Failed;
        }
        copies = it->second;
        const std::optional<u32> slot = copies->ring.Newest(Stream::LastValue());
        if (!slot || copies->memory[*slot].buffer == nullptr) {
            Count(not_ready);
            return Result::Nothing; // the first frames read before the first copy went out
        }
        memory = copies->memory[*slot];
        value = copies->ring.At(*slot).value;
    }
    Vkb::DevLog::Count(Vkb::DevLog::Kind::StagingRead);
    Stream::Wait(value);
    vmaInvalidateAllocation(Vkb::Device::Instance().GetAllocator(), memory.allocation, 0, VK_WHOLE_SIZE);
    const u64 row = u64{copies->extent.width} * copies->texel;
    const u64 out_row = std::max<u64>(row_bytes, row), out_slice = std::max<u64>(slice_bytes, out_row * copies->extent.height);
    for (u32 z = 0; z < copies->extent.depth; ++z) {
        for (u32 y = 0; y < copies->extent.height; ++y) {
            std::memcpy(out + z * out_slice + y * out_row, memory.data + (u64{z} * copies->extent.height + y) * row, row);
        }
    }
    Count(read);
    return Result::Done;
}

void Forget(TextureId id) {
    const std::scoped_lock lock{mutex};
    rings.erase(rings.lower_bound({id.value, 0}), rings.upper_bound({id.value, ~0u}));
}

nlohmann::json Report() {
    return {{"prepared", prepared.load()}, {"read", read.load()}, {"not_ready", not_ready.load()}, {"no_copy", no_copy.load()}, {"refused", refused.load()}, {"waited", waited.load()}};
}

} // namespace Core::Device::Readback
