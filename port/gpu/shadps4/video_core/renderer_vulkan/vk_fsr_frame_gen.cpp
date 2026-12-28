// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_fsr_frame_gen.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>

#include <vk_mem_alloc.h>

#include "ffx_vk_portable.h"

namespace Vulkan {

namespace {

// The interpolation sources and the result (FSR reads 16-bit colour).
constexpr auto ColorFormat = vk::Format::eR16G16B16A16Sfloat;
constexpr vk::ImageUsageFlags SourceUsage = vk::ImageUsageFlagBits::eSampled |
                                            vk::ImageUsageFlagBits::eTransferSrc |
                                            vk::ImageUsageFlagBits::eTransferDst;
constexpr vk::ImageUsageFlags ResultUsage = vk::ImageUsageFlagBits::eStorage |
                                            vk::ImageUsageFlagBits::eSampled |
                                            vk::ImageUsageFlagBits::eTransferSrc;
constexpr vk::ImageUsageFlags DepthUsage = vk::ImageUsageFlagBits::eSampled |
                                           vk::ImageUsageFlagBits::eTransferSrc |
                                           vk::ImageUsageFlagBits::eTransferDst;
constexpr vk::ImageUsageFlags MotionUsage =
    vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled;
constexpr vk::ImageUsageFlags SmallMotionUsage = MotionUsage | vk::ImageUsageFlagBits::eTransferDst;

void FullBarrier(vk::CommandBuffer cmdbuf) {
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const vk::MemoryBarrier2 barrier{.srcStageMask = all,
                                     .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                     .dstStageMask = all,
                                     .dstAccessMask = vk::AccessFlagBits2::eMemoryRead |
                                                      vk::AccessFlagBits2::eMemoryWrite};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

void Blit(vk::CommandBuffer cmdbuf, vk::Image src, u32 sw, u32 sh, vk::Image dst, u32 dw, u32 dh,
          vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor) {
    const vk::ImageSubresourceLayers layers{aspect, 0, 0, 1};
    const vk::ImageBlit region{
        .srcSubresource = layers,
        .srcOffsets = std::array<vk::Offset3D, 2>{vk::Offset3D{0, 0, 0},
                                                  vk::Offset3D{s32(sw), s32(sh), 1}},
        .dstSubresource = layers,
        .dstOffsets = std::array<vk::Offset3D, 2>{vk::Offset3D{0, 0, 0},
                                                  vk::Offset3D{s32(dw), s32(dh), 1}},
    };
    cmdbuf.blitImage(src, vk::ImageLayout::eGeneral, dst, vk::ImageLayout::eGeneral, region,
                     vk::Filter::eNearest);
}

vk::ImageAspectFlags DepthAspects(vk::Format format) {
    return format == vk::Format::eD32SfloatS8Uint
               ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
               : vk::ImageAspectFlagBits::eDepth;
}

FfxVkPortableImage Describe(vk::Image image, vk::Format format, u32 width, u32 height,
                            vk::ImageUsageFlags usage, VkImageAspectFlags aspect,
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
    std::printf("Frame generation: FSR %s rejected: %s\n", what, names.c_str());
}

} // namespace

FsrFrameGen::FsrFrameGen(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {}

FsrFrameGen::~FsrFrameGen() {
    Destroy();
}

bool FsrFrameGen::MakeImage(Image& image, vk::Format format, u32 width, u32 height,
                            vk::ImageUsageFlags usage) {
    const VkImageCreateInfo info = static_cast<VkImageCreateInfo>(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = usage,
    });
    const VmaAllocationCreateInfo alloc_info = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage handle{};
    if (vmaCreateImage(instance.GetAllocator(), &info, &alloc_info, &handle, &image.allocation,
                       nullptr) != VK_SUCCESS) {
        return false;
    }
    image.image = vk::Image{handle};
    return true;
}

bool FsrFrameGen::Create(u32 width, u32 height, u32 new_render_width, u32 new_render_height,
                         vk::Format new_depth_format) {
    display_width = width;
    display_height = height;
    render_width = new_render_width;
    render_height = new_render_height;
    depth_format = new_depth_format;
    if (!MakeImage(color, ColorFormat, width, height, SourceUsage) ||
        !MakeImage(hudless_color, ColorFormat, width, height, SourceUsage) ||
        !MakeImage(result, ColorFormat, width, height, ResultUsage)) {
        return false;
    }
    // Supersampling renders larger than the window; FSR takes depth and motion up to its size.
    shrink = render_width > width || render_height > height;
    const u32 fsr_w = std::min(render_width, width), fsr_h = std::min(render_height, height);
    if (shrink && (!MakeImage(small_depth, depth_format, fsr_w, fsr_h, DepthUsage) ||
                   !MakeImage(small_motion, vk::Format::eR16G16Sfloat, fsr_w, fsr_h,
                              SmallMotionUsage))) {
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
    device_info.shaderFloat16Enabled = instance.IsShaderFloat16Enabled();
    device_info.subgroupSizeControlEnabled = instance.IsSubgroupSizeControlEnabled();
    device_info.synchronization2Enabled = VK_TRUE;
    device_info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE; // as the FSR 3.1 upscaler
    FfxVkPortableFrameGenerationCreateInfo info{};
    info.structSize = sizeof(info);
    info.flags = 0; // the game's depth: 0 near
    info.maxRenderSize = {fsr_w, fsr_h};
    info.displaySize = {width, height};
    info.interpolationSourceFormat = static_cast<VkFormat>(ColorFormat);
    info.outputFormat = static_cast<VkFormat>(ColorFormat);
    if (const u64 issues = ffxVkPortableValidateFrameGenerationCreateInfo(&info); issues != 0) {
        IssueLine("create info", issues);
        return false;
    }
    if (const auto code = ffxVkPortableFrameGenerationContextCreate(&device_info, &info, &context);
        code != FFX_VK_PORTABLE_OK) {
        std::printf("Frame generation: FSR context creation failed (%d)\n", int(code));
        context = nullptr;
        return false;
    }
    std::printf("Frame generation: FSR (portable API) %ux%u, from %ux%u depth and motion%s\n",
                width, height, render_width, render_height,
                shrink ? " (scaled to the window)" : "");
    return true;
}

void FsrFrameGen::Destroy() {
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

bool FsrFrameGen::Record(vk::Image frame, vk::Image hudless, vk::Image output, u32 width,
                         u32 height, const TemporalUpscaler::FgInputs& inputs, bool reset,
                         bool hdr, float frame_ms) {
    if (inputs.depth_format != vk::Format::eD32Sfloat &&
        inputs.depth_format != vk::Format::eD32SfloatS8Uint) {
        std::printf("Frame generation: FSR needs 32-bit depth, the game has %s\n",
                    vk::to_string(inputs.depth_format).c_str());
        return false;
    }
    if (display_width != width || display_height != height || render_width != inputs.width ||
        render_height != inputs.height || depth_format != inputs.depth_format) {
        scheduler.Finish();
        Destroy();
        if (!Create(width, height, inputs.width, inputs.height, inputs.depth_format)) {
            std::printf("Frame generation: FSR could not be created\n");
            Destroy();
            return false;
        }
        reset = true;
    }
    const bool with_hudless = static_cast<bool>(hudless);
    if (with_hudless != had_hudless) {
        // Optical flow compares this frame's source with the last one: never across a change.
        reset = true;
        had_hudless = with_hudless;
    }
    ++(with_hudless ? hudless_frames : plain_frames);
    if ((hudless_frames + plain_frames) % 600 == 1) {
        std::printf("Frame generation: FSR frames with the frame before the interface %llu, "
                    "without %llu\n",
                    static_cast<unsigned long long>(hudless_frames),
                    static_cast<unsigned long long>(plain_frames));
    }

    const auto cmdbuf = scheduler.CommandBuffer();
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const auto to_general = [&](vk::Image image, vk::ImageAspectFlags aspect) {
        return vk::ImageMemoryBarrier2{
            .srcStageMask = all,
            .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
            .dstStageMask = all,
            .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eGeneral,
            .image = image,
            .subresourceRange = {aspect, 0, 1, 0, 1},
        };
    };
    const auto color_aspect = vk::ImageAspectFlagBits::eColor;
    const std::array barriers{to_general(color.image, color_aspect),
                              to_general(hudless_color.image, color_aspect),
                              to_general(result.image, color_aspect)};
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(barriers.size()),
                             .pImageMemoryBarriers = barriers.data()});
    Blit(cmdbuf, frame, width, height, color.image, width, height);
    if (with_hudless) {
        Blit(cmdbuf, hudless, width, height, hudless_color.image, width, height);
    }
    const u32 fsr_w = shrink ? std::min(inputs.width, width) : inputs.width;
    const u32 fsr_h = shrink ? std::min(inputs.height, height) : inputs.height;
    vk::Image fsr_depth = inputs.depth, fsr_motion = inputs.motion;
    vk::Format motion_format = inputs.motion_format;
    vk::ImageUsageFlags motion_usage = MotionUsage;
    if (shrink) {
        const std::array small{to_general(small_depth.image, DepthAspects(inputs.depth_format)),
                               to_general(small_motion.image, color_aspect)};
        cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = u32(small.size()),
                                 .pImageMemoryBarriers = small.data()});
        Blit(cmdbuf, inputs.depth, inputs.width, inputs.height, small_depth.image, fsr_w, fsr_h,
             vk::ImageAspectFlagBits::eDepth);
        Blit(cmdbuf, inputs.motion, inputs.width, inputs.height, small_motion.image, fsr_w, fsr_h);
        fsr_depth = small_depth.image;
        fsr_motion = small_motion.image;
        motion_format = vk::Format::eR16G16Sfloat;
        motion_usage = SmallMotionUsage;
    }
    const float scale_x = float(fsr_w) / float(inputs.width);
    const float scale_y = float(fsr_h) / float(inputs.height);
    FullBarrier(cmdbuf);

