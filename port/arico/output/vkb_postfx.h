// SPDX-License-Identifier: GPL-2.0-or-later
// The backend presenter's filters on the game's finished picture (the game's interface is part of it), before the post process pass: SMAA 1x, then CAS.
// From the presenter of the Classic Engine (the renderer up to v0.99.3): the same passes with the same
// compiled shaders (the smaa_*_vert / smaa_*_frag, fs_tri_vert and cas_frag headers) and lookup textures, on the backend's
// own device and frame scheduler. Pipelines and images are made on first use, so a filter that is off (or switched off) makes nothing.
#pragma once

#include <array>
#include <initializer_list>
#include <utility>
#include <vector>

#include "base/types.h"
#include "arico/vk/vk_common.h" // before anything that includes vulkan.h (VK_ENABLE_BETA_EXTENSIONS)
#include <vk_mem_alloc.h>
#include "arico/output/output_frame.h"

namespace VkbVulkan {
class Scheduler;
}

namespace VkbVulkan::HostPasses {

/// One image a pass draws into (or a lookup texture), with its view
struct PassTarget {
    vk::Image image{};
    VmaAllocation allocation{};
    vk::ImageView view{};
};

/// SMAA 1x (Jimenez et al., MIT): luma edge detection, blending weights, neighborhood blending. Keeps the input's encoding: an sRGB view (linear values) gives
/// linear output. Used on one scheduler only (the presenter's frame scheduler, under its frame lock).
class SmaaPass {
public:
    /// Keeps the device and allocator; makes nothing (the shaders, pipelines and images are made on the first Render)
    void Bind(vk::Device device, VmaAllocator allocator);
    ~SmaaPass();

    /// Reads the frame's colour (in ShaderReadOnlyOptimal) and color_linear: linear values are encoded for edge detection first, as SMAA's luma edges need.
    /// Returns an RGBA16F image of the same size, in that layout.
    Core::Vkb::Output::Image Render(vk::CommandBuffer cmdbuf, Scheduler& scheduler, const Core::Vkb::Output::Frame& frame);

private:
    /// Samplers, descriptor layout and the three pipelines (first Render)
    void Create();
    using Target = PassTarget;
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

/// AMD FidelityFX CAS (MIT), sharpen only, as the Classic Engine's CasPass: one full-screen pixel shader pass. Used on one scheduler only (the presenter's
/// frame scheduler, under its frame lock).
class CasPass {
public:
    /// Keeps the device and allocator; makes nothing (the pipeline and the output image are made on the first Render)
    void Bind(vk::Device device, VmaAllocator allocator);
    ~CasPass();

    /// Reads the frame's colour (in ShaderReadOnlyOptimal) and sharpness; returns an RGBA16F image of the same size, in that layout. Values pass through in
    /// the input's encoding (as in the Classic Engine).
    Core::Vkb::Output::Image Render(vk::CommandBuffer cmdbuf, Scheduler& scheduler, const Core::Vkb::Output::Frame& frame);

private:
    /// Sampler, descriptor layout and the pipeline (first Render)
    void Create();
    /// Frees the output of an older size once the GPU is past the tick it was last used at
    void FreeRetired(Scheduler& scheduler);

    vk::Device device{};
    VmaAllocator allocator{};
    vk::UniqueDescriptorSetLayout desc_set_layout{};
    vk::UniquePipelineLayout pipeline_layout{};
    vk::UniquePipeline pipeline{};
    vk::UniqueSampler sampler{};
    PassTarget output;
    vk::Extent2D cur_size{};
    std::vector<std::pair<u64, PassTarget>> retired;
};

} // namespace VkbVulkan::HostPasses
