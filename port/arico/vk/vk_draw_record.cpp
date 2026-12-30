// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_draw_record.h"

#include <algorithm>
#include <cstring>

#include "arico/diag/switch_reader.h"
#include "arico/vk/native_vkb_indexed.h"
#include "arico/tracker/draw_rules.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_fixed_state.h"

namespace Core::Device::Draws {

namespace {

using Vkb::Stream::Pass;

/// The same stages the pipeline layouts name
constexpr vk::ShaderStageFlags AllStages = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eTessellationControl | vk::ShaderStageFlagBits::eTessellationEvaluation |
                                           vk::ShaderStageFlagBits::eGeometry | vk::ShaderStageFlagBits::eFragment;

template <class T>
bool SameBytes(const T& a, const T& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0);
}

/// Debug: every draw sets everything again
bool Everything() {
    static const bool on = Diag::On("TLG_VKB_ALL_STATE", false, Diag::Off::NotOne);
    return on;
}

/// Returns the first viewport as sent
vk::Viewport SendViewports(vk::CommandBuffer cmd, const Vk::Context& card, const VkbVulkan::FixedState& fixed, bool jittered, const std::array<float, 2>& jitter) {
    const u32 count = std::max(fixed.viewport_count, 1u);
    auto viewports = fixed.viewports;
    for (u32 i = 0; i < count; ++i) {
        vk::Viewport& viewport = viewports[i];
        if (!card.IsDepthRangeUnrestrictedSupported()) {
            viewport.minDepth = std::max(viewport.minDepth, 0.f);
            viewport.maxDepth = std::min(viewport.maxDepth, 1.f);
        }
        if (fixed.clip_disabled && !fixed.viewport_empty) { // the shader works in screen coordinates itself
            viewport.x = viewport.y = 0.f;
            viewport.width = static_cast<float>(std::min(card.GetMaxViewportWidth(), 16384u));
            viewport.height = static_cast<float>(std::min(card.GetMaxViewportHeight(), 16384u));
        } else if (jittered && fixed.clip_disabled) {
            viewport.x += jitter[0];
            viewport.y += jitter[1];
        }
    }
    cmd.setViewportWithCount(vk::ArrayProxy<const vk::Viewport>{count, viewports.data()});
    cmd.setScissorWithCount(vk::ArrayProxy<const vk::Rect2D>{count, fixed.scissors.data()});
    return viewports[0];
}

void SendDepth(vk::CommandBuffer cmd, const Vk::Context& card, const VkbVulkan::FixedState& fixed, bool has_depth) {
    const bool test = fixed.depth_test && fixed.depth_target && has_depth;
    cmd.setDepthTestEnable(test);
    cmd.setDepthWriteEnable(test && fixed.depth_write && !fixed.depth_clear);
    cmd.setDepthCompareOp(test ? fixed.depth_compare : vk::CompareOp::eAlways);
    if (card.IsDepthBoundsSupported()) {
        cmd.setDepthBoundsTestEnable(fixed.depth_bounds_test && has_depth);
        cmd.setDepthBounds(fixed.depth_bounds_min, fixed.depth_bounds_max);
    }
    cmd.setDepthBiasEnable(fixed.depth_bias);
    cmd.setDepthBias(fixed.depth_bias_constant, fixed.depth_bias_clamp, fixed.depth_bias_slope);
}

void SendStencil(vk::CommandBuffer cmd, const VkbVulkan::FixedState& fixed, bool has_stencil) {
    cmd.setStencilTestEnable(fixed.stencil_test && fixed.stencil_target && has_stencil);
    const std::array faces{vk::StencilFaceFlags{vk::StencilFaceFlagBits::eFront}, vk::StencilFaceFlags{vk::StencilFaceFlagBits::eBack}};
    const std::array ops{&fixed.stencil_front_ops, &fixed.stencil_back_ops};
    for (u32 i = 0; i < faces.size(); ++i) {
        cmd.setStencilOp(faces[i], ops[i]->fail_op, ops[i]->pass_op, ops[i]->depth_fail_op, ops[i]->compare_op);
        cmd.setStencilReference(faces[i], fixed.stencil_reference[i]);
        cmd.setStencilWriteMask(faces[i], fixed.stencil_clear ? 0u : fixed.stencil_write_mask[i]);
        cmd.setStencilCompareMask(faces[i], fixed.stencil_compare_mask[i]);
    }
}

/// What the pass meter wants to know of a draw: the tests it runs and what it writes
u32 MeterFlags(const VkbVulkan::FixedState& fixed, const Pass& pass) {
    const bool has_depth = static_cast<bool>(pass.depth);
    const bool test = fixed.depth_test && fixed.depth_target && has_depth;
    return (has_depth ? 1u : 0u) | (pass.depth_has_stencil ? 2u : 0u) | (test ? 4u : 0u) | (fixed.stencil_test && fixed.stencil_target && pass.depth_has_stencil ? 8u : 0u) |
           (fixed.depth_bounds_test && has_depth ? 16u : 0u) | (test && fixed.depth_write && !fixed.depth_clear ? 32u : 0u);
}

} // namespace

