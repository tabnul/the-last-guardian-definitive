// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>

#include "base/log.h"
#include "base/check.h"
#include "arico/device/native_image_desc.h"
#include "arico/diag/switch_reader.h"
#include "arico/vk/vk_extra_stages.h"
#include "arico/vk/vk_convert.h"
#include "arico/vk/vk_shader_module.h"
#include "arico/vk/native_vkb_pipeline.h"
#include "arico/vk/native_vkb_pipeline_warm.h"
#include "arico/vk/vk_context.h"

namespace VkbVulkan::Vkb {

namespace ExtraStages = Core::Vkb::ExtraStages;

namespace {

/// The varyings a pixel stage reads from the stage before it (an input with a default value has none)
boost::container::small_vector<u32, 32> VaryingsOf(const Core::Program::HwFragmentRuntimeInfo& pixel) {
    boost::container::small_vector<u32, 32> locations;
    for (u32 i = 0; i < pixel.num_inputs; ++i) {
        if (!pixel.inputs[i].IsDefault()) {
            locations.push_back(pixel.inputs[i].param_index);
        }
    }
    return locations;
}

/// Where a vertex stage writes its clip distances when they go to the pixel stage as varyings
boost::container::small_vector<ExtraStages::ClipDistance, 8> ClipDistancesOf(const Core::Program::HwVertexRuntimeInfo& vertex) {
    using Core::Program::Output;
    boost::container::small_vector<ExtraStages::ClipDistance, 8> distances;
    for (u32 location = 0; location < vertex.outputs.size(); ++location) {
        for (u32 element = 0; element < vertex.outputs[location].size(); ++element) {
            if (const Output output = vertex.outputs[location][element]; output >= Output::ClipDist0 && output <= Output::ClipDist7) {
                distances.push_back({.location = location, .element = element});
            }
        }
    }
    return distances;
}

/// TLG_VKB_REFUSE_PIPELINE=<hash>[,<hash>...] (test switch): a graphics pipeline with a stage whose program hash is listed
/// is treated as refused by the driver, so the refusal path (one log line, the pipeline left empty, its draws skipped) can be run
/// on any machine. Read once; off (empty list) when unset.
const std::vector<u64>& RefusedHashes() {
    static const std::vector<u64> hashes = [] {
        std::vector<u64> out;
        const char* e = Core::Diag::Raw("TLG_VKB_REFUSE_PIPELINE");
        while (e != nullptr && *e != '\0') {
            char* end = nullptr;
            const u64 h = std::strtoull(e, &end, 16);
            if (end == e) {
                break;
            }
            out.push_back(h);
            e = *end == ',' ? end + 1 : end;
        }
        return out;
    }();
    return hashes;
}

/// The build steps of a graphics pipeline the driver can refuse
enum class Step : int { SetLayout, Layout, Pipeline };

/// TLG_VKB_REFUSE_PIPELINE_AT=set_layout|layout|pipeline (default pipeline): the step at which TLG_VKB_REFUSE_PIPELINE forces the refusal
bool Forced(Step step, std::span<const Core::Program::StageInfo* const> stages) {
    const auto& refused = RefusedHashes();
    if (refused.empty()) [[likely]] {
        return false;
    }
    static const Step at = [] {
        const std::string_view v = Core::Diag::Text("TLG_VKB_REFUSE_PIPELINE_AT", "");
        return v == "set_layout" ? Step::SetLayout : v == "layout" ? Step::Layout : Step::Pipeline;
    }();
    bool hit = false;
    for (const auto* stage : stages) {
        hit |= stage != nullptr && std::ranges::find(refused, stage->pgm_hash) != refused.end();
    }
    return hit && step == at;
}

/// One refused build step of a graphics pipeline: one error line (per pipeline, never per draw). The pipeline stays empty and the
/// caller skips its draws. A lost device or no memory is not a refusal of this pipeline: those still stop the game (exit codes 25, 24).
void Refused(const char* what, const std::string& stages, vk::Result result, bool forced) {
    ASSERT_CODE_MSG(result != vk::Result::eErrorDeviceLost, Base::StopCardLost, "Failed to create graphics {} ({}): {}", what, stages, vk::to_string(result));
    ASSERT_CODE_MSG(result != vk::Result::eErrorOutOfDeviceMemory && result != vk::Result::eErrorOutOfHostMemory, Base::StopOutOfMemory,
                    "Failed to create graphics {} ({}): {}", what, stages, vk::to_string(result));
    LOG_ERROR(Render_Vulkan, "vkb: the driver refused graphics {} ({}{}): {}; its draws are skipped", what, stages,
              forced ? ", forced by TLG_VKB_REFUSE_PIPELINE" : "", vk::to_string(result));
}

} // namespace

static constexpr std::array LogicalStageToStageBit = {
    vk::ShaderStageFlagBits::eFragment,
    vk::ShaderStageFlagBits::eTessellationControl,
    vk::ShaderStageFlagBits::eTessellationEvaluation,
    vk::ShaderStageFlagBits::eVertex,
    vk::ShaderStageFlagBits::eGeometry,
    vk::ShaderStageFlagBits::eCompute,
};

GraphicsPipeline::GraphicsPipeline(
    const Core::Vk::Context& instance, const GraphicsPipelineKey& key_,
    vk::PipelineCache pipeline_cache, std::span<const Core::Program::StageInfo*, MaxShaderStages> infos,
    std::span<const Core::Program::RuntimeInfo, MaxShaderStages> runtime_infos,
    const Core::Program::VertexLayout* fetch_shader_, std::span<const vk::ShaderModule> modules,
    SerializationSupport& sdata, bool preloading, vk::Format depth_format_override, vk::DescriptorSetLayout global_layout, vk::Pipeline ready)
    : Pipeline{instance}, key{key_} {
    if (fetch_shader_) {
        fetch_shader = *fetch_shader_;
    }

    const vk::Device device = instance.GetDevice();
    std::ranges::copy(infos, stages.begin());
    const auto debug_str = GetDebugString();
    BuildDescSetLayout(preloading);

    const vk::PushConstantRange push_constants = {
        .stageFlags = AllGraphicsStageBits,
        .offset = 0,
        .size = sizeof(Core::Program::PushData),
    };

    // R2: a record-mode pipeline reads every resource through the global set (its shaders were checked to have nothing in the legacy set)
    if (!desc_layout) { // refused descriptor set layout (logged where it was made): no pipeline, also for a record-mode twin
        return;
    }
    const vk::DescriptorSetLayout set_layout = global_layout ? global_layout : *desc_layout;
    if (global_layout) {
        uses_push_descriptors = false;
    }
    const vk::PipelineLayoutCreateInfo layout_info = {
        .setLayoutCount = 1U,
        .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_constants,
    };
    const bool layout_forced = Forced(Step::Layout, stages);
    auto [layout_result, layout] = layout_forced ? vk::ResultValue<vk::UniquePipelineLayout>{vk::Result::eErrorInitializationFailed, {}}
                                                 : instance.GetDevice().createPipelineLayoutUnique(layout_info);
    // a refused layout or pipeline leaves the pipeline empty (Handle() is null): the caller counts it and skips its draws
    if (layout_result != vk::Result::eSuccess) {
        Refused("pipeline layout", debug_str, layout_result, layout_forced);
        return;
    }
    pipeline_layout = std::move(layout);
    Core::Vk::SetObjectName(device, *pipeline_layout, "Graphics PipelineLayout {}", debug_str);

    if (!preloading) {
        VertexInputs<Core::NativeDesc::BufferDesc> guest_buffers;
        if (!instance.IsVertexInputDynamicState()) {
            const auto& vs_info = runtime_infos[u32(Core::Program::SwStage::Vertex)].sw.vs;
            GetVertexInputs(sdata.vertex_attributes, sdata.vertex_bindings, sdata.divisors,
                            guest_buffers, vs_info.step_rate_0, vs_info.step_rate_1);
        }
    }

    const vk::PipelineVertexInputDivisorStateCreateInfo divisor_state = {
        .vertexBindingDivisorCount = static_cast<u32>(sdata.divisors.size()),
        .pVertexBindingDivisors = sdata.divisors.data(),
    };

    const vk::PipelineVertexInputStateCreateInfo vertex_input_info = {
        .pNext = sdata.divisors.empty() ? nullptr : &divisor_state,
        .vertexBindingDescriptionCount = static_cast<u32>(sdata.vertex_bindings.size()),
        .pVertexBindingDescriptions = sdata.vertex_bindings.data(),
        .vertexAttributeDescriptionCount = static_cast<u32>(sdata.vertex_attributes.size()),
        .pVertexAttributeDescriptions = sdata.vertex_attributes.data(),
    };

    const auto topology = Core::Vk::Convert::PrimitiveType(key.prim_type);
    const vk::PipelineInputAssemblyStateCreateInfo input_assembly = {
        .topology = topology,
    };

    const bool is_rect_list = key.prim_type == Core::NativePrimitive::Kind::RectList;
    const bool is_quad_list = key.prim_type == Core::NativePrimitive::Kind::QuadList;
    const vk::PipelineTessellationStateCreateInfo tessellation_state = {
        .patchControlPoints = is_rect_list ? 3U : (is_quad_list ? 4U : key.patch_control_points),
    };

    vk::StructureChain raster_chain = {
        vk::PipelineRasterizationStateCreateInfo{
            .depthClampEnable = key.depth_clamp_enable &&
                                (!key.depth_clip_enable || instance.IsDepthClipEnableSupported()),
            .rasterizerDiscardEnable = false,
            .polygonMode = key.polygon_mode,
            .lineWidth = 1.0f,
        },
        vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT{
            .provokingVertexMode = key.provoking_first ? vk::ProvokingVertexModeEXT::eFirstVertex
                                                       : vk::ProvokingVertexModeEXT::eLastVertex,
        },
        vk::PipelineRasterizationDepthClipStateCreateInfoEXT{
            .depthClipEnable = key.depth_clip_enable,
        },
    };

    if (!instance.IsProvokingVertexSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationProvokingVertexStateCreateInfoEXT>();
    }
    if (!instance.IsDepthClipEnableSupported()) {
        raster_chain.unlink<vk::PipelineRasterizationDepthClipStateCreateInfoEXT>();
    }

    if (!preloading) {
        const auto& fs_info = runtime_infos[u32(Core::Program::SwStage::Fragment)].hw.fs;
        sdata.multisampling = {
            .rasterizationSamples = Core::Vk::Convert::NumSamples(
                key.num_samples, instance.GetColorSampleCounts() & instance.GetDepthSampleCounts()),
            .sampleShadingEnable =
                fs_info.addr_flags.persp_sample_ena || fs_info.addr_flags.linear_sample_ena,
        };
    }

    const vk::PipelineViewportDepthClipControlCreateInfoEXT clip_control = {
        .negativeOneToOne = key.negative_one_to_one,
    };

    const vk::PipelineViewportStateCreateInfo viewport_info = {
        .pNext = instance.IsDepthClipControlSupported() ? &clip_control : nullptr,
    };

    boost::container::static_vector<vk::DynamicState, 32> dynamic_states = {
        vk::DynamicState::eViewportWithCount,  vk::DynamicState::eScissorWithCount,
        vk::DynamicState::eBlendConstants,     vk::DynamicState::eDepthTestEnable,
        vk::DynamicState::eDepthWriteEnable,   vk::DynamicState::eDepthCompareOp,
        vk::DynamicState::eDepthBiasEnable,    vk::DynamicState::eDepthBias,
        vk::DynamicState::eStencilTestEnable,  vk::DynamicState::eStencilReference,
        vk::DynamicState::eStencilCompareMask, vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eStencilOp,          vk::DynamicState::eCullMode,
        vk::DynamicState::eFrontFace,          vk::DynamicState::eRasterizerDiscardEnable,
        vk::DynamicState::eLineWidth,          vk::DynamicState::ePrimitiveRestartEnable,
    };

    if (instance.IsDepthBoundsSupported()) {
        dynamic_states.push_back(vk::DynamicState::eDepthBoundsTestEnable);
        dynamic_states.push_back(vk::DynamicState::eDepthBounds);
    }
    if (instance.IsDynamicColorWriteMaskSupported()) {
        dynamic_states.push_back(vk::DynamicState::eColorWriteMaskEXT);
    }
    if (instance.IsVertexInputDynamicState()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputEXT);
    } else if (!sdata.vertex_bindings.empty()) {
        dynamic_states.push_back(vk::DynamicState::eVertexInputBindingStride);
    }

