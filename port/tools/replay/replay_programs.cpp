// SPDX-License-Identifier: GPL-2.0-or-later
// The way back from a recipe to a pipeline; what goes into one is taken down in arico/vk/vk_trace_programs.cpp.
#include "tools/replay/replay_programs.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

#include <fmt/format.h>

#include "arico/tracker/native_vkb.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"

namespace Core::Replay {
namespace {

using Trace::GraphicsRecipe;
using Trace::Recipe;

const auto& Driver() { return VULKAN_HPP_DEFAULT_DISPATCHER; }
VkBool32 Bool(bool value) { return value ? VK_TRUE : VK_FALSE; }

struct Made {
    VkDescriptorSetLayout set{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
};

/// Puts an addition in front of the ones a description has
template <class Info, class Addition>
void Extend(Info& info, Addition& addition) {
    addition.pNext = const_cast<void*>(static_cast<const void*>(info.pNext));
    info.pNext = &addition;
}

VkResult MakeGraphics(VkDevice device, const GraphicsRecipe& g, std::span<const VkPipelineShaderStageCreateInfo> stages, Made& made) {
    VkPipelineVertexInputStateCreateInfo vertex{.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                .vertexBindingDescriptionCount = static_cast<u32>(g.bindings.size()),
                                                .pVertexBindingDescriptions = g.bindings.data(),
                                                .vertexAttributeDescriptionCount = static_cast<u32>(g.attributes.size()),
                                                .pVertexAttributeDescriptions = g.attributes.data()};
    VkPipelineVertexInputDivisorStateCreateInfoEXT divisors{.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                            .vertexBindingDivisorCount = static_cast<u32>(g.divisors.size()),
                                                            .pVertexBindingDivisors = g.divisors.data()};
    if (!g.divisors.empty()) {
        Extend(vertex, divisors);
    }
    const VkPipelineInputAssemblyStateCreateInfo assembly{.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                          .topology = static_cast<VkPrimitiveTopology>(g.topology),
                                                          .primitiveRestartEnable = Bool(g.restart)};
    const VkPipelineTessellationStateCreateInfo tessellation{.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, .patchControlPoints = g.patch_points};
    VkPipelineViewportStateCreateInfo viewport{.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = g.viewports, .scissorCount = g.scissors};
    VkPipelineViewportDepthClipControlCreateInfoEXT clip_control{.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT,
                                                                 .negativeOneToOne = Bool(g.negative_one_to_one)};
    if (g.has_clip_control) {
        Extend(viewport, clip_control);
    }
    VkPipelineRasterizationStateCreateInfo rasterizer{.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                      .depthClampEnable = Bool(g.depth_clamp),
                                                      .rasterizerDiscardEnable = Bool(g.discard),
                                                      .polygonMode = static_cast<VkPolygonMode>(g.polygon),
                                                      .cullMode = g.cull,
                                                      .frontFace = static_cast<VkFrontFace>(g.front),
                                                      .lineWidth = g.line_width};
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking{.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
                                                                       .provokingVertexMode = static_cast<VkProvokingVertexModeEXT>(g.provoking)};
    if (g.has_provoking) {
        Extend(rasterizer, provoking);
    }
    VkPipelineRasterizationDepthClipStateCreateInfoEXT depth_clip{.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT,
                                                                  .depthClipEnable = Bool(g.depth_clip)};
    if (g.has_depth_clip) {
        Extend(rasterizer, depth_clip);
    }
    const VkPipelineMultisampleStateCreateInfo multisample{.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                           .rasterizationSamples = static_cast<VkSampleCountFlagBits>(g.samples),
                                                           .sampleShadingEnable = Bool(g.sample_shading),
                                                           .minSampleShading = g.min_shading,
                                                           .alphaToCoverageEnable = Bool(g.alpha_to_coverage),
                                                           .alphaToOneEnable = Bool(g.alpha_to_one)};
    const VkPipelineDepthStencilStateCreateInfo depth_stencil{.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendStateCreateInfo blend{.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .logicOpEnable = Bool(g.logic),
                                              .logicOp = static_cast<VkLogicOp>(g.logic_op),
                                              .attachmentCount = static_cast<u32>(g.blend.size()),
                                              .pAttachments = g.blend.data()};
    std::copy_n(g.blend_constants.begin(), 4, blend.blendConstants);
    const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                   .dynamicStateCount = static_cast<u32>(g.dynamic.size()),
                                                   .pDynamicStates = reinterpret_cast<const VkDynamicState*>(g.dynamic.data())};
    VkPipelineRenderingCreateInfo targets{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                          .colorAttachmentCount = static_cast<u32>(g.color_formats.size()),
                                          .pColorAttachmentFormats = reinterpret_cast<const VkFormat*>(g.color_formats.data()),
                                          .depthAttachmentFormat = static_cast<VkFormat>(g.depth_format),
                                          .stencilAttachmentFormat = static_cast<VkFormat>(g.stencil_format)};
    VkAttachmentSampleCountInfoAMD samples{.sType = VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD,
                                           .colorAttachmentCount = static_cast<u32>(g.color_samples.size()),
                                           .pColorAttachmentSamples = reinterpret_cast<const VkSampleCountFlagBits*>(g.color_samples.data()),
                                           .depthStencilAttachmentSamples = static_cast<VkSampleCountFlagBits>(g.depth_samples)};
    VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                      .stageCount = static_cast<u32>(stages.size()),
                                      .pStages = stages.data(),
                                      .pVertexInputState = g.has_vertex_input ? &vertex : nullptr,
                                      .pInputAssemblyState = &assembly,
                                      .pTessellationState = g.patch_points != 0 ? &tessellation : nullptr,
                                      .pViewportState = &viewport,
                                      .pRasterizationState = &rasterizer,
                                      .pMultisampleState = &multisample,
                                      .pDepthStencilState = g.has_depth_stencil ? &depth_stencil : nullptr,
                                      .pColorBlendState = &blend,
                                      .pDynamicState = &dynamic,
                                      .layout = made.layout};
    if (!g.color_samples.empty()) {
        Extend(info, samples);
    }
    Extend(info, targets);
    return Driver().vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &made.pipeline);
}

VkResult Make(const Recipe& recipe, Made& made) {
    const VkDevice device = Vkb::Device::Instance().GetDevice();
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    for (const Trace::SetBinding& b : recipe.layout.set.bindings) {
        bindings.push_back({b.binding, static_cast<VkDescriptorType>(b.type), b.count, b.stages, nullptr});
    }
    const VkDescriptorSetLayoutCreateInfo set{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                              .flags = recipe.layout.set.flags,
                                              .bindingCount = static_cast<u32>(bindings.size()),
                                              .pBindings = bindings.data()};
    if (const VkResult r = Driver().vkCreateDescriptorSetLayout(device, &set, nullptr, &made.set); r != VK_SUCCESS) {
        return r;
    }
    const VkPipelineLayoutCreateInfo layout{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                            .setLayoutCount = 1,
                                            .pSetLayouts = &made.set,
                                            .pushConstantRangeCount = static_cast<u32>(recipe.layout.constants.size()),
                                            .pPushConstantRanges = recipe.layout.constants.data()};
    if (const VkResult r = Driver().vkCreatePipelineLayout(device, &layout, nullptr, &made.layout); r != VK_SUCCESS) {
        return r;
    }
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    std::vector<VkPipelineShaderStageRequiredSubgroupSizeCreateInfo> sizes(recipe.stages.size());
    std::vector<std::string> entries(recipe.stages.size());
    VkResult result = VK_SUCCESS;
    for (size_t i = 0; i < recipe.stages.size() && result == VK_SUCCESS; ++i) {
        const Trace::StageRecipe& s = recipe.stages[i];
        const VkShaderModuleCreateInfo code{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = s.code->size() * sizeof(u32), .pCode = s.code->data()};
        VkShaderModule module{};
        result = Driver().vkCreateShaderModule(device, &code, nullptr, &module);
        entries[i].assign(s.entry.begin(), s.entry.end());
        VkPipelineShaderStageCreateInfo& stage = stages.emplace_back(VkPipelineShaderStageCreateInfo{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                                                                     .flags = s.flags,
                                                                                                     .stage = static_cast<VkShaderStageFlagBits>(s.stage),
                                                                                                     .module = module,
                                                                                                     .pName = entries[i].c_str()});
        if (s.subgroup != 0) {
            sizes[i] = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = s.subgroup};
            Extend(stage, sizes[i]);
        }
    }
    if (result == VK_SUCCESS && recipe.compute) {
        const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = stages[0], .layout = made.layout};
        result = Driver().vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &made.pipeline);
    } else if (result == VK_SUCCESS) {
        result = MakeGraphics(device, recipe.graphics, stages, made);
    }
    for (const VkPipelineShaderStageCreateInfo& stage : stages) {
        Driver().vkDestroyShaderModule(device, stage.module, nullptr);
    }
    return result;
}

