// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What frame generation reads of a frame: the motion in render pixels (DLSS, XeSS, FSR 4 and TAA read it too), our copy of the depth, and the finished frame
// before its interface. Also the count of the generated frames, which halves the game's motion blur.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <span>

#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"
#include "arico/output/native_vkb_aa_session.h"
#include "arico/output/native_vkb_dlss_glue.h"
#include "arico/output/output_barrier.h"
#include "arico/output/vkb_reflex.h"
#include "arico/vk/frame_work.h"
#include "arico/vk/shaders/vkb_aa_motion_comp.h"
#include "arico/vk/vk_context.h"
#include <vk_mem_alloc.h> // after the Vulkan headers with our defines
#include "base/log.h"

namespace Core::Vkb::Aa {
namespace {
using Output::Barrier;

/// F2: the motion and depth copies rotate over this many frames, each published with the timeline value of its command buffer; the presenter takes the newest whose
/// value the GPU has passed (the frame being flipped; the recorder may already record the next ones into other slots). Upstream records frame generation on the frame's
/// own scheduler; ours is the presenter's, so this stands in for that order.
constexpr u32 FgSlots = 4;
std::array<VkImage, FgSlots> motion_pxs{};
std::array<VmaAllocation, FgSlots> motion_px_allocs{};
std::array<vk::ImageView, FgSlots> motion_px_views{};
u32 px_index = 0; ///< the slot of this run
VkImage motion_px = VK_NULL_HANDLE;
vk::ImageView motion_px_view{};
// F2: the newest frame's inputs for frame generation
std::mutex fg_mutex;
struct FgSlot {
    Output::Frame inputs{};
    u64 value = 0;  ///< the stream timeline value the slot's commands go out with
    u64 serial = 0; ///< 0: empty
};
std::array<FgSlot, FgSlots> fg_slots{};
u64 fg_serial = 0, fg_taken = 0;
// F2: our copy of the scene depth (double-buffered with the motion): the presenter reads only images the AA owns, the backend frees the game's (loading)
std::array<VkImage, FgSlots> depth_copies{};
std::array<VmaAllocation, FgSlots> depth_copy_allocs{};
std::array<vk::ImageView, FgSlots> depth_copy_views{};
vk::Format depth_copy_format{};
u32 depth_copy_w = 0, depth_copy_h = 0;
// F2b G3: the finished frame before its interface: the game's final quad target (RenderScene S25, PS f5fe28e2) copied right after the quad, before the
// interface draws over it (S26-S28); one copy per slot. Recording thread only (hudless_due: the newest slot waits for its quad).
std::array<VkImage, FgSlots> hudless_copies{};
std::array<VmaAllocation, FgSlots> hudless_allocs{};
std::array<vk::ImageView, FgSlots> hudless_views{};
vk::Format hudless_format{};
u32 hudless_w = 0, hudless_h = 0;
bool hudless_due = false;
bool fg_only_failed = false;              ///< F2b: frame generation without an AA could not make its images (recording thread)
std::atomic<u64> c_fg_only_runs{0};       ///< F2b: frames whose FG inputs were made without an AA
std::atomic<u64> c_fg_take_matched{0};    ///< F2b: FG inputs taken from the frame whose display buffer is shown
std::atomic<u64> c_fg_take_finished{0};   ///< F2b: FG inputs taken as the newest finished frame (no frame matched the shown buffer)
std::atomic<u64> c_hudless_copies{0}, c_hudless_failed{0}, c_hudless_used{0}, c_hudless_other_buffer{0}, c_hudless_not_made{0};
vk::DescriptorSetLayout motion_set_layout{};
vk::PipelineLayout motion_layout{};
vk::Pipeline motion_pipeline{};
u32 dl_w = 0, dl_h = 0;

std::atomic<u64> c_fg_made{0}, c_fg_presented{0}, c_fg_failed{0};
std::atomic<s64> last_fg_made_ns{0}; ///< steady clock of the last generated frame

// F2b G6: the game's motion blur halved while frame generation shows a made-up frame between every two game frames (NVIDIA's DLSS-G guide: the blur
// should cover the shown frame's time, half the game frame's). The engine's JitterTable computes the blur length
// (bias + strength) * max(cameraBlurScale + 0x268, cameraBlurScale2 + 0x278, dizz2BlurScale + 0x260 * t) from PostProcessSettings into its constant
// block + 0xb00 (a float) and uploads the block at its end; the mid hook halves the stored value. The game
// thread's settings object is left alone. TLG_FG_BLUR_HALF=0: the full blur.
bool BlurHalfSwitch() {
    static const bool on = Core::Diag::On("TLG_FG_BLUR_HALF", true);
    return on;
}
std::atomic<u64> c_blur_seen{0}, c_blur_halved{0};
std::atomic<float> last_blur{0.f};

void DestroyDepthCopies() {
    {
        std::scoped_lock fg_lock{fg_mutex};
        fg_slots = {};
    }
    for (u32 i = 0; i < FgSlots; ++i) {
        if (depth_copies[i] != VK_NULL_HANDLE) {
            instance->GetDevice().destroyImageView(depth_copy_views[i]);
            vmaDestroyImage(instance->GetAllocator(), depth_copies[i], depth_copy_allocs[i]);
            depth_copies[i] = VK_NULL_HANDLE;
        }
        if (hudless_copies[i] != VK_NULL_HANDLE) {
            instance->GetDevice().destroyImageView(hudless_views[i]);
            vmaDestroyImage(instance->GetAllocator(), hudless_copies[i], hudless_allocs[i]);
            hudless_copies[i] = VK_NULL_HANDLE;
        }
    }
    hudless_w = hudless_h = 0;
    hudless_due = false;
}

/// F2b G3: our copies of the final quad's target (its size and format; mutable so the presenter can read an 8-bit one through its sRGB twin)
bool EnsureHudless(u32 w, u32 h, vk::Format format) {
    if (hudless_copies[0] != VK_NULL_HANDLE && hudless_format == format && hudless_w == w && hudless_h == h) {
        return true;
    }
    if (hudless_copies[0] != VK_NULL_HANDLE) {
        IdleDevice(instance->GetDevice()); // the presenter may still read the old copies
        {
            std::scoped_lock fg_lock{fg_mutex};
            for (FgSlot& slot : fg_slots) {
                slot.inputs.no_interface.image = vk::Image{}, slot.inputs.no_interface.view = vk::ImageView{};
            }
        }
        for (u32 i = 0; i < FgSlots; ++i) {
            instance->GetDevice().destroyImageView(hudless_views[i]);
            vmaDestroyImage(instance->GetAllocator(), hudless_copies[i], hudless_allocs[i]);
            hudless_copies[i] = VK_NULL_HANDLE;
        }
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < FgSlots; ++i) {
        if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &hudless_copies[i], &hudless_allocs[i], nullptr) != VK_SUCCESS) {
            hudless_copies[i] = VK_NULL_HANDLE;
            for (u32 k = 0; k < i; ++k) {
                instance->GetDevice().destroyImageView(hudless_views[k]);
                vmaDestroyImage(instance->GetAllocator(), hudless_copies[k], hudless_allocs[k]);
                hudless_copies[k] = VK_NULL_HANDLE;
            }
            return false;
        }
        hudless_views[i] = instance->GetDevice().createImageView({.image = vk::Image{hudless_copies[i]}, .viewType = vk::ImageViewType::e2D, .format = format,
                                                                  .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    }
    hudless_format = format, hudless_w = w, hudless_h = h;
    return true;
}
} // namespace

bool EnsureDepthCopies(u32 w, u32 h, vk::Format format) {
    if (depth_copies[0] != VK_NULL_HANDLE && depth_copy_format == format && depth_copy_w == w && depth_copy_h == h) {
        return true;
    }
    DestroyDepthCopies(); // EnsureMotionPx has idled the device on a size change; a format change idles here
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, // source: FSR's depth copy
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < FgSlots; ++i) {
        if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &depth_copies[i], &depth_copy_allocs[i], nullptr) != VK_SUCCESS) {
            return false;
        }
        depth_copy_views[i] = instance->GetDevice().createImageView({.image = vk::Image{depth_copies[i]}, .viewType = vk::ImageViewType::e2D, .format = format,
                                                                     .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}}).value;
    }
    depth_copy_format = format, depth_copy_w = w, depth_copy_h = h;
    return true;
}

