// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include "base/types.h"

/// What belongs to a graphics shader itself, read from the game's shader objects: where its code is, how it asks to be run, what it reads and what it writes.
/// The state of the draw (target formats, blending, primitive type) is not here: that is device/draw_state and device/bound_targets.
namespace Core::ShaderEnv {

/// Where the code is and how it asks to be run.
struct Program {
    u64 address{};              ///< game address of the code
    u16 vgprs{};                ///< vector registers it needs
    u8 user_data_count{};       ///< how many of the 16 user words it reads
    u8 input_vgpr_components{}; ///< the built-in inputs it reads: vertex number, instance number, ...
    u8 fp_denorm_mode32{};
    u8 fp_denorm_mode16_64{};
    u8 fp_round_mode32{};
    u8 fp_round_mode16_64{};
    bool dx10_clamp{};
};

/// What a vertex shader writes besides the position (point size, clip distances, ...), and how many instances share one value of an instanced input.
struct VertexIo {
    u32 output_control{};
    u32 instance_step_rate_0{};
    u32 instance_step_rate_1{};
};

/// What a pixel shader reads and writes.
struct FragmentIo {
    u32 input_enable{};
    u32 input_address{};
    u8 num_interpolants{};
    struct Interpolant {
        u8 input_offset{}; ///< which output of the vertex shader
        bool use_default{};
        bool flat_shade{};
        u8 default_value{};
    };
    std::array<Interpolant, 32> interpolants{};
    bool front_face_all_bits{};
    bool depth_before_shader{};
    u8 z_export_format{};
    u8 depth_export_mask{};                  ///< depth, stencil reference, sample mask, coverage to mask
    std::array<u8, 8> color_export_format{}; ///< per render target
    bool sample_coverage{};
};

/// One stage; `vertex` or `fragment` holds something, depending on which stage it is.
struct ShaderEnv {
    Program program{};
    VertexIo vertex{};
    FragmentIo fragment{};
};

/// The two stages of a draw.
struct DrawEnv {
    ShaderEnv vertex{};
    ShaderEnv pixel{};
    bool has_vertex{};
    bool has_pixel{};
};

/// Reads the two stages from the game's shader binaries (0: the draw has no such stage) and the fetch object of the vertex shader (0: none).
[[nodiscard]] DrawEnv ReadDrawEnv(u64 vertex_binary, u64 pixel_binary, u64 fetch_object);

} // namespace Core::ShaderEnv
