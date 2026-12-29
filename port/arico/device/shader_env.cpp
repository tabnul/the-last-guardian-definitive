// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/shader_env.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <string>

#include <fmt/format.h>

#include "base/log.h"
#include "arico/binding/shader_binary.h"
#include "arico/formats/program_words.h"

namespace Core::ShaderEnv {

namespace {

template <typename T>
T Rd(u64 base, u64 offset) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(base + offset), sizeof(T));
    return value;
}

/// The program header: address and the two resource words, decoded with the console's own bit layout.
void FillProgram(Program& out, u32 address_lo, u32 rsrc1, u32 rsrc2) {
    const auto program = std::bit_cast<Ps4Layout::ProgramSettings>(std::array<u32, 2>{rsrc1, rsrc2});
    out.address = static_cast<u64>(address_lo) << 8;
    out.vgprs = static_cast<u16>(program.NumVgprs());
    out.user_data_count = static_cast<u8>(program.num_user_regs);
    out.input_vgpr_components = static_cast<u8>(program.vgpr_comp_cnt);
    out.fp_denorm_mode32 = static_cast<u8>(program.fp_denorm_mode32);
    out.fp_denorm_mode16_64 = static_cast<u8>(program.fp_denorm_mode64);
    out.fp_round_mode32 = static_cast<u8>(program.fp_round_mode32);
    out.fp_round_mode16_64 = static_cast<u8>(program.fp_round_mode64);
    out.dx10_clamp = program.dx10_clamp != 0;
}

void BuildVertex(ShaderEnv& env, u64 binary, u64 fetch_object) {
    // PrepareDraw merges the fetch object's modifier into the first resource word when it is not zero
    const u32 modifier = fetch_object ? Rd<u32>(fetch_object, offsetof(Binding::FetchObject, program_word)) : 0;
    const u32 rsrc1 = Rd<u32>(binary, offsetof(Binding::VertexShaderBinary, registers[2]));
    FillProgram(env.program, Rd<u32>(binary, offsetof(Binding::VertexShaderBinary, registers[0])), modifier != 0 ? (rsrc1 & 0xfcfffc3fu) | modifier : rsrc1, Rd<u32>(binary, offsetof(Binding::VertexShaderBinary, registers[3])));
    env.vertex.output_control = Rd<u32>(binary, offsetof(Binding::VertexShaderBinary, registers[6]));
    // The step rates of the instanced attributes. The layout object keeps 0 for "no divisor"; the hardware holds the frame's default, 1 (a divisor of 1 and no
    // divisor give the same instance index, but the translator keys its variants on the value).
    env.vertex.instance_step_rate_0 = 1;
    env.vertex.instance_step_rate_1 = 1;
    if (fetch_object) {
        if (const u32 rate = Rd<u32>(fetch_object, offsetof(Binding::FetchObject, step_rates[0])); rate != 0) {
            env.vertex.instance_step_rate_0 = rate;
        }
        if (const u32 rate = Rd<u32>(fetch_object, offsetof(Binding::FetchObject, step_rates[1])); rate != 0) {
            env.vertex.instance_step_rate_1 = rate;
        }
    }
}