bool EnsureMotionPx(u32 w, u32 h) {
    const vk::Device device = instance->GetDevice();
    if (!motion_pipeline) {
        const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
            {.binding = 0, .descriptorType = vk::DescriptorType::eSampledImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
            {.binding = 1, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        }};
        motion_set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                              .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = 8};
        motion_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &motion_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range}).value;
        const std::span<const u32> code{VKB_AA_MOTION_COMP};
        const vk::ShaderModule module = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()}).value;
        const auto [r, pipeline] = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = motion_layout});
        device.destroyShaderModule(module);
        if (r != vk::Result::eSuccess) {
            LOG_ERROR(Render_Vulkan, "vkb aa: motion pipeline failed");
            return false;
        }
        motion_pipeline = pipeline;
    }
    if (motion_pxs[0] != VK_NULL_HANDLE && dl_w == w && dl_h == h) {
        px_index = (px_index + 1) % FgSlots;
        motion_px = motion_pxs[px_index], motion_px_view = motion_px_views[px_index];
        return true;
    }
    if (motion_pxs[0] != VK_NULL_HANDLE) {
        IdleDevice(device);
        for (u32 i = 0; i < FgSlots; ++i) {
            device.destroyImageView(motion_px_views[i]);
            vmaDestroyImage(instance->GetAllocator(), motion_pxs[i], motion_px_allocs[i]);
            motion_pxs[i] = VK_NULL_HANDLE;
        }
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = VK_FORMAT_R16G16_SFLOAT,
                               .extent = {w, h, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < FgSlots; ++i) {
        if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &motion_pxs[i], &motion_px_allocs[i], nullptr) != VK_SUCCESS) {
            return false;
        }
        motion_px_views[i] = device.createImageView({.image = vk::Image{motion_pxs[i]}, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR16G16Sfloat,
                                                     .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    }
    px_index = 0;
    motion_px = motion_pxs[0], motion_px_view = motion_px_views[0];
    {
        std::scoped_lock fg_lock{fg_mutex};
        fg_slots = {};
    }
    dl_w = w, dl_h = h;
    return true;
}

