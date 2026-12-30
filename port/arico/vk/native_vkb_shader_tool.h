// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// The shader tool as the game uses it (port/tools/shader-build, tlg-shader-build next to the engine module): the program that holds the
// shader translator.
//
// A stage the shader store lacks is built by the tool, in the store's folder, and the game loads it from there.
// The game itself cannot translate a shader. The frame waits for the tool; each one is logged. The tool also keeps its recipe (native_vkb_shader_recipe.h), so the list of the player's own
// shaders holds it for the next build of the engine. The start's pre-build (native_vkb_shader_prebuild.h) runs the tool too.
//
// One helper process serves the session (--serve). A translation reads guest memory (descriptor tables, the fetch shader), which only the
// game has: the tool asks for each read, and for the walk of the resource tables, and the thread that waits for the shader answers.
// A tool that ends, hangs or refuses never stops the game: it is logged and counted, and the next miss starts it again. The draw or
// dispatch that needs such a shader is left out.

#include <filesystem>
#include <mutex>
#include <nlohmann/json_fwd.hpp>

#include "arico/vk/native_vkb_shader_store.h"

namespace Core::Vkb::ShaderTool {

/// The tool's program is there (looked at once; when it is not, that is logged)
[[nodiscard]] bool On();
/// The tool's program file: next to the engine module
[[nodiscard]] std::filesystem::path Program();
/// The translator's sources this module was built from: the tool refuses to work for a game built from others
[[nodiscard]] const char* SourceKey();

/// A miss: the tool builds the stage of `in` (`local_x`: the compute stage's local size x, graphics 0), then it is taken from the store into
/// `out`. False: the reason was logged.
bool Fetch(const ShaderStore::Inputs& in, u32 local_x, ShaderStore::Translation& out);

/// Windows: puts a process (a HANDLE) into the game's job object, so it ends with the game. False: it may outlive the game.
bool EndWithGame(void* process);
/// Held around the start of a process that inherits handles, so none inherits another's pipe
[[nodiscard]] std::mutex& StartMutex();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::ShaderTool
