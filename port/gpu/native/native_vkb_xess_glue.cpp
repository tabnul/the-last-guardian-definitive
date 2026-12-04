// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_vkb_xess_glue.h"

#include <array>
#include <cstdlib>
#include <mutex>
#include <fmt/format.h>

#include "native/shadps4/video_core/renderer_vulkan/vk_scheduler.h"
#include "common/logging/log.h"
#include "tlg_toggles.h"
#include "../shadps4/video_core/renderer_vulkan/vk_xess.h"

namespace {
/// a device-wide wait: every queue must be left alone meanwhile (Vulkan), so the backend's recording and upload threads wait at the queue lock, as the
/// presenter's swapchain recreate does (a wait without it lost the device, owner play 2026-11-16)
void IdleDevice(vk::Device device) {
    std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
    (void)device.waitIdle();
}
} // namespace

namespace Core::Vkb::XessGlue {
namespace {

std::string refused; ///< the device could not take XeSS's extensions (device creation, before any frame)

Vulkan::Xess::Resource Res(const Image& i) {
    return {.image = i.image, .view = i.view, .format = i.format, .aspect = i.aspect, .width = i.width, .height = i.height};
}

bool HasStencil(vk::Format f) {
    return f == vk::Format::eD32SfloatS8Uint || f == vk::Format::eD24UnormS8Uint || f == vk::Format::eD16UnormS8Uint;
}

} // namespace

bool Switch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_XESS");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

bool Wanted() {
    // as DlssGlue::Wanted with live AA switching: XeSS can be picked in game whatever the start choice, so it is set up whenever the library is there, as
    // the normal renderer does (their vk_platform.cpp / vk_instance.cpp)
    static const bool wanted = Switch() && Vulkan::Xess::Get() != nullptr;
    return wanted;
}

bool Usable(std::string& why) {
    if (!Switch()) {
        why = "XeSS is switched off in the new engine (TLG_VKB_XESS=0)";
        return false;
    }
    Vulkan::Xess* xess = Vulkan::Xess::Get();
    if (xess == nullptr) {
#ifdef _WIN32
        why = "libxess.dll is not next to the executable (or TLG_XESS=0)";
#else
        why = "XeSS is only available on Windows";
#endif
        return false;
    }
    if (!refused.empty()) {
        why = refused;
        return false;
    }
    if (!xess->Available()) {
        why = xess->Problem().empty() ? std::string("XeSS did not start with this graphics card or driver") : xess->Problem();
        return false;
    }
    return true;
}

void AppendInstanceExtensions(std::vector<const char*>& enabled) {
    if (Wanted()) {
        Vulkan::Xess::Get()->AppendInstanceExtensions(enabled);
    }
}

void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical, std::vector<const char*>& wanted) {
    if (Wanted()) {
        Vulkan::Xess::Get()->AppendDeviceExtensions(instance, physical, wanted);
    }
}

void DeviceExtensionsRefused(const std::string& why) {
    refused = why;
    LOG_ERROR(Render_Vulkan, "vkb aa: XeSS cannot be set up: {}", why);
}

void* AppendDeviceFeatures(vk::Instance instance, vk::PhysicalDevice physical, void* features2) {
    if (!Wanted() || !refused.empty()) {
        return features2;
    }
    return Vulkan::Xess::Get()->AppendDeviceFeatures(instance, physical, features2);
}

void Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device) {
    if (!Wanted() || !refused.empty()) {
        return;
    }
    Vulkan::Xess* xess = Vulkan::Xess::Get();
    xess->Initialize(instance, physical, device);
    if (xess->Available()) {
        LOG_INFO(Render_Vulkan, "vkb aa: XeSS is ready (libxess.dll)");
    } else {
        LOG_WARNING(Render_Vulkan, "vkb aa: XeSS did not start: {}", xess->Problem());
    }
}

