// SPDX-License-Identifier: GPL-2.0-or-later
// The words that come with a shader program and with a draw: the modes the program runs in, what it takes in and gives out, how it blends and
// which shapes it draws. The PS4's graphics chip defines them and the game's data holds them, so numbers and bit places stay as they are. The
// names of the members began as the ones in shadPS4 (GPL-2.0-or-later), whose shader translator we still use in the shader tool.

#pragma once

#include <array>
#include <span>
#include <string_view>

#include "base/check.h"
#include "base/types.h"

namespace Ps4Layout {

// ------------------------------------------------------------------------------------------------------------------------------------- blending

/// How a colour target blends: one word
struct BlendControl {
    enum class BlendFactor : u32 {
        Zero = 0,
        One = 1,
        SrcColor = 2,
        OneMinusSrcColor = 3,
        SrcAlpha = 4,
        OneMinusSrcAlpha = 5,
        DstAlpha = 6,
        OneMinusDstAlpha = 7,
        DstColor = 8,
        OneMinusDstColor = 9,
        SrcAlphaSaturate = 10,
        ConstantColor = 13,
        OneMinusConstantColor = 14,
        Src1Color = 15,
        InvSrc1Color = 16,
        Src1Alpha = 17,
        InvSrc1Alpha = 18,
        ConstantAlpha = 19,
        OneMinusConstantAlpha = 20,
    };
    enum class BlendFunc : u32 {
        Add = 0,
        Subtract = 1,
        Min = 2,
        Max = 3,
        ReverseSubtract = 4,
    };

    BlendFactor color_src_factor : 5;
    BlendFunc color_func : 3;
    BlendFactor color_dst_factor : 5;
    u32 : 3;
    BlendFactor alpha_src_factor : 5;
    BlendFunc alpha_func : 3;
    BlendFactor alpha_dst_factor : 5;
    u32 separate_alpha_blend : 1;
    u32 enable : 1;
    u32 disable_rop3 : 1;

    bool operator==(const BlendControl&) const = default;
};
static_assert(sizeof(BlendControl) == 4);

/// The logic operation of the colour targets, as the usual two-input truth table written twice
enum class LogicOp : u32 {
    Clear = 0x00,
    Nor = 0x11,
    AndInverted = 0x22,
    CopyInverted = 0x33,
    AndReverse = 0x44,
    Invert = 0x55,
    BrushXor = 0x5a,
    Xor = 0x66,
    Nand = 0x77,
    And = 0x88,
    Equiv = 0x99,
    Noop = 0xaa,
    OrInverted = 0xbb,
    Copy = 0xcc,
    OrReverse = 0xdd,
    Or = 0xee,
    Set = 0xff,
};

// --------------------------------------------------------------------------------------------------------------------- what a program takes and gives

/// What a pixel shader does with depth and stencil: one word
struct DepthShaderControl {
    u32 z_export_enable : 1;
    u32 stencil_test_val_export_enable : 1;
    u32 stencil_op_val_export_enable : 1;
    u32 : 1;
    u32 z_order : 2;
    u32 kill_enable : 1;
    u32 coverage_to_mask_enable : 1;
    u32 mask_export_enable : 1;
    u32 exec_on_hier_fail : 1;
    u32 exec_on_noop : 1;
    u32 alpha_to_mask_disable : 1;
    u32 depth_before_shader : 1;
    u32 conservative_z_export : 2;
    u32 : 17;
};
static_assert(sizeof(DepthShaderControl) == 4);

/// What a vertex shader gives out besides its position: one word
struct VsOutputControl {
    u32 clip_distance_enable : 8;
    u32 cull_distance_enable : 8;
    u32 use_vtx_point_size : 1;
    u32 use_vtx_edge_flag : 1;
    u32 use_vtx_render_target_idx : 1;
    u32 use_vtx_viewport_idx : 1;
    u32 use_vtx_kill_flag : 1;
    u32 vs_out_misc_enable : 1;
    u32 vs_out_ccdist0_enable : 1;
    u32 vs_out_ccdist1_enable : 1;
    u32 vs_out_misc_side_bus_ena : 1;
    u32 use_vtx_gs_cut_flag : 1;
    u32 : 6;

    [[nodiscard]] bool IsClipDistEnabled(u32 index) const {
        return ((clip_distance_enable >> index) & 1) != 0;
    }
    [[nodiscard]] bool IsCullDistEnabled(u32 index) const {
        return ((cull_distance_enable >> index) & 1) != 0;
    }
};
static_assert(sizeof(VsOutputControl) == 4);

// ----------------------------------------------------------------------------------------------------------------------------------- the program

/// The two words of settings of a program
struct ProgramSettings {
    u32 num_vgprs : 6; ///< in steps of four, minus one
    u32 num_sgprs : 4;
    u32 priority : 2;
    u32 fp_round_mode32 : 2;
    u32 fp_round_mode64 : 2;
    u32 fp_denorm_mode32 : 2;
    u32 fp_denorm_mode64 : 2;
    u32 : 1;
    u32 dx10_clamp : 1;
    u32 debug_mode : 1;
    u32 ieee_mode : 1;
    u32 vgpr_comp_cnt : 2;
    u32 : 6;

    u32 scratch_en : 1;
    u32 num_user_regs : 5;
    u32 : 1;
    u32 oc_lds_en : 1;
    u32 : 24;

    [[nodiscard]] u32 NumVgprs() const {
        return (num_vgprs + 1) * 4;
    }
};
static_assert(sizeof(ProgramSettings) == 8);

/// The note the shader compiler leaves behind a program's code: how long the code is and a number that stands for it
struct BinaryInfo {
    std::array<char, 7> signature;
    u8 version;
    u32 pssl_or_cg : 1;
    u32 cached : 1;
    u32 type : 4;
    u32 source_type : 2;
    u32 length : 24; ///< bytes of code
    u8 chunk_usage_base_offset_in_dw;
    u8 num_input_usage_slots;
    u8 is_srt : 1;
    u8 is_srt_used_info_valid : 1;
    u8 is_extended_usage_info : 1;
    u8 : 5;
    u8 reserved;
    u64 shader_hash;
    u32 crc32;

    [[nodiscard]] bool Valid() const {
        return std::string_view{signature.data(), signature.size()} == "OrbShdr";
    }
};
static_assert(sizeof(BinaryInfo) == 32);

/// Finds that note. A program normally begins with an instruction that says where it is; one that does not is searched, word by word.
[[nodiscard]] inline const BinaryInfo& SearchBinaryInfo(const u32* code) {
    constexpr u32 SaysWhere = 0xbeeb03ff;
    constexpr u32 MostWords = 0x4000;
    const auto at = [code](u64 word) { return reinterpret_cast<const BinaryInfo*>(code + word); };
    if (code[0] == SaysWhere) {
        if (const BinaryInfo* note = at((u64{code[1]} + 1) * 2); note->Valid()) {
            return *note;
        }
    }
    for (u64 word = 0; word < MostWords; ++word) {
        if (at(word)->Valid()) {
            return *at(word);
        }
    }
    UNREACHABLE_MSG("Shader binary info not found.");
}

} // namespace Ps4Layout
