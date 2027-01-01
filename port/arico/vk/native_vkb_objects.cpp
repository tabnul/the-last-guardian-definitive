// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "base/log.h"
#include "base/folders.h"
#include "base/threads.h"
#include "arico/device/device.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/native_vkb_asset_override.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/vk/native_vkb_upload.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_retire.h"
#include "arico/vk/vk_samplers.h"
#include "arico/vk/vk_setup.h"
#include "arico/vk/vk_storage.h"
#include "arico/vk/vk_writes.h"
#include "arico/vk/vk_writes.h"

#include <vk_mem_alloc.h>

namespace Core::Vkb {

void RetireView(vk::ImageView view) {
    Core::Device::Retire::Later(view);
}

void RetireImage(vk::Image image, VmaAllocation allocation) {
    Core::Device::Retire::Later(image, allocation);
}

bool PlaceFrameRing(u32 bytes, u64& start) {
    return Core::Device::CardMemory::PlaceRing(bytes, start);
}

void ObjectsTick() {
    Core::Device::Storage::Tick();
}

u64 ViewEpoch() {
    return Core::Device::Images::ViewEpoch();
}

bool BufferHasDeviceCopy(u64 address, u64 size) {
    return Core::Device::Buffers::HasCopy({address, size});
}

std::string DescribeHandle(u64 handle) {
    Core::Device::Images::Facts image;
    if (handle == 0 || !Core::Device::Images::OfHandle(vk::Image{reinterpret_cast<VkImage>(handle)}, image)) {
        return "other";
    }
    const auto& [made, format, shape, stencil] = image.texture;
    return fmt::format("image {} {}x{}x{} mips {} layers {} {}{}", image.id.value, shape.width, shape.height, shape.depth, shape.mips, shape.layers, vk::to_string(format),
                       shape.depth_target ? " depth" : "");
}

std::string DescribeView(u64 view_id) {
    return Core::Device::Images::Describe({view_id});
}

/// Test only: copies the subresource of our view of engine view `view_id` (its first mip and layer) into a host buffer and writes it, once the GPU has
/// done this command buffer, to log/vkb_image_dump/<name>_<w>x<h>_<format>.bin (raw texels; depth images: the depth aspect). Recording thread, lock held, outside a pass.
void DumpImageCore(vk::CommandBuffer cmd, vk::Image image, vk::Format format, u32 width, u32 height, u32 slices, u32 mip, u32 layer, bool depth, const std::string& name);
/// The dump files are written by one thread in order (a thread per file was fine for one draw; a frame capture writes thousands)
namespace {
struct DumpTask {
    u64 after{};
    std::function<void()> work;
};
std::mutex dump_mutex;
std::condition_variable dump_cv;
std::deque<DumpTask> dump_tasks;
std::atomic<u64> dump_pending{0};
bool dump_thread_started = false;
void QueueDump(u64 after, std::function<void()> work) {
    dump_pending.fetch_add(1, std::memory_order_relaxed);
    {
        std::scoped_lock lock{dump_mutex};
        dump_tasks.push_back({after, std::move(work)});
        if (!dump_thread_started) {
            dump_thread_started = true;
            std::thread([] {
                Base::NameThisThread("vkb:dumps");
                for (;;) {
                    DumpTask t;
                    {
                        std::unique_lock l{dump_mutex};
                        dump_cv.wait(l, [] { return !dump_tasks.empty(); });
                        t = std::move(dump_tasks.front());
                        dump_tasks.pop_front();
                    }
                    Stream::Wait(t.after);
                    t.work();
                    dump_pending.fetch_sub(1, std::memory_order_relaxed);
                }
            }).detach();
        }
    }
    dump_cv.notify_one();
}
} // namespace

bool WaitDumps(u64 timeout_ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (dump_pending.load() != 0) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

void DumpView(vk::CommandBuffer cmd, u64 view_id, const std::string& name) {
    Core::Device::Images::Facts facts;
    vk::ImageSubresourceRange range;
    u32 w = 0, h = 0, d = 1;
    if (!Core::Device::Images::Of(Core::Device::ViewId{view_id}, facts, range) || !ViewExtent(view_id, w, h, &d, nullptr)) {
        LOG_WARNING(Render_Vulkan, "vkb image dump {}: unknown view", name);
        return;
    }
    DumpImageCore(cmd, facts.texture.image, facts.texture.format, w, h, d, range.baseMipLevel, range.baseArrayLayer, facts.texture.shape.depth_target, name);
}

void DumpImageCore(vk::CommandBuffer cmd, vk::Image image, vk::Format format, u32 width, u32 height, u32 slices, u32 mip, u32 layer, bool depth, const std::string& name) {
    u32 texel = 0;
    switch (format) {
    case vk::Format::eR8Unorm: texel = 1; break;
    case vk::Format::eR8G8Unorm: case vk::Format::eR16Unorm: case vk::Format::eR16Sfloat: case vk::Format::eD16Unorm: texel = 2; break;
    case vk::Format::eR8G8B8A8Unorm: case vk::Format::eR8G8B8A8Srgb: case vk::Format::eB8G8R8A8Unorm: case vk::Format::eB8G8R8A8Srgb:
    case vk::Format::eA2B10G10R10UnormPack32: case vk::Format::eB10G11R11UfloatPack32: case vk::Format::eR32Sfloat: case vk::Format::eR32Uint:
    case vk::Format::eR16G16Sfloat: case vk::Format::eR16G16Unorm: case vk::Format::eD32Sfloat: case vk::Format::eD32SfloatS8Uint: case vk::Format::eE5B9G9R9UfloatPack32:
        texel = 4; break;
    case vk::Format::eR16G16B16A16Sfloat: case vk::Format::eR32G32Sfloat: case vk::Format::eR16G16B16A16Unorm: texel = 8; break;
    case vk::Format::eR32G32B32A32Sfloat: texel = 16; break;
    default: break;
    }
    u32 block = 0; // compressed formats: bytes per 4x4 block (raw blocks are written)
    switch (format) {
    case vk::Format::eBc1RgbaUnormBlock: case vk::Format::eBc1RgbaSrgbBlock: case vk::Format::eBc1RgbUnormBlock: case vk::Format::eBc1RgbSrgbBlock:
    case vk::Format::eBc4UnormBlock: case vk::Format::eBc4SnormBlock: block = 8; break;
    case vk::Format::eBc2UnormBlock: case vk::Format::eBc2SrgbBlock: case vk::Format::eBc3UnormBlock: case vk::Format::eBc3SrgbBlock: case vk::Format::eBc5UnormBlock:
    case vk::Format::eBc5SnormBlock: case vk::Format::eBc6HUfloatBlock: case vk::Format::eBc6HSfloatBlock: case vk::Format::eBc7UnormBlock: case vk::Format::eBc7SrgbBlock:
        block = 16; break;
    default: break;
    }
    if (texel == 0 && block == 0) {
        LOG_WARNING(Render_Vulkan, "vkb image dump {}: format {} not handled", name, vk::to_string(format));
        return;
    }
    const u64 bytes = (block != 0 ? u64{(width + 3) / 4} * ((height + 3) / 4) * block : u64{width} * height * texel) * slices;
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(Device::Instance().GetAllocator(), &ci, &alloc, &buffer, &allocation, &info) != VK_SUCCESS || info.pMappedData == nullptr) {
        return;
    }
    const vk::MemoryBarrier2 before{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                    .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const vk::BufferImageCopy region{.bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0,
                                     .imageSubresource = {depth ? vk::ImageAspectFlagBits::eDepth : vk::ImageAspectFlagBits::eColor, mip, layer, 1},
                                     .imageOffset = {0, 0, 0}, .imageExtent = {width, height, slices}};
    cmd.copyImageToBuffer(image, vk::ImageLayout::eGeneral, vk::Buffer{buffer}, region);
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
    const u64 after = Stream::RecordingValue(); // this command buffer goes out with that submission
    const auto dir = Base::PathOf(Base::Folder::Log) / "vkb_image_dump";
    const std::string file = (dir / (slices > 1 ? fmt::format("{}_{}x{}x{}_{}.bin", name, width, height, slices, vk::to_string(format))
                                                 : fmt::format("{}_{}x{}_{}.bin", name, width, height, vk::to_string(format)))).string();
    QueueDump(after, [buffer, allocation, mapped = info.pMappedData, bytes, after, dir, file] {
        Stream::Wait(after);
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(file).parent_path(), ec);
        if (FILE* f = std::fopen(file.c_str(), "wb")) {
            std::fwrite(mapped, 1, bytes, f);
            std::fclose(f);
        }
        vmaDestroyBuffer(Device::Instance().GetAllocator(), buffer, allocation);
        LOG_INFO(Render_Vulkan, "vkb image dump written: {}", file);
    });
}

bool ImageFacts(vk::Image handle, vk::Format& format, u32& width, u32& height, bool& depth) {
    Core::Device::Images::Facts facts;
    if (!Core::Device::Images::OfHandle(handle, facts)) {
        return false;
    }
    format = facts.texture.format, width = facts.texture.shape.width, height = facts.texture.shape.height, depth = facts.texture.shape.depth_target;
    return true;
}

void DumpImageHandle(vk::CommandBuffer cmd, vk::Image handle, const std::string& name) {
    vk::Format format{};
    u32 width = 0, height = 0;
    bool depth = false;
    if (!ImageFacts(handle, format, width, height, depth)) {
        LOG_WARNING(Render_Vulkan, "vkb image dump {}: unknown image", name);
        return;
    }
    DumpImageCore(cmd, handle, format, width, height, 1, 0, 0, depth, name);
}

void DumpBuffer(vk::CommandBuffer cmd, vk::Buffer source, u64 offset, u64 size, const std::string& name) {
    if (!source || size == 0 || size > (256ull << 20)) {
        return;
    }
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
    alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(Device::Instance().GetAllocator(), &ci, &alloc, &buffer, &allocation, &info) != VK_SUCCESS || info.pMappedData == nullptr) {
        return;
    }
    const vk::MemoryBarrier2 barrier{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                     .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    cmd.copyBuffer(source, vk::Buffer{buffer}, vk::BufferCopy{offset, 0, size});
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    const u64 after = Stream::RecordingValue();
    const auto dir = Base::PathOf(Base::Folder::Log) / "vkb_image_dump";
    const std::string file = (dir / fmt::format("{}_{}B.gpu", name, size)).string();
    QueueDump(after, [buffer, allocation, mapped = info.pMappedData, size, after, dir, file] {
        Stream::Wait(after);
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(file).parent_path(), ec);
        if (FILE* f = std::fopen(file.c_str(), "wb")) {
            std::fwrite(mapped, 1, size, f);
            std::fclose(f);
        }
        vmaDestroyBuffer(Device::Instance().GetAllocator(), buffer, allocation);
    });
}

