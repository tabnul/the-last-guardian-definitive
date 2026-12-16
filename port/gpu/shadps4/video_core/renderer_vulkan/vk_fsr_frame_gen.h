// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "video_core/renderer_vulkan/vk_temporal_upscaler.h"

struct FfxVkPortableFrameGenerationContext;
struct VmaAllocation_T;

namespace Vulkan {

class Instance;
class Scheduler;

/// tlg: AMD FSR 3 frame generation, through the portable API of UniversalScalers-Vulkan by @FireBurn,
/// as the new engine uses it (ported from @thearturord's vkb_fsr_fg). The frame (and the frame before
/// the interface, #159) pass through 16-bit copies owned here.
class FsrFrameGen {
public:
    FsrFrameGen(const Instance& instance, Scheduler& scheduler);
    /// The GPU must be done with its work: call scheduler.Finish() first.
    ~FsrFrameGen();

    /// Records the image between the last frame and this one into output. Both stay in General.
    /// `hudless` (may be null): the same frame before the game drew its interface, in General.
    bool Record(vk::Image frame, vk::Image hudless, vk::Image output, u32 width, u32 height,
                const TemporalUpscaler::FgInputs& inputs, bool reset, bool hdr, float frame_ms);

private:
    struct Image {
        vk::Image image{};
        VmaAllocation_T* allocation{};
    };
    bool Create(u32 width, u32 height, u32 new_render_width, u32 new_render_height,
                vk::Format depth_format);
    void Destroy();
    bool MakeImage(Image& image, vk::Format format, u32 width, u32 height,
                   vk::ImageUsageFlags usage);

    const Instance& instance;
    Scheduler& scheduler;
    FfxVkPortableFrameGenerationContext* context{};
    Image color{}, hudless_color{}, result{}, small_depth{}, small_motion{};
    u32 display_width{}, display_height{}, render_width{}, render_height{};
    vk::Format depth_format{};
    bool shrink{};       ///< the render size is larger than the window: depth and motion are scaled down
    bool had_hudless{};  ///< the last frame had a frame before the interface
    u64 frame_id{};
    u64 hudless_frames{}, plain_frames{}; ///< log counters
};

} // namespace Vulkan
