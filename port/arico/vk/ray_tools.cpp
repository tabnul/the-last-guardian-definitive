// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/ray_tools.h"

#include <cstdio>
#include <vector>

#include "arico/vk/ray_device.h"
#include "arico/vk/vk_retire.h"
#include "base/log.h"

namespace Core::Vk::RayTools {

namespace Retire = Core::Device::Retire;

void Say(const std::string& line) {
    std::printf("ray tracing: %s\n", line.c_str());
}

const Context& Card() { return Core::Vkb::Device::Instance(); }

bool Make(CardBuffer& out, u64 bytes, vk::BufferUsageFlags usage) {
    const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
                                  .usage = static_cast<VkBufferUsageFlags>(usage | vk::BufferUsageFlagBits::eShaderDeviceAddress), .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    const VmaAllocationCreateInfo how{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkBuffer made{};
    VmaAllocation memory{};
    if (vmaCreateBufferWithAlignment(Card().GetAllocator(), &info, &how, RayDevice::ScratchAlignment(), &made, &memory, nullptr) != VK_SUCCESS) {
        return false;
    }
    out = {vk::Buffer{made}, memory, bytes, Card().GetDevice().getBufferAddress({.buffer = vk::Buffer{made}})};
    return true;
}

Pass MakePass(std::span<const u32> code, std::span<const vk::DescriptorType> kinds, u32 constant_bytes, const char* name) {
    Pass p;
    p.constant_bytes = constant_bytes;
    const vk::Device device = Card().GetDevice();
    std::vector<vk::DescriptorSetLayoutBinding> bindings;
    for (const vk::DescriptorType type : kinds) {
        p.kinds[p.count++] = type;
        bindings.push_back({.binding = static_cast<u32>(bindings.size()), .descriptorType = type, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute});
    }
    if (!bindings.empty()) {
        p.set = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                  .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
    }
    const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .size = constant_bytes};
    p.layout = device.createPipelineLayout({.setLayoutCount = p.set ? 1u : 0u, .pSetLayouts = &p.set, .pushConstantRangeCount = constant_bytes != 0 ? 1u : 0u, .pPushConstantRanges = &range}).value;
    const auto [loaded, module] = device.createShaderModule({.codeSize = code.size_bytes(), .pCode = code.data()});
    if (loaded == vk::Result::eSuccess && p.layout) {
        p.pipeline = device.createComputePipeline({}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"}, .layout = p.layout}).value;
        device.destroyShaderModule(module);
    }
    if (!p.pipeline) {
        LOG_ERROR(Render_Vulkan, "ray tracing: the {} pass could not be made", name);
    }
    return p;
}

void Run(vk::CommandBuffer cmd, const Pass& pass, std::initializer_list<Given> given, const void* constants, u32 across, u32 down) {
    std::array<vk::WriteDescriptorSet, 12> writes;
    std::array<vk::WriteDescriptorSetAccelerationStructureKHR, 12> trees;
    u32 count = 0;
    for (const Given& one : given) {
        const vk::DescriptorType kind = pass.kinds[count];
        trees[count] = {.accelerationStructureCount = 1, .pAccelerationStructures = &one.tree};
        writes[count] = {.pNext = kind == vk::DescriptorType::eAccelerationStructureKHR ? &trees[count] : nullptr, .dstBinding = count, .descriptorCount = 1,
                         .descriptorType = kind, .pImageInfo = &one.image, .pBufferInfo = &one.buffer};
        ++count;
    }
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pass.pipeline);
    cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pass.layout, 0, count, writes.data());
    if (pass.constant_bytes != 0) {
        cmd.pushConstants(pass.layout, vk::ShaderStageFlagBits::eCompute, 0, pass.constant_bytes, constants);
    }
    cmd.dispatch(across, down, 1);
}

void Drop(Picture& picture) {
    if (picture.image) {
        Retire::Later(picture.view);
        Retire::Later(picture.image, picture.memory);
    }
    picture = {};
}

bool Fit(Picture& picture, u32 width, u32 height, vk::Format format, bool* fresh) {
    if (picture.image && picture.width == width && picture.height == height) {
        return true;
    }
    Drop(picture);
    if (fresh != nullptr) {
        *fresh = true;
    }
    const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = static_cast<VkFormat>(format),
                                 .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                 .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                 .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    const VmaAllocationCreateInfo how{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage image{};
    if (vmaCreateImage(Card().GetAllocator(), &info, &how, &image, &picture.memory, nullptr) != VK_SUCCESS) {
        return false;
    }
    picture.image = vk::Image{image}, picture.width = width, picture.height = height;
    picture.view = Card().GetDevice().createImageView({.image = picture.image, .viewType = vk::ImageViewType::e2D, .format = format,
                                                       .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}}).value;
    return static_cast<bool>(picture.view);
}

void Barrier(vk::CommandBuffer cmd, vk::PipelineStageFlags2 from, vk::AccessFlags2 made, vk::PipelineStageFlags2 to, vk::AccessFlags2 used) {
    const vk::MemoryBarrier2 barrier{.srcStageMask = from, .srcAccessMask = made, .dstStageMask = to, .dstAccessMask = used};
    cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

} // namespace Core::Vk::RayTools