    const auto transfer =
        hdr ? FFX_VK_PORTABLE_TRANSFER_FUNCTION_PQ : FFX_VK_PORTABLE_TRANSFER_FUNCTION_SRGB;
    const float max_luminance = hdr ? 1000.0f : 1.0f;
    const auto read = FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ; // General
    const auto color_info = Describe(color.image, ColorFormat, width, height, SourceUsage,
                                     VK_IMAGE_ASPECT_COLOR_BIT, read);
    const auto hudless_info = Describe(hudless_color.image, ColorFormat, width, height,
                                       SourceUsage, VK_IMAGE_ASPECT_COLOR_BIT, read);
    const float cam_near = inputs.camera_near, cam_far = inputs.camera_far,
                cam_fov = inputs.camera_fov;
    const u64 id = ++frame_id;

    FfxVkPortableFrameGenerationPrepareInfo prepare{};
    prepare.structSize = sizeof(prepare);
    prepare.commandBuffer = cmdbuf;
    prepare.depth = Describe(fsr_depth, inputs.depth_format, fsr_w, fsr_h, DepthUsage,
                             VK_IMAGE_ASPECT_DEPTH_BIT, read);
    prepare.motionVectors = Describe(fsr_motion, motion_format, fsr_w, fsr_h, motion_usage,
                                     VK_IMAGE_ASPECT_COLOR_BIT, read);
    prepare.renderSize = {fsr_w, fsr_h};
    prepare.jitterOffset = {inputs.jitter_x * scale_x, inputs.jitter_y * scale_y};
    prepare.motionVectorScale = {scale_x, scale_y};
    prepare.frameTimeMilliseconds = frame_ms;
    prepare.cameraNear = cam_near;
    prepare.cameraFar = cam_far;
    prepare.cameraVerticalFovRadians = cam_fov;
    prepare.viewSpaceToMeters = 1.0f;
    prepare.minLuminance = 0.0f;
    prepare.maxLuminance = max_luminance;
    prepare.transferFunction = transfer;
    prepare.cameraUp = {0.0f, 1.0f, 0.0f};
    prepare.cameraRight = {1.0f, 0.0f, 0.0f};
    prepare.cameraForward = {0.0f, 0.0f, -1.0f};
    prepare.reset = reset ? VK_TRUE : VK_FALSE;
    prepare.frameId = id;
    FfxVkPortableFrameGenerationCreateInfo create{};
    create.structSize = sizeof(create);
    create.flags = 0;
    create.maxRenderSize = {std::min(render_width, display_width),
                            std::min(render_height, display_height)};
    create.displaySize = {display_width, display_height};
    create.interpolationSourceFormat = static_cast<VkFormat>(ColorFormat);
    create.outputFormat = static_cast<VkFormat>(ColorFormat);
    if (const u64 issues = ffxVkPortableValidateFrameGenerationPrepareInfo(&create, &prepare);
        issues != 0) {
        IssueLine("prepare", issues);
        return false;
    }
    // Optical flow must watch the image that is interpolated: the frame before the interface.
    const FfxVkPortableImage* source = with_hudless ? &hudless_info : &color_info;
    if (const auto code = ffxVkPortableFrameGenerationContextPrepare(context, &prepare, source);
        code != FFX_VK_PORTABLE_OK) {
        std::printf("Frame generation: FSR prepare failed (%d)\n", int(code));
        return false;
    }

