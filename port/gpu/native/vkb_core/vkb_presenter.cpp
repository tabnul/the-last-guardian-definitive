// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project, tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// The engine-to-Vulkan backend's presenter (merge note 5). From the old port's vk_presenter.cpp: its backend path (PrepareFrame with the display image of
// Core::Vkb::DisplayImageAt, note 42 sRGB view, note 69 own frame scheduler), the blank and last frames, the frame pool and Present; without the old renderer.

#include "native/native_vkb_dlss_glue.h"
#include "native/trims.h"
#include "native/native_vkb_aa.h"
#include "native/vkb_core/vkb_presenter.h"
#include <array>

#include <cmath>
#include <cstdio>
#include <thread>
#include <algorithm>
#include <limits>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "native/native_capture.h"
#include "native/native_debug_server.h"
#include "native/native_frame_gate.h"
#include "native/native_hooks.h"
#include "native/native_prof.h"
#include "native/native_test_delay.h"
#include "native/native_vkb_stream.h"
#include "native/native_timeline.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_postfx.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_platform.h"
#include "native/vkb_core/vkb_device.h"
#include "native/vkb_core/vkb_precise_wait.h"
#include "native/vkb_core/vkb_reflex.h"
#include "sdl_window.h"
#include "tlg_overlay.h"
#include "tlg_graphics.h" // CasFromSharpness: the Sharpening slider to CAS strength, one rule for both renderers
#include "tlg_settings.h"
#ifdef MemoryBarrier
#undef MemoryBarrier // winnt.h macro (through fmt), clashes with vk::MemoryBarrier
#endif

namespace VkbVulkan {

std::unique_ptr<Presenter> g_presenter;

namespace {

constexpr vk::ImageSubresourceRange ColorRange{
    .aspectMask = vk::ImageAspectFlagBits::eColor,
    .baseMipLevel = 0,
    .levelCount = 1,
    .baseArrayLayer = 0,
    .layerCount = VK_REMAINING_ARRAY_LAYERS,
};

vk::ImageBlit BlitFit(s32 frame_width, s32 frame_height, s32 swapchain_width, s32 swapchain_height) {
    const float frame_aspect = static_cast<float>(frame_width) / frame_height;
    const float swapchain_aspect = static_cast<float>(swapchain_width) / swapchain_height;
    s32 dst_width = swapchain_width;
    s32 dst_height = swapchain_height;
    if (frame_aspect > swapchain_aspect) {
        dst_height = static_cast<s32>(swapchain_width / frame_aspect);
    } else {
        dst_width = static_cast<s32>(swapchain_height * frame_aspect);
    }
    const s32 x = (swapchain_width - dst_width) / 2;
    const s32 y = (swapchain_height - dst_height) / 2;
    const vk::ImageSubresourceLayers layers{.aspectMask = vk::ImageAspectFlagBits::eColor, .mipLevel = 0, .baseArrayLayer = 0, .layerCount = 1};
    return vk::ImageBlit{
        .srcSubresource = layers,
        .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{frame_width, frame_height, 1}},
        .dstSubresource = layers,
        .dstOffsets = std::array{vk::Offset3D{x, y, 0}, vk::Offset3D{x + dst_width, y + dst_height, 1}},
    };
}

void WaitFence(vk::Device device, vk::Fence fence) {
    while (true) {
        const vk::Result result = device.waitForFences(fence, false, std::numeric_limits<u64>::max());
        if (result == vk::Result::eSuccess) {
            return;
        }
        ASSERT_MSG(result != vk::Result::eErrorDeviceLost, "Device lost during waiting for a frame");
    }
}

/// Box test TLG_VKB_HDR_TEST=1 (default off; read once): HDR10 is offered to the game although the screen has no HDR10 format, so a machine without an HDR
/// screen runs the game's HDR output, the 10-bit frames, the post process pass's HDR mode and the HDR photo. The swapchain stays SDR: the screen shows the
/// PQ signal pale; the captures translate it as with a real HDR screen. Off unless tlg.ini hdr10=1 (TLG_HDR=1).
bool HdrTest() {
    static const bool on = EmulatorSettingsImpl::Flag("TLG_VKB_HDR_TEST", false) && EmulatorSettings.IsHdrAllowed();
    return on;
}

constexpr vk::Format HdrFrameFormat = vk::Format::eA2B10G10R10UnormPack32;

} // namespace

bool Presenter::IsHDRSupported() const {
    return hdr_formats_ok && (swapchain.HasHDR() || HdrTest());
}

void Presenter::SetHDR(bool enable) {
    if (!IsHDRSupported() || enable == hdr_output.load(std::memory_order_relaxed)) {
        return;
    }
    const bool screen = swapchain.HasHDR();
    if (screen) {
        // the swapchain change waits for the device to go idle (as a recreate in Present): every queue is left alone meanwhile. No overlay draw is in flight
        // after the wait, so its pipeline is made again for the new format here.
        std::scoped_lock queue_lock{Scheduler::submit_mutex};
        swapchain.SetHDR(enable);
        TlgOverlay::SetColorFormat(swapchain.ImageFormat());
    }
    hdr_output.store(enable, std::memory_order_relaxed);
    // printed (not an info line): the owner's log shows it without TLG_GPU_LOG=info, as their presenter's "Swapchain:" lines
    std::printf("vkb presenter: HDR10 output %s, frames %s%s\n", enable ? "on" : "off", vk::to_string(FrameFormat(enable)).c_str(),
                screen ? "" : " (box test TLG_VKB_HDR_TEST=1: the screen stays SDR)");
    std::fflush(stdout);
}

vk::Format Presenter::FrameFormat(bool hdr) const {
    return hdr ? HdrFrameFormat : swapchain.GetSurfaceFormat().format;
}

