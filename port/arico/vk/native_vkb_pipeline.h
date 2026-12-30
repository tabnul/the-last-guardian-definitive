// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// VKB: the backend's own graphics pipeline (our vk_graphics_pipeline from tlg-pc-port-hayato, moved to VkbVulkan::Vkb);
// their renderer keeps video_core/renderer_vulkan/vk_graphics_pipeline.h.

#include "arico/device/native_primitive.h"

#include <boost/container/static_vector.hpp>
#include <xxhash.h>

#include "arico/device/native_desc.h"
#include "arico/device/vertex_layout.h"
#include "arico/device/stage_program.h"
#include "arico/vk/vk_fixed_state.h"
#include "arico/vk/vk_pipeline.h"

namespace Core::Vk {
class Context;
}

namespace VkbVulkan::Vkb {

using Core::Vk::AllGraphicsStageBits;
using Core::Vk::Pipeline;

static constexpr u32 MaxShaderStages = static_cast<u32>(Core::Program::SwStage::NumLogicalStages);
static constexpr u32 MaxVertexBufferCount = 32;

template <typename T>
using VertexInputs = boost::container::static_vector<T, MaxVertexBufferCount>;

struct GraphicsPipelineKey {
    std::array<size_t, MaxShaderStages> stage_hashes;
    std::array<vk::Format, MaxVertexBufferCount> vertex_buffer_formats;
    u32 patch_control_points;
    u32 num_color_attachments;
    std::array<Core::Program::PsColorBuffer, Core::Program::MaxColorBuffers> color_buffers;
    std::array<BlendTarget, Core::Program::MaxColorBuffers> blend;
    std::array<vk::ColorComponentFlags, Core::Program::MaxColorBuffers> write_masks;
    vk::LogicOp logic_op;
    vk::PolygonMode polygon_mode;
    u8 alpha_not_exported;
    u8 logic_op_enable;
    u8 num_samples;
    u8 depth_samples;
    std::array<u8, Core::Program::MaxColorBuffers> color_samples;
    u32 mrt_mask;
    struct {
        Core::Device::DepthBits z_format : 2;
        Core::Device::StencilBits stencil_format : 1;
        u32 depth_clamp_enable : 1;
    };
    struct {
        Core::NativePrimitive::Kind prim_type : 5;
        u32 negative_one_to_one : 1;
        u32 provoking_first : 1;
        u32 depth_clip_enable : 1;
    };

    GraphicsPipelineKey() {
        std::memset(this, 0, sizeof(*this));
    }

    bool operator==(const GraphicsPipelineKey& key) const noexcept {
        return std::memcmp(this, &key, sizeof(key)) == 0;
    }

};

class GraphicsPipeline : public Pipeline {
public:
    struct SerializationSupport {
        VertexInputs<vk::VertexInputAttributeDescription> vertex_attributes{};
        VertexInputs<vk::VertexInputBindingDescription> vertex_bindings{};
        VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT> divisors{};
        vk::PipelineMultisampleStateCreateInfo multisampling{};
        std::vector<u32> tcs{};
        std::vector<u32> tes{};
        std::vector<u32> fragment{};
    };

    GraphicsPipeline(const Core::Vk::Context& instance, const GraphicsPipelineKey& key,
                     vk::PipelineCache pipeline_cache,
                     std::span<const Core::Program::StageInfo*, MaxShaderStages> stages,
                     std::span<const Core::Program::RuntimeInfo, MaxShaderStages> runtime_infos,
                     const Core::Program::VertexLayout* fetch_shader,
                     std::span<const vk::ShaderModule> modules, SerializationSupport& sdata,
                     bool preloading, vk::Format depth_format_override = vk::Format::eUndefined,
                     vk::DescriptorSetLayout global_layout = {},
                     vk::Pipeline ready = {}); ///< scene on the GPU R2: set 0 is the global set (record mode)
    /// tlg: gives the pipeline handle away (the pipeline warm-up keeps it for the draw that asks for this pipeline); Handle() is null after it
    [[nodiscard]] vk::Pipeline ReleaseHandle() noexcept {
        return pipeline.release();
    }
    /// tlg: the handle belongs to the pipeline warm-up's store (several variants of one pipeline share it): not destroyed with this object
    void MarkShared() noexcept {
        shared_handle = true;
    }

    ~GraphicsPipeline();

    const Core::Program::VertexLayout& GetFetchShader() const noexcept {
        return fetch_shader;
    }

    const GraphicsPipelineKey& GetGraphicsKey() const {
        return key;
    }

    /// Gets the attributes and bindings for vertex inputs.
    template <typename Attribute, typename Binding>
    void GetVertexInputs(VertexInputs<Attribute>& attributes, VertexInputs<Binding>& bindings,
                         VertexInputs<vk::VertexInputBindingDivisorDescriptionEXT>& divisors,
                         VertexInputs<Core::NativeDesc::BufferDesc>& guest_buffers, u32 step_rate_0,
                         u32 step_rate_1) const;

private:
    bool shared_handle = false; ///< tlg: see MarkShared
    void BuildDescSetLayout(bool preloading);

private:
    GraphicsPipelineKey key;
    Core::Program::VertexLayout fetch_shader{};
};

struct ClipDistanceShaderKey {
    std::array<std::tuple<u8, u8>, 8> clip_locations;

    bool operator==(const ClipDistanceShaderKey& key) const noexcept {
        return std::memcmp(this, &key, sizeof(key)) == 0;
    }
};

} // namespace VkbVulkan::Vkb

template <>
struct std::hash<VkbVulkan::Vkb::GraphicsPipelineKey> {
    std::size_t operator()(const VkbVulkan::Vkb::GraphicsPipelineKey& key) const noexcept {
        return XXH3_64bits(&key, sizeof(key));
    }
};

template <>
struct std::hash<VkbVulkan::Vkb::ClipDistanceShaderKey> {
    std::size_t operator()(const VkbVulkan::Vkb::ClipDistanceShaderKey& key) const noexcept {
        return XXH3_64bits(&key, sizeof(key));
    }
};
