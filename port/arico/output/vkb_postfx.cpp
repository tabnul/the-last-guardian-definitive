// SPDX-License-Identifier: GPL-2.0-or-later
// The backend presenter's SMAA 1x and CAS (vkb_postfx.h). Same passes, shaders and lookup textures as in the Classic Engine, the renderer up to v0.99.3.

#include "arico/output/vkb_postfx.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <nlohmann/json.hpp>

#include "base/check.h"
#include "arico/diag/settings.h"
#include "arico/diag/switch_reader.h"
#include "arico/output/native_vkb_postfx.h"
#include "arico/vk/vk_setup.h"
#include "arico/vk/vk_scheduler.h"
#include "arico/vk/vk_shader_module.h"

// The compiled SMAA stages (arico/output/shaders/smaa.vert / smaa.frag, from the Classic Engine) and SMAA's
// precomputed lookup textures (MIT, github.com/iryoku/smaa Textures/)
#include "arico/output/shaders/smaa_blend_frag.h"
#include "arico/output/shaders/smaa_blend_vert.h"
#include "arico/output/shaders/smaa_edges_frag.h"
#include "arico/output/shaders/smaa_edges_vert.h"
#include "arico/output/shaders/smaa_weights_frag.h"
#include "arico/output/shaders/smaa_weights_vert.h"
#include "arico/output/shaders/smaa/AreaTex.h"
#include "arico/output/shaders/smaa/SearchTex.h"
// The compiled CAS pass (arico/output/shaders/fs_tri.vert / cas.frag, from the Classic Engine) and AMD's CAS setup for its constants (MIT)
#include "arico/output/shaders/cas_frag.h"
#include "arico/output/shaders/fs_tri_vert.h"
// ffx_cas.h defines CasSupportScaling without `inline`, so this file's copy gets its own name: another file that includes it must not clash
#define A_CPU
#define CasSupportScaling VkbCasSupportScaling
#include "arico/output/shaders/fsr/ffx_a.h"
#include "arico/output/shaders/cas/ffx_cas.h"
#undef CasSupportScaling

namespace Core::Vkb::PostFx {

namespace {
std::atomic<u64> c_smaa_frames{0}, c_smaa_switched_off{0};
std::atomic<u32> smaa_width{0}, smaa_height{0};
std::atomic<u64> c_cas_frames{0}, c_cas_switched_off{0}, c_aa_sharpened_frames{0};
std::atomic<u32> cas_width{0}, cas_height{0}, cas_percent{0};
} // namespace

bool SmaaSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_SMAA", true);
    return on;
}

void CountSmaa(bool ran, unsigned width, unsigned height) {
    if (ran) {
        c_smaa_frames.fetch_add(1, std::memory_order_relaxed);
        smaa_width.store(width, std::memory_order_relaxed);
        smaa_height.store(height, std::memory_order_relaxed);
    } else if (c_smaa_switched_off.fetch_add(1, std::memory_order_relaxed) == 0) {
        // principle 5: not dropped silently (printed, not a log line: it reports the switch, not a fault)
        std::printf("Vulkan backend: SMAA 1x is on in the menu but off by TLG_VKB_SMAA=0: the picture has no SMAA\n");
        std::fflush(stdout);
    }
}

bool CasSwitch() {
    static const bool on = Core::Diag::On("TLG_VKB_CAS", true);
    return on;
}

void CountSharpening(Sharpening how, int percent, unsigned width, unsigned height) {
    switch (how) {
    case Sharpening::Cas:
        c_cas_frames.fetch_add(1, std::memory_order_relaxed);
        cas_width.store(width, std::memory_order_relaxed);
        cas_height.store(height, std::memory_order_relaxed);
        cas_percent.store(u32(percent), std::memory_order_relaxed);
        break;
    case Sharpening::InAaStep:
        c_aa_sharpened_frames.fetch_add(1, std::memory_order_relaxed);
        break;
    case Sharpening::CasSwitchedOff:
        if (c_cas_switched_off.fetch_add(1, std::memory_order_relaxed) == 0) {
            // principle 5: not dropped silently (printed, not a log line: it reports the switch, not a fault)
            std::printf("Vulkan backend: Sharpening is on in the menu but CAS is off by TLG_VKB_CAS=0: frames without the AA step are not sharpened\n");
            std::fflush(stdout);
        }
        break;
    case Sharpening::Off:
        break;
    }
}