Presenter::Presenter(Frontend::WindowSDL& window_)
    : window{window_}, instance{window, EmulatorSettings.GetGpuId(), EmulatorSettings.IsVkValidationEnabled(), EmulatorSettings.IsVkCrashDiagnosticEnabled()},
      frame_scheduler{instance}, present_scheduler{instance}, swapchain{instance, window} {
    const u32 num_images = swapchain.GetImageCount();
    const vk::Device device = instance.GetDevice();
    present_frames.resize(num_images);
    for (u32 i = 0; i < num_images; i++) {
        Frame& frame = present_frames[i];
        frame.id = static_cast<u8>(i);
        frame.present_done = Check<"create present done fence">(device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled}));
        free_queue.push(&frame);
    }
    pp_pass.Create(device, swapchain.GetSurfaceFormat().format);
    smaa_pass.Bind(device, instance.GetAllocator()); // made on first use
    cas_pass.Bind(device, instance.GetAllocator());  // made on first use
    pp_pass_hdr.Create(device, HdrFrameFormat); // always: the screen's HDR support is asked again at every swapchain rebuild (another monitor)
    // the engine's HDR display buffer is an A2R10G10B10 image (native_vkb_objects.cpp ColorFormat 101: sampled by the post process pass, copied like every image),
    // drawn through an A2B10G10R10 view (blended: the interface); the HDR frames are A2B10G10R10 too (drawn, sampled, copied to the swapchain). Asked once; without
    // it HDR10 is not offered to the game (it stays SDR) and the log says why
    using Feature = vk::FormatFeatureFlagBits2;
    const bool display_ok = instance.IsFormatSupported(vk::Format::eA2R10G10B10UnormPack32, Feature::eSampledImage | Feature::eTransferSrc | Feature::eTransferDst);
    const bool drawn_ok = instance.IsFormatSupported(HdrFrameFormat, Feature::eColorAttachment | Feature::eColorAttachmentBlend | Feature::eSampledImage |
                                                                         Feature::eTransferSrc | Feature::eTransferDst | Feature::eBlitSrc);
    hdr_formats_ok = display_ok && drawn_ok;
    if (!hdr_formats_ok && (swapchain.HasHDR() || HdrTest())) {
        LOG_ERROR(Render_Vulkan, "Engine-to-Vulkan backend: HDR10 output not offered: the driver lacks {}{}", display_ok ? "" : "sampling / copies of A2R10G10B10 (the game's HDR display buffer) ",
                  drawn_ok ? "" : "drawing / blending / sampling / copies of A2B10G10R10 (its drawing view and the HDR frames)");
    }
    if (IsHDRSupported()) {
        LOG_INFO(Render_Vulkan, "Engine-to-Vulkan backend: HDR10 output can be offered to the game{}",
                 swapchain.HasHDR() ? "" : " (box test TLG_VKB_HDR_TEST=1, the screen has no HDR10 format)");
    }
    // the overlay's own font atlas uploads go to the graphics queue under our queue lock (not their renderer's)
    TlgOverlay::SetQueueMutex(&Scheduler::submit_mutex);
    TlgOverlay::Init(TlgOverlay::Device{.api_version = instance.ApiVersion(),
                                        .instance = instance.GetInstance(),
                                        .physical_device = instance.GetPhysicalDevice(),
                                        .device = device,
                                        .queue_family = instance.GetGraphicsQueueFamilyIndex(),
                                        .queue = instance.GetGraphicsQueue()},
                     swapchain.GetSurfaceFormat().format, num_images);
    // the performance overlay's GPU name and video memory (their renderer hands its Vulkan::Instance instead)
    TlgOverlay::SetStatsDevice(TlgPerfStats::Device{
        .name = std::string(instance.GetModelName()),
        .can_report_memory = [this] { return instance.CanReportMemoryUsage(); },
        .memory_used = [this] { return uint64_t(instance.GetDeviceMemoryUsage()); },
        .memory_budget = [this] { return uint64_t(instance.GetDeviceMemoryBudgetNow()); },
    });
    // tlg (issue #149): the "RAM stats" line every 5 s and the RAM jump / low watcher, as with the normal
    // renderer (which starts them from its buffer cache and videoout, both never created here)
    TlgPerfStats::StartRamWatch(true);
    // The backend's objects, pipelines and streams reach this device from here on (they wait for it: Core::Vkb::Device::Ready)
    Core::Vkb::Device::Init(instance, frame_scheduler);
    LOG_INFO(Render_Vulkan, "Engine-to-Vulkan backend: presenter ready ({} swapchain images)", num_images);
}

Presenter::~Presenter() {
    frame_scheduler.Finish();
    present_scheduler.Finish();
    const vk::Device device = instance.GetDevice();
    for (auto& frame : present_frames) {
        if (frame.image) {
            vmaDestroyImage(instance.GetAllocator(), frame.image, frame.allocation);
            device.destroyImageView(frame.image_view);
        }
        device.destroyFence(frame.present_done);
    }
}

bool Presenter::MustKeepDrawing() {
    // only while the menu or a dialog takes input (it must answer while the game sends no frames). Not for the FPS overlay: the present
    // thread then repeated the last frame on every vblank without a new one, and the overlay counted those repeats as frames.
    return TlgOverlay::CapturesInput();
}