Recorder& Recorder::For(vk::CommandBuffer cmd) {
    thread_local Recorder recorder;
    const u64 generation = Vkb::Stream::RecordingGeneration();
    if (recorder.cmd != cmd || recorder.generation != generation) {
        recorder.global_set = false;
        recorder.Forget();
        recorder.cmd = cmd, recorder.generation = generation;
    } else if (Everything()) {
        recorder.Forget();
    }
    return recorder;
}

void Recorder::Forget() {
    pipeline = vk::Pipeline{};
    look = {};
    pass_kind = ~0ull;
    vertex_known = false;
    vertex.buffers.clear(), vertex.offsets.clear();
    index = vk::Buffer{}, index_offset = ~0ull;
}

void Recorder::Pipeline(const Program& program) {
    if (pipeline != program.pipeline) {
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, program.pipeline);
        pipeline = program.pipeline;
    }
}

void Recorder::GlobalSet(const Program& program) {
    if (!global_set) {
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, program.layout, 0, Vkb::Indexed::Set(), {});
        global_set = true;
    }
}

void Recorder::SendSettings(const Look& next, const Pass& pass) {
    const Vk::Context& card = Vkb::Device::Instance();
    const VkbVulkan::FixedState& fixed = *next.fixed;
    const vk::Viewport viewport = SendViewports(cmd, card, fixed, next.jittered, next.jitter);
    Vkb::Stream::NotePassDraw(MeterFlags(fixed, pass), next.program->pixel.hash, static_cast<u32>(next.program->color_formats[0]), viewport, fixed.scissors[0]);
    SendDepth(cmd, card, fixed, static_cast<bool>(pass.depth));
    SendStencil(cmd, fixed, pass.depth_has_stencil);
    cmd.setCullMode(fixed.cull_mode);
    cmd.setFrontFace(fixed.front_face);
    // a restart index in a list is a feature of its own, which a card may not have
    cmd.setPrimitiveRestartEnable(fixed.primitive_restart && (card.IsListRestartSupported() || !fixed.list_topology) &&
                                  (card.IsPatchListRestartSupported() || !fixed.patch_list_topology));
    cmd.setRasterizerDiscardEnable(fixed.rasterizer_discard);
    cmd.setLineWidth(1.f);
    cmd.setBlendConstants(fixed.blend_constants.data());
    if (card.IsDynamicColorWriteMaskSupported() && pass.color_count != 0) {
        cmd.setColorWriteMaskEXT(0, vk::ArrayProxy<const vk::ColorComponentFlags>{pass.color_count, next.program->write_masks.data()});
    }
}

void Recorder::Settings(const Look& next, const Pass& pass, const Pass& drawn) {
    const u64 kind = (pass.depth ? 1u : 0u) | (pass.depth_has_stencil ? 2u : 0u) | static_cast<u64>(pass.color_count) << 2;
    const bool same = pass_kind == kind && look.fixed == next.fixed && look.program != nullptr &&
                      (look.program == next.program || look.program->write_masks == next.program->write_masks) && look.jittered == next.jittered && look.jitter == next.jitter;
    if (same && Vkb::Stream::StampsLean()) { // the pass meter wants to hear of every draw
        return;
    }
    SendSettings(next, drawn);
    look = next, pass_kind = kind;
}

void Recorder::VertexInputs(const Inputs& next) {
    if (!vertex_known || !SameBytes(vertex.bindings, next.bindings) || !SameBytes(vertex.attributes, next.attributes)) {
        cmd.setVertexInputEXT(next.bindings, next.attributes);
        vertex.bindings = next.bindings, vertex.attributes = next.attributes;
        vertex_known = true;
    }
    if (!next.buffers.empty() && (!SameBytes(vertex.buffers, next.buffers) || !SameBytes(vertex.offsets, next.offsets))) {
        cmd.bindVertexBuffers(0, next.buffers, next.offsets);
        vertex.buffers = next.buffers, vertex.offsets = next.offsets;
    }
}

void Recorder::Index(vk::Buffer buffer, u64 offset, vk::IndexType type) {
    if (index != buffer || index_offset != offset || index_type != type) {
        cmd.bindIndexBuffer(buffer, offset, type);
        index = buffer, index_offset = offset, index_type = type;
    }
}

void Recorder::Push(const Look& next, ShaderInputs inputs) {
    // The antialiasing moves the picture by a part of a pixel. A draw that is clipped to its viewport does it in the vertex shader: with a moved viewport some cards leave
    // the last row or column unwritten. Any other draw keeps its screen transform and gets a moved viewport.
    if (const VkbVulkan::FixedState& fixed = *next.fixed; !fixed.clip_disabled) {
        const auto shift = next.jittered ? Tracker::ClipShift(next.jitter, fixed.viewports[0].width, fixed.viewports[0].height) : std::array<float, 2>{};
        inputs.x_offset = shift[0], inputs.y_offset = shift[1];
    }
    cmd.pushConstants(next.program->layout, AllStages, 0, sizeof(inputs), &inputs);
}

} // namespace Core::Device::Draws
