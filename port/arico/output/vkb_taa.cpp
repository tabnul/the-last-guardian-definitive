// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/vkb_taa.h"

#include <array>
#include <atomic>
#include <span>

#include <vk_mem_alloc.h>

#include "arico/vk/vk_context.h"
// issue 57: the TAA shader of the Classic Engine, the renderer up to v0.99.3 (compiled from arico/output/shaders/taa.comp in this build)
#include "arico/output/shaders/taa_comp.h"

namespace Core::Vkb::Output::Taa {
namespace {

std::array<VkImage, 2> history{};
std::array<VmaAllocation, 2> history_allocs{};
std::array<vk::ImageView, 2> history_views{};
u32 next = 0; ///< the history written this frame (the other one is read)
vk::DescriptorSetLayout set_layout{};
vk::PipelineLayout layout{};
vk::Pipeline pipeline{};
vk::Sampler sampler{};
std::atomic<u64> c_runs{0};

} // namespace

// Their layout: 4 sampled inputs with a nearest sampler, 3 storage outputs, 64 bytes of push constants
bool Create(const Core::Vk::Context& instance, u32 width, u32 height, std::string& why) {
    const vk::Device device = instance.GetDevice();
    if (!pipeline) {
        std::array<vk::DescriptorSetLayoutBinding, 7> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) {
            bindings[i] = {.binding = i, .descriptorType = i < 4 ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage,
                           .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        // each part made once; one that failed is tried again on the next call (null)
        if (!set_layout) {
            set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                           .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
        }
        if (set_layout && !layout) {
            const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = 64};
            layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range}).value;
        }
        if (!sampler) {
            sampler = device.createSampler({.magFilter = vk::Filter::eNearest, .minFilter = vk::Filter::eNearest, .mipmapMode = vk::SamplerMipmapMode::eNearest,
                                            .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge,
                                            .addressModeW = vk::SamplerAddressMode::eClampToEdge}).value;
        }
        if (!set_layout || !layout || !sampler) {
            why = "its pipeline layout could not be made";
            return false;
        }
        const std::span<const u32> code{TAA_COMP};
        const auto [mr, module] = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()});
        if (mr != vk::Result::eSuccess) {
            why = "its shader could not be loaded";
            return false;
        }
        const auto [r, made] = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = layout});
        device.destroyShaderModule(module);
        if (r != vk::Result::eSuccess) {
            why = "its pipeline could not be made";
            return false;
        }
        pipeline = made;
    }
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = VK_FORMAT_R32G32B32A32_SFLOAT,
                               .extent = {width, height, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    for (u32 i = 0; i < history.size(); ++i) {
        if (vmaCreateImage(instance.GetAllocator(), &ci, &alloc, &history[i], &history_allocs[i], nullptr) != VK_SUCCESS) {
            history[i] = VK_NULL_HANDLE, history_allocs[i] = nullptr;
            why = "its history images could not be made";
            return false;
        }
        const auto [vr, view] = device.createImageView({.image = vk::Image{history[i]}, .viewType = vk::ImageViewType::e2D, .format = vk::Format::eR32G32B32A32Sfloat,
                                                        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
        if (vr != vk::Result::eSuccess) {
            why = "its history views could not be made";
            return false; // the caller's Destroy frees the images made so far
        }
        history_views[i] = view;
    }
    next = 0;
    return true;
}

bool Ready() {
    return history[0] != VK_NULL_HANDLE;
}

void Destroy(const Core::Vk::Context& instance) {
    for (u32 i = 0; i < history.size(); ++i) {
        if (history[i] != VK_NULL_HANDLE) {
            instance.GetDevice().destroyImageView(history_views[i]);
            vmaDestroyImage(instance.GetAllocator(), history[i], history_allocs[i]);
            history[i] = VK_NULL_HANDLE, history_allocs[i] = nullptr, history_views[i] = vk::ImageView{};
        }
    }
}

void Record(vk::CommandBuffer cmd, const Frame& frame) {
    // as the Classic Engine's RecordTaa: the histories alternate between read and write (a reset starts both from nothing; the shader then reads no history)
    std::array<vk::ImageMemoryBarrier2, 2> hist_barriers{};
    for (u32 i = 0; i < hist_barriers.size(); ++i) {
        hist_barriers[i] = {.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                            .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
                            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                            .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead | vk::AccessFlagBits2::eShaderStorageWrite,
                            .oldLayout = frame.reset ? vk::ImageLayout::eUndefined : vk::ImageLayout::eGeneral, .newLayout = vk::ImageLayout::eGeneral,
                            .image = vk::Image{history[i]}, .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    }
    cmd.pipelineBarrier2({.imageMemoryBarrierCount = static_cast<u32>(hist_barriers.size()), .pImageMemoryBarriers = hist_barriers.data()});
    // their bindings: colour, depth, motion (pixels), history read; result, history written, diagnostic (never written
    // here: diagnostics 0, so the output stands in)
    const std::array<vk::ImageView, 7> views{frame.color.view, frame.depth.view, frame.motion.view, history_views[1 - next], frame.output.view,
                                             history_views[next], frame.output.view};
    std::array<vk::DescriptorImageInfo, 7> infos{};
    std::array<vk::WriteDescriptorSet, 7> writes{};
    for (u32 i = 0; i < infos.size(); ++i) {
        infos[i] = {.sampler = i < 4 ? sampler : vk::Sampler{}, .imageView = views[i], .imageLayout = vk::ImageLayout::eGeneral};
        writes[i] = {.dstBinding = i, .descriptorCount = 1,
                     .descriptorType = i < 4 ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage, .pImageInfo = &infos[i]};
    }
    // the shader's push constants: the jitter, the reset, a zero (the shader's diagnostic output, off) and the camera for the depth test
    // (current projection, previous projection, row Z of previous view * inverse view). The engine reads no camera, and the Classic Engine found
    // none in this game either (its logs said "no game camera"): zeros, the same depth test
    struct Params {
        std::array<float, 2> jitter;
        u32 reset, pad;
        std::array<std::array<float, 4>, 3> depth;
    } params{frame.jitter, frame.reset ? 1u : 0u, 0u, {}};
    static_assert(sizeof(Params) == 64);
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
    cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params), &params);
    cmd.dispatch((frame.color.width + 7) / 8, (frame.color.height + 7) / 8, 1);
    next = 1 - next;
    c_runs.fetch_add(1, std::memory_order_relaxed);
}

u64 Runs() {
    return c_runs.load(std::memory_order_relaxed);
}

} // namespace Core::Vkb::Output::Taa