nlohmann::json Report() {
    return {{"switch", SmaaSwitch()},
            {"smaa_frames", c_smaa_frames.load()},
            {"smaa_asked_switched_off_frames", c_smaa_switched_off.load()},
            {"smaa_size", std::to_string(smaa_width.load()) + "x" + std::to_string(smaa_height.load())},
            {"cas_switch", CasSwitch()},
            {"cas_frames", c_cas_frames.load()},
            {"cas_asked_switched_off_frames", c_cas_switched_off.load()},
            {"sharpened_in_aa_step_frames", c_aa_sharpened_frames.load()},
            {"cas_size", std::to_string(cas_width.load()) + "x" + std::to_string(cas_height.load())},
            {"cas_percent", cas_percent.load()}};
}

} // namespace Core::Vkb::PostFx

namespace VkbVulkan::HostPasses {

namespace {

constexpr vk::ImageSubresourceRange ColorRange = {
    .aspectMask = vk::ImageAspectFlagBits::eColor,
    .levelCount = 1,
    .layerCount = 1,
};

constexpr vk::Format ColorFormat = vk::Format::eR16G16B16A16Sfloat;

struct SmaaConstants {
    float rt_metrics[4];
    u32 input_linear;
};

vk::ImageMemoryBarrier2 Barrier(vk::Image image, vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage,
                                vk::AccessFlags2 dst_access, vk::ImageLayout old_layout, vk::ImageLayout new_layout) {
    return {
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .image = image,
        .subresourceRange = ColorRange,
    };
}

void PipelineBarrier(vk::CommandBuffer cmdbuf, std::initializer_list<vk::ImageMemoryBarrier2> barriers) {
    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
        .imageMemoryBarrierCount = u32(barriers.size()),
        .pImageMemoryBarriers = barriers.begin(),
    });
}

/// The target is about to be written again: previous frames read it in any stage
vk::ImageMemoryBarrier2 ToAttachment(vk::Image image) {
    return Barrier(image, vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eNone, vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                   vk::AccessFlagBits2::eColorAttachmentWrite, vk::ImageLayout::eUndefined, vk::ImageLayout::eColorAttachmentOptimal);
}

vk::ImageMemoryBarrier2 AttachmentToRead(vk::Image image, vk::PipelineStageFlags2 dst_stage) {
    return Barrier(image, vk::PipelineStageFlagBits2::eColorAttachmentOutput, vk::AccessFlagBits2::eColorAttachmentWrite, dst_stage,
                   vk::AccessFlagBits2::eShaderRead, vk::ImageLayout::eColorAttachmentOptimal, vk::ImageLayout::eShaderReadOnlyOptimal);
}

vk::UniqueSampler MakeSampler(vk::Device device, vk::Filter filter) {
    return Core::Vk::Check<"create vkb postfx sampler">(device.createSamplerUnique(vk::SamplerCreateInfo{
        .magFilter = filter,
        .minFilter = filter,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .maxAnisotropy = 1.0f,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    }));
}