void DropOtherDepthCopies(vk::Format format) {
    if (depth_copies[0] != VK_NULL_HANDLE && depth_copy_format != format) {
        IdleDevice(instance->GetDevice()); // the presenter may read the old copies
        DestroyDepthCopies();
    }
}

Output::Image MotionPx(u32 w, u32 h) {
    return {.image = vk::Image{motion_px}, .view = motion_px_view, .format = vk::Format::eR16G16Sfloat, .aspect = vk::ImageAspectFlagBits::eColor, .width = w, .height = h};
}

void ConvertMotion(vk::CommandBuffer cmd, const Input& m, u32 w, u32 h) {
    const vk::DescriptorImageInfo game_info{.imageView = ViewOf(m.image, m.format, vk::ImageAspectFlagBits::eColor), .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo px_info{.imageView = motion_px_view, .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampledImage, .pImageInfo = &game_info},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &px_info},
    }};
    const vk::ImageMemoryBarrier2 px_barrier{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                             .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader, .dstAccessMask = vk::AccessFlagBits2::eShaderWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{motion_px},
                                             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &px_barrier});
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, motion_pipeline);
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, motion_layout, 0, writes);
    const std::array<float, 2> size{static_cast<float>(w), static_cast<float>(h)};
    cmd.pushConstants(motion_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(size), size.data());
    cmd.dispatch((w + 7) / 8, (h + 7) / 8, 1);
    Barrier(cmd);
}

