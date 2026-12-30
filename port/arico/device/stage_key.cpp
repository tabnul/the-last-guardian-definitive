// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/stage_key.h"

#include "arico/device/stage_descriptors.h"

namespace Core::Program {
namespace {

bool IsTessellation(SwStage stage) {
    return stage == SwStage::TessellationControl || stage == SwStage::TessellationEval;
}

void Fill(VertexInputKey& key, const VertexAttribute& input, const Ps4Layout::Buffer& bound,
          const RuntimeInfo& state) {
    using Step = VertexAttribute::InstanceIdType;
    switch (input.GetStepRate()) {
    case Step::None: break;
    case Step::OverStepRate0: key.divisor = state.sw.vs.step_rate_0; break;
    case Step::OverStepRate1: key.divisor = state.sw.vs.step_rate_1; break;
    default: key.divisor = 1; break;
    }
    key.num_class = Ps4Layout::GetNumberClass(bound.GetNumberFmt());
    key.dst_select = bound.DstSelect();
}

void Fill(BufferKey& key, const BufferResource& buffer, const Ps4Layout::Buffer& bound,
          const StageInfo&) {
    key.stride = bound.GetStride();
    key.is_formatted = buffer.is_formatted;
    key.swizzle_enable = bound.swizzle_enable;
    if (key.is_formatted) {
        key.data_format = static_cast<u32>(bound.GetDataFmt());
        key.num_format = static_cast<u32>(bound.GetNumberFmt());
        key.dst_select = bound.DstSelect();
        key.num_conversion = bound.GetNumberConversion();
    }
    if (key.swizzle_enable) {
        key.index_stride = bound.index_stride;
        key.element_size = bound.element_size;
    }
}

void Fill(ImageBindingKey& key, const ImageResource& image, const Ps4Layout::Image& bound,
          const StageInfo& program) {
    const auto numbers = bound.GetNumberFmt();
    key.type = static_cast<u64>(bound.GetViewType(image.is_array));
    key.is_integer = Ps4Layout::IsInteger(numbers);
    key.is_storage = image.is_written;
    if (key.is_storage) {
        key.dst_select = bound.DstSelect();
    } else {
        key.is_srgb = numbers == Ps4Layout::NumberFormat::Srgb;
    }
    key.num_conversion = bound.GetNumberConversion();
    key.num_bindings = image.NumBindings(program);
}

void Fill(FMaskKey& key, const FMaskResource&, const Ps4Layout::Image& bound, const StageInfo&) {
    key.width = bound.width;
    key.height = bound.height;
}

void Fill(SamplerKey& key, const SamplerResource&, const Ps4Layout::Sampler& bound,
          const StageInfo&) {
    key.force_unnormalized = bound.force_unnormalized;
    key.force_degamma = bound.force_degamma;
}

/// One key per entry of `resources`; an entry with nothing bound keeps the empty key. `bound`
/// hears about every entry, in order.
template <typename Keys, typename Resources, typename Bound>
void FillAll(Keys& keys, const Resources& resources, const StageInfo& program, Bound&& bound) {
    for (const auto& resource : resources) {
        auto& key = keys.emplace_back();
        const auto sharp = resource.GetSharp(program);
        if (sharp) {
            Fill(key, resource, sharp, program);
        }
        bound(static_cast<bool>(sharp));
    }
}

/// Compares the kept keys with what is bound now. An entry with nothing bound is skipped, or
/// with `empty_counts` compared as the empty key. `any` becomes true when one is bound.
template <typename Keys, typename Resources>
bool SameAll(const Keys& keys, const Resources& resources, const StageInfo& program,
             bool empty_counts, bool& any) {
    for (size_t i = 0; i < keys.size(); ++i) {
        typename Keys::value_type now{};
        if (const auto sharp = resources[i].GetSharp(program)) {
            any = true;
            Fill(now, resources[i], sharp, program);
        } else if (!empty_counts) {
            continue;
        }
        if (!(keys[i] == now)) {
            return false;
        }
    }
    return true;
}

} // namespace

StageKey::StageKey(const StageInfo& program, const RuntimeInfo& state, Bindings first)
    : info{&program}, runtime_info{state}, start{first} {
    if (program.sw_stage == SwStage::Vertex && VertexLayoutOf(program, fetch_shader_data)) {
        for (const VertexAttribute& input : fetch_shader_data.attributes) {
            VertexInputKey& key = vs_attribs.emplace_back();
            if (const auto sharp = input.GetSharp(program)) {
                Fill(key, input, sharp, state);
            }
        }
    }
    size_t binding = 0;
    const auto count = [&](bool bound) { bitset[binding++] = bound; };
    FillAll(buffers, program.buffers, program, count);
    FillAll(images, program.images, program, count);
    FillAll(fmasks, program.fmasks, program, count);
    FillAll(samplers, program.samplers, program, [](bool) {});

    if (IsTessellation(program.sw_stage)) {
        TessellationDataConstantBuffer found{};
        program.ReadTessConstantBuffer(found);
        runtime_info.InitFromTessConstants(found);
    }
}

bool StageKey::operator==(const StageKey& other) const {
    if (!Valid() || vs_attribs != other.vs_attribs || runtime_info != other.runtime_info ||
        fetch_shader_data != other.fetch_shader_data || fmasks != other.fmasks) {
        return false;
    }
    // Without any binding the place where they begin does not matter. It still moves for a vertex
    // program without inputs, with the pixel program that was counted before it.
    if (buffers.empty() && images.empty() && samplers.empty()) {
        return true;
    }
    if (start != other.start) {
        return false;
    }
    // What the other one has nothing bound to can be anything.
    size_t binding = 0;
    for (size_t i = 0; i < buffers.size(); ++i) {
        if (other.bitset[binding++] && !(buffers[i] == other.buffers[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < images.size(); ++i) {
        if (other.bitset[binding++] && images[i] != other.images[i]) {
            return false;
        }
    }
    return samplers == other.samplers;
}

bool StageKey::Matches(const StageInfo& program, const RuntimeInfo& state,
                       const Bindings& first) const {
    if (!Valid() || IsTessellation(program.sw_stage) || runtime_info != state) {
        return false;
    }
    VertexLayout layout{};
    const bool has_layout = program.sw_stage == SwStage::Vertex && VertexLayoutOf(program, layout);
    if (fetch_shader_data != layout ||
        vs_attribs.size() != (has_layout ? layout.attributes.size() : 0)) {
        return false;
    }
    for (size_t i = 0; i < vs_attribs.size(); ++i) {
        VertexInputKey now{};
        if (const auto sharp = layout.attributes[i].GetSharp(program)) {
            Fill(now, layout.attributes[i], sharp, state);
        }
        if (vs_attribs[i] != now) {
            return false;
        }
    }
    if (buffers.size() != program.buffers.size() || images.size() != program.images.size() ||
        fmasks.size() != program.fmasks.size() || samplers.size() != program.samplers.size()) {
        return false;
    }
    bool any = false;
    if (!SameAll(fmasks, program.fmasks, program, true, any) ||
        !SameAll(buffers, program.buffers, program, false, any) ||
        !SameAll(images, program.images, program, false, any)) {
        return false;
    }
    // Neither then nor now anything bound: the place where the bindings begin does not matter.
    if (!any && bitset.none()) {
        return true;
    }
    bool sampled = false;
    return start == first && SameAll(samplers, program.samplers, program, true, sampled);
}

} // namespace Core::Program
