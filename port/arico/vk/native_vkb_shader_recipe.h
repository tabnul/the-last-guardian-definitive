// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// TLG_VKB_SHADER_RECIPES: Arico Engine's shader recipes, the inputs of every fresh translation, so a build process can fill the shader
// store (native_vkb_shader_store.h) again without the game: after a new build (its store folder starts empty) or a cleared store.
//
// A recipe holds what the translator read: the stage, the program's hash, base and code, the 16 user data words, the guest memory the
// translator read through them (descriptor tables through Info::ReadUdReg, the fetch shader's code, tessellation constants; the bytes as
// the translator got them), the flattened user data after translation (the resource tables' walk, replayed instead of walked again), the
// runtime info as handed to the translator, where its bindings start, the caller's salt and the compute stage's local size x. It is the
// Classic Engine's way (commit 4e42ca0: video_core/renderer_vulkan/shader_recipe.cpp, ported from deadinside28/bloodborne_pc), on the
// Arico Engine's own translator copy (port/tools/shader-build/shader_recompiler: guest_read_hook, replay_flat, guest_valid_hook in info.h).
//
// Folder: <user>/cache/<serial>-vkb-recipes/<program>_<hw stage>_<sw stage>_<digest>.vkr, written by the store's writer thread. It holds
// program code and game memory: the player's own cache, never shipped (a shipped list names the game file instead). The launcher's "clear
// shader cache" removes cache/<serial>* and so this folder too (port/tests/test_shader_cache.py checks the rule).
// A recipe carries a layout id (native_vkb_shader_fields.h): a build that lays RuntimeInfo or Bindings out otherwise does not read it.
//
// Recording: a recipe is kept for each translation the store keeps (Keep), so one per stage variant the store
// lacked.
//
// Import and repair (the Classic Engine's ImportMissing): at each start the shader pre-build (native_vkb_shader_prebuild.h) builds in the
// background every recipe whose stage the store does not hold, before the shader list: after a new build of the engine, another card,
// driver or setting (a new, empty store folder) the player's own stages come back without being translated during play; a stage file that
// is gone (removed as damaged, or by hand) is built again. The import keeps a record in the store folder (recipes-built-<part>.txt: recipe
// file -> the store file that holds its stage, or "-" when this build cannot make it), so a start with nothing new starts no process.
//
// TLG_VKB_SHADER_RECIPES (default on): =0 records none and imports none (the old behaviour).

#include <filesystem>
#include <map>
#include <span>
#include <vector>
#include <nlohmann/json_fwd.hpp>

#include "arico/vk/native_vkb_shader_store.h"

