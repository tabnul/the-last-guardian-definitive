// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/native_vkb_dlss_glue.h"

#include <algorithm>

#include "platform/settings/tlg_settings.h"

#include <mutex>
#include <cstddef>

#include "arico/diag/switch_reader.h"
#include "base/log.h"
#include "arico/output/video_core/renderer_vulkan/vk_dlss.h"
#include "arico/vk/vk_queue_lock.h"
#include "../../gpu/dlss_bridge/tlg_dlss_bridge.h"

// F2b G2: our camera goes to the bridge as it is
static_assert(sizeof(Core::Vkb::FgCamera::Camera) == sizeof(TlgDlssFgCamera));
static_assert(offsetof(Core::Vkb::FgCamera::Camera, clip_to_prev_clip) == offsetof(TlgDlssFgCamera, clip_to_prev_clip));
static_assert(offsetof(Core::Vkb::FgCamera::Camera, position) == offsetof(TlgDlssFgCamera, position));
static_assert(offsetof(Core::Vkb::FgCamera::Camera, forward) == offsetof(TlgDlssFgCamera, forward));
static_assert(offsetof(Core::Vkb::FgCamera::Camera, aspect) == offsetof(TlgDlssFgCamera, aspect));

namespace {
/// a device-wide wait: every queue must be left alone meanwhile (Vulkan), so the backend's recording and upload threads wait at the queue lock, as the
/// presenter's swapchain recreate does (a wait without it lost the device, owner play 2026-11-16)
void IdleDevice(vk::Device device) {
    std::scoped_lock queue_lock{Core::Vk::queue_mutex};
    (void)device.waitIdle();
}
} // namespace

namespace Core::Vkb::DlssGlue {
namespace {

Vulkan::Dlss::Resource Res(const Image& i) {
    return {.image = i.image, .view = i.view, .format = i.format, .aspect = i.aspect, .width = i.width, .height = i.height};
}

} // namespace

bool LiveFgSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_FG_LIVE", true);
    return on;
}

namespace {
/// F2b G5: the menu's Frame generation as the game runs it now (tlg.ini frame_generation, live): 0 at a 30 FPS game rate or while the end credits lock it
/// (TlgSettings::EffectiveFrameGeneration's rule; its DLSS check was made for the Classic Engine, the renderer up to v0.99.3, so DLSS is left to Dlss::FgAvailable here)
int MenuFg() {
    const auto& v = TlgSettings::Get();
    const int mode = v.frame_generation.load(std::memory_order_relaxed);
    const u32 lock = v.credits_fps_lock;
    if (mode == 0 || TlgSettings::FrameGenerationBlocked() || (lock != 0 && lock <= 30)) {
        return 0;
    }
    return mode;
}
/// TLG_VKB_FG (the launcher's start choice): dlss / fsr, the only source with TLG_VKB_FG_LIVE=0
int EnvFg() {
    static const int fg = [] {
        const std::string_view kind = Core::Diag::Text("TLG_VKB_FG", "");
        return kind == "dlss" ? 1 : kind == "fsr" ? 2 : 0;
    }();
    return fg;
}
} // namespace

bool FgWanted() {
    if (Vulkan::Dlss::Get() == nullptr) {
        return false;
    }
    return (LiveFgSwitch() ? MenuFg() : EnvFg()) == 1;
}

bool FsrFgWanted() {
    return (LiveFgSwitch() ? MenuFg() : EnvFg()) == 2;
}

bool FgSupported() {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    return dlss != nullptr && dlss->Available() && dlss->FgAvailable();
}

void FgRelease(vk::Device device) {
    if (Vulkan::Dlss* dlss = Vulkan::Dlss::Get()) {
        IdleDevice(device);
        dlss->FgRelease();
    }
}

bool AnyFgWanted() {
    return FgWanted() || FsrFgWanted();
}

bool LiveAaSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_AA_LIVE", true);
    return on;
}

