// SPDX-License-Identifier: GPL-2.0-or-later

// What the draw or dispatch around a program says about it: which stage it runs as, how its
// inputs and outputs are laid out and which states change the code it needs. It is part of the
// key a program is stored under, so two programs with the same code and another state are two
// entries.
//
// The renderer owns these types; the shader tool (tools/shader-build) uses them under its own
// names. The field order began as the one of the translator (shadPS4, GPL-2.0-or-later) and the
// shader store, the recipes and the frame trace write the fields out, so a change here needs a
// new version there (vk/native_vkb_shader_fields.h checks the sizes).

#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

#include <fmt/format.h>

#include "arico/device/stage_terms.h"
#include "base/channels.h"
#include "base/types.h"

namespace Core::Program {

/// The stage as the console's hardware counts them.
enum class HwStage : u32 { Fragment, Vertex, Geometry, Export, Hull, Local, Compute };

/// The stage as the game means it. Vertex comes after the two tessellation stages because they
/// have to be known before it.
enum class SwStage : u32 {
    Fragment,
    TessellationControl,
    TessellationEval,
    Vertex,
    Geometry,
    Compute,
    NumLogicalStages
};

inline constexpr u32 MaxStageTypes = static_cast<u32>(SwStage::NumLogicalStages);
inline constexpr u32 MaxEmulatedClipDistances = 4;
inline constexpr u32 MaxColorBuffers = 8;
inline constexpr u32 MaxViewports = 16;
inline constexpr u32 GsMaxOutputStreams = 4;

constexpr HwStage StageFromIndex(size_t index) noexcept {
    return static_cast<HwStage>(index);
}

/// What one component of the extra position exports carries.
enum class Output : u8 {
    None,
    PointSize,
    EdgeFlag,
    KillFlag,
    GsCutFlag,
    RenderTargetIndex,
    ViewportIndex,
    CullDist0,
    CullDist1,
    CullDist2,
    CullDist3,
    CullDist4,
    CullDist5,
    CullDist6,
    CullDist7,
    ClipDist0,
    ClipDist1,
    ClipDist2,
    ClipDist3,
    ClipDist4,
    ClipDist5,
    ClipDist6,
    ClipDist7,
};
using OutputMap = std::array<Output, 4>;

/// Object motion vectors for the upscalers: the G-buffer's vertex programs store the clip space
/// position of every vertex and read the one of the frame before; the pixel program writes the
/// difference on the screen into one more colour target.
struct MotionVectors {
    static constexpr u32 CurrentLocation = 30;  ///< between the stages: position now
    static constexpr u32 PreviousLocation = 31; ///< between the stages: position before, z = valid
    static constexpr u32 Output = 7;            ///< which colour target
    static constexpr u32 FlagStore = 1;
    static constexpr u32 FlagLoad = 2;
    /// The values per draw (four u32: where to store, where to read, vertices per instance,
    /// flags) and the positions (one vec4 per vertex; the first is a scratch place). Both stay
    /// where they are for the whole session.
    static inline u64 params_address = 0;
    static inline u64 positions_address = 0;
};

struct SwVertexRuntimeInfo {
    u32 step_rate_0;
    u32 step_rate_1;
    u16 vertex_sgpr_offset{};
    u16 instance_sgpr_offset{};
    bool is_indirect{};
    bool tess_emulated_primitive{};

    bool operator==(const SwVertexRuntimeInfo&) const noexcept = default;
};

struct SwTessControlRuntimeInfo {
    u32 hs_output_cp_stride;
    u32 num_input_control_points;
    u32 num_threads;
    TessellationType tess_type;
    bool offchip_lds_enable;
    u32 ls_stride;
    u32 hs_output_base;

    /// The program only hands its points on.
    bool IsPassthrough() const {
        return num_threads == 1 && hs_output_base == 0 && ls_stride == hs_output_cp_stride;
    }

    /// The register holds the number of threads; a program that only hands on says 1 there.
    u32 NumOutputControlPoints() const {
        return IsPassthrough() ? num_input_control_points : num_threads;
    }

    bool operator==(const SwTessControlRuntimeInfo&) const noexcept = default;
};

struct SwTessEvalRuntimeInfo {
    u32 hs_output_cp_stride;
    TessellationType tess_type;
    TessellationTopology tess_topology;
    TessellationPartitioning tess_partitioning;