void Presenter::RecreateFrame(Frame* frame, u32 width, u32 height, bool hdr) {
    const vk::Device device = instance.GetDevice();
    if (frame->fg_image) { // F2: made again at the new size on its next use
        device.destroyImageView(frame->fg_view);
        vmaDestroyImage(instance.GetAllocator(), frame->fg_image, frame->fg_allocation);
        frame->fg_image = vk::Image{}, frame->fg_view = vk::ImageView{}, frame->fg_allocation = nullptr;
    }
    if (frame->fg_hudless) { // F2b: likewise
        device.destroyImageView(frame->fg_hudless_view);
        vmaDestroyImage(instance.GetAllocator(), frame->fg_hudless, frame->fg_hudless_allocation);
        frame->fg_hudless = vk::Image{}, frame->fg_hudless_view = vk::ImageView{}, frame->fg_hudless_allocation = nullptr;
    }
    frame->fg_ready = false;
    if (frame->image_view) {
        device.destroyImageView(frame->image_view);
    }
    if (frame->image) {
        vmaDestroyImage(instance.GetAllocator(), frame->image, frame->allocation);
    }
    const vk::Format format = FrameFormat(hdr);
    const vk::ImageCreateInfo image_info = {
        .flags = vk::ImageCreateFlagBits::eMutableFormat,
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {width, height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc |
                 vk::ImageUsageFlagBits::eSampled,
    };
    const VmaAllocationCreateInfo alloc_info = {
        .flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };
    VkImage unsafe_image{};
    const VkImageCreateInfo unsafe_image_info = static_cast<VkImageCreateInfo>(image_info);
    const VkResult result = vmaCreateImage(instance.GetAllocator(), &unsafe_image_info, &alloc_info, &unsafe_image, &frame->allocation, nullptr);
    ASSERT_MSG(result == VK_SUCCESS, "vkb presenter: frame image allocation failed: {}", vk::to_string(vk::Result{result}));
    frame->image = vk::Image{unsafe_image};
    SetObjectName(device, frame->image, "VKB frame image #{}", frame->id);
    frame->image_view = Check<"create frame image view">(device.createImageView({
        .image = frame->image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    frame->width = width;
    frame->height = height;
    frame->format = format;
    frame->is_hdr = hdr;
}

Frame* Presenter::GetRenderFrame() {
    Frame* frame;
    {
        TLG_PROF("present.wait_free_frame");
        std::unique_lock lock{free_mutex};
        free_cv.wait(lock, [this] { return !free_queue.empty(); });
        frame = free_queue.front();
        free_queue.pop();
    }
    {
        TLG_PROF("present.wait_present_done");
        WaitFence(instance.GetDevice(), frame->present_done);
    }
    const bool hdr = hdr_output.load(std::memory_order_relaxed);
    if (frame->width != u32(expected_frame_width) || frame->height != u32(expected_frame_height) || frame->is_hdr != hdr || frame->format != FrameFormat(hdr)) {
        TLG_PROF("present.recreate_frame");
        // the frame's last use (a present, or a reading of it as the last frame) is done: its fence was waited above, the last frame reads only on the present thread
        RecreateFrame(frame, expected_frame_width, expected_frame_height, hdr);
    }
    return frame;
}

void Presenter::SetExpectedGameSize(s32 width, s32 height) {
    if (width <= 0 || height <= 0) {
        return; // no surface (minimized window): keep the last frame size
    }
    const float ratio = static_cast<float>(width) / static_cast<float>(height);
    expected_frame_height = height;
    expected_frame_width = width;
    if (ratio > expected_ratio) {
        expected_frame_width = static_cast<s32>(height * expected_ratio);
    } else {
        expected_frame_height = static_cast<s32>(width / expected_ratio);
    }
}

Frame* Presenter::PrepareFrame(const Libraries::VkbVideoOut::BufferAttributeGroup& attribute, VAddr cpu_address) {
    TLG_PROF_LEVEL("present.prepare_frame", 1);
    std::scoped_lock frame_lock{frame_mutex};
    // V4c: the display buffer is our image of the engine's swap chain texture; the guest memory is not read
    Core::Vkb::DisplayImage display{};
    if (!Core::Vkb::DisplayImageAt(cpu_address, display)) {
        // nothing drawn into it yet (start-up): a black frame
        return ClearFrame(frame_scheduler);
    }
    Frame* frame = GetRenderFrame();
    frame->present_id = Reflex::Flip(); // F2b G4b: the flip ends the frame's render submission; the id its present carries (0: none)
    const vk::CommandBuffer cmdbuf = frame_scheduler.CommandBuffer();
    const vk::ImageMemoryBarrier2 pre_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = ColorRange,
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &pre_barrier});

    // note 42: an sRGB video out buffer is read through the sRGB twin of our image's format (the engine's last pass writes gamma-encoded values into its unorm
    // swap chain texture; a unorm view handed them on as linear: too bright, blacks lifted)
    const auto pixel_format = attribute.attrib.pixel_format;
    vk::Format view_format = display.format;
    const bool srgb_out = pixel_format == Libraries::VkbVideoOut::PixelFormat::A8B8G8R8Srgb || pixel_format == Libraries::VkbVideoOut::PixelFormat::A8R8G8B8Srgb;
    if (srgb_out && display.mutable_format) {
        if (view_format == vk::Format::eR8G8B8A8Unorm) {
            view_format = vk::Format::eR8G8B8A8Srgb;
        } else if (view_format == vk::Format::eB8G8R8A8Unorm) {
            view_format = vk::Format::eB8G8R8A8Srgb;
        }
    }
    const vk::Device device = instance.GetDevice();
    const vk::ImageView image_view = Check(device.createImageView({
        .image = display.image,
        .viewType = vk::ImageViewType::e2D,
        .format = view_format,
        .components = {vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eOne},
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    }));
    const vk::Extent2D image_size{display.width, display.height};
    const vk::ImageMemoryBarrier2 to_read{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
        .oldLayout = vk::ImageLayout::eGeneral,
        .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .image = display.image,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_read});
    expected_ratio = static_cast<float>(image_size.width) / static_cast<float>(image_size.height);

    // Vulkan has no sRGB variant of the 10-bit format, so an A2R10G10B10Srgb buffer is decoded in the pass
    pp_settings.srgb_input = pixel_format == Libraries::VkbVideoOut::PixelFormat::A2R10G10B10Srgb;
    // HDR: the pass hands the game's PQ signal on unchanged (no gamma, no colour adjustments), into the 10-bit frame
    pp_settings.hdr = frame->is_hdr ? 1u : 0u;
    if (frame->is_hdr && !display_hdr_seen) {
        display_hdr_seen = true;
        std::printf("vkb presenter: first HDR frame: display buffer %s in a %s image, frame %s\n",
                    std::string(Libraries::VkbVideoOut::GetPixelFormatString(pixel_format)).c_str(), vk::to_string(display.format).c_str(),
                    vk::to_string(frame->format).c_str());
        std::fflush(stdout);
    }
    // the menu's colour adjustments (SDR only, as their presenter), in the post process pass
    {
        TlgSettings::ReloadIfRequested(); // the in-game menu and the launcher change tlg.ini live
        const auto& graphics = TlgSettings::Get();
        pp_settings.color_adjust = graphics.color_adjust && !frame->is_hdr ? 1u : 0u;
        pp_settings.brightness = graphics.brightness;
        pp_settings.contrast = graphics.contrast;
        pp_settings.saturation = graphics.saturation;
        pp_settings.user_gamma = graphics.color_gamma;
    }
    // the menu's SMAA 1x on the game's picture (its interface included: the game draws it into the same image), at the game's size, before the post process
    // pass scales it into the frame: where the normal renderer's presenter runs it, with its shaders. TLG_VKB_SMAA=0: off (counted, one line)
    vk::ImageView pp_input = image_view;
    if (TlgSettings::Get().smaa) {
        const bool ran = Core::Vkb::PostFx::SmaaSwitch();
        if (ran) {
            pp_input = smaa_pass.Render(cmdbuf, frame_scheduler, image_view, image_size, !pp_settings.srgb_input);
        }
        Core::Vkb::PostFx::CountSmaa(ran, image_size.width, image_size.height);
    }
    // the menu's Sharpening, as the normal renderer's presenter (one sharpener per frame): the AA step's RCAS when the AA ran on this frame (it marks
    // TlgSettings::MarkAaSharpened), else CAS here on the final picture after SMAA, strength = the setting up to 100%. TLG_VKB_CAS=0: no CAS (counted, one line)
    {
        namespace P = Core::Vkb::PostFx;
        const auto& graphics = TlgSettings::Get();
        const bool aa_sharpened = graphics.sharpen && TlgSettings::AaSharpenedRecently();
        const bool wanted = graphics.sharpen && !aa_sharpened;
        const bool ran = wanted && P::CasSwitch();
        const int pct = int(std::lround(graphics.sharpness.load() * 100.0f));
        if (ran) {
            pp_input = cas_pass.Render(cmdbuf, frame_scheduler, pp_input, image_size, TlgGraphics::CasFromSharpness(graphics.sharpness));
        }
        TlgSettings::Get().rcas_applied = ran;
        const P::Sharpening how = ran ? P::Sharpening::Cas : wanted ? P::Sharpening::CasSwitchedOff : aa_sharpened ? P::Sharpening::InAaStep : P::Sharpening::Off;
        P::CountSharpening(how, std::min(pct, 100), image_size.width, image_size.height);
        // one line whenever the sharpener or its strength changes, the normal renderer's line (a state note, not a fault)
        static int last_state = -1;
        static const char* last_name = nullptr; // the AA step's sharpener (a string literal), so a live AA change prints too
        const int state = int(how) * 1000 + (how == P::Sharpening::Off ? 0 : pct);
        const char* name = how == P::Sharpening::InAaStep ? TlgSettings::AaSharpenerName() : nullptr;
        if (state != last_state || name != last_name) {
            last_state = state;
            last_name = name;
            char text[128];
            if (how == P::Sharpening::Off) {
                std::snprintf(text, sizeof(text), "off");
            } else if (how == P::Sharpening::InAaStep) {
                std::snprintf(text, sizeof(text), "%s in the AA step, %d%%, no CAS", name, pct);
            } else if (how == P::Sharpening::CasSwitchedOff) {
                std::snprintf(text, sizeof(text), "none (CAS off by TLG_VKB_CAS=0), %d%%", pct);
            } else {
                std::snprintf(text, sizeof(text), "CAS on the final picture, %d%% (CAS %d%%)", pct, std::min(pct, 100));
            }
            std::printf("Sharpening: %s\n", text);
            std::fflush(stdout);
        }
        // The picture's settings, one line whenever they change: the Classic Engine's Upscaler / Output resolution / Frame generation lines in one
        // (log parity for players' reports, owner 2026-12-25)
        const auto& st = TlgSettings::Get();
        int render_w = 0, render_h = 0;
        TlgSettings::StartupRenderSize(render_w, render_h);
        const int upscaler = st.upscaler.load(), preset = st.preset.load(), fg = TlgSettings::EffectiveFrameGeneration();
        const bool no_aa = TlgSettings::NoAaChosen();
        static std::array<int, 7> last_picture{-1, -1, -1, -1, -1, -1, -1};
        const std::array<int, 7> picture{upscaler, preset, fg, int(no_aa), int(image_size.width), int(image_size.height), render_w * 65536 + render_h};
        if (picture != last_picture) {
            last_picture = picture;
            static constexpr const char* fg_names[] = {"off", "DLSS", "FSR 3.1"};
            std::printf("Picture: %ux%u on screen, rendered at %dx%d; anti-aliasing %s%s%s; frame generation %s; new engine\n", image_size.width, image_size.height,
                        render_w, render_h, no_aa ? "off" : TlgSettings::UpscalerName(upscaler), no_aa ? "" : " ", no_aa ? "" : TlgSettings::PresetName(preset),
                        fg >= 0 && fg < 3 ? fg_names[fg] : "?");
            std::fflush(stdout);
        }
    }
    (frame->is_hdr ? pp_pass_hdr : pp_pass).Render(cmdbuf, pp_input, image_size, *frame, pp_settings);

    // our image goes back to the general layout (the backend keeps every image there)
    const vk::ImageMemoryBarrier2 back{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eShaderRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = display.image,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &back});
    vk::ImageView hudless_view{};
    RecordFrameGeneration(frame, cmdbuf, display.image, srgb_out && display.mutable_format, hudless_view); // F2

    frame->ready_semaphore = frame_scheduler.GetMasterSemaphore()->Handle();
    frame->ready_tick = frame_scheduler.CurrentTick();
    {
        TLG_PROF("present.flush");
        frame_scheduler.Flush();
    }
    // the view lives until the GPU has read it: kept with its tick, destroyed by a later frame
    {
        static std::deque<std::pair<u64, vk::ImageView>> retired;
        retired.emplace_back(frame->ready_tick, image_view);
        if (hudless_view) {
            retired.emplace_back(frame->ready_tick, hudless_view);
        }
        while (!retired.empty() && frame_scheduler.IsFree(retired.front().first)) {
            device.destroyImageView(retired.front().second);
            retired.pop_front();
        }
    }

    // TLG_FRAMES_AHEAD / frames in flight (native/native_frame_gate.h): the flipping thread runs at most that many frames ahead of the GPU
    const u32 frames_ahead = Core::FrameGate::PresenterAhead(u32(std::max(0, TlgSettings::Get().frames_queued.load())));
    if (Core::FrameGate::PresenterWaitsOwnFrame()) {
        recent_frame_ticks.clear();
        TLG_PROF("present.wait_own_frame (TLG_FRAMES_IN_FLIGHT=0)");
        frame_scheduler.Wait(frame->ready_tick);
    } else if (!frames_ahead) {
        recent_frame_ticks.clear();
    } else {
        recent_frame_ticks.push_back(frame->ready_tick);
        while (recent_frame_ticks.size() > frames_ahead) {
            const u64 tick = recent_frame_ticks.front();
            recent_frame_ticks.pop_front();
            if (recent_frame_ticks.size() == frames_ahead) {
                TLG_PROF("present.wait_frames_ahead");
                frame_scheduler.Wait(tick);
            }
        }
    }
    return frame;
}

