// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "arico/device/native_desc.h"
#include "arico/diag/trace_fields.h"
#include "arico/vk/vk_dispatch.h"
#include "arico/vk/vk_draw.h"

/// What a Program block of a recorded frame holds: a pipeline's recipe (everything it was made from, the shaders in their translated form), then what the draw path knows of the
/// program (`Draws::Program` or `Dispatches::Program`, without the card's own handles).
namespace Core::Trace {

/// A list of plain items: their number, then their bytes
template <class IO, class T>
    requires std::is_trivially_copyable_v<T>
void Many(IO& io, std::vector<T>& items) {
    if constexpr (IO::Reads) {
        u32 count = 0;
        io.Raw(count);
        const u8* const from = io.Take(u64{count} * sizeof(T));
        items.resize(from != nullptr ? count : 0);
        if (!items.empty()) {
            std::memcpy(items.data(), from, items.size() * sizeof(T));
        }
    } else {
        io.Raw(static_cast<u32>(items.size()));
        io.Bytes(items.data(), items.size() * sizeof(T));
    }
}
/// A list of structs with fields of their own
template <class IO, class T>
void Each(IO& io, std::vector<T>& items) {
    if constexpr (IO::Reads) {
        u32 count = 0;
        io.Raw(count);
        items.clear();
        for (u32 i = 0; i < count && io.Ok(); ++i) {
            Fields(io, items.emplace_back());
        }
    } else {
        io.Raw(static_cast<u32>(items.size()));
        for (T& item : items) {
            Fields(io, item);
        }
    }
}

struct SetBinding {
    u32 binding{}, type{}, count{}, stages{};
};
struct SetLayoutRecipe {
    u32 flags{};
    std::vector<SetBinding> bindings;
};
struct LayoutRecipe {
    SetLayoutRecipe set;
    std::vector<VkPushConstantRange> constants;
};
using Code = std::shared_ptr<const std::vector<u32>>;
struct StageRecipe {
    u32 flags{}, stage{}, subgroup{}; ///< `subgroup`: the size asked for, 0: none
    std::vector<char> entry;          ///< the entry point's name
    Code code;                        ///< SPIR-V
};
struct GraphicsRecipe {
    bool has_vertex_input{}; ///< false: the card takes it with each draw
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;
    std::vector<VkVertexInputBindingDivisorDescriptionEXT> divisors;
    u32 topology{};
    bool restart{};
    u32 patch_points{};
    u32 viewports{}, scissors{};
    bool has_clip_control{}, negative_one_to_one{};
    bool depth_clamp{}, discard{};
    u32 polygon{}, cull{}, front{};
    float line_width{};
    bool has_provoking{}, has_depth_clip{}, depth_clip{};
    u32 provoking{};
    u32 samples{};
    bool sample_shading{}, alpha_to_coverage{}, alpha_to_one{};
    float min_shading{};
    bool has_depth_stencil{}; ///< then all of it is off: it is set with each draw
    bool logic{};
    u32 logic_op{};
    std::vector<VkPipelineColorBlendAttachmentState> blend;
    std::array<float, 4> blend_constants{};
    std::vector<u32> dynamic;
    std::vector<u32> color_formats;
    u32 depth_format{}, stencil_format{};
    std::vector<u32> color_samples; ///< empty: the same number for every target
    u32 depth_samples{};
};
struct Recipe {
    bool compute{};
    LayoutRecipe layout;
    std::vector<StageRecipe> stages;
    GraphicsRecipe graphics;
};

template <class IO>
void Fields(IO& io, StageRecipe& v) {
    Row(io, v.flags, v.stage, v.subgroup);
    Many(io, v.entry);
    if constexpr (IO::Reads) {
        auto code = std::make_shared<std::vector<u32>>();
        Many(io, *code);
        v.code = std::move(code);
    } else {
        Many(io, const_cast<std::vector<u32>&>(*v.code)); // (writing does not change it)
    }
}
template <class IO>
void Fields(IO& io, GraphicsRecipe& v) {
    Row(io, v.has_vertex_input);
    Many(io, v.bindings), Many(io, v.attributes), Many(io, v.divisors);
    Row(io, v.topology, v.restart, v.patch_points, v.viewports, v.scissors, v.has_clip_control, v.negative_one_to_one, v.depth_clamp, v.discard, v.polygon, v.cull, v.front,
        v.line_width, v.has_provoking, v.has_depth_clip, v.depth_clip, v.provoking, v.samples, v.sample_shading, v.alpha_to_coverage, v.alpha_to_one, v.min_shading,
        v.has_depth_stencil, v.logic, v.logic_op);
    Many(io, v.blend);
    Row(io, v.blend_constants);
    Many(io, v.dynamic), Many(io, v.color_formats);
    Row(io, v.depth_format, v.stencil_format);
    Many(io, v.color_samples);
    Row(io, v.depth_samples);
}
template <class IO>
void Fields(IO& io, Recipe& v) {
    Row(io, v.compute, v.layout.set.flags);
    Many(io, v.layout.set.bindings), Many(io, v.layout.constants);
    Each(io, v.stages);
    if (!v.compute) {
        Fields(io, v.graphics);
    }
}

template <class IO>
void Fields(IO& io, Device::BufferPlace& v) { Row(io, v.from, v.slot.kind, v.slot.slot, v.constants, v.written); }
template <class IO>
void Fields(IO& io, Device::ImagePlace& v) { Row(io, v.known, v.slot.kind, v.slot.slot, v.shape, v.written, v.array_key); }
template <class IO>
void Fields(IO& io, Device::SamplerPlace& v) {
    static_assert(std::has_unique_object_representations_v<NativeDesc::SamplerDesc> || std::is_trivially_copyable_v<NativeDesc::SamplerDesc>);
    bool own = v.constant != nullptr;
    Row(io, v.known, v.slot, v.compare, own);
    if constexpr (IO::Reads) {
        v.constant = nullptr;
        if (own) {
            static std::deque<NativeDesc::SamplerDesc> kept; // (a place only points at it; it lives for the whole run, as in the game)
            io.Raw(kept.emplace_back());
            v.constant = &kept.back();
        }
    } else if (own) {
        io.Raw(*v.constant);
    }
}
template <class IO>
void Fields(IO& io, Core::Program::WriteWindow::Window& v) {
    Row(io, v.valid, v.a_wg, v.a_lid, v.k, v.cb_binding, v.cb_index, v.c_min, v.c_max, v.guarded, v.guard_immediate, v.guard_signed, v.guard_binding, v.guard_index, v.guard_value);
}
template <class IO>
void Fields(IO& io, Device::Draws::Stage& v) {
    Row(io, v.hash);
    Each(io, v.buffers), Each(io, v.images), Each(io, v.samplers);
    Row(io, v.row_start);
}
template <class IO>
void Fields(IO& io, Device::Draws::VertexInput& v) { Row(io, v.known, v.element, v.offset, v.format, v.rate, v.divisor); }
/// Without the handles, and without the quicker form's fields: a replay has none
template <class IO>
void Fields(IO& io, Device::Draws::Program& v) {
    Row(io, v.push_descriptors, v.vertex, v.pixel, v.has_pixel);
    Each(io, v.inputs);
    Row(io, v.color_formats, v.color_count, v.color_mask);
    for (vk::ColorComponentFlags& mask : v.write_masks) {
        io.Raw(mask);
    }
    Row(io, v.depth, v.stencil, v.card_adds_first_vertex, v.hdr_output);
}
template <class IO>
void Fields(IO& io, Device::Dispatches::Program& v) {
    Row(io, v.hash);
    Each(io, v.buffers), Each(io, v.images), Each(io, v.samplers), Each(io, v.windows);
    Row(io, v.group_width, v.shared_bytes, v.wide_groups, v.async, v.arrays);
}

} // namespace Core::Trace