    bool operator==(const SwTessEvalRuntimeInfo&) const noexcept = default;
};

struct HwLocalRuntimeInfo {
    u32 ls_stride;

    bool operator==(const HwLocalRuntimeInfo&) const noexcept = default;
};

struct HwExportRuntimeInfo {
    u32 vertex_data_size;

    bool operator==(const HwExportRuntimeInfo&) const noexcept = default;
};

using GsOutputPrimTypes = std::array<GsOutputPrimitiveType, GsMaxOutputStreams>;

struct HwGeometryRuntimeInfo {
    u32 num_outputs;
    std::array<OutputMap, 3> outputs;
    u32 num_invocations{};
    u32 output_vertices{};
    u32 in_vertex_data_size{};
    u32 out_vertex_data_size{};
    PrimitiveType in_primitive;
    GsOutputPrimTypes out_primitive;
    GsScenario mode;
    std::span<const u32> vs_copy;
    u64 vs_copy_hash;

    /// The copy program counts by its hash: the span only says where it was found.
    bool operator==(const HwGeometryRuntimeInfo& other) const noexcept {
        return num_outputs == other.num_outputs && outputs == other.outputs &&
               num_invocations == other.num_invocations &&
               output_vertices == other.output_vertices && in_primitive == other.in_primitive &&
               out_primitive == other.out_primitive && vs_copy_hash == other.vs_copy_hash;
    }
};

struct HwVertexRuntimeInfo {
    u32 num_outputs;
    std::array<OutputMap, 3> outputs;
    bool emulate_depth_negative_one_to_one{};
    bool clip_disable{};
    u32 user_clip_plane_mask{};
    bool motion_vectors{}; ///< this draw stores and reads positions, see MotionVectors

    bool operator==(const HwVertexRuntimeInfo&) const noexcept = default;
};

/// The order in which a colour target takes the four values of the program.
enum class MrtSwizzle : u8 { Identity, Alt, Reverse, ReverseAlt };

struct PsColorBuffer {
    u32 data_format : 6;
    u32 num_format : 4;
    Base::NumberConversion num_conversion : 3;
    ShaderExportFormat export_format : 4;
    u32 blend_self_scale : 1;
    Base::CompMapping swizzle;

    bool operator==(const PsColorBuffer&) const noexcept = default;
};

struct HwFragmentRuntimeInfo {
    struct PsInput {
        u16 param_index : 5;
        u16 is_default : 1;
        u16 is_flat : 1;
        u16 default_value : 2;
        u16 : 7;

        bool IsDefault() const {
            return is_default && !is_flat;
        }
        bool IsPassthrough() const {
            return is_default && is_flat;
        }
        bool operator==(const PsInput&) const noexcept = default;
    };

    PixelStartValues en_flags;
    PixelStartValues addr_flags;
    u32 num_inputs;
    std::array<PsInput, 32> inputs;
    std::array<PsColorBuffer, MaxColorBuffers> color_buffers;
    ShaderExportFormat z_export_format : 4;
    u32 num_samples : 8;
    u32 mrtz_mask : 4;
    u32 front_face_all_bits : 1;
    u32 dual_source_blending : 1;
    u32 clip_distance_emulation : 1;
    u32 depth_before_shader : 1;
    u32 motion_vectors : 1; ///< writes the motion of the object to MotionVectors::Output
    u32 : 11;

    /// Only the inputs that are in use count.
    bool operator==(const HwFragmentRuntimeInfo& other) const noexcept {
        return color_buffers == other.color_buffers && en_flags == other.en_flags &&
               addr_flags == other.addr_flags && z_export_format == other.z_export_format &&
               num_samples == other.num_samples && mrtz_mask == other.mrtz_mask &&
               front_face_all_bits == other.front_face_all_bits &&
               dual_source_blending == other.dual_source_blending &&
               clip_distance_emulation == other.clip_distance_emulation &&
               depth_before_shader == other.depth_before_shader &&
               motion_vectors == other.motion_vectors && num_inputs == other.num_inputs &&
               std::equal(inputs.begin(), inputs.begin() + num_inputs, other.inputs.begin());
    }
};

struct HwComputeRuntimeInfo {
    u32 shared_memory_size;
    std::array<u32, 3> workgroup_size;
    std::array<bool, 3> tgid_enable;