Frame* Presenter::ClearFrame(Scheduler& scheduler) {
    Frame* frame = GetRenderFrame();
    const vk::CommandBuffer cmdbuf = scheduler.CommandBuffer();
    const vk::ImageMemoryBarrier2 pre_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .image = frame->image,
        .subresourceRange = ColorRange,
    };
    const vk::ImageMemoryBarrier2 post_barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
        .srcAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
        .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .newLayout = vk::ImageLayout::eGeneral,
        .image = frame->image,
        .subresourceRange = ColorRange,
    };
    const vk::RenderingAttachmentInfo attachment{
        .imageView = frame->image_view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear,
        .storeOp = vk::AttachmentStoreOp::eStore,
        .clearValue = vk::ClearValue{vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}}},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &pre_barrier});
    cmdbuf.beginRendering({.renderArea = {.extent = {frame->width, frame->height}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &attachment});
    cmdbuf.endRendering();
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &post_barrier});
    frame->ready_semaphore = scheduler.GetMasterSemaphore()->Handle();
    frame->ready_tick = scheduler.CurrentTick();
    scheduler.Flush();
    return frame;
}

Frame* Presenter::PrepareBlankFrame(bool present_thread) {
    if (present_thread) {
        return ClearFrame(present_scheduler);
    }
    std::scoped_lock frame_lock{frame_mutex};
    return ClearFrame(frame_scheduler);
}

