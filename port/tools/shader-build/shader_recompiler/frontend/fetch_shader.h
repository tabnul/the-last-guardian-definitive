// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The game and the shader tool read fetch shaders with the same code: arico/device/vertex_layout.h. These are the translator's names for it.

#include "tools/shader-build/shader_recompiler/info.h"
#include "arico/device/vertex_layout.h"

namespace VkbShader::Gcn {

using VertexAttribute = Core::Program::VertexAttribute;
using FetchShaderData = Core::Program::VertexLayout;

inline bool ParseFetchShader(const Info& info, FetchShaderData& out) {
    return Core::Program::VertexLayoutOf(info, out);
}
inline const u32* GetFetchShaderCode(const Info& info, u32 sgpr_base) {
    return Core::Program::FetchCodeOf(info, sgpr_base);
}

} // namespace VkbShader::Gcn