struct Contents {
    u64 number{};
    Recipe recipe;
    Device::Draws::Program draw;
    Device::Dispatches::Program dispatch;
};
bool Take(std::span<const u8> block, const Trace::Unpack::Place& place, Contents& c) {
    Trace::Unpack in{block, place};
    in.Raw(c.number);
    Fields(in, c.recipe);
    c.recipe.compute ? Fields(in, c.dispatch) : Fields(in, c.draw);
    return in.Whole() && !c.recipe.stages.empty();
}

} // namespace

bool TracePrograms::Read(std::span<const u8> block, const Trace::Unpack::Place& place) {
    Contents c;
    return Take(block, place, c);
}

bool TracePrograms::Add(std::span<const u8> block, const Trace::Unpack::Place& place, std::string& error) {
    Contents c;
    if (!Take(block, place, c)) {
        error = "a program cannot be read";
        return false;
    }
    Made made;
    if (const VkResult result = Make(c.recipe, made); result != VK_SUCCESS) {
        error = fmt::format("the driver does not make program {} (error {})", c.number, static_cast<int>(result));
        return false;
    }
    if (c.recipe.compute) {
        c.dispatch.pipeline = made.pipeline, c.dispatch.layout = made.layout;
        dispatches.emplace(c.number, std::move(c.dispatch));
    } else {
        c.draw.pipeline = made.pipeline, c.draw.layout = made.layout, c.draw.set_layout = made.set;
        draws.emplace(c.number, std::move(c.draw));
    }
    return true;
}

u64 TracePrograms::State(std::span<const u8> bytes) {
    static_assert(std::is_trivially_copyable_v<VkbVulkan::FixedState>);
    if (bytes.size() != sizeof(VkbVulkan::FixedState)) {
        return 0;
    }
    const std::string_view key{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    auto i = states.find(key);
    if (i == states.end()) {
        i = states.emplace(std::string{key}, VkbVulkan::FixedState{}).first;
        std::memcpy(static_cast<void*>(&i->second), bytes.data(), bytes.size());
    }
    return reinterpret_cast<u64>(&i->second);
}

const Device::Draws::Program* TracePrograms::Draw(Device::ProgramId id, Device::Programs::DrawStore) {
    const auto i = draws.find(id.value);
    return i != draws.end() ? &i->second : nullptr;
}
const Device::Dispatches::Program* TracePrograms::Dispatch(Device::ProgramId id, Device::Programs::DispatchStore) {
    const auto i = dispatches.find(id.value);
    return i != dispatches.end() ? &i->second : nullptr;
}

} // namespace Core::Replay