Frame* Presenter::PrepareLastFrame() {
    // present thread only; the last frame is shown again (its picture is unchanged, General layout)
    if (last_submit_frame == nullptr) {
        return nullptr;
    }
    Frame* frame = last_submit_frame;
    WaitFence(instance.GetDevice(), frame->present_done);
    frame->ready_semaphore = present_scheduler.GetMasterSemaphore()->Handle();
    frame->ready_tick = present_scheduler.CurrentTick();
    present_scheduler.Flush();
    return frame;
}

void Presenter::Present(Frame* frame, bool is_reusing_frame, bool is_game_frame) {
    Core::FrameTimeline::Mark(Core::FrameTimeline::PresentStart, is_reusing_frame ? 1 : 0);
    if (!is_reusing_frame) {
        // the frame counter of the debug server (fps, frame time) and the frame tick of the guest hooks
        Core::DebugServer::NotePresent();
        Core::GuestHooks::OnFrame();
    }
    const auto free_frame = [&] {
        if (!is_reusing_frame) {
            last_submit_frame = frame;
            std::scoped_lock lock{free_mutex};
            free_queue.push(frame);
            free_cv.notify_one();
        }
    };
    // a minimized window has no pixels on Windows (0x0): keep the swapchain, skip presenting until it is restored
    if (window.GetWidth() == 0 || window.GetHeight() == 0) {
        free_frame();
        return;
    }
    // a VSync change and a swapchain recreate wait for the device to go idle (vkDeviceWaitIdle): every queue must be left alone meanwhile, so the
    // backend's recording and upload threads wait at the queue lock
    {
        std::scoped_lock queue_lock{Scheduler::submit_mutex};
        swapchain.UpdateVsync();
        if (u32(window.GetWidth()) != swapchain.GetWidth() || u32(window.GetHeight()) != swapchain.GetHeight()) {
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
    }
    // F2: the generated image now, the real frame half a game frame later. F2b G4 (NVIDIA's DLSS-FG guide: the generated frame right after its evaluation,
    // the real one at equal spacing, off the render thread: this is the VideoOut present thread): the half frame counts from the flip, not from the end of
    // the generated present (a present that waited for its swapchain image pushed the real frame late), and the wait sleeps on a timer instead of holding a core
    const auto flip_time = std::chrono::steady_clock::now();
    if (frame->fg_ready && !is_reusing_frame) {
        const float gap_ms = std::chrono::duration<float, std::milli>(flip_time - fg_last_flip).count();
        if (gap_ms > 0.0f && gap_ms < 100.0f) {
            fg_interval_ms += (gap_ms - fg_interval_ms) * 0.1f;
        }
        TlgOverlay::SetPresentingGenerated(true); // the overlay counts it as a generated image
        const bool shown = PresentImage(frame, frame->fg_image, false, is_reusing_frame);
        TlgOverlay::SetPresentingGenerated(false);
        if (shown) {
            Core::Vkb::Aa::NoteFg(false, true, false);
            const auto target = flip_time + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<float, std::milli>(fg_interval_ms * 0.5f));
            WaitUntil(target);
            if (++fg_presented % 600 == 0) {
                LOG_INFO(Render_Vulkan, "vkb frame generation: {} generated, {:.1f} ms a game frame", fg_presented, fg_interval_ms);
            }
        }
    }
    if (!is_reusing_frame) {
        fg_last_flip = flip_time;
    }
    frame->fg_ready = false;
    if (!PresentImage(frame, frame->image, true, is_reusing_frame)) {
        free_frame();
        return;
    }
    Core::FrameTimeline::Mark(Core::FrameTimeline::PresentEnd, is_reusing_frame ? 1 : 0);
    TlgCapture::Poll(present_scheduler); // copies of earlier frames the GPU finished go to the writer
    free_frame();
    if (!is_reusing_frame && is_game_frame) {
        DebugState.IncFlipFrameNum();
    }
}

