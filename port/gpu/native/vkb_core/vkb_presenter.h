// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <chrono>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <queue>
#include <vector>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h" // before anything that includes vulkan.h (VK_ENABLE_BETA_EXTENSIONS)
#include <vk_mem_alloc.h>
#include "native/shadps4/core/libraries/videoout/buffer.h"
#include "native/shadps4/video_core/renderer_vulkan/host_passes/pp_pass.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_scheduler.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_swapchain.h"
#include "native/vkb_core/vkb_fsr_fg.h"
#include "native/vkb_core/vkb_postfx.h"

namespace Frontend {
class WindowSDL;
}

namespace VkbVulkan {

/// One presentation frame: the game's picture after the post process pass, at the window's size
struct Frame {
    u32 width{};
    u32 height{};
    VmaAllocation allocation{};
    vk::Image image{};
    vk::ImageView image_view{};
    vk::Fence present_done{};
    vk::Semaphore ready_semaphore{};
    u64 ready_tick{};
    u8 id{};
    /// the frame's pixel format and whether it holds the HDR10 signal (BT.2020, PQ): 10-bit while HDR is on, else the swapchain's SDR format
    vk::Format format{};
    bool is_hdr{};
    // F2 frame generation: the image made between the previous frame and this one (presented first), ready when made from fresh inputs
    vk::Image fg_image{};
    VmaAllocation fg_allocation{};
    vk::ImageView fg_view{};
    bool fg_ready{};
    // F2b G3: the frame before its interface after the same post process pass (DLSS FG's HUD-less input)
    vk::Image fg_hudless{};
    VmaAllocation fg_hudless_allocation{};
    vk::ImageView fg_hudless_view{};
    u64 present_id{}; ///< F2b G4b: the game frame's Reflex id for its present (0: none)
};

/// The engine-to-Vulkan backend's presenter (merge note 5), written for the backend: its own instance, device, swapchain and schedulers. It shows the backend's
/// image of the engine's swap chain texture (Core::Vkb::DisplayImageAt) through the post process pass, letterboxed into the swapchain, with the shim's overlay
/// (menu, save dialogs, frame counter) over it, and the menu's SMAA 1x and CAS before the post process pass (vkb_postfx.h). HDR10 output and the HDR photo are
/// here too (issue 188): see SetHDR. Their renderer's other presenter features (FSR 1, screenshots) are not here: M7.
/// Threads: PrepareFrame / PrepareBlankFrame(false) on the game's flipping threads (under frame_mutex, on frame_scheduler); Present, PrepareLastFrame and
/// PrepareBlankFrame(true) on the VideoOut present thread (present_scheduler).
class Presenter {
public:
    explicit Presenter(Frontend::WindowSDL& window);
    ~Presenter();
    Presenter(const Presenter&) = delete;
    Presenter& operator=(const Presenter&) = delete;

    HostPasses::PostProcessingPass::Settings& GetPPSettingsRef() {
        return pp_settings;
    }
    /// The graphics card's memory in use and the budget now, in bytes (0, 0: the driver cannot tell); for the log's GPU memory line
    void GpuMemory(u64& used, u64& budget) const {
        const bool can = instance.CanReportMemoryUsage();
        used = can ? instance.GetDeviceMemoryUsage() : 0;
        budget = can ? instance.GetDeviceMemoryBudgetNow() : 0;
    }
    /// The game is offered HDR10 output (sceVideoOutGetDeviceCapabilityInfo) when the screen takes the HDR10 format and tlg.ini hdr10 was on at the start
    /// (Swapchain::HasHDR), or under the box test TLG_VKB_HDR_TEST=1 (see HdrTest)
    [[nodiscard]] bool IsHDRSupported() const;
    /// Present thread, before each flip (VideoOutDriver::Flip): the game's output mode (HDR10 or not). On a change the swapchain is made again in the HDR10
    /// format and the overlay's pipeline with it; the frames that follow are 10-bit and the post process pass hands the PQ signal on unchanged.
    void SetHDR(bool enable);
    /// The backend reads no guest display memory: its display image is the engine's swap chain texture
    void RegisterVideoOutSurface(const Libraries::VkbVideoOut::BufferAttributeGroup&, VAddr) {}

    Frame* PrepareFrame(const Libraries::VkbVideoOut::BufferAttributeGroup& attribute, VAddr cpu_address);
    Frame* PrepareBlankFrame(bool present_thread);
    Frame* PrepareLastFrame();
    void Present(Frame* frame, bool is_reusing_frame = false, bool is_game_frame = true);

