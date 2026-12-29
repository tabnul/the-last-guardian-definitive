// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

namespace VkbVulkan {
class Instance;
class HostImport;
} // namespace VkbVulkan

/// V2b of the engine-to-Vulkan backend: the backend's own recorder for work outside the frame's passes (uploads), and the one-time upload of a texture's contents.
/// The recorder has its own command pool and timeline semaphore and submits to the graphics queue under the shared submit lock (VkbVulkan::Scheduler::submit_mutex), in batches at each graphics
/// submit; what a batch used (staging buffers) is freed when the GPU has passed its timeline value.
namespace Core::Vkb::Upload {

void Init(const VkbVulkan::Instance& instance, VkbVulkan::HostImport& host_import);

/// Our image of engine texture `texture_id` gets the texture's contents: the engine's memory (its address and size from the engine's own description), converted from the PS4 tiling
/// by the tiling shaders reading the imported backing in place, then copied level by level. The image is left in `final_layout`. False (counted): no description, the memory is not in
/// one imported chunk, or the texel size of the image does not match the layout.
/// The size of the engine texture's memory from its description (its tiled layout); 0 when it cannot be derived
u64 GuestSize(u64 texture_id);
/// api-contract.md R9 census: the size and mip count the engine's live T# gives the texture now
bool LiveExtent(u64 texture_id, u32& width, u32& height, u32& mips);
/// Button icons (native_vkb_xbox_pad.h): the top level of engine texture `texture_id` as the game holds it (the layout's first level), from the file payload when there
/// is one, else from the engine's memory (`guest_memory`: the texture has memory of its own). Empty when it cannot be derived.
std::span<const u8> TopLevel(u64 texture_id, std::span<const u8> payload, bool guest_memory);
bool TextureContents(u64 texture_id, vk::Image image, vk::Format format, u32 mips, u32 layers, vk::ImageLayout final_layout, u32 subresource = ~0u);
/// api-contract.md W5 / L5 / L6 / L8: the same upload as a job of the frame stream, made where the engine changed the texture's memory (a file read, a fill, UpdateSubresource,
/// a GPU copy into it): the stream's hazard barriers order it after earlier work on the image (and on the memory) and before later reads. The image must already be GENERAL.
/// Its temporary buffers are freed three graphics submits later. False (counted): as TextureContents.
/// `subresource` (mip + layer x mips): only that one; ~0u: all (api-contract.md L5 / review A3)
/// A completed file payload is copied into owned staging before returning.
bool TextureContentsInStream(u64 texture_id, vk::Image image, vk::Format format, u32 mips, u32 layers,
                             u32 subresource = ~0u, std::span<const u8> payload = {});

/// A18 step 3: host bytes into a device buffer, as a job of the frame stream (staged now, so `data` may go away on return); the staging buffer is freed once the
/// submission that records the job is done. False when staging fails.
bool BufferBytesInStream(vk::Buffer destination, u64 destination_offset, std::span<const u8> data);

/// A buffer copy in the batch (kill-experiment TLG_VKB_HOST_CACHE)
void CopyBuffer(vk::Buffer source, u64 source_offset, vk::Buffer destination, u64 destination_offset, u64 bytes);

/// A built-in picture (native_vkb_xbox_pad.cpp) into `image`, all of it, through the batch: from undefined to GENERAL, staged now (`data` may go away on return).
/// False when staging fails.
bool PictureContents(vk::Image image, std::span<const u8> data, std::span<const vk::BufferImageCopy> copies);

/// Submits the recorded batch (graphics submit) and frees what finished batches used
void Submit();
/// note 66: an image whose contents can come through this batch (a colour texture that is not a render target) gets its one layout, GENERAL, here: in order with its uploads;
/// `zero`: then it is cleared to zeros (issue 227: an image made without contents starts as zeros; used before the frame stream is ready)
void InitLayout(vk::Image image, bool zero);

/// Everything given to the batches so far is on the card and done
[[nodiscard]] bool Done();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::Upload