bool DisplayImageAt(u64 address, DisplayImage& out) {
    Core::Device::Images::Facts facts;
    if (!Core::Device::Images::OnDisplay(address, facts)) {
        return false;
    }
    out = {facts.texture.image, facts.texture.format, facts.texture.shape.width, facts.texture.shape.height, !facts.texture.shape.depth_target};
    return true;
}

vk::Format ViewFormat(u64 view_id) {
    return Core::Device::Images::FormatOf({view_id});
}

bool ViewKnown(u64 view_id) {
    return ViewFormat(view_id) != vk::Format::eUndefined;
}

bool ViewExtent(u64 view_id, u32& width, u32& height, u32* depth, u64* texture_id) {
    Core::Device::Images::Facts facts;
    vk::ImageSubresourceRange range;
    if (!Core::Device::Images::Of(Core::Device::ViewId{view_id}, facts, range)) {
        return false;
    }
    const auto& shape = facts.texture.shape;
    width = std::max(1u, shape.width >> range.baseMipLevel), height = std::max(1u, shape.height >> range.baseMipLevel);
    if (depth != nullptr) {
        *depth = shape.kind == Core::Tracker::TextureShape::Kind::Volume ? std::max(1u, shape.depth >> range.baseMipLevel) : 1u;
    }
    if (texture_id != nullptr) {
        *texture_id = facts.id.value;
    }
    return true;
}

