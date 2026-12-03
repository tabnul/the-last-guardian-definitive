// SPDX-License-Identifier: GPL-2.0-or-later
// The backend presenter's filters on the game's finished picture (the game's interface is part of it), before the post process pass: SMAA 1x.
// From the normal renderer's presenter (shadps4/video_core/renderer_vulkan/host_passes/postfx_pass.cpp, read only): the same three passes with the same
// compiled shaders (its smaa_*_vert / smaa_*_frag headers, one SMAA source for both renderers) and lookup textures, on the backend's own device and
// frame scheduler. Its pipelines and images are made on first use, so SMAA off (or TLG_VKB_SMAA=0) makes nothing.
#pragma once

#include <array>
#include <initializer_list>
#include <vector>

#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h" // before anything that includes vulkan.h (VK_ENABLE_BETA_EXTENSIONS)
#include <vk_mem_alloc.h>

namespace VkbVulkan {
class Scheduler;
}

namespace VkbVulkan::HostPasses {

/// SMAA 1x (Jimenez et al., MIT): luma edge detection, blending weights, neighborhood blending. Keeps the input's encoding: an sRGB view (linear values) gives
/// linear output. Used on one scheduler only (the presenter's frame scheduler, under its frame lock).
class SmaaPass {
public:
    /// Keeps the device and allocator; makes nothing (the shaders, pipelines and images are made on the first Render)
    void Bind(vk::Device device, VmaAllocator allocator);
    ~SmaaPass();

    /// `input` is in ShaderReadOnlyOptimal; returns a view of an RGBA16F image of the same size, in that layout. `input_linear`: the input view gives linear
    /// values (an sRGB view); edge detection then encodes them first, as SMAA's luma edges need.
    vk::ImageView Render(vk::CommandBuffer cmdbuf, Scheduler& scheduler, vk::ImageView input, vk::Extent2D size, bool input_linear);

private:
    /// Samplers, descriptor layout and the three pipelines (first Render)
    void Create();
    struct Target {
        vk::Image image{};
        VmaAllocation allocation{};
        vk::ImageView view{};
    };
    void CreateTarget(Target& target, vk::Format format, vk::Extent2D size, bool lookup, const char* name);
    void DestroyTarget(Target& target);
    void UploadLookupTextures(vk::CommandBuffer cmdbuf, Scheduler& scheduler);
    void Draw(vk::CommandBuffer cmdbuf, u32 pass, const Target& target, vk::Extent2D size, std::initializer_list<vk::DescriptorImageInfo> inputs,
              bool input_linear);
    /// Frees the images of an older size and the upload buffer once the GPU is past the tick they were last used at
    void FreeRetired(Scheduler& scheduler);

    vk::Device device{};
    VmaAllocator allocator{};
    vk::UniqueDescriptorSetLayout desc_set_layout{};
    vk::UniquePipelineLayout pipeline_layout{};
    std::array<vk::UniquePipeline, 3> pipelines{};
    vk::UniqueSampler linear_sampler{};
    vk::UniqueSampler point_sampler{};
    Target area, search;
    bool lookup_ready = false;
    Target edges, weights, output;
    vk::Extent2D cur_size{};
    struct Retired {
        u64 tick{};
        Target target{};
        VkBuffer buffer{};
        VmaAllocation buffer_allocation{};
    };
    std::vector<Retired> retired;
};

} // namespace VkbVulkan::HostPasses
