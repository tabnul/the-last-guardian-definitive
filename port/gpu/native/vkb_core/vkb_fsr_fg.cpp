// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// F2 FSR frame generation for the backend, on the portable FSR 3 frame generation API (see vkb_fsr_fg.h).

#include "native/vkb_core/vkb_fsr_fg.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <vk_mem_alloc.h>
#include "common/logging/log.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_scheduler.h"

#include "ffx_vk_portable.h"

namespace VkbVulkan {

namespace {

constexpr auto ColorFormat = vk::Format::eR16G16B16A16Sfloat; ///< the interpolation sources and the result (FSR reads 16-bit colour)
constexpr vk::ImageUsageFlags SourceUsage =
    vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst; ///< sampled + copied (the API's rule)
constexpr vk::ImageUsageFlags ResultUsage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc;
// without a camera from the game (FgCamera found none this frame): the normal renderer's old stand-ins
constexpr float StandInNear = 0.1f, StandInFar = 3000.0f, StandInFov = 1.0f;

void FullBarrier(vk::CommandBuffer cmdbuf) {
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const vk::MemoryBarrier2 barrier{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = all,
                                     .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

void Blit(vk::CommandBuffer cmdbuf, vk::Image src, vk::Image dst, u32 width, u32 height) {
    const vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    const std::array<vk::Offset3D, 2> area{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(width), s32(height), 1}};
    const vk::ImageBlit region{.srcSubresource = layers, .srcOffsets = area, .dstSubresource = layers, .dstOffsets = area};
    cmdbuf.blitImage(src, vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
}

/// `src` (`sw` x `sh`) scaled into `dst` (`dw` x `dh`), nearest sample (depth and motion stay values of real pixels)
void Shrink(vk::CommandBuffer cmdbuf, vk::Image src, u32 sw, u32 sh, vk::Image dst, u32 dw, u32 dh, vk::ImageAspectFlags aspect) {
    const vk::ImageSubresourceLayers layers{aspect, 0, 0, 1};
    const vk::ImageBlit region{.srcSubresource = layers,
                               .srcOffsets = std::array<vk::Offset3D, 2>{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(sw), s32(sh), 1}},
                               .dstSubresource = layers,
                               .dstOffsets = std::array<vk::Offset3D, 2>{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(dw), s32(dh), 1}}};
    cmdbuf.blitImage(src, vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eGeneral, region, vk::Filter::eNearest);
}

vk::ImageAspectFlags DepthAspects(vk::Format format) {
    return format == vk::Format::eD32SfloatS8Uint ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
}

constexpr vk::ImageUsageFlags DepthUsage =
    vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst; ///< the AA's copies (EnsureDepthCopies)
constexpr vk::ImageUsageFlags SmallMotionUsage =
    vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;

FfxVkPortableImage Describe(vk::Image image, vk::Format format, u32 width, u32 height, vk::ImageUsageFlags usage, VkImageAspectFlags aspect,
                            FfxVkPortableResourceState state) {
    FfxVkPortableImage info{};
    info.structSize = sizeof(info);
    info.image = image;
    info.format = static_cast<VkFormat>(format);
    info.extent = {width, height};
    info.mipCount = 1;
    info.arrayLayers = 1;
    info.usage = static_cast<VkImageUsageFlags>(usage);
    info.aspect = aspect;
    info.state = state;
    return info;
}

void IssueLine(const char* what, u64 issues) {
    std::string names;
    for (u32 bit = 0; bit < 64; ++bit) {
        if ((issues >> bit) & 1) {
            names += names.empty() ? "" : ", ";
            names += ffxVkPortableValidationIssueName(u64{1} << bit);
        }
    }
    LOG_ERROR(Render_Vulkan, "vkb frame generation (FSR): {} rejected: {}", what, names);
}

} // namespace

FsrFg::FsrFg(const Instance& instance_, Scheduler& scheduler) : instance{instance_} {
    (void)scheduler; // the presenter's frames are retired by the device idle before Destroy (the API keeps no per-frame imports)
}

FsrFg::~FsrFg() {
    Destroy();
}

bool FsrFg::MakeImage(Image& image, vk::Format format, u32 width, u32 height, vk::ImageUsageFlags usage) {
    const VkImageCreateInfo info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D, .format = format, .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1, .usage = usage});
    const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage handle{};
    if (vmaCreateImage(instance.GetAllocator(), &info, &alloc_info, &handle, &image.allocation, nullptr) != VK_SUCCESS) {
        return false;
    }
    image.image = vk::Image{handle};
    return true;
}