std::atomic<u64> c_texture_map_no_pointer{0};
void NoteTextureMapNoPointer() {
    c_texture_map_no_pointer.fetch_add(1, std::memory_order_relaxed);
}

u32 ReuploadVolumes() {
    return Core::Device::Writes::VolumesAgain();
}

nlohmann::json ObjectsReport() {
    // The picture gate (tools/vkb-sweep/sweep.py, COUNTERS) reads the uploads that were skipped, what could not be made and `gpu_pool`; tests/test_report_keys.cpp keeps the names.
    const nlohmann::json pictures = Core::Device::Images::Report();
    nlohmann::json upload = Upload::Report();
    upload["skipped_rows"] = Core::Device::Writes::RowsRefused();
    upload["skipped_moves"] = Core::Device::Writes::MovesRefused();
    return {{"upload", std::move(upload)},
            {"images_failed", pictures.at("images_failed")},
            {"views_failed", pictures.at("views_failed")},
            {"image_mb_live", pictures.at("image_mb")},
            // Always 0: this counted the pages that fell out of the card memory the game itself used on Linux, and the game's memory is ordinary memory now.
            {"gpu_pool", {{"exec_dropped", 0}}},
            {"a18_no_guest", A18::Report()},
            {"xbox_pad", AssetOverride::ButtonReport()},
            {"texture_pack", AssetOverride::PackReport()},
            {"texture_maps_with_no_pointer", c_texture_map_no_pointer.load()}};
}

} // namespace Core::Vkb
