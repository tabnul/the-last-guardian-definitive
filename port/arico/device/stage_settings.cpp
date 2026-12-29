// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/stage_settings.h"

#include <bit>
#include <cstring>
#include <span>
#include "arico/device/native_primitive.h"
#include "arico/device/sampler_words.h"
#include "arico/device/stage_descriptors.h"
#include "arico/formats/program_words.h"

namespace Core::Device {

using Core::Program::HwStage;
using Core::Program::Output;

// the plain primitive enum of the fixed state is the console's primitive type code, the same numbers the shader programs use
#define TLG_PRIM_SAME(name) static_assert(static_cast<u32>(Core::NativePrimitive::Kind::name) == static_cast<u32>(Core::Program::PrimitiveType::name))
TLG_PRIM_SAME(None);
TLG_PRIM_SAME(PointList);
TLG_PRIM_SAME(LineList);
TLG_PRIM_SAME(LineStrip);
TLG_PRIM_SAME(TriangleList);
TLG_PRIM_SAME(TriangleFan);
TLG_PRIM_SAME(TriangleStrip);
TLG_PRIM_SAME(PatchPrimitive);
TLG_PRIM_SAME(AdjLineList);
TLG_PRIM_SAME(AdjLineStrip);
TLG_PRIM_SAME(AdjTriangleList);
TLG_PRIM_SAME(AdjTriangleStrip);
TLG_PRIM_SAME(RectList);
TLG_PRIM_SAME(LineLoop);
TLG_PRIM_SAME(QuadList);
TLG_PRIM_SAME(QuadStrip);
TLG_PRIM_SAME(Polygon);
#undef TLG_PRIM_SAME

static u32 MapOutputs(std::span<Core::Program::OutputMap, 3> outputs, const Ps4Layout::VsOutputControl& ctl) {
    u32 num_outputs = 0;

    if (ctl.vs_out_misc_enable) {
        auto& misc_vec = outputs[num_outputs++];
        misc_vec[0] = ctl.use_vtx_point_size ? Output::PointSize : Output::None;
        misc_vec[1] = ctl.use_vtx_edge_flag
                          ? Output::EdgeFlag
                          : (ctl.use_vtx_gs_cut_flag ? Output::GsCutFlag : Output::None);
        misc_vec[2] =
            ctl.use_vtx_kill_flag
                ? Output::KillFlag
                : (ctl.use_vtx_render_target_idx ? Output::RenderTargetIndex : Output::None);
        misc_vec[3] = ctl.use_vtx_viewport_idx ? Output::ViewportIndex : Output::None;
    }

    if (ctl.vs_out_ccdist0_enable) {
        auto& ccdist0 = outputs[num_outputs++];
        ccdist0[0] = ctl.IsClipDistEnabled(0)
                         ? Output::ClipDist0
                         : (ctl.IsCullDistEnabled(0) ? Output::CullDist0 : Output::None);
        ccdist0[1] = ctl.IsClipDistEnabled(1)
                         ? Output::ClipDist1
                         : (ctl.IsCullDistEnabled(1) ? Output::CullDist1 : Output::None);
        ccdist0[2] = ctl.IsClipDistEnabled(2)
                         ? Output::ClipDist2
                         : (ctl.IsCullDistEnabled(2) ? Output::CullDist2 : Output::None);
        ccdist0[3] = ctl.IsClipDistEnabled(3)
                         ? Output::ClipDist3
                         : (ctl.IsCullDistEnabled(3) ? Output::CullDist3 : Output::None);
    }

    if (ctl.vs_out_ccdist1_enable) {
        auto& ccdist1 = outputs[num_outputs++];
        ccdist1[0] = ctl.IsClipDistEnabled(4)
                         ? Output::ClipDist4
                         : (ctl.IsCullDistEnabled(4) ? Output::CullDist4 : Output::None);
        ccdist1[1] = ctl.IsClipDistEnabled(5)
                         ? Output::ClipDist5
                         : (ctl.IsCullDistEnabled(5) ? Output::CullDist5 : Output::None);
        ccdist1[2] = ctl.IsClipDistEnabled(6)
                         ? Output::ClipDist6
                         : (ctl.IsCullDistEnabled(6) ? Output::CullDist6 : Output::None);
        ccdist1[3] = ctl.IsClipDistEnabled(7)
                         ? Output::ClipDist7
                         : (ctl.IsCullDistEnabled(7) ? Output::CullDist7 : Output::None);
    }

    return num_outputs;
}

void ApplyShaderEnv(Core::Program::RuntimeInfo& info, const Core::ShaderEnv::DrawEnv& draw, HwStage stage, u32 aa_samples) {
    const Core::ShaderEnv::ShaderEnv& env = stage == HwStage::Vertex ? draw.vertex : draw.pixel;
    info.props.fp_denorm_mode32 = static_cast<Core::Program::FpDenormMode>(env.program.fp_denorm_mode32);
    info.props.fp_denorm_mode16_64 = static_cast<Core::Program::FpDenormMode>(env.program.fp_denorm_mode16_64);
    info.props.fp_round_mode32 = static_cast<Core::Program::FpRoundMode>(env.program.fp_round_mode32);
    info.props.fp_round_mode16_64 = static_cast<Core::Program::FpRoundMode>(env.program.fp_round_mode16_64);
    info.props.num_allocated_vgprs = env.program.vgprs;
    info.props.num_user_data = env.program.user_data_count;
    info.props.num_input_vgprs = env.program.input_vgpr_components;
    info.props.dx10_clamp = env.program.dx10_clamp ? 1u : 0u;
    if (stage == HwStage::Vertex) {
        info.hw.vs.num_outputs = MapOutputs(info.hw.vs.outputs, std::bit_cast<Ps4Layout::VsOutputControl>(env.vertex.output_control));
        if (info.sw_stage == Core::Program::SwStage::Vertex) {
            info.sw.vs.step_rate_0 = env.vertex.instance_step_rate_0;
            info.sw.vs.step_rate_1 = env.vertex.instance_step_rate_1;
        }
        return;
    }
    const auto& f = env.fragment;
    info.hw.fs.en_flags = std::bit_cast<Core::Program::PixelStartValues>(f.input_enable);
    info.hw.fs.addr_flags = std::bit_cast<Core::Program::PixelStartValues>(f.input_address);
    info.hw.fs.num_inputs = f.num_interpolants;
    info.hw.fs.front_face_all_bits = f.front_face_all_bits ? 1u : 0u;
    info.hw.fs.depth_before_shader = f.depth_before_shader ? 1u : 0u;
    info.hw.fs.z_export_format = static_cast<Core::Program::ShaderExportFormat>(f.z_export_format);
    info.hw.fs.mrtz_mask = f.depth_export_mask;
    info.hw.fs.num_samples = f.sample_coverage ? aa_samples : 1;
    for (u32 i = 0; i < f.num_interpolants && i < 32; ++i) {
        const auto& want = f.interpolants[i];
        info.hw.fs.inputs[i] = {
            .param_index = u16(want.input_offset),
            .is_default = u16(want.use_default ? 1 : 0),
            .is_flat = u16(want.flat_shade ? 1 : 0),
            .default_value = u16(want.default_value),
        };
    }
    for (u32 i = 0; i < Core::Program::MaxColorBuffers; ++i) {
        // the export format of each target is the shader's (SPI_SHADER_COL_FORMAT); only the targets the key keeps bound have one
        if (info.hw.fs.color_buffers[i].data_format != 0) {
            info.hw.fs.color_buffers[i].export_format = static_cast<Core::Program::ShaderExportFormat>(f.color_export_format[i]);
        }
    }
}

ComputeStage ReadComputeStage(Core::Program::RuntimeInfo& info, u64 settings, const std::array<u32, 16>& user) {
    // what lies there: the thread counts in x, y and z, the address of the code (in units of 256 bytes) and two words of settings
    std::array<u32, 7> from{};
    std::memcpy(from.data(), reinterpret_cast<const void*>(settings), sizeof(from));
    const u32 first = from[2], second = from[3];
    const auto bits = [](u32 word, u32 at, u32 count) { return (word >> at) & ((1u << count) - 1); };
    info.props.num_user_data = bits(second, 1, 5);
    info.props.num_allocated_vgprs = bits(first, 0, 6) * 4;
    info.props.fp_round_mode32 = static_cast<decltype(info.props.fp_round_mode32)>(bits(first, 12, 2));
    info.props.fp_round_mode16_64 = static_cast<decltype(info.props.fp_round_mode16_64)>(bits(first, 14, 2));
    info.props.fp_denorm_mode32 = static_cast<decltype(info.props.fp_denorm_mode32)>(bits(first, 16, 2));
    info.props.fp_denorm_mode16_64 = static_cast<decltype(info.props.fp_denorm_mode16_64)>(bits(first, 18, 2));
    info.props.dx10_clamp = bits(first, 21, 1);
    info.hw.cs.workgroup_size = {from[4] & 0xffff, from[5] & 0xffff, from[6] & 0xffff};
    info.hw.cs.tgid_enable = {bits(second, 7, 1) != 0, bits(second, 8, 1) != 0, bits(second, 9, 1) != 0};
    info.hw.cs.shared_memory_size = bits(second, 15, 9) * 512;
    return {.params = StageParams(user, reinterpret_cast<const u32*>(static_cast<u64>(from[0]) << 8)),
            .group_width = from[4] & 0xffff,
            .shared_bytes = bits(second, 15, 9) * 512};
}

Core::Program::ShaderParams StageParams(const std::array<u32, 16>& user, const u32* code) {
    const Ps4Layout::BinaryInfo& binary = Ps4Layout::SearchBinaryInfo(code);
    return {.user_data = std::span<const u32, Core::Program::ShaderParams::NumShaderUserData>{user},
            .code = std::span<const u32>{code, binary.length / sizeof(u32)},
            .hash = binary.shader_hash};
}

DeclaredView ViewOf(const Core::Program::ImageResource& image, const Core::Program::StageInfo& info) {
    switch (Core::Program::HostViewType(image.GetSharp(info), image.is_array)) {
    case Ps4Layout::ImageType::Color1DArray:
    case Ps4Layout::ImageType::Color2DArray:
    case Ps4Layout::ImageType::Color2DMsaaArray:
    case Ps4Layout::ImageType::Cube: return DeclaredView::Layers;
    case Ps4Layout::ImageType::Color3D: return DeclaredView::Volume;
    default: return DeclaredView::Flat; // (a shader declares a 1D image as a 2D one)
    }
}

u32 PictureCount(const Core::Program::ImageResource& image, const Core::Program::StageInfo& info) {
    return image.NumBindings(info);
}

Core::NativeDesc::BufferDesc DescribeBuffer(const Core::Program::BufferResource& buffer, const Core::Program::StageInfo& info) {
    return Core::NativeDesc::BufferDescOf(buffer.GetSharp(info));
}

Core::NativeDesc::SamplerDesc DescribeSampler(const Core::Program::SamplerResource& sampler, const Core::Program::StageInfo& info) {
    return DescribeSampler(sampler.GetSharp(info));
}

VertexInput DescribeVertexInput(const Core::Program::VertexAttribute& attribute, const Core::Program::StageInfo& info) {
    const auto found = attribute.GetSharp(info);
    return {Core::NativeDesc::BufferDescOf(found), static_cast<u32>(found.GetDataFmt()), static_cast<u32>(found.GetNumberFmt())};
}

bool GuestClipDistances(const Core::ShaderEnv::ShaderEnv& vertex) {
    return std::bit_cast<Ps4Layout::VsOutputControl>(vertex.vertex.output_control).clip_distance_enable;
}

void SetExportFormat(Core::Program::PsColorBuffer& color_buffer, u32 code) {
    color_buffer.export_format = static_cast<Core::Program::ShaderExportFormat>(code);
}

void SetNoExport(Core::Program::PsColorBuffer& color_buffer) {
    color_buffer.export_format = Core::Program::ShaderExportFormat::Zero; // no pixel shader: nothing is exported
}

} // namespace Core::Device
