// SPDX-License-Identifier: GPL-2.0-or-later

// What one build of a program was made for. The same code needs another build when the state
// around it differs (stage_state.h), when the vertices are laid out in another way, or when the
// buffers, images and samplers bound to it have other kinds of formats. The lists can only be
// known once the program was looked at, so the key belongs to a program and compares its builds.
//
// The field order began as the one of the translator (shadPS4, GPL-2.0-or-later); the shader
// store writes the key out field by field.

#pragma once

#include <bitset>

#include <boost/container/small_vector.hpp>

#include "arico/device/stage_program.h"
#include "arico/device/vertex_layout.h"
#include "base/channels.h"
#include "base/types.h"

namespace Core::Program {

struct VertexInputKey {
    u32 divisor{};
    Base::NumberClass num_class{};
    Base::CompMapping dst_select{};

    bool operator==(const VertexInputKey&) const = default;
};

struct BufferKey {
    u32 stride : 14;
    u32 is_formatted : 1;
    u32 swizzle_enable : 1;
    u32 data_format : 6;
    u32 num_format : 4;
    u32 index_stride : 2;
    u32 element_size : 2;
    Base::CompMapping dst_select{};
    Base::NumberConversion num_conversion{};

    /// The format counts only for a buffer read with one, the rest of the swizzle only with it.
    bool operator==(const BufferKey& other) const {
        if (stride != other.stride || is_formatted != other.is_formatted ||
            swizzle_enable != other.swizzle_enable) {
            return false;
        }
        if (is_formatted && (data_format != other.data_format || num_format != other.num_format ||
                             dst_select != other.dst_select || num_conversion != other.num_conversion)) {
            return false;
        }
        return !swizzle_enable ||
               (index_stride == other.index_stride && element_size == other.element_size);
    }
};

struct ImageBindingKey {
    u64 type = 9; ///< the kind of view, by its number in the descriptor (9: one flat picture)
    bool is_integer = false;
    bool is_storage = false;
    bool is_srgb = false;
    Base::CompMapping dst_select{};
    Base::NumberConversion num_conversion{};
    u32 num_bindings = 0;

    bool operator==(const ImageBindingKey&) const = default;
};

struct FMaskKey {
    u32 width;
    u32 height;

    bool operator==(const FMaskKey&) const = default;
};

struct SamplerKey {
    u8 force_unnormalized : 1;
    u8 force_degamma : 1;

    bool operator==(const SamplerKey&) const = default;
};

struct StageKey {
    static constexpr size_t MaxStageResources = 128;

    const StageInfo* info{};
    RuntimeInfo runtime_info{};
    std::bitset<MaxStageResources> bitset{}; ///< which buffers, images and masks were bound
    VertexLayout fetch_shader_data{};
    boost::container::small_vector<VertexInputKey, 32> vs_attribs;
    boost::container::small_vector<BufferKey, 16> buffers;
    boost::container::small_vector<ImageBindingKey, 16> images;
    boost::container::small_vector<FMaskKey, 8> fmasks;
    boost::container::small_vector<SamplerKey, 16> samplers;
    Bindings start{};

    StageKey() = default;
    /// The key for the user data `program` holds now.
    StageKey(const StageInfo& program, const RuntimeInfo& state, Bindings first);

    [[nodiscard]] bool Valid() const {
        return info != nullptr;
    }

    bool operator==(const StageKey& other) const;

    /// The answer of `*this == StageKey(program, state, first)` without making that key: the
    /// descriptors are read and compared one by one up to the first difference. Every draw asks
    /// this about the build its program took last time. Never true for the tessellation stages:
    /// part of their state is read from the game's memory while the key is made.
    [[nodiscard]] bool Matches(const StageInfo& program, const RuntimeInfo& state,
                               const Bindings& first) const;
};

} // namespace Core::Program