bool Wanted() {
    // live AA switching (native_vkb_aa.cpp FollowMenu): DLAA can be picked in game whatever the start choice, so NGX is set up whenever the DLLs are
    // there, as the Classic Engine did. TLG_VKB_AA_LIVE=0: the old rule (only with TLG_VKB_AA=dlaa)
    static const bool wanted = [] {
        if (Vulkan::Dlss::Get() == nullptr) {
            return false;
        }
        return LiveAaSwitch() || LiveFgSwitch() || Core::Diag::Text("TLG_VKB_AA", "") == "dlaa" || EnvFg() == 1;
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
    return FgWanted() && dlss != nullptr && dlss->FgAvailable();
}

bool FgCreate(vk::Device device, vk::CommandBuffer cmd, u32 width, u32 height, vk::Format format, u32 render_width, u32 render_height) {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    if (dlss == nullptr) {
        return false;
    }
    IdleDevice(device);
    dlss->FgRelease();
    return dlss->FgCreate(cmd, width, height, format, render_width, render_height);
}

bool FgEvaluate(vk::CommandBuffer cmd, const Output::Frame& in) {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    if (dlss == nullptr) {
        return false;
    }
    Vulkan::Dlss::FgFrame frame{.backbuffer = Res(in.color), .depth = Res(in.depth), .motion = Res(in.motion), .output = Res(in.output), .reset = in.reset, .hdr = in.hdr};
    if (in.no_interface.image) {
        frame.hudless = Res(in.no_interface);
    }
    if (const FgCamera::Frame* camera = in.camera.get(); camera != nullptr) {
        frame.camera = reinterpret_cast<const TlgDlssFgCamera*>(&camera->camera); // same layout (checked above)
        frame.depth_inverted = camera->depth_inverted;
    }
    return dlss->FgEvaluate(cmd, frame);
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

// Ray Reconstruction could not be made on this card: plain DLSS for the rest of the run
static bool reconstruct_failed = false;

bool ReconstructAvailable() {
    const Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    return dlss != nullptr && !reconstruct_failed && dlss->ReconstructAvailable();
}

bool Run(vk::Device device, vk::CommandBuffer cmd, const Output::Frame& frame) {
    Vulkan::Dlss* dlss = Vulkan::Dlss::Get();
    if (dlss == nullptr) {
        return false;
    }
    const Image &color = frame.color, &output = frame.output;
    bool reset = frame.reset;
    // as the Classic Engine's RecordMl: the quality for the size ratio, auto exposure on. The player's preset (0: the driver's default) only when upscaling: DLAA keeps the
    // driver's default it always had here (the AA rows are a later step; a preset change there is its own decision)
    const bool upscale = output.width != color.width || output.height != color.height;
    // DLSS's HDR flag says the colour is in linear light, which the upscale's finished 8-bit frame is too (read as sRGB). Without the flag DLSS takes it as gamma
    // encoded, and the boy left a black trail in dark fog (issue 195, s10_Pit)
    Vulkan::Dlss::FeatureDesc desc{color.width, color.height, output.width, output.height,
                                         Vulkan::Dlss::QualityForScale(static_cast<float>(output.width) / static_cast<float>(color.width)), frame.color_linear,
                                         upscale ? static_cast<u32>(std::clamp(TlgSettings::Get().dlss_preset.load(), 0, 15)) : 0u, true,
                                         frame.albedo.image && ReconstructAvailable()};
    if (!dlss->HasFeature(desc)) {
        IdleDevice(device); // the previous feature may still be in use by submitted work
        dlss->ReleaseFeature();
        bool made = dlss->CreateFeature(cmd, desc);
        if (!made && desc.reconstruct) {
            LOG_WARNING(Render_Vulkan, "vkb aa: DLSS Ray Reconstruction could not be made, plain DLSS instead");
            reconstruct_failed = true;
            desc.reconstruct = false;
            made = dlss->CreateFeature(cmd, desc);
        }
        if (!made) {
            LOG_ERROR(Render_Vulkan, "vkb aa: DLSS feature creation failed");
            return false;
        }
        LOG_INFO(Render_Vulkan, "vkb aa: {} {}x{} -> {}x{} on the game's motion vectors (preset {}, HDR flag {})", desc.reconstruct ? "DLSS Ray Reconstruction" : output.width == color.width ? "DLAA" : "DLSS upscale",
                 color.width, color.height, output.width, output.height, desc.preset, desc.hdr ? "on" : "off");
        reset = true;
    }
    return dlss->Evaluate(cmd, {.color = Res(color), .depth = Res(frame.depth), .motion = Res(frame.motion), .output = Res(output), .jitter_x = frame.jitter[0],
                                .jitter_y = frame.jitter[1], .reset = reset, .frame_ms = frame.frame_ms, .sharpness = frame.sharpness, .albedo = Res(frame.albedo), .shine = Res(frame.shine), .normal = Res(frame.normal)});
}

} // namespace Core::Vkb::DlssGlue
