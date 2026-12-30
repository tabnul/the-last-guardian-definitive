// SPDX-License-Identifier: GPL-2.0-or-later
// The folders the renderer writes to, below the user folder (TLG_GPU_USER_DIR, or "user" next to the game). They are made at the first use.
#pragma once

#include <filesystem>
#include <string>

namespace Base {

enum class Folder {
    User,
    Log,
    Screenshots,
    Shader,        ///< dumps of the shader translator
    Cache,         ///< pipeline cache, shader store, recipes
    CustomConfigs, ///< a player's own tables, read before the built-in ones
};

[[nodiscard]] const std::filesystem::path& PathOf(Folder folder);
[[nodiscard]] std::string Utf8(const std::filesystem::path& path);

} // namespace Base
