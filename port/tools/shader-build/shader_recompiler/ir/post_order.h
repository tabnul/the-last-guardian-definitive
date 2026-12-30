// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "tools/shader-build/shader_recompiler/ir/abstract_syntax_list.h"
#include "tools/shader-build/shader_recompiler/ir/basic_block.h"

namespace VkbShader::IR {

BlockList PostOrder(Block* const first_block);

} // namespace VkbShader::IR