vk::UniquePipeline MakeGraphicsPipeline(vk::Device device, vk::PipelineLayout layout, std::span<const u32> vs_code, std::span<const u32> fs_code,
                                        vk::Format format, const char* name) {
    const auto vs_module = Core::Vk::CompileSPV(vs_code, device);
    const auto fs_module = Core::Vk::CompileSPV(fs_code, device);
    ASSERT_MSG(vs_module && fs_module, "vkb presenter: postfx shader module failed ({})", name);
    const std::array stages{
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eVertex, .module = vs_module, .pName = "main"},
        vk::PipelineShaderStageCreateInfo{.stage = vk::ShaderStageFlagBits::eFragment, .module = fs_module, .pName = "main"},
    };
    const vk::PipelineRenderingCreateInfo rendering_ci{
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &format,
    };
    const vk::PipelineVertexInputStateCreateInfo vertex_input{};
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo viewport_info{
        .viewportCount = 1,
        .scissorCount = 1,
    };
    const vk::PipelineRasterizationStateCreateInfo raster{
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eClockwise,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo multisample{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineColorBlendAttachmentState attachment{
        .blendEnable = false,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const vk::PipelineColorBlendStateCreateInfo blend{
        .attachmentCount = 1,
        .pAttachments = &attachment,
    };
    const std::array dynamic_states{vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dynamic{
        .dynamicStateCount = dynamic_states.size(),
        .pDynamicStates = dynamic_states.data(),
    };
    auto pipeline = Core::Vk::Check<"create vkb postfx pipeline">(device.createGraphicsPipelineUnique({}, vk::GraphicsPipelineCreateInfo{
                                                                                                  .pNext = &rendering_ci,
                                                                                                  .stageCount = stages.size(),
                                                                                                  .pStages = stages.data(),
                                                                                                  .pVertexInputState = &vertex_input,
                                                                                                  .pInputAssemblyState = &input_assembly,
                                                                                                  .pViewportState = &viewport_info,
                                                                                                  .pRasterizationState = &raster,
                                                                                                  .pMultisampleState = &multisample,
                                                                                                  .pColorBlendState = &blend,
                                                                                                  .pDynamicState = &dynamic,
                                                                                                  .layout = layout,
                                                                                              }));
    Core::Vk::SetObjectName(device, *pipeline, name);
    device.destroyShaderModule(vs_module);
    device.destroyShaderModule(fs_module);
    return pipeline;
}

void CreateTarget(vk::Device device, VmaAllocator allocator, PassTarget& target, vk::Format format, vk::Extent2D size, bool lookup, const char* name) {
    const vk::ImageCreateInfo image_info{
        .imageType = vk::ImageType::e2D,
        .format = format,
        .extent = {size.width, size.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = vk::SampleCountFlagBits::e1,
        .usage = vk::ImageUsageFlagBits::eSampled | (lookup ? vk::ImageUsageFlagBits::eTransferDst : vk::ImageUsageFlagBits::eColorAttachment),
        .initialLayout = vk::ImageLayout::eUndefined,
    };
    const VmaAllocationCreateInfo alloc_info{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage image{};
    const VkImageCreateInfo unsafe_info = static_cast<VkImageCreateInfo>(image_info);
    const VkResult result = vmaCreateImage(allocator, &unsafe_info, &alloc_info, &image, &target.allocation, nullptr);
    ASSERT_MSG(result == VK_SUCCESS, "vkb presenter: {} image allocation failed: {}", name, vk::to_string(vk::Result{result}));
    target.image = vk::Image{image};
    Core::Vk::SetObjectName(device, target.image, name);
    target.view = Core::Vk::Check<"create vkb postfx image view">(device.createImageView({
        .image = target.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .subresourceRange = ColorRange,
    }));
}

void DestroyTarget(vk::Device device, VmaAllocator allocator, PassTarget& target) {
    if (target.view) {
        device.destroyImageView(target.view);
    }
    if (target.image) {
        vmaDestroyImage(allocator, target.image, target.allocation);
    }
    target = {};
}

} // namespace

void SmaaPass::Bind(vk::Device device_, VmaAllocator allocator_) {
    device = device_;
    allocator = allocator_;
}

void SmaaPass::Create() {
    linear_sampler = MakeSampler(device, vk::Filter::eLinear);
    point_sampler = MakeSampler(device, vk::Filter::eNearest);

    std::array<vk::DescriptorSetLayoutBinding, 3> bindings{};
    for (u32 i = 0; i < bindings.size(); ++i) {
        bindings[i] = {
            .binding = i,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eFragment,
        };
    }
    desc_set_layout = Core::Vk::Check<"create vkb smaa descriptor set layout">(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = bindings.size(),
        .pBindings = bindings.data(),
    }));
    const vk::PushConstantRange push_constants{
        .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
        .offset = 0,
        .size = sizeof(SmaaConstants),
    };
    pipeline_layout = Core::Vk::Check<"create vkb smaa pipeline layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*desc_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_constants,
    }));
    pipelines[0] = MakeGraphicsPipeline(device, *pipeline_layout, SMAA_EDGES_VERT, SMAA_EDGES_FRAG, vk::Format::eR8G8Unorm, "VKB smaa edges");
    pipelines[1] = MakeGraphicsPipeline(device, *pipeline_layout, SMAA_WEIGHTS_VERT, SMAA_WEIGHTS_FRAG, vk::Format::eR8G8B8A8Unorm, "VKB smaa weights");
    pipelines[2] = MakeGraphicsPipeline(device, *pipeline_layout, SMAA_BLEND_VERT, SMAA_BLEND_FRAG, ColorFormat, "VKB smaa blend");
}