void BuildPixel(ShaderEnv& env, u64 binary, u64 vertex_binary) {
    FillProgram(env.program, Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[0])), Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[2])), Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[3])));
    auto& f = env.fragment;
    const u32 z_format = Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[4]));
    const u32 col_format = Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[5]));
    f.z_export_format = static_cast<u8>(z_format & 0xf);
    for (u32 i = 0; i < 8; ++i) {
        f.color_export_format[i] = static_cast<u8>((col_format >> (i * 4)) & 0xf);
    }
    f.input_enable = Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[6]));
    f.input_address = Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[7]));
    f.num_interpolants = static_cast<u8>(Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[8])) & 0x3f);
    f.front_face_all_bits = ((Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[9])) >> 24) & 1) != 0;
    const auto depth = std::bit_cast<Ps4Layout::DepthShaderControl>(Rd<u32>(binary, offsetof(Binding::PixelShaderBinary, registers[10])));
    f.depth_before_shader = depth.depth_before_shader != 0;
    const u8 stencil_ref_export = static_cast<u8>(depth.stencil_op_val_export_enable | depth.stencil_test_val_export_enable);
    f.depth_export_mask = static_cast<u8>(depth.z_export_enable | (stencil_ref_export << 1) | (depth.mask_export_enable << 2) | (depth.coverage_to_mask_enable << 3));
    f.sample_coverage = ((f.input_enable >> 14) & 1) != 0 && ((f.input_address >> 14) & 1) != 0;

    // SPI_PS_INPUT_CNTL_n: the interpolant table that follows the shader's input usage table, each entry matched with the vertex shader's output semantics
    const u64 interpolants = binary + offsetof(Binding::PixelShaderBinary, tables) + u64(Rd<u8>(binary, offsetof(Binding::PixelShaderBinary, input_usage_count))) * 4;
    if (vertex_binary == 0) {
        return;
    }
    const u64 vertex_semantics = vertex_binary + u64(Rd<u8>(vertex_binary, offsetof(Binding::VertexShaderBinary, input_usage_count))) * 4 + offsetof(Binding::VertexShaderBinary, tables) + u64(Rd<u8>(vertex_binary, offsetof(Binding::VertexShaderBinary, input_count))) * 4;
    const u32 vertex_semantic_count = Rd<u8>(vertex_binary, offsetof(Binding::VertexShaderBinary, output_count));
    for (u32 k = 0; k < Rd<u8>(binary, offsetof(Binding::PixelShaderBinary, input_count)) && k < 32; ++k) {
        const u32 entry = Rd<u16>(interpolants, k * 2);
        bool found = false;
        u32 offset = 0;
        for (u32 j = 0; j < vertex_semantic_count && !found; ++j) {
            if (Rd<u8>(vertex_semantics, j * 2) == (entry & 0xff)) {
                found = true;
                offset = Rd<u8>(vertex_semantics, j * 2 + 1) & 0x1f;
            }
        }
        if (!found) { // Debug log: a pixel shader input with no vertex shader output of its semantic reads the default
            static std::atomic<u32> logged{0};
            if (logged.fetch_add(1) < 40) {
                std::string vs_list;
                for (u32 j = 0; j < vertex_semantic_count; ++j) {
                    vs_list += fmt::format(" {:#x}->{}", Rd<u8>(vertex_semantics, j * 2), Rd<u8>(vertex_semantics, j * 2 + 1));
                }
                LOG_WARNING(Render_Vulkan, "shader env: pixel shader {:#x} input {} semantic {:#x} not among the {} outputs of vertex shader {:#x}:{}", binary, k, entry & 0xff,
                            vertex_semantic_count, vertex_binary, vs_list);
            }
        }
        u32 value = 0x20;
        if (found) {
            value = ((entry >> 7) & 0x20) | offset;
            value |= (((entry >> 12) | (entry >> 10)) & 1) << 10;
        }
        const u32 reg = ((entry >> 8) & 3) << 8 | value;
        auto& in = f.interpolants[k];
        in.input_offset = static_cast<u8>(reg & 0x1f);
        in.use_default = ((reg >> 5) & 1) != 0;
        in.default_value = static_cast<u8>((reg >> 8) & 3);
        in.flat_shade = ((reg >> 10) & 1) != 0;
    }
}

} // namespace

DrawEnv ReadDrawEnv(u64 vertex_binary, u64 pixel_binary, u64 fetch_object) {
    DrawEnv out;
    if (vertex_binary != 0) {
        BuildVertex(out.vertex, vertex_binary, fetch_object);
        out.has_vertex = true;
    }
    if (pixel_binary != 0) {
        BuildPixel(out.pixel, pixel_binary, vertex_binary);
        out.has_pixel = true;
    }
    return out;
}

} // namespace Core::ShaderEnv
