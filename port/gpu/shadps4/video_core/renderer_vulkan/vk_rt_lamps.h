// SPDX-License-Identifier: GPL-2.0-or-later
// tlg (proof of concept, TLG_RT=1 + TLG_RT_PT=<mode>): lamp and torch light with ray traced
// shadows. The G-buffer draws' clip positions are captured with transform feedback into one
// ray scene per frame; at the display pass the game's lamps (and glowing pixels) light the
// finished frame, with shadow rays through that scene (the boy and Trico cast shadows).

#pragma once

#include <array>
#include <mutex>
#include <string>
#include <vector>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

#include <vk_mem_alloc.h>
#include "video_core/texture_cache/image.h"

namespace VideoCore {
class TextureCache;
}

namespace Vulkan {

class Instance;
class Scheduler;
class Runtime;

class RtLamps {
public:
    RtLamps(const Instance& instance, Scheduler& scheduler, VideoCore::TextureCache& texture_cache,
            Runtime& runtime);

    [[nodiscard]] bool Enabled() const noexcept {
        return on;
    }

    struct Xfb {
        bool on = false;
        vk::Buffer buffer{};
        u64 offset = 0;
        u64 size = 0;
    };
    /// A draw of the scene pass: where its clip positions go (or off).
    Xfb OnDraw(u32 colors, bool scene_depth, bool tri_list, bool plain_vs, bool cut_out,
               u32 indices, u32 instances);

    /// The game's lamp pass (fragment hash 0x88a0a0cb): the bound buffers of that draw.
    void OnLampBuffer(VAddr address, u64 size, bool gpu_written);
    /// The same buffers on the GPU (the lamp list is GPU-written in this renderer).
    void OnLampGpuBuffer(vk::Buffer buffer, u64 offset, u64 size);
    void EndLampDraw();

    /// The G-buffer pass: its colour targets (one of them holds the surface colour).
    void OnGBuffer(const VideoCore::ImageId* targets, u32 n) {
        for (u32 i = 0; i < 8; ++i) {
            gbuf[i] = i < n ? targets[i] : VideoCore::ImageId{};
        }
        const u32 k = static_cast<u32>(s.aslot < 0 ? 0 : (s.aslot > 7 ? 7 : s.aslot));
        albedo_id = gbuf[k];
    }

    /// At the display pass: lights the finished frame.
    void Shade(VideoCore::ImageId frame, VideoCore::ImageId depth,
               const std::array<float, 4>& proj);

private:
    struct Settings {
        float mode = 0, reach = 30, rays = 6, bias = 0.01f, ao = 0.4f, ao_reach = 1.0f;
        float glow = 4, glow_thr = 0.7f, lamp_k = 1, widen = 2.5f, soft = 0.15f, sky_k = 0.6f,
              floor = 0.03f;
        float exposure = 0.3f, rexposure = 1, autob = 1;
        float albedo_gain = 1, debug = 0, div = 2;
        float glight = 30, grays = 2, gnear = 0.5f, gthr = 0.6f, gsat = 0.55f;
        float hist = 0.9f, blur = 3, stride = 1, hidden = 0.1f;
        float capmask = 96, gpull = 1.0f;
        float tl = 0, tlx = 0, tly = 0, tlz = 3, tlr = 6;
        float ysign = -1, zsign = -1; ///< lens y flip; sign of the depth offset (fit b)
        float aslot = 0; ///< the G-buffer target that holds the surface colour
    };

    bool Make(vk::DeviceSize size, VkBufferUsageFlags usage, bool host, VkBuffer& b,
              VmaAllocation& a, void** mapped);
    bool Init();
    bool Image(vk::CommandBuffer cmd, VkFormat format, u32 w, u32 h, VkImage& image,
               VmaAllocation& a, vk::ImageView& view, bool clear_meter = false);
    vk::Pipeline FullPipe(const u32* spv, size_t size, vk::Format format, u32 blend);
    void Load();
    u32 Lamps(const std::array<float, 4>& lens);
    void Reproj(float* out);
    void Keys();

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::TextureCache& texture_cache;
    Runtime& runtime;
    bool on = false;
    bool ready = false, failed = false;
    Settings s;

    // capture
    VkBuffer xfb{};
    VmaAllocation xfb_a{};
    u32 cursor = 0, cut_cursor = 0;
    u64 draws_taken = 0, draws_full = 0;

    // acceleration structures
    VkBuffer blas_buf{}, tlas_buf{}, inst{}, scratch{};
    VmaAllocation blas_a{}, tlas_a{}, inst_a{}, scratch_a{};
    vk::AccelerationStructureKHR blas{}, tlas{};
    u64 verts_addr = 0, inst_addr = 0, scratch_addr = 0, blas_scratch = 0;
    bool built = false;

    // passes
    vk::DescriptorSetLayout dsl{};
    vk::PipelineLayout layout{};
    vk::Sampler sampler{};
    vk::Pipeline raw_pipe{}, pdepth_pipe{}, comp_pipe{}, glow_pipe{}, meter_pipe{};
    vk::Format comp_format{};
    VkImage himg[2]{}, pdimg{}, glow_img{}, meter_img{};
    VmaAllocation ha[2]{}, pda{}, glow_a{}, meter_a{};
    vk::ImageView hview[2]{}, pdview{}, glow_view{}, meter_view{};
    u32 tw = 0, th = 0, cur = 0;
    bool have_hist = false;
    u32 frame = 0;

    // lamps
    VkBuffer lamp_buf{};
    VmaAllocation lamp_a{};
    u8* lamp_ptr = nullptr;
    u32 slot = 0;
    std::mutex lamp_mu;
    std::vector<u32> records, draw_records;
    u32 count = 0;
    float vm[16]{}, draw_vm[16]{}, prev_vm[16]{};
    bool vm_ok = false, draw_vm_ok = false, prev_ok = false;
    u64 lamp_draws = 0;
    VAddr best = 0;
    u64 best_size = 0;
    std::string lamp_sizes; ///< the first lamp passes' buffers, for the log
    // GPU copies of the lamp list, read two lamp passes later
    vk::Buffer gpu_src{};
    u64 gpu_off = 0, gpu_size = 0;
    VkBuffer rb[3]{};
    VmaAllocation rb_a[3]{};
    void* rb_ptr[3]{};
    u32 rb_n[3]{};
    u32 rb_slot = 0;
    u64 rb_done = 0;

    VideoCore::ImageId albedo_id{};
    VideoCore::ImageId gbuf[8]{};
};

} // namespace Vulkan