SmaaPass::~SmaaPass() {
    // the presenter finished its schedulers before its members go (nothing to free if SMAA never ran)
    for (Retired& r : retired) {
        DestroyTarget(device, allocator, r.target);
        if (r.buffer) {
            vmaDestroyBuffer(allocator, r.buffer, r.buffer_allocation);
        }
    }
    for (Target* t : {&area, &search, &edges, &weights, &output}) {
        DestroyTarget(device, allocator, *t);
    }
}

void SmaaPass::FreeRetired(Scheduler& scheduler) {
    std::erase_if(retired, [&](Retired& r) {
        if (!scheduler.IsFree(r.tick)) {
            return false;
        }
        DestroyTarget(device, allocator, r.target);
        if (r.buffer) {
            vmaDestroyBuffer(allocator, r.buffer, r.buffer_allocation);
        }
        return true;
    });
}

void SmaaPass::UploadLookupTextures(vk::CommandBuffer cmdbuf, Scheduler& scheduler) {
    CreateTarget(device, allocator, area, vk::Format::eR8G8Unorm, {AREATEX_WIDTH, AREATEX_HEIGHT}, true, "VKB SMAA area");
    CreateTarget(device, allocator, search, vk::Format::eR8Unorm, {SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT}, true, "VKB SMAA search");
    const VkBufferCreateInfo buffer_ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = AREATEX_SIZE + SEARCHTEX_SIZE, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
    };
    VkBuffer buffer{};
    VmaAllocation allocation{};
    VmaAllocationInfo info{};
    const VkResult result = vmaCreateBuffer(allocator, &buffer_ci, &alloc_ci, &buffer, &allocation, &info);
    ASSERT_MSG(result == VK_SUCCESS, "vkb presenter: SMAA lookup upload buffer failed: {}", vk::to_string(vk::Result{result}));
    std::memcpy(info.pMappedData, areaTexBytes, AREATEX_SIZE);
    std::memcpy(static_cast<u8*>(info.pMappedData) + AREATEX_SIZE, searchTexBytes, SEARCHTEX_SIZE);
    vmaFlushAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);

    PipelineBarrier(cmdbuf, {
                                Barrier(area.image, vk::PipelineStageFlagBits2::eNone, vk::AccessFlagBits2::eNone, vk::PipelineStageFlagBits2::eTransfer,
                                        vk::AccessFlagBits2::eTransferWrite, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal),
                                Barrier(search.image, vk::PipelineStageFlagBits2::eNone, vk::AccessFlagBits2::eNone, vk::PipelineStageFlagBits2::eTransfer,
                                        vk::AccessFlagBits2::eTransferWrite, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal),
                            });
    cmdbuf.copyBufferToImage(buffer, area.image, vk::ImageLayout::eTransferDstOptimal,
                             vk::BufferImageCopy{
                                 .bufferOffset = 0,
                                 .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                 .imageExtent = {AREATEX_WIDTH, AREATEX_HEIGHT, 1},
                             });
    cmdbuf.copyBufferToImage(buffer, search.image, vk::ImageLayout::eTransferDstOptimal,
                             vk::BufferImageCopy{
                                 .bufferOffset = AREATEX_SIZE,
                                 .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
                                 .imageExtent = {SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1},
                             });
    PipelineBarrier(cmdbuf, {
                                Barrier(area.image, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                                        vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead, vk::ImageLayout::eTransferDstOptimal,
                                        vk::ImageLayout::eShaderReadOnlyOptimal),
                                Barrier(search.image, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                                        vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderRead, vk::ImageLayout::eTransferDstOptimal,
                                        vk::ImageLayout::eShaderReadOnlyOptimal),
                            });
    retired.push_back({.tick = scheduler.CurrentTick(), .buffer = buffer, .buffer_allocation = allocation});
    lookup_ready = true;
}