    const vk::PipelineDynamicStateCreateInfo dynamic_info = {
        .dynamicStateCount = static_cast<u32>(dynamic_states.size()),
        .pDynamicStates = dynamic_states.data(),
    };

    boost::container::static_vector<vk::PipelineShaderStageCreateInfo, MaxShaderStages>
        shader_stages;
    auto stage = u32(Core::Program::SwStage::Vertex);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = modules[stage],
            .pName = "main",
        });
    }
    stage = u32(Core::Program::SwStage::Geometry);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eGeometry,
            .module = modules[stage],
            .pName = "main",
        });
    }
    stage = u32(Core::Program::SwStage::TessellationControl);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationControl,
            .module = modules[stage],
            .pName = "main",
        });
    } else if (is_rect_list || is_quad_list) {
        if (!preloading) {
            const auto varyings = VaryingsOf(runtime_infos[u32(Core::Program::SwStage::Fragment)].hw.fs);
            sdata.tcs = is_quad_list ? ExtraStages::QuadControl(varyings) : ExtraStages::RectangleControl(varyings);
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationControl,
            .module = Core::Vk::CompileSPV(sdata.tcs, instance.GetDevice()),
            .pName = "main",
        });
    }
    stage = u32(Core::Program::SwStage::TessellationEval);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationEvaluation,
            .module = modules[stage],
            .pName = "main",
        });
    } else if (is_rect_list || is_quad_list) {
        if (!preloading) {
            sdata.tes = ExtraStages::CornerEvaluation(VaryingsOf(runtime_infos[u32(Core::Program::SwStage::Fragment)].hw.fs));
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eTessellationEvaluation,
            .module = Core::Vk::CompileSPV(sdata.tes, instance.GetDevice()),
            .pName = "main",
        });
    }
    stage = u32(Core::Program::SwStage::Fragment);
    if (infos[stage]) {
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = modules[stage],
            .pName = "main",
        });
    } else if (runtime_infos[u32(Core::Program::SwStage::Fragment)].hw.fs.clip_distance_emulation) {
        if (!preloading) {
            sdata.fragment = ExtraStages::ClipPixels(ClipDistancesOf(runtime_infos[u32(Core::Program::SwStage::Vertex)].hw.vs));
        }
        shader_stages.emplace_back(vk::PipelineShaderStageCreateInfo{
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = Core::Vk::CompileSPV(sdata.fragment, instance.GetDevice()),
            .pName = "main",
        });
    }

    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup_size_ci = {
        .requiredSubgroupSize = 64,
    };
    for (auto& stage : shader_stages) {
        stage.pNext = instance.IsSubgroupSize64Supported() ? &subgroup_size_ci : nullptr;
    }

    // V4 (native_vkb_graphics.cpp): our pipelines render into our depth images, whose format is the engine texture's
    const auto depth_format =
        depth_format_override != vk::Format::eUndefined
            ? depth_format_override
            : instance.GetSupportedFormat(Core::Vk::Convert::DepthFormat(key.z_format, key.stencil_format),
                                          vk::FormatFeatureFlagBits2::eDepthStencilAttachment);
    std::array<vk::Format, Core::Program::MaxColorBuffers> color_formats;
    for (s32 i = 0; i < key.num_color_attachments; ++i) {
        const auto& col_buf = key.color_buffers[i];
        const auto format = Core::Vk::Convert::SurfaceFormat(static_cast<u32>(col_buf.data_format), static_cast<u32>(col_buf.num_format));
        const auto color_format =
            instance.GetSupportedFormat(format, vk::FormatFeatureFlagBits2::eColorAttachment);
        if (!instance.IsFormatSupported(color_format,
                                        vk::FormatFeatureFlagBits2::eColorAttachment)) {
            LOG_WARNING(Render_Vulkan,
                        "color buffer format {} does not support COLOR_ATTACHMENT_BIT",
                        vk::to_string(color_format));
        }
        color_formats[i] = color_format;
    }

    std::array<vk::SampleCountFlagBits, Core::Program::MaxColorBuffers> color_samples;
    std::ranges::transform(key.color_samples, color_samples.begin(), [&instance](u8 num_samples) {
        return num_samples ? Core::Vk::Convert::NumSamples(num_samples, instance.GetColorSampleCounts())
                           : vk::SampleCountFlagBits::e1;
    });
    const vk::AttachmentSampleCountInfoAMD mixed_samples = {
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentSamples = color_samples.data(),
        .depthStencilAttachmentSamples =
            Core::Vk::Convert::NumSamples(key.depth_samples, instance.GetDepthSampleCounts()),
    };

    const vk::PipelineRenderingCreateInfo pipeline_rendering_ci = {
        .pNext = instance.IsMixedDepthSamplesSupported() ? &mixed_samples : nullptr,
        .colorAttachmentCount = key.num_color_attachments,
        .pColorAttachmentFormats = color_formats.data(),
        .depthAttachmentFormat = key.z_format != Core::Device::DepthBits::Invalid
                                     ? depth_format
                                     : vk::Format::eUndefined,
        .stencilAttachmentFormat = key.stencil_format != Core::Device::StencilBits::Invalid
                                       ? depth_format
                                       : vk::Format::eUndefined,
    };

    std::array<vk::PipelineColorBlendAttachmentState, Core::Program::MaxColorBuffers> attachments;
    for (u32 i = 0; i < key.num_color_attachments; i++) {
        const auto& control = key.blend[i];

        const auto src_color = control.src_color;
        const auto dst_color = control.dst_color;
        const auto color_blend = control.color_op;

        const auto src_alpha = control.src_alpha;
        const auto dst_alpha = control.dst_alpha;
        const auto alpha_blend = control.alpha_op;

        attachments[i] = vk::PipelineColorBlendAttachmentState{
            .blendEnable = control.enable,
            .srcColorBlendFactor = src_color,
            .dstColorBlendFactor = dst_color,
            .colorBlendOp = color_blend,
            .srcAlphaBlendFactor = src_alpha,
            .dstAlphaBlendFactor = dst_alpha,
            .alphaBlendOp = alpha_blend,
            .colorWriteMask =
                instance.IsDynamicColorWriteMaskSupported()
                    ? vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA
                    : key.write_masks[i],
        };

        // The shader squares its color output for this attachment (see PsColorBuffer), so the
        // factors must not scale the operands again.
        if (key.color_buffers[i].blend_self_scale) {
            LOG_WARNING(
                Render_Vulkan,
                "Emulating scaled min/max blend with squared shader output on attachment {}", i);
            attachments[i].srcColorBlendFactor = vk::BlendFactor::eOne;
            attachments[i].dstColorBlendFactor = vk::BlendFactor::eOne;
        }

        // On GCN GPU there is an additional mask which allows to control color components exported
        // from a pixel shader. A situation possible, when the game may mask out the alpha channel,
        // while it is still need to be used in blending ops. For such cases, HW will default alpha
        // to 1 and perform the blending, while shader normally outputs 0 in the last component.
        // Unfortunatelly, Vulkan doesn't provide any control on blend inputs, so below we detecting
        // such cases and override alpha value in order to emulate HW behaviour.
        const auto has_alpha_masked_out = ((key.alpha_not_exported >> i) & 1) != 0;
        const auto has_src_alpha_in_src_blend = src_color == vk::BlendFactor::eSrcAlpha ||
                                                src_color == vk::BlendFactor::eOneMinusSrcAlpha;
        const auto has_src_alpha_in_dst_blend = dst_color == vk::BlendFactor::eSrcAlpha ||
                                                dst_color == vk::BlendFactor::eOneMinusSrcAlpha;
        if (has_alpha_masked_out && has_src_alpha_in_src_blend) {
            attachments[i].srcColorBlendFactor = src_color == vk::BlendFactor::eSrcAlpha
                                                     ? vk::BlendFactor::eOne
                                                     : vk::BlendFactor::eZero; // 1-A
        }
        if (has_alpha_masked_out && has_src_alpha_in_dst_blend) {
            attachments[i].dstColorBlendFactor = dst_color == vk::BlendFactor::eSrcAlpha
                                                     ? vk::BlendFactor::eOne
                                                     : vk::BlendFactor::eZero; // 1-A
        }

        auto& attachment = attachments[i];
        Core::Vk::Convert::NormalizeMinMaxBlend(attachment.colorBlendOp, attachment.srcColorBlendFactor,
                                            attachment.dstColorBlendFactor,
                                            Core::Device::StaysBelowOne(static_cast<u32>(key.color_buffers[i].num_format)));
        Core::Vk::Convert::NormalizeMinMaxBlend(attachment.alphaBlendOp, attachment.srcAlphaBlendFactor,
                                            attachment.dstAlphaBlendFactor,
                                            Core::Device::StaysBelowOne(static_cast<u32>(key.color_buffers[i].num_format)));

        const auto color_scaled_min_max =
            (attachment.colorBlendOp == vk::BlendOp::eMin ||
             attachment.colorBlendOp == vk::BlendOp::eMax) &&
            (attachment.srcColorBlendFactor != vk::BlendFactor::eOne ||
             attachment.dstColorBlendFactor != vk::BlendFactor::eOne);
        const auto alpha_scaled_min_max =
            (attachment.alphaBlendOp == vk::BlendOp::eMin ||
             attachment.alphaBlendOp == vk::BlendOp::eMax) &&
            (attachment.srcAlphaBlendFactor != vk::BlendFactor::eOne ||
             attachment.dstAlphaBlendFactor != vk::BlendFactor::eOne);
        if (control.enable && (color_scaled_min_max || alpha_scaled_min_max)) {
            LOG_WARNING(
                Render_Vulkan,
                "Unimplemented use of min/max blend op with blend factor not equal to one.");
        }
    }

    const vk::PipelineColorBlendStateCreateInfo color_blending = {
        .logicOpEnable = instance.IsLogicOpSupported() && key.logic_op_enable,
        .logicOp = key.logic_op,
        .attachmentCount = key.num_color_attachments,
        .pAttachments = attachments.data(),
        .blendConstants = std::array{1.0f, 1.0f, 1.0f, 1.0f},
    };

    // Required by spec unless VK_EXT_extended_dynamic_state3 is supported.
    // In practice, we use dynamic state for all of it.
    constexpr vk::PipelineDepthStencilStateCreateInfo depth_stencil_info = {};

    const vk::GraphicsPipelineCreateInfo pipeline_info = {
        .pNext = &pipeline_rendering_ci,
        .stageCount = static_cast<u32>(shader_stages.size()),
        .pStages = shader_stages.data(),
        .pVertexInputState = !instance.IsVertexInputDynamicState() ? &vertex_input_info : nullptr,
        .pInputAssemblyState = &input_assembly,
        .pTessellationState = &tessellation_state,
        .pViewportState = &viewport_info,
        .pRasterizationState = &raster_chain.get(),
        .pMultisampleState = &sdata.multisampling,
        .pDepthStencilState =
            !instance.IsExtendedDynamicState3Supported() ? &depth_stencil_info : nullptr,
        .pColorBlendState = &color_blending,
        .pDynamicState = &dynamic_info,
        .layout = *pipeline_layout,
    };

    if (ready) { // tlg: the pipeline warm-up made this very pipeline (same key, stages and layout definition) and kept it: no second driver make
        pipeline = vk::UniquePipeline{ready, vk::UniqueHandleTraits<vk::Pipeline, VULKAN_HPP_DEFAULT_DISPATCHER_TYPE>::deleter{device}};
        shared_handle = true; // the warm-up's store owns it
        return;
    }
    const bool forced = Forced(Step::Pipeline, stages);
    auto making = Core::Vkb::PipelineWarm::MakingPipeline();
    auto [pipeline_result, pipe] = forced ? vk::ResultValue<vk::UniquePipeline>{vk::Result::eErrorInitializationFailed, {}}
                                          : device.createGraphicsPipelineUnique(pipeline_cache, pipeline_info);
    if (making) {
        making.unlock();
    }
    if (pipeline_result != vk::Result::eSuccess) {
        Refused("pipeline", debug_str, pipeline_result, forced);
        return;
    }
    pipeline = std::move(pipe);
    Core::Vk::SetObjectName(device, *pipeline, "Graphics Pipeline {}", debug_str);
}