    FfxVkPortableFrameGenerationDispatchInfo dispatch{};
    dispatch.structSize = sizeof(dispatch);
    dispatch.commandBuffer = cmdbuf;
    dispatch.currentColor = color_info;
    // Optional images: a null image with its size set (the API's validation).
    dispatch.hudlessColor.structSize = sizeof(dispatch.hudlessColor);
    dispatch.distortionField.structSize = sizeof(dispatch.distortionField);
    if (with_hudless) {
        // The interface is then taken from currentColor and not moved with the scene (#159).
        dispatch.hudlessColor = hudless_info;
    }
    dispatch.output = Describe(result.image, ColorFormat, width, height, ResultUsage,
                               VK_IMAGE_ASPECT_COLOR_BIT,
                               FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch.displaySize = {width, height};
    dispatch.interpolationRect = {0, 0, width, height};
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
    if (const u64 issues = ffxVkPortableValidateFrameGenerationDispatchInfo(&create, &dispatch);
        issues != 0) {
        IssueLine("dispatch", issues);
        return false;
    }
    if (const auto code = ffxVkPortableFrameGenerationContextRecordDispatch(context, &dispatch);
        code != FFX_VK_PORTABLE_OK) {
        std::printf("Frame generation: FSR dispatch failed (%d)\n", int(code));
        return false;
    }
    FullBarrier(cmdbuf);
    Blit(cmdbuf, result.image, width, height, output, width, height);
    return true;
}

} // namespace Vulkan
