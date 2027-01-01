// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The HDR output: the upscale of the float scene result for the engine's HDR output pass, and the output-size images its interface draws into.

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <span>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "arico/diag/switch_reader.h"
#include "arico/output/native_vkb_aa_session.h"
#include "arico/output/output_barrier.h"
#include "arico/vk/frame_work.h"
#include "arico/vk/vk_context.h"
#include <vk_mem_alloc.h> // after the Vulkan headers with our defines
#include "base/log.h"

namespace Core::Vkb::Aa {
namespace {
// HDR interface (HdrUiTarget): the upscaled float frame the interface draws into and the HDR output pass then samples, the output-size depth/stencil
// stand-in the interface draws use, and this frame's state (recording thread). Not freed in DestroyContext: an AA switch remakes the context in the
// middle of an upscale into up_hdr (that freed it under the draw: device lost / crash when switching FSR 3.1 <-> DLSS with HDR on)
VkImage up_hdr = VK_NULL_HANDLE;
VmaAllocation up_hdr_alloc = nullptr;
vk::ImageView up_hdr_view{};
u32 up_hdr_w = 0, up_hdr_h = 0;
vk::Format up_hdr_format{};
VkImage ui_depth = VK_NULL_HANDLE;
VmaAllocation ui_depth_alloc = nullptr;
vk::ImageView ui_depth_view{};
u32 ui_depth_w = 0, ui_depth_h = 0;
vk::Format ui_depth_format{};
bool ui_active = false;      ///< this frame's interface draws into up_hdr (the frame is upscaled already)
vk::Image ui_frame{};        ///< the render-size float frame they were sent away from
std::atomic<u64> c_ui_frames{0}, c_ui_draws{0};
std::atomic<u64> c_ui_plain{0}; ///< issue 347: interface frames enlarged plainly (the AA did not upscale them)
std::array<std::atomic<u64>, 4> c_ui_plain_failed{}; ///< issue 347: plain enlargements refused (EnlargeHdrForUi: image, format, output image)
std::atomic<u64> c_ui_used{0}; ///< interface frames the HDR output pass sampled (RunUpscaleHdr); equal to hdr_ui_frames when none is left unused
std::atomic<u64> c_ui_unused{0}; ///< interface frames the HDR output pass did not sample (it ran without RunUpscaleHdr, or read another frame)
/// Issue 347: the engine's HDR output pass, one per HDR frame (HdrOutputPassRecorded). Its count marks the frame: up_hdr filled before the last one is
/// an earlier frame's (ui_epoch); its time says HDR output is on (the plain enlargement only then)
std::atomic<u64> hdr_out_passes{0};
std::atomic<bool> game_hdr{false}; ///< the game chose HDR output (output/screen_calls.cpp; NoteGameHdr)
std::atomic<u64> c_ui_left_small{0}; ///< HDR interface draws (HDR on, upscale session) left in the render-size frame: HdrUiDraw false at the pass
std::atomic<u64> c_ui_no_depth{0};   ///< interface draws lost: the frame was enlarged but the depth stand-in could not be made
u64 ui_epoch = 0; ///< hdr_out_passes when up_hdr was last filled for the interface
u64 ui_depth_frame = ~0ull; ///< the c_ui_frames value the stand-in was last cleared for
/// HDR upscale ordering: waits for earlier submissions before taking, takes on a runner thread (not ordered)
std::atomic<u64> c_up_waits{0}, c_up_on_runner{0};
/// HDR upscale (RunUpscaleHdr): frames upscaled for the engine's HDR output pass, and frames it could not use
std::atomic<u64> c_up_hdr_runs{0}, c_up_hdr_unusable{0};

/// HDR: the menu text and the HDR output pass share up_hdr and ui_active; waiting for the earlier submissions keeps them in frame order
void WaitEarlierForHdr() {
    if (Core::Vk::FrameWork::RecordsAhead()) {
        c_up_on_runner.fetch_add(1, std::memory_order_relaxed);
    } else if (Core::Vk::FrameWork::WaitEarlierRecorded()) {
        c_up_waits.fetch_add(1, std::memory_order_relaxed);
    }
}

/// The HDR interface's float image (`ow` x `oh`, the game's float frame format): the AA's result is blitted in, the interface draws into it, the HDR output
/// pass samples it
bool EnsureUpscaleHdr(u32 ow, u32 oh, vk::Format format) {
    if (up_hdr != VK_NULL_HANDLE && up_hdr_w == ow && up_hdr_h == oh && up_hdr_format == format) {
        return true;
    }
    if (up_hdr != VK_NULL_HANDLE) {
        IdleDevice(instance->GetDevice()); // frames already sent may still sample the old one
        instance->GetDevice().destroyImageView(up_hdr_view);
        up_hdr_view = vk::ImageView{};
        vmaDestroyImage(instance->GetAllocator(), up_hdr, up_hdr_alloc);
        up_hdr = VK_NULL_HANDLE, up_hdr_alloc = nullptr, up_hdr_w = 0, up_hdr_h = 0;
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {ow, oh, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &up_hdr, &up_hdr_alloc, nullptr) != VK_SUCCESS) {
        up_hdr = VK_NULL_HANDLE, up_hdr_alloc = nullptr;
        return false;
    }
    const auto [r, view] = instance->GetDevice().createImageView({.image = vk::Image{up_hdr}, .viewType = vk::ImageViewType::e2D, .format = format,
                                                                   .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
    if (r != vk::Result::eSuccess) {
        vmaDestroyImage(instance->GetAllocator(), up_hdr, up_hdr_alloc);
        up_hdr = VK_NULL_HANDLE, up_hdr_alloc = nullptr;
        return false;
    }
    up_hdr_view = view, up_hdr_w = ow, up_hdr_h = oh, up_hdr_format = format;
    return true;
}

bool HasStencil(vk::Format f) {
    return f == vk::Format::eD32SfloatS8Uint || f == vk::Format::eD24UnormS8Uint || f == vk::Format::eD16UnormS8Uint || f == vk::Format::eS8Uint;
}

/// The HDR interface's depth/stencil stand-in (`ow` x `oh`, the game's depth format): the interface draws keep their depth/stencil attachment at the output size
bool EnsureUiDepth(u32 ow, u32 oh, vk::Format format) {
    if (ui_depth != VK_NULL_HANDLE && ui_depth_w == ow && ui_depth_h == oh && ui_depth_format == format) {
        return true;
    }
    if (ui_depth != VK_NULL_HANDLE) {
        IdleDevice(instance->GetDevice());
        instance->GetDevice().destroyImageView(ui_depth_view);
        ui_depth_view = vk::ImageView{};
        vmaDestroyImage(instance->GetAllocator(), ui_depth, ui_depth_alloc);
        ui_depth = VK_NULL_HANDLE, ui_depth_alloc = nullptr, ui_depth_w = 0, ui_depth_h = 0;
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = static_cast<VkFormat>(format),
                               .extent = {ow, oh, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance->GetAllocator(), &ci, &alloc, &ui_depth, &ui_depth_alloc, nullptr) != VK_SUCCESS) {
        ui_depth = VK_NULL_HANDLE, ui_depth_alloc = nullptr;
        return false;
    }
    const vk::ImageAspectFlags aspect = HasStencil(format) ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
    const auto [r, view] = instance->GetDevice().createImageView({.image = vk::Image{ui_depth}, .viewType = vk::ImageViewType::e2D, .format = format,
                                                                   .subresourceRange = {aspect, 0, 1, 0, 1}});
    if (r != vk::Result::eSuccess) {
        vmaDestroyImage(instance->GetAllocator(), ui_depth, ui_depth_alloc);
        ui_depth = VK_NULL_HANDLE, ui_depth_alloc = nullptr;
        return false;
    }
    ui_depth_view = view, ui_depth_w = ow, ui_depth_h = oh, ui_depth_format = format, ui_depth_frame = ~0ull;
    return true;
}

/// The HDR upscale of this frame (`p`): the float scene result among `reads` upscaled by the chosen AA. `into_ui`: the result is blitted into up_hdr (the
/// interface draws into it next), else it stays in our output image (`upscaled`). `source` the render-size image it stands for, `upscaled` the result's view
bool UpscaleHdrFrame(vk::CommandBuffer cmd, Pending p, std::span<const vk::Image> reads, bool into_ui, vk::Image& source, vk::ImageView& upscaled) {
    if (!UpscaleReady(p)) {
        return false;
    }
    // the HDR scene result among the images the pass samples: a float colour image at the size of this frame's motion target (both render-size targets)
    const auto is_float = [](vk::Format f) {
        return f == vk::Format::eR16G16B16A16Sfloat || f == vk::Format::eB10G11R11UfloatPack32 || f == vk::Format::eR32G32B32A32Sfloat ||
               f == vk::Format::eE5B9G9R9UfloatPack32;
    };
    Input c, any;
    for (const vk::Image image : reads) {
        Input r;
        if (Facts(image, r) && !r.depth && r.width == p.motion.width && r.height == p.motion.height) {
            any = r;
            if (is_float(r.format)) {
                c = r;
                break;
            }
        }
    }
    const auto miss = [&](const char* why) {
        if (c_up_hdr_unusable.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_WARNING(Render_Vulkan, "vkb aa: HDR upscale inputs unusable ({}: {} image(s) read, render-size one {} {}x{}, motion {}x{}, depth {}x{}); the engine's HDR "
                        "output pass enlarges", why, reads.size(), vk::to_string(any.format), any.width, any.height, p.motion.width, p.motion.height, p.depth.width,
                        p.depth.height);
        }
        if (UpscaleMissed()) {
            LOG_WARNING(Render_Vulkan, "vkb aa: upscaling off for this run after {} unusable HDR frames in a row: the AA runs at the render size, the engine's HDR pass "
                        "enlarges", UpMissLimit);
        }
        return false;
    };
    if (!c.image) {
        return miss("no float HDR result at the render size");
    }
    if (p.depth.width != c.width || p.depth.height != c.height) {
        return miss("depth");
    }
    // the real sizes (the targets are allocated aligned, as in RunUpscale)
    const UpscaleSizes& z = Sizes();
    c.width = std::min(c.width, z.rw), c.height = std::min(c.height, z.rh);
    static std::atomic<bool> noted{false};
    if (!noted.exchange(true, std::memory_order_relaxed)) {
        LOG_INFO(Render_Vulkan, "vkb aa: HDR output: {} upscales the HDR scene result ({} {}x{}) to {}x{} for the engine's HDR output pass", KindName(Chosen()),
                 vk::to_string(c.format), c.width, c.height, z.ow, z.oh);
    }
    if (into_ui && !EnsureUpscaleHdr(z.ow, z.oh, c.format)) {
        return miss("the interface's float image could not be made");
    }
    Core::Vk::FrameWork::BreakPass(cmd);
    Output::Barrier(cmd);
    if (into_ui) {
        const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                 .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                                 .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{up_hdr},
                                                 .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
        // the result blitted into up_hdr (Record ends with a barrier)
        if (!Record(cmd, c, p.motion, p.depth, z.ow, z.oh, false, vk::Image{up_hdr}, p.jitter, p.cut, std::move(p.camera), p.queued_ns)) {
            return false;
        }
        upscaled = up_hdr_view;
    } else {
        vk::ImageView kept{};
        // HDR colour in (as at the combine: FSR's HDR flags, DLSS / XeSS HDR), the result kept in our output image (no `dest`)
        if (!Record(cmd, c, p.motion, p.depth, z.ow, z.oh, false, vk::Image{}, p.jitter, p.cut, std::move(p.camera), p.queued_ns, &kept) || !kept) {
            return false;
        }
        upscaled = kept;
    }
    UpscaleWorked();
    c_up_hdr_runs.fetch_add(1, std::memory_order_relaxed);
    source = c.image;
    return true;
}

/// Issue 347 switch TLG_VKB_HDR_UI_ENLARGE (default on): the HDR interface gets its output-size image also when the AA does not upscale the frame.
/// TLG_VKB_HDR_UI_ENLARGE=0: the old way (the interface stays in the render-size frame then: start logos and menus off centre, too big, cut off)
bool HdrUiEnlargeSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_HDR_UI_ENLARGE", true);
    return on;
}

/// Issue 347: the interface's output-size image when the AA does not upscale this frame (AA off or not upscaling, an AA that failed or was switched off
/// after unusable frames, or no scene combine before the interface: start logos, menus, loading screens). The render-size float frame is enlarged plainly
/// (linear blit, as the Classic Engine's EnlargeEngineHdr) into up_hdr; the interface draws there and the HDR output pass samples it (RunUpscaleHdr),
/// as after an upscale. Without it the interface drew into the render-size frame with its output-size viewport and the HDR output pass blew that up.
bool EnlargeHdrForUi(vk::CommandBuffer cmd, vk::Image frame) {
    const UpscaleSizes& z = Sizes();
    Input f;
    const auto refuse = [](u32 reason, const char* why) {
        // said once per reason in the log; the counters keep the number (the interface then stays in the render-size frame, as before issue 347)
        static std::array<std::atomic<bool>, 4> said{};
        c_ui_plain_failed[reason].fetch_add(1, std::memory_order_relaxed);
        if (!said[reason].exchange(true, std::memory_order_relaxed)) {
            LOG_ERROR(Render_Vulkan, "vkb aa: the HDR interface could not be enlarged to the output size ({}): it stays in the render-size frame", why);
        }
        return false;
    };
    if (instance == nullptr || !z.session || !Facts(frame, f) || f.depth) {
        return refuse(0, "its frame is not a known colour image of an upscale session");
    }
    if (f.width >= z.ow || f.height >= z.oh) {
        return refuse(3, "its frame is at the output size already");
    }
    // the real render size (the targets are allocated aligned, as in UpscaleHdrFrame)
    const u32 w = std::min(f.width, z.rw), h = std::min(f.height, z.rh);
    // asked once per format: a linear blit from the frame's format into the same format (B10G11R11 on every driver seen; the AA path blits into up_hdr too)
    static std::mutex format_mutex;
    static std::unordered_map<VkFormat, bool> format_ok;
    bool can_blit = false;
    {
        std::scoped_lock lock{format_mutex};
        const auto it = format_ok.find(static_cast<VkFormat>(f.format));
        if (it != format_ok.end()) {
            can_blit = it->second;
        } else {
            const vk::FormatFeatureFlags have = instance->GetPhysicalDevice().getFormatProperties(f.format).optimalTilingFeatures;
            const vk::FormatFeatureFlags need = vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst | vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
            can_blit = (have & need) == need;
            format_ok.emplace(static_cast<VkFormat>(f.format), can_blit);
        }
    }
    if (!can_blit) {
        return refuse(1, "the driver cannot blit its format with a linear filter");
    }
    if (!EnsureUpscaleHdr(z.ow, z.oh, f.format)) {
        return refuse(2, "the output-size float image could not be made");
    }
    Core::Vk::FrameWork::BreakPass(cmd);
    Output::Barrier(cmd);
    const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                             .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                             .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{up_hdr},
                                             .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
    const vk::ImageSubresourceLayers layers{vk::ImageAspectFlagBits::eColor, 0, 0, 1};
    const vk::ImageBlit region{.srcSubresource = layers,
                               .srcOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(w), s32(h), 1}},
                               .dstSubresource = layers,
                               .dstOffsets = std::array{vk::Offset3D{0, 0, 0}, vk::Offset3D{s32(z.ow), s32(z.oh), 1}}};
    cmd.blitImage(frame, vk::ImageLayout::eGeneral, vk::Image{up_hdr}, vk::ImageLayout::eGeneral, region, vk::Filter::eLinear);
    Output::Barrier(cmd);
    c_ui_plain.fetch_add(1, std::memory_order_relaxed);
    return true;
}
} // namespace