    /// The present thread redraws the last frame while nothing new comes, as long as the menu or a dialog takes input
    [[nodiscard]] static bool MustKeepDrawing();

private:
    Frame* GetRenderFrame();
    void RecreateFrame(Frame* frame, u32 width, u32 height, bool hdr);
    /// The frame format: 10-bit while HDR is on (the PQ signal keeps its precision; the swapchain's 8-bit SDR format bands dark gradients), else the
    /// swapchain's SDR format as before
    [[nodiscard]] vk::Format FrameFormat(bool hdr) const;
    void SetExpectedGameSize(s32 width, s32 height);
    Frame* ClearFrame(Scheduler& scheduler);
    /// F2 (TLG_VKB_FG=dlss): DLSS frame generation into frame->fg_image from the finished frame and the AA's depth and motion (native_vkb_aa.h).
    /// F2b: `display_image` the engine's display buffer this frame shows, `srgb_view` read it through its sRGB twin (as PrepareFrame does); `hudless_view`
    /// out: a view this frame made (retired with the frame's own)
    void RecordFrameGeneration(Frame* frame, vk::CommandBuffer cmdbuf, vk::Image display_image, bool srgb_view, vk::ImageView& hudless_view);
    /// F2b G3: the AA's HUD-less copy through the post process pass into frame->fg_hudless (false: none made)
    bool RecordHudless(Frame* frame, vk::CommandBuffer cmdbuf, const Core::Vkb::Aa::FgInputs& inputs, bool srgb_view, vk::ImageView& input_view);
    /// One image (the frame's or its generated one) into the swapchain, with the overlay; `real`: the frame's own (its fence, the captures)
    bool PresentImage(Frame* frame, vk::Image source, bool real, bool is_reusing_frame);

    Frontend::WindowSDL& window;
    Instance instance;
    Scheduler frame_scheduler;   ///< game frames (the flipping threads, one at a time)
    Scheduler present_scheduler; ///< the present thread
    Swapchain swapchain;
    HostPasses::PostProcessingPass pp_pass;
    HostPasses::PostProcessingPass pp_pass_hdr; ///< into the 10-bit HDR frames
    bool hdr_formats_ok{}; ///< the driver samples the engine's HDR display buffer format (asked once at the start)
    std::atomic<bool> hdr_output{}; ///< SetHDR's state (present thread), read where frames are made (flipping threads)
    bool display_hdr_seen{}; ///< the first HDR frame's formats are logged once (frame_mutex)
    HostPasses::PostProcessingPass::Settings pp_settings{};
    HostPasses::SmaaPass smaa_pass; ///< the menu's SMAA 1x (frame_scheduler only, under frame_mutex)
    HostPasses::CasPass cas_pass;   ///< the menu's Sharpening on a frame the AA step did not sharpen (frame_scheduler only, under frame_mutex)
    std::mutex frame_mutex;
    std::vector<Frame> present_frames;
    std::queue<Frame*> free_queue;
    std::mutex free_mutex;
    std::condition_variable free_cv;
    Frame* last_submit_frame{};
    std::deque<u64> recent_frame_ticks;
    float expected_ratio{16.0f / 9.0f};
    s32 expected_frame_width{1920};
    s32 expected_frame_height{1080};
    // F2
    int fg_state{-1}; ///< -1 not asked yet, 0 not available, 1 available
    int fg_kind{};    ///< F2b G5: the frame generation of the last frame (0 off, 1 DLSS, 2 FSR): a change asks again
    bool fg_failed{};
    u32 fg_width{}, fg_height{};
    u32 fg_render_width{}, fg_render_height{}; ///< F2b: the depth / motion size the feature was made for
    vk::Format fg_format{};
    float fg_interval_ms{16.6f};
    std::chrono::steady_clock::time_point fg_last_flip{};
    u64 fg_presented{};
    /// The present_scheduler tick of the submit that last waited on each swapchain acquire semaphore (by Swapchain::GetFrameIndex): waited before the semaphore is
    /// acquired with again. With frame generation two presents per frame turn the rotation over twice as fast, and the generated present has no fence of its own
    /// (VUID-vkAcquireNextImageKHR-semaphore-01779, then device lost: owner play 2026-11-16)
    std::vector<u64> acquire_slot_ticks;
    std::unique_ptr<FsrFg> fsr_fg; ///< F2 TLG_VKB_FG=fsr; last member: destroyed first, after ~Presenter finished the schedulers
};

extern std::unique_ptr<Presenter> g_presenter;

} // namespace VkbVulkan
