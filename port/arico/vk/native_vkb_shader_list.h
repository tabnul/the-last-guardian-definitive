// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Arico Engine's shader list is the Classic Engine's (owner decision 2026-11-24: one shipped list for both
// renderers; way A of 2026-11-25). The list file is shader-list/shaders.tlgsl next to the executable, made by
// port/tools/shader-list/make_list.py and read by Arico Engine's own reader (native_vkb_list_file.h, which follows the Classic Engine's
// format field for field and uses none of its code). Each entry names one shader stage as the normal
// renderer's translator was handed it, its program by where the player's game files hold it; Convert below turns it into the inputs of the
// Arico Engine's translator.
//
// Per field of Arico Engine's inputs (native_vkb_shader_fields.h, by member name):
// - copied: the stages, the program's hash and base, the 16 user data words, the flattened user data, the recorded memory reads, the vertex
//   input layout (without the Classic Engine's `semantic`, which Arico Engine does not have), every runtime info field both renderers
//   have, and the binding starts `unified` and `buffer`;
// - derived: kind (compute when the stage is compute), the code length (the entry's length / 4), salt and local size x (compute: the
//   workgroup's size x, Arico Engine's own rule in native_vkb_compute.cpp, tagged for a feather or grass program that gets the
//   corrections for frame rates above 30, stage_rate_rules.h; graphics: 0), vs.is_indirect (a vertex or instance offset
//   register is named: the Classic Engine sets them only for indirect draws, Arico Engine sets is_indirect with them,
//   native_vkb_graphics.cpp), props.reserved = 0 (spare bits), Bindings.indexed = 0 (Arico Engine never starts a stage past 0 there);
// - fixed (way A; the normal list does not hold them): props.dx10_clamp = 1 and, for a pixel stage, fs.depth_before_shader = 0, the values
//   of every stage Arico Engine recorded (60907 stages of 219 scenes). Each fixed value is counted in the build result. A stage the game
//   uses with another value is never built from the list: the store's rule (same inputs) lets the game translate it while playing, and
//   the store counts that (OutsideFixedValues, report: built_outside_list_fixed_values) with a warning line.
// - dropped: the Classic Engine's Bindings.user_data (its own push constant counter; Arico Engine's translation does not have it).
// A field of either side that is in none of these lists stops the conversion of the entry (counted by reason): nothing is guessed.

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/types.h"
#include "arico/device/stage_program.h"
#include "arico/device/vertex_layout.h"
#include "arico/device/stage_state.h"

namespace Core::Vkb::ListFile {
struct Entry;
}

namespace Core::Vkb::ShaderList {

/// The fixed values of way A (see above)
inline constexpr bool FixedDx10Clamp = true;
inline constexpr bool FixedDepthBeforeShader = false;

/// A stage whose inputs hold another value than the list's fixed ones: the list can never hold it
[[nodiscard]] inline bool OutsideFixedValues(const Core::Program::RuntimeInfo& runtime) {
    return runtime.props.dx10_clamp != FixedDx10Clamp ||
           (runtime.hw_stage == Core::Program::HwStage::Fragment && runtime.hw.fs.depth_before_shader != FixedDepthBeforeShader);
}

/// The list of this game: TLG_VKB_SHADER_LIST (a path; "0": none), else shaders.tlgsl in shader-list/ next to the executable or one folder
/// above it (a build in port/out); the US game (CUSA03627) without a list of its own reads the European one's (CUSA03745: the same game
/// files), and says so. Empty when there is none.
[[nodiscard]] std::filesystem::path Path();

/// An id of the list file's contents (its size and a hash of its bytes): the shader pre-build's "built" marker names it. 0 when unreadable.
[[nodiscard]] u64 FileId(const std::filesystem::path& path);

/// One list entry in Arico Engine's form: the inputs of one translation, without the program (the game files hold it)
struct Stage {
    u32 kind{}; ///< 0 graphics, 1 compute
    Core::Program::HwStage hw_stage{};
    Core::Program::SwStage sw_stage{};
    u64 pgm_hash{};
    u64 pgm_base{};
    u64 code_words{};
    std::array<u32, Core::Program::ShaderParams::NumShaderUserData> user_data{};
    std::vector<u32> flat;
    Core::Program::RuntimeInfo runtime{};
    Core::Program::Bindings start{};
    u64 salt{};
    u32 local_x{};
    std::optional<Core::Program::VertexLayout> fetch; ///< the vertex input layout in place of the fetch shader's code
    std::vector<std::pair<u64, std::vector<u8>>> regions; ///< the recorded memory reads, without the program
    bool fixed_dx10_clamp{};          ///< the conversion set dx10_clamp to its fixed value (every stage)
    bool fixed_depth_before_shader{}; ///< the conversion set depth_before_shader to its fixed value (a pixel stage)
};

/// Arico Engine's form of a normal list entry; nullopt with the reason in `why` when a field has no rule (see above) or the entry is not
/// one Arico Engine can build (a geometry stage, a damaged entry).
[[nodiscard]] std::optional<Stage> Convert(const ListFile::Entry& entry, std::string& why);

/// The files of the list build in the store folder (they go with it: the launcher's "clear shader cache" removes them, and a new build of
/// the engine, card or setting has a new folder without them). Progress: the entry a build process works on. Result: its counts. Left out: a
/// first line "list <id>", then one line per entry a build process stopped on (its number, how it stopped). Built: the marker of a finished
/// build, first line "list <id> game <files>": a start that finds it with the same first line builds nothing.
inline std::filesystem::path ProgressFile(const std::filesystem::path& store, u32 part) {
    return store / ("list-build-progress-" + std::to_string(part) + ".txt");
}
inline std::filesystem::path ResultFile(const std::filesystem::path& store, u32 part) {
    return store / ("list-build-result-" + std::to_string(part) + ".txt");
}
inline std::filesystem::path LeftOutFile(const std::filesystem::path& store) {
    return store / "list-build-left-out.txt";
}
inline std::filesystem::path BuiltMarker(const std::filesystem::path& store) {
    return store / "list-built.txt";
}

/// The game folder on the host; empty for a packed game (.zar), which the list cannot read yet.
[[nodiscard]] std::filesystem::path HostGameDir();

} // namespace Core::Vkb::ShaderList
