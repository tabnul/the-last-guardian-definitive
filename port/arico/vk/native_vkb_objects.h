// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>

#include <string>
#include <nlohmann/json_fwd.hpp>
#include "base/types.h"
#include "arico/device/native_device.h"
#include "arico/diag/switch_reader.h"
#include "arico/vk/vk_common.h"

struct VmaAllocation_T;
namespace Core::Device { // (device/device_interface.h)
struct BufferDescription;
struct TextureDescription;
struct ViewDescription;
struct SamplerDescription;
} // namespace Core::Device

/// V2 of the engine-to-Vulkan backend: our Vulkan objects for the engine's objects, made when the engine makes
/// its own and keyed by the engine's id (+0x10, never reused).
///  - textures: a `VkImage` from the texture's Direct3D 11 description (size, levels, layers, format, bind flags); depth targets get a depth format
///  - texture views (shader resource, unordered access, render target, depth stencil): a `VkImageView` from the view's Direct3D 11 description
///  - buffers: a buffer that does not change gets a copy of its own on the card at its first use; of the others the processor copies what a use reads
///  - V2f: a buffer the GPU writes (the unordered access bind flag) is our own device-local `VkBuffer` instead, as a Direct3D 11 default buffer is on a PC: its initial data and
///    its UpdateSubresource writes are copied in; the CPU never reads it but through the engine's copies into staging buffers (V0c), which are our copies (below)
/// An object the engine deletes is destroyed three graphics submits later (the frames that may still use it).
namespace Core::Vkb {

/// Once per graphics submit: the deferred destructions that are due
void ObjectsTick();

/// What a view and a sampler object are (image size, formats, mips; the sampler's engine description)
std::string DescribeView(u64 view_id);
/// What an image of ours is, by its Vulkan handle (tools)
std::string DescribeHandle(u64 handle);

/// Issue 82: moves whenever a view or an image goes or an image's layout is set back; while it stays, an AttachmentFor answer for the same view id and format stays
[[nodiscard]] u64 ViewEpoch();
/// The format of our view of engine view `view_id` (eUndefined: none)
[[nodiscard]] vk::Format ViewFormat(u64 view_id);
/// Whether we have a view of engine view `view_id` at all
[[nodiscard]] bool ViewKnown(u64 view_id);
/// Debug: the size of the first subresource of our view of engine view `view_id` (false: none)
bool ViewExtent(u64 view_id, u32& width, u32& height, u32* depth = nullptr, u64* texture_id = nullptr);
/// Test only: the first subresource of our view of engine view `view_id` to log/vkb_image_dump/<name>_<w>x<h>_<format>.bin once the GPU has it (recording thread, outside a pass)
void DumpView(vk::CommandBuffer cmd, u64 view_id, const std::string& name);
void DumpBuffer(vk::CommandBuffer cmd, vk::Buffer buffer, u64 offset, u64 size, const std::string& name);
/// The image `image` (a pass attachment, by its Vulkan handle) at full size, as DumpView
void DumpImageHandle(vk::CommandBuffer cmd, vk::Image image, const std::string& name);
/// F1: the format, size and kind of our image `image` (false: not one of ours); a scan, once a frame at most
bool ImageFacts(vk::Image image, vk::Format& format, u32& width, u32& height, bool& depth);
/// A view recorded into the graphics stream, destroyed once the GPU has done the submit that may use it (as views of deleted engine objects)
void RetireView(vk::ImageView view);
/// An image of ours outside the engine's objects (a texture pack image), destroyed with its memory as RetireView
void RetireImage(vk::Image image, VmaAllocation_T* allocation);
bool WaitDumps(u64 timeout_ms);
/// True when [address, address + size) lies in a buffer we draw from our own device copy (R3d / V4e, mode 2): a CPU write into its memory with no API call
/// (the fur results, open item N94b) would not reach the GPU.
[[nodiscard]] bool BufferHasDeviceCopy(u64 address, u64 size);
void NoteTextureMapNoPointer(); ///< a texture Map for writing that handed out no block (counted)
/// debug (tint hunt): every 3D texture uploaded again from the engine's memory; returns how many
u32 ReuploadVolumes();
/// V4c: our image of the engine texture whose memory is display buffer `address` (the swap chain's render target), for the presenter: the image, its format and size. Our
/// images are kept in the general layout; the presenter's barriers go from it and back. False: no such image.
struct DisplayImage {
    vk::Image image{};
    vk::Format format{};
    u32 width{}, height{};
    bool mutable_format{}; ///< A view of another format (its sRGB twin) is allowed
};
bool DisplayImageAt(u64 address, DisplayImage& out);

/// The figures PublishObjects publishes (debugger mode: also snapshot every frame, native_vkb.cpp FrameSnapshots)
[[nodiscard]] nlohmann::json ObjectsReport();
} // namespace Core::Vkb
