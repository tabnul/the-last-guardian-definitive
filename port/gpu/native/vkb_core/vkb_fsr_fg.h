// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"
#include "native/native_vkb_aa.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

struct FfxVkPortableFrameGenerationContext;
struct VmaAllocation_T;

namespace VkbVulkan {

class Instance;
class Scheduler;

/// F2 (TLG_VKB_FG=fsr, or the menu's FSR frame generation): AMD FSR 3 frame generation (analytical frame interpolation + optical flow) through the
/// portable Vulkan API of UniversalScalers-Vulkan by @FireBurn (ffx_vk_portable.h), the way AMD's FidelityFX docs ask for it (FSR-FG step, 2026-12-08):
/// the game's camera (near, far, vertical field of view, world position and axes: "required" for PrepareV2), the frame before its interface
/// (hudlessColor, so the interface is not interpolated), render-size depth and motion as the game drew them (depth read directly, no copies), and a
/// reset on camera cuts. The presenter owns presentation and pacing (AMD's "own presentation" path: no proxy swap chain).
class FsrFg {
public:
    FsrFg(const Instance& instance, Scheduler& scheduler);
    ~FsrFg(); ///< the GPU must be done with its work (device idle)

    /// Records the image between the last frame and this one into `output` on `cmdbuf`. `frame`: the shown frame (with its interface), `hudless`: the same
    /// frame before its interface at the display size (null: none this frame). All stay in General.
    /// `hdr`: the frames hold the HDR10 signal (PQ), else sRGB.
    bool Record(vk::CommandBuffer cmdbuf, vk::Image frame, vk::Image hudless, vk::Image output, u32 width, u32 height, const Core::Vkb::Aa::FgInputs& inputs,
                bool hdr, float frame_ms);

private:
    struct Image {
        vk::Image image{};
        VmaAllocation_T* allocation{};
    };
    bool Create(u32 width, u32 height, u32 render_width, u32 render_height, bool depth_inverted, vk::Format depth_format);
    void Destroy();
    bool MakeImage(Image& image, vk::Format format, u32 width, u32 height, vk::ImageUsageFlags usage);

    const Instance& instance;
    FfxVkPortableFrameGenerationContext* context{};
    Image color{}, hudless_color{}, result{};
    /// A window smaller than the render size (AMD's rule: render size <= display size): depth and motion go to FSR at the window size
    Image small_depth{}, small_motion{};
    vk::Format small_depth_format{};
    bool shrink{};
    u32 display_width{}, display_height{}, render_width{}, render_height{};
    bool inverted{};
    bool had_hudless{};
    u64 frame_id{};
};

} // namespace VkbVulkan
