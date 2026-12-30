// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// The recipe file's marks (native_vkb_shader_recipe.h), for its writer (the game) and its reader (the build process)

#include "base/types.h"

namespace Core::Vkb::ShaderRecipe {

inline constexpr u32 Magic = 0x524b5654; // "TVKR"
inline constexpr u32 Version = 1;

} // namespace Core::Vkb::ShaderRecipe