bool Presenter::PresentImage(Frame* frame, vk::Image source, bool real, bool is_reusing_frame) {
    const auto wait_acquire_slot = [&] {
        const u32 slot = swapchain.GetFrameIndex();
        if (slot < acquire_slot_ticks.size() && acquire_slot_ticks[slot] != 0) {
            present_scheduler.Wait(acquire_slot_ticks[slot]);
        }
    };
    wait_acquire_slot();
    if (!swapchain.AcquireNextImage()) {
        wait_acquire_slot();
        {
            std::scoped_lock queue_lock{Scheduler::submit_mutex};
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
        if (!swapchain.AcquireNextImage()) {
            LOG_WARNING(Render_Vulkan, "Skipping frame!");
            return false;
        }
    }
    // reset here, not in GetRenderFrame: a skipped frame would leave the fence unsignalled and the next GetRenderFrame waiting forever
    if (real) {
        const vk::Result reset_result = instance.GetDevice().resetFences(frame->present_done);
        ASSERT_MSG(reset_result == vk::Result::eSuccess, "Unexpected error resetting present done fence: {}", vk::to_string(reset_result));
    }

    const vk::Image swapchain_image = swapchain.Image();
    const vk::CommandBuffer cmdbuf = present_scheduler.CommandBuffer();
    const vk::Extent2D extent = swapchain.GetExtent();
    SetExpectedGameSize(s32(extent.width), s32(extent.height));
    const std::array pre_barriers{
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eNone,
            .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
            .oldLayout = vk::ImageLayout::eUndefined,
            .newLayout = vk::ImageLayout::eTransferDstOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain_image,
            .subresourceRange = ColorRange,
        },
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eTransferRead,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eTransferSrcOptimal,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = source,
            .subresourceRange = ColorRange,
        },
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion, {}, {}, pre_barriers);
    const vk::ImageBlit fit = BlitFit(frame->width, frame->height, extent.width, extent.height);
    // the bars beside the picture are black; a picture that covers the window needs no clear before it (issue 83)
    const bool covers = fit.dstOffsets[0].x <= 0 && fit.dstOffsets[0].y <= 0 && fit.dstOffsets[1].x >= s32(extent.width) && fit.dstOffsets[1].y >= s32(extent.height);
    if (!covers || !Core::Trims::On(Core::Trims::Clear)) {
        Core::Trims::clears.fetch_add(1, std::memory_order_relaxed);
        cmdbuf.clearColorImage(swapchain_image, vk::ImageLayout::eTransferDstOptimal, vk::ClearColorValue{std::array<float, 4>{0.0f, 0.0f, 0.0f, 1.0f}}, ColorRange);
        const vk::MemoryBarrier clear_done{.srcAccessMask = vk::AccessFlagBits::eTransferWrite, .dstAccessMask = vk::AccessFlagBits::eTransferWrite};
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlagBits::eByRegion, clear_done, {}, {});
    } else {
        Core::Trims::clears_left_out.fetch_add(1, std::memory_order_relaxed);
    }
    cmdbuf.blitImage(source, vk::ImageLayout::eTransferSrcOptimal, swapchain_image, vk::ImageLayout::eTransferDstOptimal, fit, vk::Filter::eLinear);
    // where the picture lands in the window (letterbox bars): the overlay lines its pieces up with the game's interface there (issue 346)
    TlgOverlay::SetPicture(fit.dstOffsets[0].x, fit.dstOffsets[0].y, u32(fit.dstOffsets[1].x - fit.dstOffsets[0].x),
                           u32(fit.dstOffsets[1].y - fit.dstOffsets[0].y));
    // F12 / Shift+F12, the glitch marker and the frame walk: a copy of the game frame, before the overlay (native/native_capture.h)
    if (real && !is_reusing_frame) {
        // photo mode's Cross and the menu's Print Screen ask the overlay for a picture; under ours it is our capture (user/screenshots)
        if (TlgOverlay::TakeScreenshotRequest()) {
            TlgCapture::RequestScreenshot();
        }
        TlgCapture::Record(instance, cmdbuf, frame->image, frame->width, frame->height, frame->format, frame->is_hdr, present_scheduler.CurrentTick());
    }
    // the overlay (menu, save dialogs, frame counter) over the frame, at the window's resolution
    const bool overlay = TlgOverlay::Visible();
    const std::array post_barriers{
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
            .dstAccessMask = overlay ? vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite : vk::AccessFlagBits::eNone,
            .oldLayout = vk::ImageLayout::eTransferDstOptimal,
            .newLayout = overlay ? vk::ImageLayout::eColorAttachmentOptimal : vk::ImageLayout::ePresentSrcKHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain_image,
            .subresourceRange = ColorRange,
        },
        vk::ImageMemoryBarrier{
            .srcAccessMask = vk::AccessFlagBits::eTransferRead,
            .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = source,
            .subresourceRange = ColorRange,
        },
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, vk::DependencyFlagBits::eByRegion, {}, {}, post_barriers);
    if (overlay) {
        TlgOverlay::Render(cmdbuf, swapchain.ImageView(), extent);
        const vk::ImageMemoryBarrier to_present{
            .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eNone,
            .oldLayout = vk::ImageLayout::eColorAttachmentOptimal,
            .newLayout = vk::ImageLayout::ePresentSrcKHR,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = swapchain_image,
            .subresourceRange = ColorRange,
        };
        cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eBottomOfPipe, vk::DependencyFlagBits::eByRegion, {}, {},
                               to_present);
    }

    {
        const u32 slot = swapchain.GetFrameIndex();
        if (slot >= acquire_slot_ticks.size()) {
            acquire_slot_ticks.resize(slot + 1, 0);
        }
        acquire_slot_ticks[slot] = present_scheduler.CurrentTick(); // the submit below waits on this slot's semaphore
    }
    Scheduler::SubmitInfo info{};
    info.AddWait(swapchain.GetImageAcquiredSemaphore());
    info.AddWait(frame->ready_semaphore, frame->ready_tick);
    info.AddSignal(swapchain.GetPresentReadySemaphore());
    if (real) {
        info.fence = frame->present_done;
    }
    Core::TestDelay::AtPresent(); // sensitivity test only (TLG_TEST_DELAY_PRESENT_US, off unless set)
    // F2b G4b: the game frame's Reflex id on its own present only (a generated or repeated image has none); an id goes out once
    const u64 present_id = real && !is_reusing_frame ? std::exchange(frame->present_id, 0) : 0;
    Reflex::PresentStart(present_id);
    present_scheduler.Flush(info);
    Core::Vkb::Stream::LetQuestionGo();
    {
        std::scoped_lock submit_lock{Scheduler::submit_mutex};
        const u64 call_from = Core::FrameTimeline::capture_active.load(std::memory_order_relaxed) ? Core::FrameTimeline::Now() : 0;
        if (!swapchain.Present(present_id) && window.GetWidth() != 0 && window.GetHeight() != 0) {
            swapchain.Recreate(window.GetWidth(), window.GetHeight());
        }
        if (call_from != 0) { // issue 371: how long the present call holds the queue lock the frame stream also needs (timeline capture only)
            const u64 now = Core::FrameTimeline::Now();
            Core::FrameTimeline::Record(Core::FrameTimeline::StageSpan, (static_cast<u64>(Core::FrameTimeline::StagePresentCall) << 56) | (now - call_from), now, 0);
        }
    }
    Reflex::PresentEnd(present_id);
    return true;
}