GraphicsPipeline::~GraphicsPipeline() {
    if (shared_handle) {
        (void)pipeline.release();
    }
}

template <typename Attribute, typename Binding>
void GraphicsPipeline::GetVertexInputs(
    VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
    VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
    VertexInputs<Core::NativeDesc::BufferDesc>& guest_buffers, u32 step_rate_0, u32 step_rate_1) const {
    using InstanceIdType = Core::Program::VertexAttribute::InstanceIdType;
    if (fetch_shader.Empty() || fetch_shader.attributes.empty()) {
        return;
    }
    const auto& vs_info = GetStage(Core::Program::SwStage::Vertex);
    for (u32 semantic = 0; semantic < fetch_shader.attributes.size(); ++semantic) {
        const auto& attrib = fetch_shader.attributes[semantic];
        const auto step_rate = attrib.GetStepRate();
        // the one decode of the vertex descriptor: the host reads the plain description from here on
        const Core::Device::VertexInput input = Core::Device::DescribeVertexInput(attrib, vs_info);
        const Core::NativeDesc::BufferDesc& buffer = input.buffer;
        attributes.push_back(Attribute{
            .location = semantic,
            .binding = semantic,
            .format = Core::Vk::Convert::SurfaceFormat(input.data_format, input.number_format),
            .offset = 0,
        });
        bindings.push_back(Binding{
            .binding = semantic,
            .stride = buffer.stride,
            .inputRate = step_rate == InstanceIdType::None ? vk::VertexInputRate::eVertex
                                                           : vk::VertexInputRate::eInstance,
        });
        const u32 divisor = step_rate == InstanceIdType::OverStepRate0
                                ? step_rate_0
                                : (step_rate == InstanceIdType::OverStepRate1 ? step_rate_1 : 1);
        if constexpr (std::is_same_v<Binding, vk::VertexInputBindingDescription2EXT>) {
            bindings.back().divisor = divisor;
        } else if (step_rate != InstanceIdType::None) {
            divisors.push_back(vk::VertexInputBindingDivisorDescriptionEXT{
                .binding = semantic,
                .divisor = divisor,
            });
        }
        guest_buffers.emplace_back(buffer);
    }
}

