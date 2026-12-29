// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include "arico/device/write_window.h"

namespace VkbShader {
struct Info;
namespace IR {
struct Program;
}
} // namespace VkbShader

/// R5 (note 38): the range of a written buffer binding that one dispatch can write, proved from the shader's final IR, so that the hazard tracker sees that range and
/// not the whole binding (the write-after-write chains of async batch A, notes 32 and 37).
///
/// A binding gets a window when it is write-only (stores only: no load, atomic or constant read of it) and every store's dword index is
///   a_wg * WorkgroupId.x + a_lid * LocalInvocationId.x + k * cb[cb_binding][cb_index] + c   (a_wg, a_lid, k >= 0; one constant-buffer term at most)
/// (GlobalInvocationId.x counts as a_wg = local_x, a_lid = 1). When the index is a multiple of the global id (a_wg == a_lid * local_x) and every store sits under an
/// enclosing `if` whose condition implies `gid < cb[guard_binding][guard_index]` (or an immediate), the guard bounds the global ids too.
/// The game evaluates the window at record time from the constant buffer that is bound (arico/device/write_window.h); anything not proved keeps the whole binding.
namespace Core::Vkb::WriteWindow {

using Core::Program::WriteWindow::Window;

/// One entry per buffer binding of `info` (same order); `local_x` is the work group size in x
std::vector<Window> Analyze(const VkbShader::IR::Program& program, const VkbShader::Info& info, u32 local_x);

} // namespace Core::Vkb::WriteWindow