void SmaaPass::Draw(vk::CommandBuffer cmdbuf, u32 pass, const Target& target, vk::Extent2D size, std::initializer_list<vk::DescriptorImageInfo> inputs,
                    bool input_linear) {
    const vk::RenderingAttachmentInfo attachment{
        .imageView = target.view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eClear, // edge detection discards edgeless pixels
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    std::array<vk::WriteDescriptorSet, 3> writes{};
    u32 count = 0;
    for (const auto& input : inputs) {
        writes[count] = {
            .dstBinding = count,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .pImageInfo = &input,
        };
        ++count;
    }
    const SmaaConstants constants{
        .rt_metrics = {1.0f / float(size.width), 1.0f / float(size.height), float(size.width), float(size.height)},
        .input_linear = input_linear ? 1u : 0u,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipelines[pass]);
    cmdbuf.setViewport(0, vk::Viewport{.width = float(size.width), .height = float(size.height), .minDepth = 0.0f, .maxDepth = 1.0f});
    cmdbuf.setScissor(0, vk::Rect2D{.extent = size});
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *pipeline_layout, 0, std::span{writes.data(), count});
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, sizeof(constants), &constants);
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {.extent = size},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    cmdbuf.draw(3, 1, 0, 0);
    cmdbuf.endRendering();
}

/// The passes' result as an output-chain picture (its use flags are not asked for)
static Core::Vkb::Output::Image Result(const PassTarget& target, vk::Extent2D size) {
    return {.image = target.image, .view = target.view, .format = ColorFormat, .aspect = vk::ImageAspectFlagBits::eColor, .width = size.width, .height = size.height};
}

Core::Vkb::Output::Image SmaaPass::Render(vk::CommandBuffer cmdbuf, Scheduler& scheduler, const Core::Vkb::Output::Frame& frame) {
    const vk::ImageView input = frame.color.view;
    const vk::Extent2D size{frame.color.width, frame.color.height};
    const bool input_linear = frame.color_linear;
    if (Core::Settings::VulkanMarkers()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName = "VKB/SMAA"});
    }
    FreeRetired(scheduler);
    if (!pipeline_layout) {
        Create();
    }
    if (!lookup_ready) {
        UploadLookupTextures(cmdbuf, scheduler);
    }
    if (size != cur_size) {
        // a frame in flight may still read the old ones: freed once the GPU is past this tick (the work recorded so far)
        for (Target* t : {&edges, &weights, &output}) {
            if (t->image) {
                retired.push_back({.tick = scheduler.CurrentTick(), .target = *t});
                *t = {};
            }
        }
        CreateTarget(device, allocator, edges, vk::Format::eR8G8Unorm, size, false, "VKB SMAA edges");
        CreateTarget(device, allocator, weights, vk::Format::eR8G8B8A8Unorm, size, false, "VKB SMAA weights");
        CreateTarget(device, allocator, output, ColorFormat, size, false, "VKB SMAA output");
        cur_size = size;
    }
    const auto sampled = [](vk::Sampler sampler, vk::ImageView view) {
        return vk::DescriptorImageInfo{.sampler = sampler, .imageView = view, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
    };
    PipelineBarrier(cmdbuf, {ToAttachment(edges.image)});
    Draw(cmdbuf, 0, edges, size, {sampled(*linear_sampler, input)}, input_linear);
    PipelineBarrier(cmdbuf, {AttachmentToRead(edges.image, vk::PipelineStageFlagBits2::eFragmentShader), ToAttachment(weights.image)});
    Draw(cmdbuf, 1, weights, size, {sampled(*linear_sampler, edges.view), sampled(*linear_sampler, area.view), sampled(*point_sampler, search.view)},
         input_linear);
    PipelineBarrier(cmdbuf, {AttachmentToRead(weights.image, vk::PipelineStageFlagBits2::eFragmentShader), ToAttachment(output.image)});
    Draw(cmdbuf, 2, output, size, {sampled(*linear_sampler, input), sampled(*linear_sampler, weights.view)}, input_linear);
    PipelineBarrier(cmdbuf, {AttachmentToRead(output.image, vk::PipelineStageFlagBits2::eAllCommands)});
    if (Core::Settings::VulkanMarkers()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }
    return Result(output, size);
}

