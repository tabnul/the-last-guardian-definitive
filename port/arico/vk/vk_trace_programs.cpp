// SPDX-License-Identifier: GPL-2.0-or-later
// What the pipelines are made of, for the recorder of a frame: the functions of the card's driver that make shaders, layouts and pipelines are asked through here, and what they were
// given is kept. The game's own way of making them stays as it is.
#include <mutex>
#include <unordered_map>

#include <fmt/format.h>

#include "arico/vk/vk_trace.h"
#include "arico/vk/vk_trace_recipe.h"

namespace Core::Device::Tracing {
namespace {

struct Kept {
    Trace::Recipe recipe;
    std::string unfit; ///< why it cannot go into a file; empty: it can
};
struct KeptLayout {
    Trace::LayoutRecipe recipe;
    std::string unfit;
};

std::mutex mutex; // for the four maps
std::unordered_map<VkShaderModule, Trace::Code> modules;
std::unordered_map<VkDescriptorSetLayout, Trace::SetLayoutRecipe> set_layouts;
std::unordered_map<VkPipelineLayout, KeptLayout> layouts;
std::unordered_map<VkPipeline, std::shared_ptr<const Kept>> pipelines;

PFN_vkCreateShaderModule create_module;
PFN_vkCreateDescriptorSetLayout create_set_layout;
PFN_vkCreatePipelineLayout create_layout;
PFN_vkCreateGraphicsPipelines create_graphics;
PFN_vkCreateComputePipelines create_compute;

template <class T>
std::vector<T> Copy(const T* from, u32 count) {
    return from != nullptr ? std::vector<T>{from, from + count} : std::vector<T>{};
}

/// Goes through a chain of additions; `one` answers false for one it does not know
template <class F>
void Chain(const void* next, std::string& unfit, const char* where, F&& one) {
    for (const auto* p = static_cast<const VkBaseInStructure*>(next); p != nullptr; p = p->pNext) {
        if (!one(p)) {
            unfit = fmt::format("{} has an addition the recorder does not know (structure type {})", where, static_cast<int>(p->sType));
        }
    }
}

void AddStage(Kept& kept, const VkPipelineShaderStageCreateInfo& from) { // (under the lock)
    Trace::StageRecipe& stage = kept.recipe.stages.emplace_back();
    stage.flags = from.flags;
    stage.stage = from.stage;
    stage.entry.assign(from.pName, from.pName + std::strlen(from.pName));
    Chain(from.pNext, kept.unfit, "a shader stage", [&](const VkBaseInStructure* p) {
        if (p->sType != VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO) {
            return false;
        }
        stage.subgroup = reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo*>(p)->requiredSubgroupSize;
        return true;
    });
    if (from.pSpecializationInfo != nullptr) {
        kept.unfit = "a shader stage has constants of its own";
    }
    const auto module = modules.find(from.module);
    if (module != modules.end()) {
        stage.code = module->second;
    } else {
        stage.code = std::make_shared<const std::vector<u32>>();
        kept.unfit = "a shader's code was not seen";
    }
}

void AddLayout(Kept& kept, VkPipelineLayout from) { // (under the lock)
    if (const auto layout = layouts.find(from); layout != layouts.end()) {
        kept.recipe.layout = layout->second.recipe;
        if (!layout->second.unfit.empty()) {
            kept.unfit = layout->second.unfit;
        }
    } else {
        kept.unfit = "its layout was not seen";
    }
}

void AddGraphics(Kept& kept, const VkGraphicsPipelineCreateInfo& from) {
    Trace::GraphicsRecipe& g = kept.recipe.graphics;
    std::string& unfit = kept.unfit;
    if (from.renderPass != VK_NULL_HANDLE || from.flags != 0) {
        unfit = "it is made for a render pass object or with flags";
    }
    Chain(from.pNext, unfit, "the pipeline", [&](const VkBaseInStructure* p) {
        if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
            const auto& r = *reinterpret_cast<const VkPipelineRenderingCreateInfo*>(p);
            for (u32 i = 0; i < r.colorAttachmentCount; ++i) {
                g.color_formats.push_back(static_cast<u32>(r.pColorAttachmentFormats[i]));
            }
            g.depth_format = static_cast<u32>(r.depthAttachmentFormat);
            g.stencil_format = static_cast<u32>(r.stencilAttachmentFormat);
            return r.viewMask == 0;
        }
        if (p->sType == VK_STRUCTURE_TYPE_ATTACHMENT_SAMPLE_COUNT_INFO_AMD) {
            const auto& s = *reinterpret_cast<const VkAttachmentSampleCountInfoAMD*>(p);
            for (u32 i = 0; i < s.colorAttachmentCount; ++i) {
                g.color_samples.push_back(static_cast<u32>(s.pColorAttachmentSamples[i]));
            }
            g.depth_samples = static_cast<u32>(s.depthStencilAttachmentSamples);
            return true;
        }
        return false;
    });
    if (const auto* v = from.pVertexInputState) {
        g.has_vertex_input = true;
        g.bindings = Copy(v->pVertexBindingDescriptions, v->vertexBindingDescriptionCount);
        g.attributes = Copy(v->pVertexAttributeDescriptions, v->vertexAttributeDescriptionCount);
        Chain(v->pNext, unfit, "the vertex input", [&](const VkBaseInStructure* p) {
            if (p->sType != VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT) {
                return false;
            }
            const auto& d = *reinterpret_cast<const VkPipelineVertexInputDivisorStateCreateInfoEXT*>(p);
            g.divisors = Copy(d.pVertexBindingDivisors, d.vertexBindingDivisorCount);
            return true;
        });
    }
    if (const auto* i = from.pInputAssemblyState) {
        g.topology = static_cast<u32>(i->topology);
        g.restart = i->primitiveRestartEnable != 0;
    }
    if (const auto* t = from.pTessellationState) {
        g.patch_points = t->patchControlPoints;
    }
    if (const auto* v = from.pViewportState) {
        g.viewports = v->viewportCount, g.scissors = v->scissorCount;
        if (v->pViewports != nullptr || v->pScissors != nullptr) {
            unfit = "it has a viewport of its own";
        }
        Chain(v->pNext, unfit, "the viewport", [&](const VkBaseInStructure* p) {
            if (p->sType != VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT) {
                return false;
            }
            g.has_clip_control = true;
            g.negative_one_to_one = reinterpret_cast<const VkPipelineViewportDepthClipControlCreateInfoEXT*>(p)->negativeOneToOne != 0;
            return true;
        });
    }
    if (const auto* r = from.pRasterizationState) {
        g.depth_clamp = r->depthClampEnable != 0, g.discard = r->rasterizerDiscardEnable != 0;
        g.polygon = static_cast<u32>(r->polygonMode), g.cull = r->cullMode, g.front = static_cast<u32>(r->frontFace);
        g.line_width = r->lineWidth;
        if (r->depthBiasEnable != 0) {
            unfit = "it has a depth bias of its own";
        }
        Chain(r->pNext, unfit, "the rasterizer state", [&](const VkBaseInStructure* p) {
            if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT) {
                g.has_provoking = true;
                g.provoking = static_cast<u32>(reinterpret_cast<const VkPipelineRasterizationProvokingVertexStateCreateInfoEXT*>(p)->provokingVertexMode);
                return true;
            }
            if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT) {
                g.has_depth_clip = true;
                g.depth_clip = reinterpret_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT*>(p)->depthClipEnable != 0;
                return true;
            }
            return false;
        });
    }
    if (const auto* m = from.pMultisampleState) {
        g.samples = static_cast<u32>(m->rasterizationSamples);
        g.sample_shading = m->sampleShadingEnable != 0, g.min_shading = m->minSampleShading;
        g.alpha_to_coverage = m->alphaToCoverageEnable != 0, g.alpha_to_one = m->alphaToOneEnable != 0;
        if (m->pSampleMask != nullptr || m->pNext != nullptr) {
            unfit = "its multisample state is not a plain one";
        }
    }
    if (const auto* d = from.pDepthStencilState) {
        g.has_depth_stencil = true;
        if (d->depthTestEnable != 0 || d->stencilTestEnable != 0 || d->depthWriteEnable != 0 || d->depthBoundsTestEnable != 0 || d->pNext != nullptr) {
            unfit = "it has a depth and stencil state of its own";
        }
    }
    if (const auto* b = from.pColorBlendState) {
        g.logic = b->logicOpEnable != 0, g.logic_op = static_cast<u32>(b->logicOp);
        g.blend = Copy(b->pAttachments, b->attachmentCount);
        std::copy_n(b->blendConstants, 4, g.blend_constants.begin());
        if (b->pNext != nullptr) {
            unfit = "its blend state has an addition the recorder does not know";
        }
    }
    if (const auto* d = from.pDynamicState) {
        for (u32 i = 0; i < d->dynamicStateCount; ++i) {
            g.dynamic.push_back(static_cast<u32>(d->pDynamicStates[i]));
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL ModuleHook(VkDevice device, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks* memory, VkShaderModule* out) {
    const VkResult result = create_module(device, info, memory, out);
    if (result == VK_SUCCESS) {
        auto code = std::make_shared<const std::vector<u32>>(info->pCode, info->pCode + info->codeSize / sizeof(u32));
        const std::scoped_lock lock{mutex};
        modules[*out] = std::move(code);
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL SetLayoutHook(VkDevice device, const VkDescriptorSetLayoutCreateInfo* info, const VkAllocationCallbacks* memory, VkDescriptorSetLayout* out) {
    const VkResult result = create_set_layout(device, info, memory, out);
    if (result == VK_SUCCESS) {
        Trace::SetLayoutRecipe recipe{.flags = info->flags};
        for (u32 i = 0; i < info->bindingCount; ++i) {
            const VkDescriptorSetLayoutBinding& b = info->pBindings[i];
            recipe.bindings.push_back({b.binding, static_cast<u32>(b.descriptorType), b.descriptorCount, b.stageFlags});
        }
        const std::scoped_lock lock{mutex};
        set_layouts[*out] = std::move(recipe);
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL LayoutHook(VkDevice device, const VkPipelineLayoutCreateInfo* info, const VkAllocationCallbacks* memory, VkPipelineLayout* out) {
    const VkResult result = create_layout(device, info, memory, out);
    if (result == VK_SUCCESS) {
        KeptLayout kept;
        kept.recipe.constants = Copy(info->pPushConstantRanges, info->pushConstantRangeCount);
        const std::scoped_lock lock{mutex};
        const auto set = info->setLayoutCount == 1 ? set_layouts.find(info->pSetLayouts[0]) : set_layouts.end();
        if (set != set_layouts.end()) {
            kept.recipe.set = set->second;
        } else {
            kept.unfit = "its layout does not have exactly one known set";
        }
        layouts[*out] = std::move(kept);
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL GraphicsHook(VkDevice device, VkPipelineCache cache, u32 count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* memory,
                                            VkPipeline* out) {
    const VkResult result = create_graphics(device, cache, count, infos, memory, out);
    for (u32 i = 0; i < count; ++i) {
        if (out[i] == VK_NULL_HANDLE) {
            continue;
        }
        const auto kept = std::make_shared<Kept>();
        AddGraphics(*kept, infos[i]);
        const std::scoped_lock lock{mutex};
        for (u32 s = 0; s < infos[i].stageCount; ++s) {
            AddStage(*kept, infos[i].pStages[s]);
        }
        AddLayout(*kept, infos[i].layout);
        pipelines[out[i]] = kept;
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL ComputeHook(VkDevice device, VkPipelineCache cache, u32 count, const VkComputePipelineCreateInfo* infos, const VkAllocationCallbacks* memory,
                                           VkPipeline* out) {
    const VkResult result = create_compute(device, cache, count, infos, memory, out);
    for (u32 i = 0; i < count; ++i) {
        if (out[i] == VK_NULL_HANDLE) {
            continue;
        }
        const auto kept = std::make_shared<Kept>();
        kept->recipe.compute = true;
        if (infos[i].pNext != nullptr || infos[i].flags != 0) {
            kept->unfit = "the compute pipeline has an addition the recorder does not know";
        }
        const std::scoped_lock lock{mutex};
        AddStage(*kept, infos[i].stage);
        AddLayout(*kept, infos[i].layout);
        pipelines[out[i]] = kept;
    }
    return result;
}

} // namespace

void WatchPrograms() {
    if (WantedFrame() == 0) {
        return;
    }
    auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    create_module = std::exchange(d.vkCreateShaderModule, &ModuleHook);
    create_set_layout = std::exchange(d.vkCreateDescriptorSetLayout, &SetLayoutHook);
    create_layout = std::exchange(d.vkCreatePipelineLayout, &LayoutHook);
    create_graphics = std::exchange(d.vkCreateGraphicsPipelines, &GraphicsHook);
    create_compute = std::exchange(d.vkCreateComputePipelines, &ComputeHook);
}

std::shared_ptr<const Trace::Recipe> RecipeOf(vk::Pipeline pipeline, std::string& why) {
    const std::scoped_lock lock{mutex};
    const auto i = pipelines.find(static_cast<VkPipeline>(pipeline));
    if (i == pipelines.end()) {
        why = "its pipeline was not seen when it was made";
        return nullptr;
    }
    if (!i->second->unfit.empty()) {
        why = i->second->unfit;
        return nullptr;
    }
    return {i->second, &i->second->recipe};
}

} // namespace Core::Device::Tracing