void FillFgSlot(vk::CommandBuffer cmd, const Input& d, u32 w, u32 h, std::array<float, 2> jitter, bool reset, std::shared_ptr<const FgCamera::Frame> fg_camera) {
    const vk::Image copy{depth_copies[px_index]};
    const vk::ImageMemoryBarrier2 to_dst{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                         .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = copy,
                                         .subresourceRange = {vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
    const vk::ImageCopy region{.srcSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eDepth, 0, 0, 1},
                               .extent = {w, h, 1}};
    cmd.copyImage(d.image, vk::ImageLayout::eGeneral, copy, vk::ImageLayout::eGeneral, region);
    Barrier(cmd);
    std::scoped_lock fg_lock{fg_mutex};
    fg_slots[px_index] = {.inputs = {.depth = {.image = copy, .view = depth_copy_views[px_index], .format = d.format, .aspect = vk::ImageAspectFlagBits::eDepth,
                                               .width = w, .height = h},
                                     .motion = MotionPx(w, h),
                                     .jitter = jitter, .reset = reset, .camera = std::move(fg_camera)},
                          .value = Core::Vk::FrameWork::RecordingValue(),
                          .serial = ++fg_serial};
    // F2b: the frame's final quad notes the display buffer it draws (the presenter takes this frame's inputs for that buffer) and, for DLSS, adds its image
    // before the interface (NoteFinalQuad)
    hudless_due = true;
}

void RecordFgOnly(vk::CommandBuffer cmd, const Input& m, const Input& d, bool camera_cut, std::shared_ptr<const FgCamera::Frame> fg_camera) {
    const u32 w = d.width, h = d.height;
    if (fg_only_failed) {
        return;
    }
    DropOtherDepthCopies(d.format);
    if (!EnsureMotionPx(w, h) || !EnsureDepthCopies(w, h, d.format)) { // EnsureMotionPx: the motion pipeline and images (and this run's slot), shared with the AAs
        LOG_ERROR(Render_Vulkan, "vkb frame generation: its inputs could not be made without an AA; off for this run");
        fg_only_failed = true;
        return;
    }
    static auto last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    const bool reset = camera_cut || last == std::chrono::steady_clock::time_point{} || now - last > std::chrono::milliseconds(100);
    last = now;
    Core::Vk::FrameWork::BreakPass(cmd);
    Barrier(cmd);
    ConvertMotion(cmd, m, w, h);
    FillFgSlot(cmd, d, w, h, {0.0f, 0.0f}, reset, std::move(fg_camera)); // no AA: the scene is drawn without our jitter
    c_fg_only_runs.fetch_add(1, std::memory_order_relaxed);
}

void NoteFg(bool made, bool presented, bool failed) {
    (made ? c_fg_made : presented ? c_fg_presented : c_fg_failed).fetch_add(1, std::memory_order_relaxed);
    if (made) {
        last_fg_made_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    }
    (void)failed;
}

bool FgGenerating() {
    const s64 last = last_fg_made_ns.load(std::memory_order_relaxed);
    return last != 0 && std::chrono::steady_clock::now().time_since_epoch().count() - last < 500'000'000; // a frame made in the last 0.5 s
}

float BlurLength(float length) {
    c_blur_seen.fetch_add(1, std::memory_order_relaxed);
    last_blur.store(length, std::memory_order_relaxed);
    if (!BlurHalfSwitch() || !FgGenerating()) {
        return length;
    }
    c_blur_halved.fetch_add(1, std::memory_order_relaxed);
    return length * 0.5f;
}

void NoteFgHudless(bool used, bool other_buffer) {
    (used ? c_hudless_used : other_buffer ? c_hudless_other_buffer : c_hudless_not_made).fetch_add(1, std::memory_order_relaxed);
}

void NoteFinalQuad(vk::CommandBuffer cmd, vk::Image target) {
    if (!hudless_due || instance == nullptr) {
        return;
    }
    hudless_due = false; // the first final quad after the frame's AA: S25 (a later use of the same shader is not the frame's)
    Input t;
    if (!Facts(target, t) || t.depth) {
        c_hudless_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    static const bool fsr_hudless = Core::Diag::On("TLG_FSR_FG_HUDLESS", true);
    if (!Core::Vkb::DlssGlue::FgWanted() && !fsr_hudless) {
        // TLG_FSR_FG_HUDLESS=0, FSR frame generation: no HUD-less input, only the display buffer this frame goes to (the presenter takes the inputs of the
        // frame it shows)
        std::scoped_lock fg_lock{fg_mutex};
        if (FgSlot& slot = fg_slots[px_index]; slot.serial == fg_serial && slot.serial > fg_taken) {
            slot.inputs.no_interface_source = reinterpret_cast<u64>(static_cast<VkImage>(t.image));
            slot.value = std::max(slot.value, Core::Vk::FrameWork::RecordingValue());
        }
        return;
    }
    if (!EnsureHudless(t.width, t.height, t.format)) {
        c_hudless_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Core::Vk::FrameWork::BreakPass(cmd);
    Barrier(cmd);
    const u32 index = px_index;
    const vk::Image copy{hudless_copies[index]};
    const vk::ImageMemoryBarrier2 to_dst{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                         .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                         .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = copy,
                                         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_dst});
    const vk::ImageCopy region{.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1}, .dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                               .extent = {t.width, t.height, 1}};
    cmd.copyImage(t.image, vk::ImageLayout::eGeneral, copy, vk::ImageLayout::eGeneral, region);
    Barrier(cmd);
    std::scoped_lock fg_lock{fg_mutex};
    FgSlot& slot = fg_slots[index];
    if (slot.serial != fg_serial || slot.serial <= fg_taken) {
        c_hudless_failed.fetch_add(1, std::memory_order_relaxed); // the presenter took the frame before its quad was recorded
        return;
    }
    slot.inputs.no_interface = {.image = copy, .view = hudless_views[index], .format = t.format, .aspect = vk::ImageAspectFlagBits::eColor,
                                .width = t.width, .height = t.height};
    slot.inputs.no_interface_source = reinterpret_cast<u64>(static_cast<VkImage>(t.image));
    slot.value = std::max(slot.value, Core::Vk::FrameWork::RecordingValue()); // taken only once the copy is done too
    c_hudless_copies.fetch_add(1, std::memory_order_relaxed);
}

bool TakeFgInputs(Output::Frame& out, vk::Image display) {
    // the inputs of the frame whose final quad wrote the display buffer shown now: that work is submitted (the presenter reads its picture), and the
    // presenter's global barrier orders it on the one queue. Else the newest finished slot (a menu or movie shows another buffer)
    const u64 submitted = Core::Vk::FrameWork::LastValue();
    const u64 done = Core::Vk::FrameWork::CompletedValue();
    const u64 shown = reinterpret_cast<u64>(static_cast<VkImage>(display));
    std::scoped_lock lock{fg_mutex};
    const FgSlot* matched = nullptr;
    const FgSlot* best = nullptr;
    for (const FgSlot& slot : fg_slots) {
        if (slot.serial <= fg_taken || slot.value == 0) {
            continue;
        }
        if (shown != 0 && slot.inputs.no_interface_source == shown && slot.value <= submitted && (matched == nullptr || slot.serial > matched->serial)) {
            matched = &slot;
        }
        if (slot.value <= done && (best == nullptr || slot.serial > best->serial)) {
            best = &slot;
        }
    }
    const FgSlot* take = matched != nullptr ? matched : best;
    if (take == nullptr) {
        return false;
    }
    (matched != nullptr ? c_fg_take_matched : c_fg_take_finished).fetch_add(1, std::memory_order_relaxed);
    fg_taken = take->serial;
    out = take->inputs;
    return true;
}

nlohmann::json FgReport() {
    return {{"made", c_fg_made.load()}, {"presented", c_fg_presented.load()}, {"failed", c_fg_failed.load()}, {"without_aa", c_fg_only_runs.load()},
            {"taken_matched", c_fg_take_matched.load()}, {"taken_finished", c_fg_take_finished.load()},
            {"motion_blur", {{"switch", BlurHalfSwitch()}, {"seen", c_blur_seen.load()}, {"halved", c_blur_halved.load()}, {"last", last_blur.load()}}},
            {"camera", FgCamera::Report()}, {"reflex", VkbVulkan::Reflex::Report()},
            {"hudless", {{"copies", c_hudless_copies.load()}, {"failed", c_hudless_failed.load()}, {"used", c_hudless_used.load()},
                         {"other_buffer", c_hudless_other_buffer.load()}, {"not_made", c_hudless_not_made.load()}}}};
}

} // namespace Core::Vkb::Aa
