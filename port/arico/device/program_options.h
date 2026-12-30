// SPDX-License-Identifier: GPL-2.0-or-later

// What the card and the settings allow or ask of a translated program. It is part of the shader
// store's identity: a program built with other options is another program. The shader tool reads
// it; the renderer fills it in once at the start (vk/native_vkb_pipeline.cpp).

#pragma once

#include "base/types.h"

namespace Core::Program {

struct Options {
    u32 max_viewport_width{};
    u32 max_viewport_height{};
    u32 max_shared_memory_size{};
    u32 supported_spirv{0x00010000};
    u32 subgroup_size{};
    u32 sparse_page_shift{};

    // number types
    bool support_int8{};
    bool support_int16{};
    bool support_int64{};
    bool support_float16{};
    bool support_float64{};

    // rounding, very small numbers, infinities
    bool supports_denorm_behavior_independence{};
    bool supports_rounding_mode_independence{};
    bool support_fp16_denorm_preserve{};
    bool support_fp16_denorm_flush{};
    bool support_fp16_round_to_zero{};
    bool support_fp32_denorm_preserve{};
    bool support_fp32_denorm_flush{};
    bool support_fp32_round_to_zero{};
    bool support_fp64_denorm_preserve{};
    bool support_fp64_denorm_flush{};
    bool support_fp64_round_to_zero{};
    bool support_fp16_signed_zero_inf_nan_preserve{};
    bool support_fp32_signed_zero_inf_nan_preserve{};
    bool support_fp64_signed_zero_inf_nan_preserve{};

    // instructions
    bool supports_image_load_store_lod{};
    bool supports_native_cube_calc{};
    bool supports_trinary_minmax{};
    bool supports_buffer_fp32_atomic_min_max{};
    bool supports_image_fp32_atomic_min_max{};
    bool supports_buffer_int64_atomics{};
    bool supports_shared_int64_atomics{};
    bool supports_workgroup_explicit_memory_layout{};
    bool supports_amd_shader_explicit_vertex_parameter{};
    bool supports_fragment_shader_barycentric{};
    bool supports_shader_subgroup_clock{};
    bool supports_shader_stencil_export{};

    // what a card needs done for it
    bool has_broken_spirv_clamp{};
    bool lower_left_origin_mode{};
    bool needs_manual_interpolation{};
    bool needs_integer_interpolation_fix{}; ///< NVIDIA cards too old for barycentrics (Pascal)
    bool needs_lds_barriers{};
    bool needs_buffer_offsets{};
    bool needs_unorm_fixup{};
    bool needs_clip_distance_emulation{};

    /// Buffers, images and samplers through the global arrays (Indexed in stage_resources.h).
    bool indexed_resources{};
    /// With it: a buffer that is only read takes two more words in the row, offset and size, so
    /// that its slot can stay the same when the constants move (TLG_CONST_OFFSET=2).
    bool constant_offsets{};
    /// Pixel programs read textures with an automatic mip level before a branch that not every
    /// pixel takes, not inside it (TLG_VKB_READS_OUT_OF_BRANCH).
    bool reads_out_of_branch{};
    /// The player's option "Realistic tree shade" (TLG_LEAF_AO): the materials, one bit each,
    /// whose light from around is left out inside tree crowns. How much and how far are push
    /// constants, so a change of the setting needs no new program.
    u32 leaf_ao_materials{};

    bool operator==(const Options&) const = default;
};

} // namespace Core::Program