bool FsrFg::Create(u32 width, u32 height, u32 new_render_width, u32 new_render_height, bool depth_inverted, vk::Format depth_format) {
    display_width = width, display_height = height;
    render_width = new_render_width, render_height = new_render_height;
    inverted = depth_inverted;
    small_depth_format = depth_format;
    if (!MakeImage(color, ColorFormat, width, height, SourceUsage) || !MakeImage(hudless_color, ColorFormat, width, height, SourceUsage) ||
        !MakeImage(result, ColorFormat, width, height, ResultUsage)) {
        return false;
    }
    // AMD: the render size may not exceed the display size. A window smaller than the render size (a 4K render in a 1080p window) gets depth and motion
    // scaled to its size each frame (Shrink), the motion's pixel lengths through motionVectorScale
    shrink = render_width > width || render_height > height;
    if (shrink && (!MakeImage(small_depth, depth_format, std::min(render_width, width), std::min(render_height, height), DepthUsage) ||
                   !MakeImage(small_motion, vk::Format::eR16G16Sfloat, std::min(render_width, width), std::min(render_height, height), SmallMotionUsage))) {
        return false;
    }
    FfxVkPortableDeviceInfo device_info{};
    device_info.structSize = sizeof(device_info);
    device_info.instance = instance.GetInstance();
    device_info.physicalDevice = instance.GetPhysicalDevice();
    device_info.device = instance.GetDevice();
    device_info.getDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    device_info.queue = instance.GetGraphicsQueue();
    device_info.queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex();
    device_info.shaderFloat16Enabled = instance.IsShaderFloat16Supported() ? VK_TRUE : VK_FALSE;
    device_info.subgroupSizeControlEnabled = VK_TRUE;
    device_info.synchronization2Enabled = VK_TRUE;
    device_info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE; // as the AA's FSR 3.1 context (native_vkb_aa.cpp EnsureContext)
    FfxVkPortableFrameGenerationCreateInfo info{};
    info.structSize = sizeof(info);
    info.flags = depth_inverted ? FFX_VK_PORTABLE_CONTEXT_DEPTH_INVERTED : 0u; // the game's depth: 0 near, finite far (FgCamera)
    info.maxRenderSize = {std::min(render_width, width), std::min(render_height, height)};
    info.displaySize = {width, height};
    info.interpolationSourceFormat = static_cast<VkFormat>(ColorFormat);
    info.outputFormat = static_cast<VkFormat>(ColorFormat);
    if (const u64 issues = ffxVkPortableValidateFrameGenerationCreateInfo(&info); issues != 0) {
        IssueLine("create info", issues);
        return false;
    }
    if (const auto code = ffxVkPortableFrameGenerationContextCreate(&device_info, &info, &context); code != FFX_VK_PORTABLE_OK) {
        LOG_ERROR(Render_Vulkan, "vkb frame generation (FSR): context creation failed ({})", int(code));
        context = nullptr;
        return false;
    }
    return true;
}

void FsrFg::Destroy() {
    if (context) {
        ffxVkPortableFrameGenerationContextDestroy(context);
        context = nullptr;
    }
    for (Image* image : {&color, &hudless_color, &result, &small_depth, &small_motion}) {
        if (image->image) {
            vmaDestroyImage(instance.GetAllocator(), image->image, image->allocation);
            *image = {};
        }
    }
    display_width = 0;
}