bool Presenter::RecordHudless(Frame* frame, vk::CommandBuffer cmdbuf, const Core::Vkb::Aa::FgInputs& inputs, bool srgb_view, vk::ImageView& input_view) {
    const vk::Device device = instance.GetDevice();
    const vk::Format format = swapchain.GetSurfaceFormat().format;
    if (!frame->fg_hudless) {
        const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                   .imageType = VK_IMAGE_TYPE_2D,
                                   .format = static_cast<VkFormat>(format),
                                   .extent = {frame->width, frame->height, 1},
                                   .mipLevels = 1,
                                   .arrayLayers = 1,
                                   .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .tiling = VK_IMAGE_TILING_OPTIMAL,
                                   .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, // FSR: copied
                                   .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                   .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        const VmaAllocationCreateInfo alloc{.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage image{};
        if (vmaCreateImage(instance.GetAllocator(), &ci, &alloc, &image, &frame->fg_hudless_allocation, nullptr) != VK_SUCCESS) {
            return false;
        }
        frame->fg_hudless = vk::Image{image};
        frame->fg_hudless_view = Check(device.createImageView({.image = frame->fg_hudless, .viewType = vk::ImageViewType::e2D, .format = format,
                                                               .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));
    }
    // read as PrepareFrame reads the display buffer: an 8-bit sRGB video out through the sRGB twin, alpha one
    vk::Format view_format = inputs.hudless_format;
    if (srgb_view && view_format == vk::Format::eR8G8B8A8Unorm) {
        view_format = vk::Format::eR8G8B8A8Srgb;
    } else if (srgb_view && view_format == vk::Format::eB8G8R8A8Unorm) {
        view_format = vk::Format::eB8G8R8A8Srgb;
    }
    input_view = Check(device.createImageView({.image = inputs.hudless, .viewType = vk::ImageViewType::e2D, .format = view_format,
                                               .components = {vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity, vk::ComponentSwizzle::eIdentity,
                                                              vk::ComponentSwizzle::eOne},
                                               .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const std::array before{
        vk::ImageMemoryBarrier2{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = all, .dstAccessMask = vk::AccessFlagBits2::eShaderRead,
                                .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal, .image = inputs.hudless,
                                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
        vk::ImageMemoryBarrier2{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryRead, .dstStageMask = vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                .dstAccessMask = vk::AccessFlagBits2::eColorAttachmentWrite, .oldLayout = vk::ImageLayout::eUndefined,
                                .newLayout = vk::ImageLayout::eColorAttachmentOptimal, .image = frame->fg_hudless, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
    };
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(before.size()), .pImageMemoryBarriers = before.data()});
    Frame target{};
    target.width = frame->width, target.height = frame->height;
    target.image = frame->fg_hudless, target.image_view = frame->fg_hudless_view;
    pp_pass.Render(cmdbuf, input_view, vk::Extent2D{inputs.hudless_width, inputs.hudless_height}, target, pp_settings); // leaves it in the general layout
    const vk::ImageMemoryBarrier2 after{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eShaderRead, .dstStageMask = all,
                                        .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                                        .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal, .newLayout = vk::ImageLayout::eGeneral, .image = inputs.hudless,
                                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmdbuf.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &after});
    return true;
}

void Presenter::RecordFrameGeneration(Frame* frame, vk::CommandBuffer cmdbuf, vk::Image display_image, bool srgb_view, vk::ImageView& hudless_view) {
    frame->fg_ready = false;
    // F2b G5: the menu switches frame generation live. Off (or FSR now): the DLSS-G feature is freed; a new choice gets a new try after a failure
    if (!Core::Vkb::DlssGlue::FgWanted() && fg_width != 0) {
        Core::Vkb::DlssGlue::FgRelease(instance.GetDevice());
        fg_width = fg_height = fg_render_width = fg_render_height = 0;
        fg_format = vk::Format{};
        LOG_INFO(Render_Vulkan, "vkb frame generation (DLSS): off, its feature freed");
    }
    const bool fsr = Core::Vkb::DlssGlue::FsrFgWanted();
    const int kind = fsr ? 2 : Core::Vkb::DlssGlue::FgWanted() ? 1 : 0;
    if (kind != fg_kind) {
        fg_kind = kind;
        // the overlay's "Frame gen" line names it: FSR here is the portable FSR 3.1.4 (FidelityFX SDK 1.1.4: frame interpolation 1.1.3, optical flow 1.1.2)
        TlgOverlay::SetFrameGenerationName(kind == 2 ? "FSR 3.1.4" : kind == 1 ? "DLSS" : "");
        fg_failed = false;
        fg_state = -1;
    }
    if (kind == 0 || fg_failed) {
        return;
    }
    if (fg_state < 0) {
        fg_state = fsr || Core::Vkb::DlssGlue::FgAvailable() ? 1 : 0; // FSR: the library is linked in, its context is made on first use
        LOG_INFO(Render_Vulkan, "vkb frame generation ({}): {}", fsr ? "FSR" : "DLSS", fg_state ? "available" : "not available");
    }
    Core::Vkb::Aa::FgInputs inputs{};
    if (!fg_state || !Core::Vkb::Aa::TakeFgInputs(inputs, display_image)) {
        return; // no new game frame since the last one (menus, loading), or no AA running (TLG_VKB_AA)
    }
    const vk::Device device = instance.GetDevice();
    const vk::Format format = frame->format;
    if (!frame->fg_image) {
        const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                   .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                                   .imageType = VK_IMAGE_TYPE_2D,
                                   .format = static_cast<VkFormat>(format),
                                   .extent = {frame->width, frame->height, 1},
                                   .mipLevels = 1,
                                   .arrayLayers = 1,
                                   .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .tiling = VK_IMAGE_TILING_OPTIMAL,
                                   .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                   .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                   .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        const VmaAllocationCreateInfo alloc{.flags = VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkImage image{};
        if (vmaCreateImage(instance.GetAllocator(), &ci, &alloc, &image, &frame->fg_allocation, nullptr) != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "vkb frame generation: off, no generated image in {} with storage use", vk::to_string(format));
            fg_failed = true;
            Core::Vkb::Aa::NoteFg(false, false, true);
            return;
        }
        frame->fg_image = vk::Image{image};
        frame->fg_view = Check(device.createImageView({.image = frame->fg_image, .viewType = vk::ImageViewType::e2D, .format = format,
                                                       .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}));
    }
    if (!fsr && (fg_width != frame->width || fg_height != frame->height || fg_format != format || fg_render_width != inputs.width ||
                 fg_render_height != inputs.height)) {
        if (!Core::Vkb::DlssGlue::FgCreate(device, cmdbuf, frame->width, frame->height, format, inputs.width, inputs.height)) {
            LOG_ERROR(Render_Vulkan, "vkb frame generation: off, NVIDIA refused to create it ({}x{} {})", frame->width, frame->height, vk::to_string(format));
            fg_failed = true;
            Core::Vkb::Aa::NoteFg(false, false, true);
            return;
        }
        fg_width = frame->width, fg_height = frame->height, fg_format = format;
        fg_render_width = inputs.width, fg_render_height = inputs.height;
        LOG_INFO(Render_Vulkan, "vkb frame generation (DLSS): {}x{} {}, from {}x{} depth and motion", frame->width, frame->height, vk::to_string(format), inputs.width,
                 inputs.height);
    }
    const auto all = vk::PipelineStageFlagBits2::eAllCommands;
    const std::array barriers{
        vk::ImageMemoryBarrier2{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = all, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead,
                                .oldLayout = vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral, .image = frame->image,
                                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
        vk::ImageMemoryBarrier2{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eNone, .dstStageMask = all, .dstAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                                .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = frame->fg_image,
                                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}},
    };
    // the inputs may come from a frame still running on the GPU (submitted earlier on this queue): a global barrier makes its writes visible here
    const vk::MemoryBarrier2 earlier{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = all,
                                     .dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &earlier, .imageMemoryBarrierCount = static_cast<u32>(barriers.size()), .pImageMemoryBarriers = barriers.data()});
    using Core::Vkb::DlssGlue::Image;
    const auto color = vk::ImageAspectFlagBits::eColor;
    if (fsr && !fsr_fg) {
        fsr_fg = std::make_unique<FsrFg>(instance, frame_scheduler);
    }
    // F2b G3: the HUD-less frame, when the AA's copy is of the display buffer shown now (a menu or a movie shows another one)
    Image hudless{};
    bool has_hudless = false;
    if (inputs.hudless) { // DLSS and FSR (FSR-FG step: AMD's hudlessColor)
        const bool same = inputs.hudless_source == reinterpret_cast<u64>(static_cast<VkImage>(display_image));
        has_hudless = same && RecordHudless(frame, cmdbuf, inputs, srgb_view, hudless_view);
        if (has_hudless) {
            hudless = Image{frame->fg_hudless, frame->fg_hudless_view, format, color, frame->width, frame->height};
        }
        Core::Vkb::Aa::NoteFgHudless(has_hudless, !same);
    }
    const bool ok = fsr ? fsr_fg->Record(cmdbuf, frame->image, has_hudless ? frame->fg_hudless : vk::Image{}, frame->fg_image, frame->width, frame->height,
                                         inputs, frame->is_hdr, fg_interval_ms)
                        : Core::Vkb::DlssGlue::FgEvaluate(cmdbuf, Image{frame->image, frame->image_view, format, color, frame->width, frame->height},
                                                    Image{inputs.depth, inputs.depth_view, inputs.depth_format, vk::ImageAspectFlagBits::eDepth, inputs.width, inputs.height},
                                                    Image{inputs.motion, inputs.motion_view, vk::Format::eR16G16Sfloat, color, inputs.width, inputs.height},
                                                    Image{frame->fg_image, frame->fg_view, format, color, frame->width, frame->height}, inputs.reset, frame->is_hdr,
                                                    has_hudless ? &hudless : nullptr, inputs.camera.get());
    if (!ok) {
        LOG_ERROR(Render_Vulkan, "vkb frame generation: off, evaluation failed");
        fg_failed = true;
        Core::Vkb::Aa::NoteFg(false, false, true);
        return;
    }
    const vk::MemoryBarrier2 done{.srcStageMask = all, .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite, .dstStageMask = all, .dstAccessMask = vk::AccessFlagBits2::eMemoryRead};
    cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &done});
    frame->fg_ready = !inputs.reset;
    Core::Vkb::Aa::NoteFg(true, false, false);
}

} // namespace VkbVulkan
