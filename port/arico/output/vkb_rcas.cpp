// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/output/vkb_rcas.h"

#include <array>
#include <atomic>
#include <utility>

#include <vk_mem_alloc.h>

#include "base/log.h"
#include "arico/output/output_barrier.h"
#include "arico/output/shaders/vkb_rcas_comp.h"
#include "arico/vk/vk_context.h"

namespace Core::Vkb::Output::Rcas {
namespace {

VkImage sharpen_img = VK_NULL_HANDLE;
VmaAllocation sharpen_alloc = nullptr;
vk::ImageView sharpen_view{};
vk::DescriptorSetLayout set_layout{};
vk::PipelineLayout layout{};
vk::Pipeline pipeline{};
bool broken = false; ///< the pipeline could not be made
std::atomic<u64> c_passes{0};

bool EnsurePipeline(const Core::Vk::Context& instance) {
    if (pipeline || broken) {
        return !broken;
    }
    broken = true; // until made
    const vk::Device device = instance.GetDevice();
    const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
        {.binding = 0, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
        {.binding = 1, .descriptorType = vk::DescriptorType::eStorageImage, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute},
    }};
    set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                   .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = 8};
    layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range}).value;
    const std::span<const u32> code{VKB_RCAS_COMP};
    const vk::ShaderModule module = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()}).value;
    const auto [r, made] = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = layout});
    device.destroyShaderModule(module);
    if (r != vk::Result::eSuccess) {
        LOG_ERROR(Render_Vulkan, "vkb aa: sharpening pipeline failed");
        return false;
    }
    pipeline = made;
    broken = false;
    return true;
}

/// One RCAS pass (vkb_rcas.comp) from `src` into `dst`, both RGBA16F in GENERAL
void Pass(vk::CommandBuffer cmd, vk::ImageView src, vk::ImageView dst, u32 w, u32 h, float strength) {
    const vk::DescriptorImageInfo src_info{.imageView = src, .imageLayout = vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo dst_info{.imageView = dst, .imageLayout = vk::ImageLayout::eGeneral};
    const std::array<vk::WriteDescriptorSet, 2> writes{{
        {.dstBinding = 0, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &src_info},
        {.dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageImage, .pImageInfo = &dst_info},
    }};
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
    const std::array<float, 2> params{strength, 1.0f};
    cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(params), params.data());
    cmd.dispatch((w + 7) / 8, (h + 7) / 8, 1);
    Barrier(cmd);
    c_passes.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

bool CreateImage(const Core::Vk::Context& instance, u32 width, u32 height) {
    const VkImageCreateInfo ci{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                               .extent = {width, height, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo alloc{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(instance.GetAllocator(), &ci, &alloc, &sharpen_img, &sharpen_alloc, nullptr) != VK_SUCCESS) {
        sharpen_img = VK_NULL_HANDLE, sharpen_alloc = nullptr;
        return false;
    }
    sharpen_view = instance.GetDevice().createImageView({.image = vk::Image{sharpen_img}, .viewType = vk::ImageViewType::e2D,
                                                         .format = vk::Format::eR16G16B16A16Sfloat,
                                                         .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    return true;
}

void DestroyImage(const Core::Vk::Context& instance) {
    if (sharpen_img != VK_NULL_HANDLE) {
        instance.GetDevice().destroyImageView(sharpen_view);
        sharpen_view = vk::ImageView{};
        vmaDestroyImage(instance.GetAllocator(), sharpen_img, sharpen_alloc);
        sharpen_img = VK_NULL_HANDLE, sharpen_alloc = nullptr;
    }
}

bool Ready(const Core::Vk::Context& instance) {
    return sharpen_img != VK_NULL_HANDLE && EnsurePipeline(instance);
}

bool Broken() {
    return broken;
}

Image Record(vk::CommandBuffer cmd, const Frame& frame, std::span<const float> strengths) {
    if (!strengths.empty()) {
        const vk::ImageMemoryBarrier2 to_general{.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands, .srcAccessMask = vk::AccessFlagBits2::eNone,
                                                 .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                                                 .dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite,
                                                 .oldLayout = vk::ImageLayout::eUndefined, .newLayout = vk::ImageLayout::eGeneral, .image = vk::Image{sharpen_img},
                                                 .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
        cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_general});
    }
    Image from = frame.output, to = frame.output;
    to.image = vk::Image{sharpen_img}, to.view = sharpen_view;
    for (const float strength : strengths) {
        Pass(cmd, from.view, to.view, frame.output.width, frame.output.height, strength);
        std::swap(from, to);
    }
    return from;
}

u64 Passes() {
    return c_passes.load(std::memory_order_relaxed);
}

} // namespace Core::Vkb::Output::Rcas