bool FsrFg::Record(vk::CommandBuffer cmdbuf, vk::Image frame, vk::Image hudless, vk::Image output, u32 width, u32 height, const Core::Vkb::Aa::FgInputs& inputs,
                   bool hdr, float frame_ms) {
    if (inputs.depth_format != vk::Format::eD32Sfloat && inputs.depth_format != vk::Format::eD32SfloatS8Uint) {
        LOG_ERROR(Render_Vulkan, "vkb frame generation (FSR): needs 32-bit depth, the game has {}", vk::to_string(inputs.depth_format));
        return false;
    }
    const Core::Vkb::FgCamera::Frame* cam = inputs.camera.get();
    const bool depth_inverted = cam != nullptr && cam->depth_inverted;
    bool reset = inputs.reset;
    if (display_width != width || display_height != height || render_width != inputs.width || render_height != inputs.height ||
        (cam != nullptr && depth_inverted != inverted) || small_depth_format != inputs.depth_format) {
        {
            // the old images may still be in use by submitted work: every queue waits at the queue lock (as DlssGlue's IdleDevice)
            std::scoped_lock queue_lock{Scheduler::submit_mutex};
            (void)instance.GetDevice().waitIdle();
        }
        Destroy();
        if (!Create(width, height, inputs.width, inputs.height, depth_inverted, inputs.depth_format)) {
            LOG_ERROR(Render_Vulkan, "vkb frame generation (FSR): could not be created ({}x{}, from {}x{})", width, height, inputs.width, inputs.height);
            Destroy();
            return false;
        }
        LOG_INFO(Render_Vulkan, "vkb frame generation (FSR, portable API): {}x{}, from {}x{} depth and motion{}, {} depth", width, height, inputs.width,
                 inputs.height, shrink ? " (scaled to the window: the render size is larger)" : "", depth_inverted ? "inverted" : "standard");
        reset = true;
    }
    const bool with_hudless = static_cast<bool>(hudless);
    if (with_hudless != had_hudless) {
        reset = true; // optical flow compares this frame's interpolation source with the last one: never across a change of source
        had_hudless = with_hudless;
    }

    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const auto to_general = [&](vk::Image image) {
        return vk::ImageMemoryBarrier2{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = all,
                                       .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                       .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = image,
                                       .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    };
    const std::array barriers{to_general(color.image), to_general(hudless_color.image), to_general(result.image)};
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(barriers.size()), .pImageMemoryBarriers = barriers.data()});
    Blit(cmdbuf, frame, color.image, width, height);
    if (with_hudless) {
        Blit(cmdbuf, hudless, hudless_color.image, width, height);
    }
    // the depth and motion FSR reads: the AA's own at the render size, or (a window smaller than it) scaled to the window
    const u32 fsr_w = shrink ? std::min(inputs.width, width) : inputs.width, fsr_h = shrink ? std::min(inputs.height, height) : inputs.height;
    vk::Image fsr_depth = inputs.depth, fsr_motion = inputs.motion;
    vk::ImageUsageFlags motion_usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
    if (shrink) {
        const auto aspects = DepthAspects(inputs.depth_format);
        const std::array small{
            vk::ImageMemoryBarrier2{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryRead, .dstStageMask = all,
                                    .dstAccessMask = vk::AccessFlagBits2::eTransferWrite, .oldLayout = vk::ImageLayout::eUndefined,
                                    .newLayout = vk::ImageLayout::eGeneral, .image = small_depth.image, .subresourceRange = {aspects, 0, 1, 0, 1}},
            to_general(small_motion.image)};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(small.size()), .pImageMemoryBarriers = small.data()});
        Shrink(cmdbuf, inputs.depth, inputs.width, inputs.height, small_depth.image, fsr_w, fsr_h, vk::ImageAspectFlagBits::eDepth);
        Shrink(cmdbuf, inputs.motion, inputs.width, inputs.height, small_motion.image, fsr_w, fsr_h, vk::ImageAspectFlagBits::eColor);
        fsr_depth = small_depth.image, fsr_motion = small_motion.image;
        motion_usage = SmallMotionUsage;
    }
    const float scale_x = static_cast<float>(fsr_w) / static_cast<float>(inputs.width), scale_y = static_cast<float>(fsr_h) / static_cast<float>(inputs.height);
    FullBarrier(cmdbuf);

    // the frame's signal: HDR10 (PQ, up to 1000 nits as their presenter) or sRGB
    const auto transfer = hdr ? FFX_VK_PORTABLE_TRANSFER_FUNCTION_PQ : FFX_VK_PORTABLE_TRANSFER_FUNCTION_SRGB;
    const float max_luminance = hdr ? 1000.0f : 1.0f;
    const auto read = FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ; // General (the FidelityFX Vulkan backend's layout for it)
    const auto color_info = Describe(color.image, ColorFormat, width, height, SourceUsage, VK_IMAGE_ASPECT_COLOR_BIT, read);
    const auto hudless_info = Describe(hudless_color.image, ColorFormat, width, height, SourceUsage, VK_IMAGE_ASPECT_COLOR_BIT, read);
    const float cam_near = cam ? cam->camera.near_plane : StandInNear, cam_far = cam ? cam->camera.far_plane : StandInFar,
                cam_fov = cam ? cam->camera.fov : StandInFov;
    const u64 id = ++frame_id;

    FfxVkPortableFrameGenerationPrepareInfo prepare{};
    prepare.structSize = sizeof(prepare);
    prepare.commandBuffer = cmdbuf;
    // the AA's copies of the game's depth (its own format, read directly) and of its motion in render pixels, previous - current (FSR's convention)
    prepare.depth = Describe(fsr_depth, inputs.depth_format, fsr_w, fsr_h, DepthUsage, VK_IMAGE_ASPECT_DEPTH_BIT, read);
    prepare.motionVectors = Describe(fsr_motion, vk::Format::eR16G16Sfloat, fsr_w, fsr_h, motion_usage, VK_IMAGE_ASPECT_COLOR_BIT, read);
    prepare.renderSize = {fsr_w, fsr_h};
    prepare.jitterOffset = {inputs.jitter_x * scale_x, inputs.jitter_y * scale_y}; // render pixels -> the pixels FSR reads
    prepare.motionVectorScale = {scale_x, scale_y};                                // the same for the motion's lengths
    prepare.frameTimeMilliseconds = frame_ms;
    prepare.cameraNear = cam_near;
    prepare.cameraFar = cam_far;
    prepare.cameraVerticalFovRadians = cam_fov;
    prepare.viewSpaceToMeters = 1.0f;
    prepare.minLuminance = 0.0f;
    prepare.maxLuminance = max_luminance;
    prepare.transferFunction = transfer;
    if (cam != nullptr) {
        // world position and unit axes of the game's camera (row-vector world matrix: right, up, back rows; forward = -back)
        const auto& c = cam->camera;
        prepare.cameraPosition = {c.position[0], c.position[1], c.position[2]};
        prepare.cameraUp = {c.up[0], c.up[1], c.up[2]};
        prepare.cameraRight = {c.right[0], c.right[1], c.right[2]};
        prepare.cameraForward = {c.forward[0], c.forward[1], c.forward[2]};
    } else {
        prepare.cameraUp = {0.0f, 1.0f, 0.0f};
        prepare.cameraRight = {1.0f, 0.0f, 0.0f};
        prepare.cameraForward = {0.0f, 0.0f, -1.0f};
    }
    prepare.reset = reset ? VK_TRUE : VK_FALSE;
    prepare.frameId = id;
    FfxVkPortableFrameGenerationCreateInfo create{};
    create.structSize = sizeof(create);
    create.flags = inverted ? FFX_VK_PORTABLE_CONTEXT_DEPTH_INVERTED : 0u;
    create.maxRenderSize = {std::min(render_width, display_width), std::min(render_height, display_height)};
    create.displaySize = {display_width, display_height};
    create.interpolationSourceFormat = static_cast<VkFormat>(ColorFormat);
    create.outputFormat = static_cast<VkFormat>(ColorFormat);
    if (const u64 issues = ffxVkPortableValidateFrameGenerationPrepareInfo(&create, &prepare); issues != 0) {
        IssueLine("prepare", issues);
        return false;
    }
    // optical flow watches the image that is interpolated: the frame before its interface when there is one (the API's rule)
    const FfxVkPortableImage* source = with_hudless ? &hudless_info : &color_info;
    if (const auto code = ffxVkPortableFrameGenerationContextPrepare(context, &prepare, source); code != FFX_VK_PORTABLE_OK) {
        LOG_ERROR(Render_Vulkan, "vkb frame generation (FSR): prepare failed ({})", int(code));
        return false;
    }

    FfxVkPortableFrameGenerationDispatchInfo dispatch{};
    dispatch.structSize = sizeof(dispatch);
    dispatch.commandBuffer = cmdbuf;
    dispatch.currentColor = color_info;
    dispatch.hudlessColor.structSize = sizeof(dispatch.hudlessColor); // optional images: a null image with its size set (the API's validation)
    dispatch.distortionField.structSize = sizeof(dispatch.distortionField);
    if (with_hudless) {
        dispatch.hudlessColor = hudless_info; // the interface is taken from currentColor and not interpolated
    }
    dispatch.output = Describe(result.image, ColorFormat, width, height, ResultUsage, VK_IMAGE_ASPECT_COLOR_BIT, FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch.displaySize = {width, height};
    dispatch.interpolationRect = {0, 0, width, height}; // the whole frame (the portable API takes no empty rectangle)
    dispatch.frameTimeMilliseconds = frame_ms;
    dispatch.cameraNear = cam_near;
    dispatch.cameraFar = cam_far;
    dispatch.cameraVerticalFovRadians = cam_fov;
    dispatch.viewSpaceToMeters = 1.0f;
    dispatch.minLuminance = 0.0f;
    dispatch.maxLuminance = max_luminance;
    dispatch.transferFunction = transfer;
    dispatch.reset = reset ? VK_TRUE : VK_FALSE;
    dispatch.frameId = id;
    if (const u64 issues = ffxVkPortableValidateFrameGenerationDispatchInfo(&create, &dispatch); issues != 0) {
        IssueLine("dispatch", issues);
        return false;
    }
    if (const auto code = ffxVkPortableFrameGenerationContextRecordDispatch(context, &dispatch); code != FFX_VK_PORTABLE_OK) {
        LOG_ERROR(Render_Vulkan, "vkb frame generation (FSR): dispatch failed ({})", int(code));
        return false;
    }
    FullBarrier(cmdbuf);
    Blit(cmdbuf, result.image, output, width, height);
    return true;
}

} // namespace VkbVulkan
