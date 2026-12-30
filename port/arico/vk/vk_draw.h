// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <nlohmann/json.hpp>
#include <vector>

#include "arico/device/device_interface.h"
#include "arico/vk/vk_common.h"
#include "arico/vk/vk_places.h"

/// The draws of the draw path: finds what a draw has bound in our own stores, and records it into the frame's command stream.
namespace Core::Device::Draws {

/// One of the two shaders of a pipeline
struct Stage {
    u64 hash{};
    std::vector<BufferPlace> buffers;
    std::vector<ImagePlace> images;
    std::vector<SamplerPlace> samplers;
    u32 row_start{}; ///< record mode: its first entry in the draw's row
};
/// An input of the vertex shader
struct VertexInput {
    bool known{};
    u32 element{};       ///< of the vertex layout
    u64 offset{};        ///< bytes, on top of the element's own
    vk::Format format{}; ///< undefined: what the layout says
    vk::VertexInputRate rate{};
    u32 divisor{1};
};
/// A translated pair of shaders with their pipeline. The pipeline's one descriptor set holds the pixel shader's buffers, images and samplers, then the vertex shader's.
struct Program {
    vk::Pipeline pipeline{};
    vk::PipelineLayout layout{};
    vk::DescriptorSetLayout set_layout{};
    bool push_descriptors{}; ///< the bindings fit in the command buffer itself: no descriptor set is needed
    Stage vertex, pixel;
    bool has_pixel{};
    std::vector<VertexInput> inputs;
    std::array<vk::Format, 8> color_formats{};
    u32 color_count{};
    u32 color_mask{}; ///< bit per colour target the pixel shader writes
    std::array<vk::ColorComponentFlags, 8> write_masks{};
    bool depth{}, stencil{};
    bool card_adds_first_vertex{}; ///< false: the vertex shader adds the first vertex itself
    bool rows{};                   ///< record mode: every resource goes through the global set and the draw's row
    u32 row_words{};
    bool hdr_output{}; ///< the game's last pass with HDR on
};

[[nodiscard]] Result Run(const DrawState& state, const DrawArguments& arguments);
/// The thread's open batch goes into the frame's command stream (the end of a pass)
void Flush();
/// How often each reason kept a draw from being recorded; every reason is there, also at 0
[[nodiscard]] nlohmann::json Refusals();
void Publish();

} // namespace Core::Device::Draws