namespace Core::Vkb::ShaderRecipe {

/// TLG_VKB_SHADER_RECIPES not 0 (read once)
[[nodiscard]] bool On();
/// The game's recipe folder (<user>/cache/<serial>-vkb-recipes; made when missing); empty when it cannot be made
[[nodiscard]] std::filesystem::path Folder();
/// A build process that records (tools/shader-build --serve): the game's recipe folder, before the first recording
void SetFolder(const std::filesystem::path& folder);
/// A recipe file's bytes: the translation's inputs, the flattened user data and the guest memory it read, by address
[[nodiscard]] std::vector<u8> Encode(const ShaderStore::Inputs& in, std::span<const u32> flat, u32 local_x, const std::map<u64, std::vector<u8>>& read);

/// The import's files in the store folder (they go with it: a new store folder starts without them). Record: recipe file -> the store file
/// that holds its stage, or "-". Progress: the recipe a build process works on ("<index> <reached> <recipe file>"). Result: one line per recipe as it ends ("built 1", "already 1",
/// "skipped 1 <reason>"), so a stopped process leaves what it did counted.
/// Left out: one line per recipe a build process stopped on (its file name, how it stopped); never tried again in this folder.
inline std::filesystem::path RecipeRecordFile(const std::filesystem::path& store, u32 part) {
    return store / ("recipes-built-" + std::to_string(part) + ".txt");
}
inline std::filesystem::path RecipeProgressFile(const std::filesystem::path& store, u32 part) {
    return store / ("recipes-build-progress-" + std::to_string(part) + ".txt");
}
inline std::filesystem::path RecipeResultFile(const std::filesystem::path& store, u32 part) {
    return store / ("recipes-build-result-" + std::to_string(part) + ".txt");
}
inline std::filesystem::path RecipeLeftOutFile(const std::filesystem::path& store) {
    return store / "recipes-build-left-out.txt";
}

/// The recipes of `recipe_dir` (of part `part` of `parts`, by program hash; parts 0: all) the import still has to build into `store`: those
/// the record lacks and those whose recorded stage file is gone (`repaired`). The rest is counted by why it is not built.
struct Pending {
    std::vector<std::filesystem::path> files; ///< to build, sorted
    u64 recipes = 0, held = 0, cannot = 0, left_out = 0, repaired = 0;
    bool folder_unreadable = false;
};
[[nodiscard]] Pending FindPending(const std::filesystem::path& store, const std::filesystem::path& recipe_dir, u32 part, u32 parts);

/// Records the guest memory the translator reads on this thread while it lives (when `active`; inactive: nothing happens). Take() keeps
/// the recipe; without it the recording is dropped (a failed translation).
class Recording {
public:
    explicit Recording(bool active);
    ~Recording();
    Recording(const Recording&) = delete;
    Recording& operator=(const Recording&) = delete;
    /// Ends the recording and queues the recipe of the translation since the start: `in` as handed to the store, `info` after
    /// translation (its flattened user data), `local_x` the compute stage's local size x (graphics: 0).
    void Take(const ShaderStore::Inputs& in, const Core::Program::StageInfo& info, u32 local_x);

private:
    bool active_;
};

/// The build process (tlg-shader-build ENGINE STORE RECIPES, or STORE --recipes RECIPES PART PARTS as the game starts it): opens the
/// game's store folder `store_folder` (ShaderStore::OpenForBuild: its profile, refused when the settings or the build differ) and, for every
/// recipe of its part that FindPending names and whose stage the store lacks (the store's own rule, Find), maps the recorded memory at its guest addresses, translates with the recorded inputs and the replayed
/// flattened user data and keeps the stage through the store's own Keep (its encoder and file names). A recipe it cannot read, map or
/// translate is counted and named. No graphics device is used. 0 when the folder was opened (skipped recipes are reported, not
/// failures), 2 when the store folder was refused, 3 when the recipe folder cannot be read, 4 when stages could not be written.
/// Only the translator's four known guest reads are recorded (Info::ReadUdReg through a pointer, the fetch shader, the tessellation
/// constants, the program); a read by another way would see zeros on a mapped page (or stop the process on an unmapped one).
/// Each recipe it handles goes into the record (RecipeRecordFile); before each it writes the progress file, after all the result file.
int BuildStore(const std::filesystem::path& store_folder, const std::filesystem::path& recipe_dir, u32 part = 0, u32 parts = 1);

/// One recipe file into the store (tools/shader-build --recipe). 0 built or already there, 2 the store folder was refused, 3 the file is no
/// recipe of this build or cannot be built (the reason is printed), 4 the stage could not be written.
int BuildRecipe(const std::filesystem::path& store_folder, const std::filesystem::path& recipe);

/// The shader tool at work for a running game (tools/shader-build --serve; native_vkb_shader_tool.h): builds each shader the game sends over
/// the standard input into its store folder and answers over the standard output, until the game ends. The guest memory a translation reads
/// comes from the game. Each new stage's recipe goes to `recipe_folder` (empty: none is kept). 0 the game ended, 2 the folder was refused.
int Serve(const std::filesystem::path& store_folder, const std::filesystem::path& recipe_folder);

/// The sources the linked translator was built from (gpu/CMakeLists.txt, TRANSLATOR_KEY): the game names its own when it starts the tool
[[nodiscard]] const char* TranslatorKey();

/// The shader pre-build's build process for the list (tlg-shader-build ENGINE STORE --list LIST GAME [PART PARTS]): opens the store as
/// BuildStore does, reads LIST (the Classic Engine's shader list, with its reader) and builds the list's entries of its part (by program
/// hash) the store lacks, each converted to Arico Engine's inputs (ShaderList::Convert, native_vkb_shader_list.h; the values it fixes are
/// counted: fixed_dx10_clamp, fixed_depth_before_shader) and its program read from the game folder `game_dir` (length and CRC-32 checked).
/// Before each entry it writes the entry's number into list-build-progress-<part>.txt of the store;
/// entries named in list-build-left-out.txt (a process stopped on them before: the game's parent, native_vkb_shader_prebuild.h) are skipped.
/// Every entry of the part ends counted: built, already in the store, or skipped with its reason (list-build-result-<part>.txt, and the
/// first three of each reason in the log). 0 done, 2 refused, 3 list unreadable,
/// 4 writes failed.
int BuildList(const std::filesystem::path& store_folder, const std::filesystem::path& list, const std::filesystem::path& game_dir, u32 part, u32 parts);

/// recipes kept, recordings dropped (the translation failed or the store did not keep the stage), the folder
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::ShaderRecipe