// ---------------------------------------------------------------------------------------------
// CAS

void CasPass::Bind(vk::Device device_, VmaAllocator allocator_) {
    device = device_;
    allocator = allocator_;
}

CasPass::~CasPass() {
    // the presenter finished its schedulers before its members go (nothing to free if CAS never ran)
    for (auto& [tick, target] : retired) {
        DestroyTarget(device, allocator, target);
    }
    DestroyTarget(device, allocator, output);
}

void CasPass::Create() {
    sampler = MakeSampler(device, vk::Filter::eNearest);
    const vk::DescriptorSetLayoutBinding binding{
        .binding = 0,
        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eFragment,
    };
    desc_set_layout = Core::Vk::Check<"create vkb cas descriptor set layout">(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = 1,
        .pBindings = &binding,
    }));
    const vk::PushConstantRange push_constants{
        .stageFlags = vk::ShaderStageFlagBits::eFragment,
        .offset = 0,
        .size = 2 * 4 * sizeof(u32),
    };
    pipeline_layout = Core::Vk::Check<"create vkb cas pipeline layout">(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*desc_set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_constants,
    }));
    pipeline = MakeGraphicsPipeline(device, *pipeline_layout, FS_TRI_VERT, CAS_FRAG, ColorFormat, "VKB cas");
}

void CasPass::FreeRetired(Scheduler& scheduler) {
    std::erase_if(retired, [&](auto& r) {
        if (!scheduler.IsFree(r.first)) {
            return false;
        }
        DestroyTarget(device, allocator, r.second);
        return true;
    });
}

Core::Vkb::Output::Image CasPass::Render(vk::CommandBuffer cmdbuf, Scheduler& scheduler, const Core::Vkb::Output::Frame& frame) {
    const vk::ImageView input = frame.color.view;
    const vk::Extent2D size{frame.color.width, frame.color.height};
    if (Core::Settings::VulkanMarkers()) {
        cmdbuf.beginDebugUtilsLabelEXT(vk::DebugUtilsLabelEXT{.pLabelName = "VKB/CAS"});
    }
    FreeRetired(scheduler);
    if (!pipeline_layout) {
        Create();
    }
    if (size != cur_size) {
        // a frame in flight may still read the old one: freed once the GPU is past this tick (the work recorded so far)
        if (output.image) {
            retired.emplace_back(scheduler.CurrentTick(), output);
            output = {};
        }
        CreateTarget(device, allocator, output, ColorFormat, size, false, "VKB CAS output");
        cur_size = size;
    }
    // the constants as the Classic Engine's CasPass set them (no scaling: input and output have one size)
    varAU4(const0);
    varAU4(const1);
    CasSetup(const0, const1, frame.sharpness, AF1(size.width), AF1(size.height), AF1(size.width), AF1(size.height));
    u32 constants[8];
    std::memcpy(constants, const0, sizeof(const0));
    std::memcpy(constants + 4, const1, sizeof(const1));

    PipelineBarrier(cmdbuf, {ToAttachment(output.image)});
    const vk::DescriptorImageInfo input_info{.sampler = *sampler, .imageView = input, .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
    const vk::WriteDescriptorSet write{
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eCombinedImageSampler,
        .pImageInfo = &input_info,
    };
    const vk::RenderingAttachmentInfo attachment{
        .imageView = output.view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eDontCare,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, *pipeline);
    cmdbuf.setViewport(0, vk::Viewport{.width = float(size.width), .height = float(size.height), .minDepth = 0.0f, .maxDepth = 1.0f});
    cmdbuf.setScissor(0, vk::Rect2D{.extent = size});
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, *pipeline_layout, 0, write);
    cmdbuf.pushConstants(*pipeline_layout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(constants), constants);
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {.extent = size},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    cmdbuf.draw(3, 1, 0, 0);
    cmdbuf.endRendering();
    PipelineBarrier(cmdbuf, {AttachmentToRead(output.image, vk::PipelineStageFlagBits2::eAllCommands)});
    if (Core::Settings::VulkanMarkers()) {
        cmdbuf.endDebugUtilsLabelEXT();
    }
    return Result(output, size);
}

} // namespace VkbVulkan::HostPasses
