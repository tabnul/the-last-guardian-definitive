// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_vkb_dlss_glue.h"

#include <algorithm>

#include "tlg_settings.h"

#include <mutex>
#include <cstdlib>
#include <cstring>

#include "native/shadps4/video_core/renderer_vulkan/vk_scheduler.h"
#include "common/logging/log.h"
#include "../shadps4/video_core/renderer_vulkan/vk_dlss.h"
#include "tlg_settings.h"

namespace {
/// a device-wide wait: every queue must be left alone meanwhile (Vulkan), so the backend's recording and upload threads wait at the queue lock, as the
/// presenter's swapchain recreate does (a wait without it lost the device, owner play 2026-11-16)
void IdleDevice(vk::Device device) {
    std::scoped_lock queue_lock{VkbVulkan::Scheduler::submit_mutex};
    (void)device.waitIdle();
}
} // namespace

namespace Core::Vkb::DlssGlue {
namespace {

Vulkan::Dlss::Resource Res(const Image& i) {
    return {.image = i.image, .view = i.view, .format = i.format, .aspect = i.aspect, .width = i.width, .height = i.height};
}

} // namespace

bool FgLiveSwitch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_FG_LIVE");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

namespace {
/// TLG_VKB_FG set outside: the mode fixed for the session (-1: not set; with the live switch off an unset value is off, the old rule)
int FixedFg() {
    static const int fixed = [] {
        const char* e = std::getenv("TLG_VKB_FG");
        if (e == nullptr || e[0] == '\0') {
            return FgLiveSwitch() ? -1 : 0;
        }
        const int mode = std::strcmp(e, "dlss") == 0 ? 1 : std::strcmp(e, "fsr") == 0 ? 2 : 0;
        if (FgLiveSwitch()) {
            LOG_INFO(Render_Vulkan, "vkb frame generation: TLG_VKB_FG={} fixes it for the session ({}); the in-game row is greyed", e,
                     mode == 1 ? "DLSS" : mode == 2 ? "FSR" : "off");
        }
        return mode;
    }();
    return fixed;
}
} // namespace

bool FgFollowsMenu() {
    return FgLiveSwitch() && FixedFg() < 0;
}

int FgMode() {
    // issue 188: the in-game row, as the game may run it now (off at a 30 FPS game rate, end credits and slow motion included), read each frame as the
    // normal renderer does (their vk_presenter.cpp RecordFrameGeneration)
    const int fixed = FixedFg();
    return fixed >= 0 ? fixed : TlgSettings::EffectiveFrameGeneration();
}

bool FgWanted() {
    return FgMode() == 1 && Vulkan::Dlss::Get() != nullptr;
}

bool FsrFgWanted() {
    return FgMode() == 2;
}

bool AnyFgWanted() {
    return FgWanted() || FsrFgWanted();
}

bool LiveAaSwitch() {
    static const bool on = [] {
        const char* e = std::getenv("TLG_VKB_AA_LIVE");
        return e == nullptr || e[0] != '0';
    }();
    return on;
}

bool Wanted() {
    // live AA switching (native_vkb_aa.cpp FollowMenu): DLAA can be picked in game whatever the start choice, so NGX is set up whenever the DLLs are
    // there, as the normal renderer does (their vk_platform.cpp / vk_instance.cpp). TLG_VKB_AA_LIVE=0: the old rule (only with TLG_VKB_AA=dlaa)
    static const bool wanted = [] {
        if (Vulkan::Dlss::Get() == nullptr) {
            return false;
        }
        const char* e = std::getenv("TLG_VKB_AA");
        return LiveAaSwitch() || (e != nullptr && std::strcmp(e, "dlaa") == 0) || FgWanted();
    }();
    return wanted;
}

bool Usable(std::string& why) {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    if (!Wanted() || dlss == nullptr) {
        why = "tlg_dlss.dll / nvngx_dlss.dll are not next to the executable";
        return false;
    }
    if (!dlss->Available()) {
        why = dlss->Problem().empty() ? std::string("the DLSS bridge did not start") : dlss->Problem();
        return false;
    }
    return true;
}

void Release(vk::Device device) {
    if (Vulkan::Dlss* dlss = Vulkan::Dlss::Get()) {
        IdleDevice(device);
        dlss->ReleaseFeature();
    }
}

bool FgAvailable() {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    return Wanted() && dlss != nullptr && dlss->FgAvailable(); // asked once at the first frame, whatever the mode (the menu greys DLSS from it)
}

void FgRelease(vk::Device device) {
    if (Vulkan::Dlss* dlss = Vulkan::Dlss::Get()) {
        IdleDevice(device);
        dlss->FgRelease();
    }
}

bool FgCreate(vk::Device device, vk::CommandBuffer cmd, u32 width, u32 height, vk::Format format) {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    if (dlss == nullptr) {
        return false;
    }
    IdleDevice(device);
    dlss->FgRelease();
    return dlss->FgCreate(cmd, width, height, format);
}

bool FgEvaluate(vk::CommandBuffer cmd, const Image& backbuffer, const Image& depth, const Image& motion, const Image& output, bool reset, bool hdr) {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    return dlss != nullptr && dlss->FgEvaluate(cmd, {.backbuffer = Res(backbuffer), .depth = Res(depth), .motion = Res(motion), .output = Res(output), .reset = reset, .hdr = hdr});
}

void AppendInstanceExtensions(std::vector<const char*>& enabled) {
    if (Wanted()) {
        Vulkan::Dlss::Get()->AppendInstanceExtensions(enabled);
    }
}

void AppendDeviceExtensions(vk::Instance instance, vk::PhysicalDevice physical, std::vector<const char*>& enabled) {
    if (Wanted()) {
        Vulkan::Dlss::Get()->AppendDeviceExtensions(instance, physical, enabled);
    }
}

void Initialize(vk::Instance instance, vk::PhysicalDevice physical, vk::Device device) {
    if (Wanted()) {
        Vulkan::Dlss::Get()->Initialize(instance, physical, device);
    }
}

bool Run(vk::Device device, vk::CommandBuffer cmd, const Image& color, const Image& depth, const Image& motion, const Image& output, float jitter_x, float jitter_y,
         bool reset, float frame_ms, float sharpness, bool hdr) {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    if (dlss == nullptr) {
        return false;
    }
    // their RecordMl: the quality for the size ratio, the player's preset (0: the driver's default), auto exposure on
    const Vulkan::Dlss::FeatureDesc desc{color.width, color.height, output.width, output.height,
                                         Vulkan::Dlss::QualityForScale(static_cast<float>(output.width) / static_cast<float>(color.width)), hdr,
                                         static_cast<u32>(std::clamp(TlgSettings::Get().dlss_preset.load(), 0, 15)), true};
    if (!dlss->HasFeature(desc)) {
        IdleDevice(device); // the previous feature may still be in use by submitted work
        dlss->ReleaseFeature();
        if (!dlss->CreateFeature(cmd, desc)) {
            LOG_ERROR(Render_Vulkan, "vkb aa: DLSS feature creation failed");
            return false;
        }
        LOG_INFO(Render_Vulkan, "vkb aa: {} {}x{} -> {}x{} on the game's motion vectors (preset {})", output.width == color.width ? "DLAA" : "DLSS upscale",
                 color.width, color.height, output.width, output.height, desc.preset);
        reset = true;
    }
    return dlss->Evaluate(cmd, {.color = Res(color), .depth = Res(depth), .motion = Res(motion), .output = Res(output), .jitter_x = jitter_x, .jitter_y = jitter_y,
                                .reset = reset, .frame_ms = frame_ms, .sharpness = sharpness});
}

} // namespace Core::Vkb::DlssGlue