bool RunUpscaleHdr(vk::CommandBuffer cmd, std::span<const vk::Image> reads, vk::Image& source, vk::ImageView& upscaled) {
    WaitEarlierForHdr();
    if (ui_active) {
        // the interface drew into up_hdr (HdrUiTarget upscaled the frame before it): the HDR output pass samples that one, no second upscale
        ui_active = false;
        if (up_hdr == VK_NULL_HANDLE || std::find(reads.begin(), reads.end(), ui_frame) == reads.end()) {
            c_ui_unused.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        Core::Vk::FrameWork::BreakPass(cmd);
        Output::Barrier(cmd);
        source = ui_frame;
        upscaled = up_hdr_view;
        c_ui_used.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return UpscaleHdrFrame(cmd, TakePending(Core::Vk::FrameWork::RecordingValue()), reads, false, source, upscaled);
}

bool HdrUiDraw(float width, bool clip_disabled, bool count) {
    static const bool off = !Core::Diag::On("TLG_VKB_HDR_UI", true);
    // the frame is drawn below the output size (an upscale session: the Quality row): the interface's output-size viewport does not fit it, whether the
    // AA upscales this frame or not (HdrUiTarget enlarges plainly then)
    if (off || clip_disabled || width <= static_cast<float>(Sizes().rw) + 0.5f) {
        return false;
    }
    // issue 347: also when the AA does not upscale, while the game draws its HDR output (its interface then goes into the float frame that the HDR
    // output pass enlarges; in SDR it is drawn after the game's own enlarge pass and never comes here)
    if (UpscaleNow() || (HdrUiEnlargeSwitch() && Sizes().session && game_hdr.load(std::memory_order_relaxed))) {
        return true;
    }
    if (count && Sizes().session && game_hdr.load(std::memory_order_relaxed)) {
        c_ui_left_small.fetch_add(1, std::memory_order_relaxed); // the fault of issue 347 (switch off, or the AA neither upscales nor the switch is on)
    }
    return false;
}

void NoteGameHdr(bool hdr) {
    game_hdr.store(hdr, std::memory_order_relaxed);
}

void HdrOutputPassRecorded() {
    hdr_out_passes.fetch_add(1, std::memory_order_relaxed);
    if (ui_active && HdrUiEnlargeSwitch()) {
        // the interface image of this frame was not taken by the pass (RunUpscaleHdr did not run for it): counted, and not used for the next frame
        ui_active = false;
        c_ui_unused.fetch_add(1, std::memory_order_relaxed);
    }
}

bool HdrUiTarget(vk::CommandBuffer cmd, vk::Image frame, vk::Image depth_image, HdrUiTargets& out) {
    WaitEarlierForHdr();
    Pending p = TakePending(Core::Vk::FrameWork::RecordingValue()); // valid: a frame not upscaled yet (a new combine since the last interface draw)
    const u64 epoch = hdr_out_passes.load(std::memory_order_relaxed);
    // issue 347: an HDR output pass since the fill = a new frame (with the switch; =0: as before)
    if (!ui_active || p.valid || frame != ui_frame || (HdrUiEnlargeSwitch() && epoch != ui_epoch)) {
        ui_active = false;
        vk::Image source{};
        vk::ImageView view{};
        // the AA's upscale when it upscales this frame; else (or when it could not) the plain enlargement (issue 347)
        const bool upscaled = UpscaleNow() && UpscaleHdrFrame(cmd, std::move(p), std::span<const vk::Image>{&frame, 1}, true, source, view);
        if (!upscaled && !(HdrUiEnlargeSwitch() && EnlargeHdrForUi(cmd, frame))) {
            return false;
        }
        ui_active = true, ui_frame = frame, ui_epoch = epoch;
        c_ui_frames.fetch_add(1, std::memory_order_relaxed);
    }
    out = {};
    if (depth_image) {
        Input d;
        if (!Facts(depth_image, d) || !d.depth || !EnsureUiDepth(up_hdr_w, up_hdr_h, d.format)) {
            // the frame is upscaled already: the HDR output pass samples it without this draw (better than a second upscale); counted and said once
            static std::atomic<bool> said{false};
            c_ui_no_depth.fetch_add(1, std::memory_order_relaxed);
            if (!said.exchange(true, std::memory_order_relaxed)) {
                LOG_ERROR(Render_Vulkan, "vkb aa: an HDR interface draw is lost: its output-size depth/stencil stand-in could not be made");
            }
            return false;
        }
        if (ui_depth_frame != c_ui_frames.load(std::memory_order_relaxed)) {
            // cleared once per frame (depth 1, stencil 0, as a fresh target): the interface does not test against the scene
            ui_depth_frame = c_ui_frames.load(std::memory_order_relaxed);
            const vk::ImageAspectFlags aspect = HasStencil(d.format) ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil
                                                                     : vk::ImageAspectFlagBits::eDepth;
            Core::Vk::FrameWork::BreakPass(cmd);
            const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                     .dstStageMask = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                                     .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral,
                                                     .image = vk::Image{ui_depth}, .subresourceRange = {aspect, 0, 1, 0, 1}};
            cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
            const vk::ClearDepthStencilValue clear{1.0f, 0};
            const vk::ImageSubresourceRange range{aspect, 0, 1, 0, 1};
            cmd.clearDepthStencilImage(vk::Image{ui_depth}, vk::ImageLayout::eGeneral, clear, range);
            Output::Barrier(cmd);
        }
        out.depth_image = vk::Image{ui_depth}, out.depth = ui_depth_view;
    }
    out.color_image = vk::Image{up_hdr}, out.color = up_hdr_view, out.extent = vk::Extent2D{up_hdr_w, up_hdr_h};
    c_ui_draws.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void ReportHdr(nlohmann::json& report, nlohmann::json& upscale) {
    upscale["hdr_runs"] = c_up_hdr_runs.load();
    upscale["hdr_unusable"] = c_up_hdr_unusable.load();
    upscale["hdr_ui_frames"] = c_ui_frames.load();
    upscale["hdr_ui_draws"] = c_ui_draws.load();
    upscale["hdr_order_waits"] = c_up_waits.load();
    upscale["hdr_on_runner"] = c_up_on_runner.load();
    report["hdr_ui_enlarge"] = {{"switch", HdrUiEnlargeSwitch()}, {"frames", c_ui_plain.load()}, {"refused_image", c_ui_plain_failed[0].load()},
                                {"refused_format", c_ui_plain_failed[1].load()}, {"refused_output_image", c_ui_plain_failed[2].load()},
                                {"refused_output_size", c_ui_plain_failed[3].load()}, {"interface_frames_used", c_ui_used.load()},
                                {"interface_frames_unused", c_ui_unused.load()}, {"hdr_output_passes", hdr_out_passes.load()},
                                {"game_hdr", game_hdr.load()}, {"interface_draws_left_small", c_ui_left_small.load()},
                                {"interface_draws_lost_no_depth", c_ui_no_depth.load()}}; // issue 347
}

} // namespace Core::Vkb::Aa
