// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// The engine's translated shader stages, kept for the session and on disk.
//
// The renderer needs each stage (a program and the settings its translation reads) as a Vulkan module. The game has no translator of its
// own: the shader tool (tools/shader-build, native_vkb_shader_tool.h) makes the module and writes it into the store's folder, and the game
// takes it from here, in this session and in every later one. The shader pre-build fills the folder before the game needs a stage. A stored
// translation is used only where its inputs are the same: the program (its length and a 128-bit hash of its words), the settings handed to
// the translator, where its bindings start, a caller's salt, and the kinds of the resources the stage reads through this draw's user data
// (StageSpecialization).
//
// Folder: <user>/cache/<serial>-vkb-shaders/<id>/, id = a hash of the engine's own module file's size and time (any other build: another folder), of
// the translator's profile (another graphics card, driver or setting: another folder) and of every other setting the translator reads
// (TranslatorEnv in the .cpp; port/tests/test_vkb_store_settings.py keeps that list complete). Folders of other ids are removed when a new
// one is opened. The launcher's "clear shader cache" removes cache/<serial>* and so this folder too.

#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include <nlohmann/json_fwd.hpp>

#include "base/types.h"
#include "arico/device/write_window.h"
#include "arico/device/stage_program.h"
#include "arico/device/program_options.h"
#include "arico/device/stage_state.h"

namespace Core::Vkb::ShaderStore {

/// Opens the store for `profile` (the translator's; once, later calls are ignored): finds and lists its folder; when that fails nothing is
/// read or written (said once in the log).
void Open(const Core::Program::Options& profile);

/// What one translation hands back to its caller
struct Translation {
    std::unique_ptr<Core::Program::StageInfo> info; ///< after translation, with the user data of the draw it was asked for
    Core::Program::RuntimeInfo runtime{};       ///< after translation (the translator completes it)
    Core::Program::Bindings end{};     ///< the binding counter after the stage
    std::vector<u32> spv;
    std::vector<Core::Program::WriteWindow::Window> windows; ///< compute: the write windows of the translated program (graphics: empty)
};

/// The inputs of one translation. `salt`: anything else of the caller's that its results depend on (0: nothing).
struct Inputs {
    const Core::Program::ShaderParams& params;
    const Core::Program::RuntimeInfo& runtime; ///< as handed to the translator
    Core::Program::Bindings start{};
    u64 salt{};
};

/// A stored translation for these inputs: true and `out` filled (the info is a copy, set to `in`'s user data and program base). `file`
/// (optional): the name of its file in the store's folder (empty: kept in memory only), for the recipe import's record.
bool Find(const Inputs& in, Translation& out, std::string* file = nullptr);
/// The store's folder is listed (Open's background part is done): ForWarm finds what is on disk
[[nodiscard]] bool Ready();
/// The pipeline warm-up (native_vkb_pipeline_warm.h): the first stored translation of `pgm_hash` with these settings, start and salt,
/// without the program words and the resource kinds (both need a draw's guest memory). Its info has no user data: the warm-up only builds
/// the pipeline from its binding lists. False: none stored.
bool ForWarm(u64 pgm_hash, const Core::Program::RuntimeInfo& runtime, const Core::Program::Bindings& start, u64 salt, Translation& out);
/// Every stored compute stage, for the pipeline warm-up (as ForWarm: no user data)
[[nodiscard]] std::vector<Translation> ComputeStages();
/// Keeps a fresh translation (`info` still holds `in`'s user data) in memory and, once the folder is open, on disk. False when the stage is
/// never kept (a geometry stage: counted). `file` (optional): the name of its file in the store's folder (empty: in memory only).
bool Keep(const Inputs& in, const Core::Program::Options& profile, const Core::Program::StageInfo& info, const Core::Program::RuntimeInfo& runtime, const Core::Program::Bindings& end,
          const std::vector<u32>& spv, const std::vector<Core::Program::WriteWindow::Window>& windows, u64 translate_ns, std::string* file = nullptr);
/// The first member in which a translation differs from `a` (nullptr: the same), compared member by member: the shader list's maker checks each entry with it (native_vkb_shader_recipe.h).
[[nodiscard]] const char* Differs(const Translation& a, const Core::Program::StageInfo& info, const Core::Program::RuntimeInfo& runtime, const Core::Program::Bindings& end,
                                  const std::vector<u32>& spv, const std::vector<Core::Program::WriteWindow::Window>& windows);

/// Test tool (tlg-probe --vkb-compare-stores A B): pairs the stages of two store folders by their inputs and compares each pair as Differs
/// does (and the resource kinds); prints the counts and the summed translation times. 0 = every stage on both sides and all the same.
int CompareStores(const std::filesystem::path& dir_a, const std::filesystem::path& dir_b);

/// Lists the store's folder again and indexes the files it did not know yet (the shader pre-build's build processes write into it while the
/// game runs: native_vkb_shader_prebuild.h). Their .tmp files are left alone. The number of new files.
u64 Rescan();

/// The store's folder (empty while it is not open).
[[nodiscard]] std::filesystem::path Folder();

/// The store's folder also holds profile.bin (the translator profile, raw) and settings.txt (TranslatorSettings in the .cpp), written at
/// Open: the shader pre-build's build process (tools/shader-build, native_vkb_shader_recipe.h) translates with that profile.
/// OpenForBuild opens `folder` for that process: reads its profile into `profile`, and refuses (false, the reason in `why`) a folder whose
/// settings are not this process's own (the process must run with the game's environment) or whose id is not this build's for them (another
/// build of the engine made it). Then Find and Keep work on it as in the game; Flush waits until every queued file is written.
/// `SetEngineModule` (first): that process is tools/shader-build, whose own file is not the engine's: the file of the game's engine module
/// (tlg-probe.exe, libtlggpu.so), which names the build in the folder's id.
void SetEngineModule(std::filesystem::path file);
[[nodiscard]] std::filesystem::path EngineModule(); ///< that file; in the game its own (empty when the system does not name it)
bool OpenForBuild(const std::filesystem::path& folder, Core::Program::Options& profile, std::string& why);
void Flush();
/// Writes a shader recipe's file on the store's writer thread (as "<path>.tmp", then renamed; false, counted and said
/// once, before Open started that thread). Counted apart from the store's own files (report: recipe_files_written,
/// recipe_files_write_failed).
bool QueueWrite(std::filesystem::path path, std::vector<u8> bytes);

/// Build statistics (TLG_SHADER_BUILD_STATS=1, any mode, also off): the same log lines as the Classic Engine's (shader_recipe.cpp), so
/// one reader (port/tools/shader-list/check_run.py) counts both renderers: "Shader built while playing: <hash>_<n> (hw stage <s>)" per
/// fresh translation, "Shader used from the cache: ..., found by the lookup" at the first use of a stored one, "Frame time: <ms> ms, <n>
/// shader builds" per frame and the "Shader builds while playing: ..." summary every 5 s.
void NoteBuild(u64 pgm_hash, u32 hw_stage);
/// One frame was shown (Arico Engine's flip).
void NoteFrame();
/// TLG_SHADER_BUILD_STATS=1: a pipeline the game made while playing (Compile, native_vkb_graphics.cpp), `record` a record-mode twin; `driver_us`
/// the time of the driver's make. Each frame line and the session line count them, so a slow frame shows whether pipeline makes were in it.
void NotePipeline(bool record, u32 driver_us);
/// TLG_SHADER_BUILD_STATS=1 (the caller times the driver's make only then)
[[nodiscard]] bool BuildStatsOn();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::ShaderStore
