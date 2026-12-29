// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>

#include "base/types.h"
#include "arico/device/native_desc.h"
#include "arico/device/shader_env.h"
#include "arico/device/stage_program.h"
#include "arico/device/stage_state.h"
#include "arico/device/vertex_layout.h"

namespace Core::Device {

/// The one place where the numbers the game's shader objects hold become the settings a stage's program is chosen and built with. The pipelines call these and
/// take none of the console's words apart themselves.

/// The fields of a graphics stage's program settings that belong to the shader's own environment (program modes, vertex outputs, pixel inputs and export formats), from the shader
/// objects (shader_env.h). Everything else in `info` is left as it is.
void ApplyShaderEnv(Core::Program::RuntimeInfo& info, const Core::ShaderEnv::DrawEnv& draw, Core::Program::HwStage stage, u32 aa_samples);

/// A compute shader as the game holds it.
struct ComputeStage {
    Core::Program::ShaderParams params;
    u32 group_width{};  ///< threads of one group in x
    u32 shared_bytes{}; ///< the memory the threads of a group share
};
/// Reads the compute stage whose settings lie at `settings` and fills the program settings. `user` (the shader's 16 user words) must outlive the result.
ComputeStage ReadComputeStage(Core::Program::RuntimeInfo& info, u64 settings, const std::array<u32, 16>& user);

/// What the translator takes of a stage: its 16 user words (they must outlive the result) and its code, with the length and hash the code carries.
Core::Program::ShaderParams StageParams(const std::array<u32, 16>& user, const u32* code);

/// The kind of view a shader declares for a picture: one layer, several layers (a cube is six of them) or a volume
enum class DeclaredView : u8 { Flat, Layers, Volume };

/// What the descriptors a stage finds through its user words (as they stand in `info` now) say.
DeclaredView ViewOf(const Core::Program::ImageResource& image, const Core::Program::StageInfo& info);
/// How many pictures are bound for `image`: one, or one for each mip level.
u32 PictureCount(const Core::Program::ImageResource& image, const Core::Program::StageInfo& info);
Core::NativeDesc::BufferDesc DescribeBuffer(const Core::Program::BufferResource& buffer, const Core::Program::StageInfo& info);
Core::NativeDesc::SamplerDesc DescribeSampler(const Core::Program::SamplerResource& sampler, const Core::Program::StageInfo& info);

/// The buffer a vertex attribute is read from and the format of the attribute, as the two numbers vk/vk_convert.h's `SurfaceFormat` takes.
struct VertexInput {
    Core::NativeDesc::BufferDesc buffer;
    u32 data_format{};
    u32 number_format{};
};
VertexInput DescribeVertexInput(const Core::Program::VertexAttribute& attribute, const Core::Program::StageInfo& info);

/// True when the vertex shader's output control enables guest clip distances.
bool GuestClipDistances(const Core::ShaderEnv::ShaderEnv& vertex);

/// The export format of a colour target: the pixel shader's (SPI_SHADER_COL_FORMAT code), or none exported (a draw without a pixel shader).
void SetExportFormat(Core::Program::PsColorBuffer& color_buffer, u32 code);
void SetNoExport(Core::Program::PsColorBuffer& color_buffer);

} // namespace Core::Device