void GraphicsPipeline::BuildDescSetLayout(bool preloading) {
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    u32 binding{};

    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const auto stage_bit = LogicalStageToStageBit[u32(stage->sw_stage)];
        for (u32 k = 0; k < stage->buffers.size(); ++k) {
            bindings.push_back({
                .binding = binding++,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .descriptorCount = 1,
                .stageFlags = stage_bit,
            });
        }
        for (const auto& image : stage->images) {
            const u32 num_bindings = Core::Device::PictureCount(image, *stage);
            bindings.push_back({
                .binding = binding,
                .descriptorType = image.is_written ? vk::DescriptorType::eStorageImage
                                                   : vk::DescriptorType::eSampledImage,
                .descriptorCount = num_bindings,
                .stageFlags = stage_bit,
            });
            binding += num_bindings;
        }
        for (u32 k = 0; k < stage->samplers.size(); ++k) {
            bindings.push_back({
                .binding = binding++,
                .descriptorType = vk::DescriptorType::eSampler,
                .descriptorCount = 1,
                .stageFlags = stage_bit,
            });
        }
    }
    uses_push_descriptors = binding < instance.MaxPushDescriptors();
    const auto flags = uses_push_descriptors
                           ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                           : vk::DescriptorSetLayoutCreateFlagBits{};
    const vk::DescriptorSetLayoutCreateInfo desc_layout_ci = {
        .flags = flags,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    };
    const bool forced = Forced(Step::SetLayout, stages);
    auto [layout_result, layout] = forced ? vk::ResultValue<vk::UniqueDescriptorSetLayout>{vk::Result::eErrorInitializationFailed, {}}
                                          : instance.GetDevice().createDescriptorSetLayoutUnique(desc_layout_ci);
    if (layout_result != vk::Result::eSuccess) { // desc_layout stays empty: the constructor makes no pipeline
        Refused("descriptor set layout", GetDebugString(), layout_result, forced);
        return;
    }
    desc_layout = std::move(layout);
}

} // namespace VkbVulkan::Vkb
