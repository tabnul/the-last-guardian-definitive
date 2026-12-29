// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/vkb_fsr3.h"

#include "base/log.h"
#include "ffx_vk_portable.h"
#include "arico/vk/vk_context.h"

namespace Core::Vkb::Output::Fsr3 {
namespace {

FfxVkPortableUpscaleContext* context = nullptr;
u64 frame_id = 0; ///< frames recorded with this context

FfxVkPortableUpscaleCreateInfo CreateInfo(u32 width, u32 height, u32 output_width, u32 output_height, bool hdr) {
    FfxVkPortableUpscaleCreateInfo info{};
    info.structSize = sizeof(info);
    // native AA runs on the HDR scene colour; the upscale on the game's tonemapped frame (as in the Classic Engine, the renderer up to v0.99.3: no flags then)
    info.flags = hdr ? (FFX_VK_PORTABLE_CONTEXT_HDR_COLOR_INPUT | FFX_VK_PORTABLE_CONTEXT_AUTO_EXPOSURE) : 0u;
    info.maxRenderSize = {width, height};
    info.maxOutputSize = {output_width, output_height};
    return info;
}

FfxVkPortableImage Describe(const Image& image, FfxVkPortableResourceState state) {
    FfxVkPortableImage out{};
    out.structSize = sizeof(out);
    out.image = image.image;
    out.format = static_cast<VkFormat>(image.format);
    out.extent = {image.width, image.height};
    out.mipCount = 1;
    out.arrayLayers = 1;
    out.usage = static_cast<VkImageUsageFlags>(image.usage);
    out.aspect = static_cast<VkImageAspectFlags>(image.aspect);
    out.state = state;
    return out;
}

} // namespace

bool Create(const Core::Vk::Context& instance, u32 width, u32 height, u32 output_width, u32 output_height, bool hdr) {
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
    device_info.shaderStorageImageWriteWithoutFormatEnabled = VK_TRUE;
    const FfxVkPortableUpscaleCreateInfo create_info = CreateInfo(width, height, output_width, output_height, hdr);
    if (const u64 issues = ffxVkPortableValidateUpscaleCreateInfo(&create_info); issues != 0) {
        LOG_ERROR(Render_Vulkan, "vkb aa: FSR 3.1 create info rejected ({:#x})", issues);
        return false;
    }
    if (ffxVkPortableUpscaleContextCreate(&device_info, &create_info, &context) != FFX_VK_PORTABLE_OK) {
        LOG_ERROR(Render_Vulkan, "vkb aa: FSR 3.1 context creation failed");
        context = nullptr;
        return false;
    }
    frame_id = 0;
    return true;
}

bool Ready() {
    return context != nullptr;
}

void Destroy() {
    if (context != nullptr) {
        ffxVkPortableUpscaleContextDestroy(context);
        context = nullptr;
    }
}

bool Record(vk::CommandBuffer cmd, const Frame& frame) {
    const u32 width = frame.color.width, height = frame.color.height;
    const Lens lens = LensOf(frame);
    FfxVkPortableUpscaleDispatchInfo info{};
    info.structSize = sizeof(info);
    info.commandBuffer = cmd;
    info.color = Describe(frame.color, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.depth = Describe(frame.depth, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    // the game's motion target: UV units, current - previous, unjittered (their camera_motion.comp mode 2); FSR wants pixels toward the previous frame
    info.motionVectors = Describe(frame.motion_uv, FFX_VK_PORTABLE_RESOURCE_STATE_GENERIC_READ);
    info.output = Describe(frame.output, FFX_VK_PORTABLE_RESOURCE_STATE_UNORDERED_ACCESS);
    info.exposure.structSize = sizeof(info.exposure);
    info.reactiveMask.structSize = sizeof(info.reactiveMask);
    info.transparencyAndCompositionMask.structSize = sizeof(info.transparencyAndCompositionMask);
    info.jitterOffset = {frame.jitter[0], frame.jitter[1]}; // F1c: the offset this frame's geometry had (pixels; their sign convention)
    info.motionVectorScale = {-static_cast<float>(width), -static_cast<float>(height)};
    info.renderSize = {width, height};
    info.outputSize = {frame.output.width, frame.output.height};
    info.frameTimeMilliseconds = frame.frame_ms;
    info.preExposure = 1.0f;
    info.cameraNear = lens.near_plane;
    info.cameraFar = lens.far_plane;
    info.cameraVerticalFovRadians = lens.fov;
    info.viewSpaceToMeters = 1.0f;
    info.sharpness = frame.sharpness;
    info.enableSharpening = frame.sharpness > 0.0f ? VK_TRUE : VK_FALSE;
    info.reset = frame.reset ? VK_TRUE : VK_FALSE;
    info.frameId = frame_id++;
    const FfxVkPortableUpscaleCreateInfo create_info = CreateInfo(width, height, frame.output.width, frame.output.height, frame.hdr);
    if (const u64 issues = ffxVkPortableValidateUpscaleDispatchInfo(&create_info, &info); issues != 0) {
        LOG_ERROR(Render_Vulkan, "vkb aa: FSR 3.1 dispatch rejected ({:#x}); AA off", issues);
        return false;
    }
    if (ffxVkPortableUpscaleContextRecordDispatch(context, &info) != FFX_VK_PORTABLE_OK) {
        LOG_ERROR(Render_Vulkan, "vkb aa: FSR 3.1 dispatch failed; AA off");
        return false;
    }
    return true;
}

} // namespace Core::Vkb::Output::Fsr3