    bool operator==(const HwComputeRuntimeInfo& other) const noexcept {
        return workgroup_size == other.workgroup_size && tgid_enable == other.tgid_enable;
    }
};

/// The values the game's tessellation programs find in a constant buffer.
struct TessellationDataConstantBuffer {
    u32 ls_stride;
    u32 hs_cp_stride;            ///< bytes per point the control program writes
    u32 num_patches;
    u32 hs_output_base;          ///< 0 when nothing is stored: the control program hands on
    u32 patch_const_size;        ///< bytes per patch
    u32 patch_const_base;
    u32 patch_output_size;       ///< bytes per patch, points and patch values together
    float off_chip_tessellation_factor_threshold;
    u32 first_edge_tess_factor_index;
};

/// Everything the state around a program adds to its key. Compared by the members of the stage
/// it runs as; the rest of the two unions is not looked at.
struct RuntimeInfo {
    struct Properties {
        FpDenormMode fp_denorm_mode32 : 2;
        FpDenormMode fp_denorm_mode16_64 : 2;
        FpRoundMode fp_round_mode32 : 2;
        FpRoundMode fp_round_mode16_64 : 2;
        u32 num_allocated_vgprs : 8;
        u32 num_user_data : 5;
        u32 num_input_vgprs : 2;
        u32 dx10_clamp : 1;
        u32 reserved : 8;

        bool operator==(const Properties&) const noexcept = default;
    };
    union SwInfo {
        SwVertexRuntimeInfo vs;
        SwTessControlRuntimeInfo tcs;
        SwTessEvalRuntimeInfo tes;
    };
    union HwInfo {
        HwLocalRuntimeInfo ls;
        HwExportRuntimeInfo es;
        HwGeometryRuntimeInfo gs;
        HwVertexRuntimeInfo vs;
        HwFragmentRuntimeInfo fs;
        HwComputeRuntimeInfo cs;
    };

    SwStage sw_stage;
    HwStage hw_stage;
    Properties props;
    SwInfo sw;
    HwInfo hw;

    void Initialize(HwStage hardware, SwStage meant) {
        std::memset(static_cast<void*>(this), 0, sizeof(*this));
        hw_stage = hardware;
        sw_stage = meant;
        if (hardware == HwStage::Fragment) {
            hw.fs.num_samples = 1;
        }
    }

    void InitFromTessConstants(const TessellationDataConstantBuffer& found) {
        if (sw_stage == SwStage::TessellationControl) {
            sw.tcs.ls_stride = found.ls_stride;
            sw.tcs.hs_output_cp_stride = found.hs_cp_stride;
            sw.tcs.hs_output_base = found.hs_output_base;
        } else if (sw_stage == SwStage::TessellationEval) {
            sw.tes.hs_output_cp_stride = found.hs_cp_stride;
        }
    }

    bool HasSameSwInfo(const SwInfo& other) const noexcept {
        switch (sw_stage) {
        case SwStage::Vertex: return sw.vs == other.vs;
        case SwStage::TessellationControl: return sw.tcs == other.tcs;
        case SwStage::TessellationEval: return sw.tes == other.tes;
        default: return true;
        }
    }

    bool HasSameHwInfo(const HwInfo& other) const noexcept {
        switch (hw_stage) {
        case HwStage::Local: return hw.ls == other.ls;
        case HwStage::Export: return hw.es == other.es;
        case HwStage::Geometry: return hw.gs == other.gs;
        case HwStage::Vertex: return hw.vs == other.vs;
        case HwStage::Fragment: return hw.fs == other.fs;
        case HwStage::Compute: return hw.cs == other.cs;
        default: return true;
        }
    }

    bool operator==(const RuntimeInfo& other) const noexcept {
        return hw_stage == other.hw_stage && sw_stage == other.sw_stage && props == other.props &&
               HasSameSwInfo(other.sw) && HasSameHwInfo(other.hw);
    }
};

} // namespace Core::Program

template <>
struct fmt::formatter<Core::Program::HwStage> : fmt::formatter<std::string_view> {
    auto format(Core::Program::HwStage stage, format_context& ctx) const {
        static constexpr std::array<std::string_view, 7> Names{"fs", "vs", "gs", "es",
                                                               "hs", "ls", "cs"};
        return fmt::formatter<std::string_view>::format(Names[static_cast<size_t>(stage)], ctx);
    }
};