bool Run(vk::Device device, vk::CommandBuffer cmd, const Image& color, const Image& depth, const Image& motion, const Image& output, float jitter_x, float jitter_y,
         bool reset, bool hdr, std::string& why) {
    Vulkan::Xess* xess = Vulkan::Xess::Get();
    if (xess == nullptr || !refused.empty()) {
        why = "XeSS is not set up";
        return false;
    }
    // their RecordXess: render size, output size, the quality for their ratio (native AA when equal), HDR or not (the scene colour at the combine: HDR;
    // issue 188 upscale at the game's enlarge pass: its finished 8-bit frame, read as sRGB, as their RunGameUpscale), auto exposure unless the normal
    // renderer's toggle turns it off
    const Vulkan::Xess::FeatureDesc desc{color.width,
                                         color.height,
                                         output.width,
                                         output.height,
                                         Vulkan::Xess::QualityForScale(static_cast<float>(output.width) / static_cast<float>(color.width)),
                                         hdr,
                                         !TlgToggle::Disabled(TlgToggle::DlssAutoExposure)};
    if (!xess->HasFeature(desc)) {
        IdleDevice(device); // the previous context may still be in use by submitted work
        xess->ReleaseFeature();
        if (!xess->CreateFeature(desc)) {
            why = fmt::format("its context for {}x{} -> {}x{} could not be made", color.width, color.height, output.width, output.height);
            return false;
        }
        if (output.width == color.width && output.height == color.height) {
            LOG_INFO(Render_Vulkan, "vkb aa: XeSS native AA {}x{} on the game's motion vectors (in render pixels)", color.width, color.height);
        } else {
            LOG_INFO(Render_Vulkan, "vkb aa: XeSS upscale {}x{} -> {}x{} (quality {}) on the game's motion vectors (in render pixels)", color.width, color.height,
                     output.width, output.height, desc.quality);
        }
        reset = true;
    }
    // XeSS reads its inputs in SHADER_READ_ONLY_OPTIMAL and records no barriers itself (their RecordXess); our images stay in GENERAL around it
    const std::array<vk::Image, 3> inputs{color.image, depth.image, motion.image};
    const std::array<vk::ImageAspectFlags, 3> aspects{color.aspect, HasStencil(depth.format) ? depth.aspect | vk::ImageAspectFlagBits::eStencil : depth.aspect,
                                                      motion.aspect};
    const auto transition = [&](vk::ImageLayout from, vk::ImageLayout to, bool before) {
        std::array<vk::ImageMemoryBarrier2, 3> barriers{};
        for (size_t i = 0; i < barriers.size(); ++i) {
            barriers[i] = vk::ImageMemoryBarrier2{
                .srcStageMask = before ? vk::PipelineStageFlagBits2::eAllCommands : vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = before ? vk::AccessFlagBits2::eMemoryWrite : vk::AccessFlagBits2::eNone,
                .dstStageMask = before ? vk::PipelineStageFlagBits2::eComputeShader : vk::PipelineStageFlagBits2::eAllCommands,
                .dstAccessMask = before ? vk::AccessFlagBits2::eShaderRead : vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                .oldLayout = from,
                .newLayout = to,
                .image = inputs[i],
                .subresourceRange = {aspects[i], 0, 1, 0, 1},
            };
        }
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(barriers.size()), .pImageMemoryBarriers = barriers.data()});
    };
    transition(vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal, true);
    const bool ok = xess->Evaluate(cmd, {.color = Res(color),
                                         .depth = Res(depth),
                                         .motion = Res(motion),
                                         .output = Res(output),
                                         .input_width = color.width,
                                         .input_height = color.height,
                                         .jitter_x = jitter_x,
                                         .jitter_y = jitter_y,
                                         .reset = reset});
    transition(vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral, false);
    // the output: XeSS's compute writes before the RCAS passes / copy back that follow
    const vk::MemoryBarrier2 written{.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader, .srcAccessMask = vk::AccessFlagBits2::eShaderWrite,
                                     .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                     .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &written});
    if (!ok) {
        why = "its run on a frame failed (the XeSS line before this one has its error code)";
    }
    return ok;
}

void Release() {
    if (Vulkan::Xess* xess = Vulkan::Xess::Get()) {
        xess->ReleaseFeature();
    }
}

} // namespace Core::Vkb::XessGlue
