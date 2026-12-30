// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// The engine's shader pre-build (the player's "Build shaders ahead"). When the store's folder (native_vkb_shader_store.h) is opened
// in the game and a shader list ships with it (native_vkb_shader_list.h) that was not built into this folder yet (no list-built.txt naming
// this list), the game starts build processes in the background (tlg-shader-build FOLDER --list LIST GAME PART PARTS;
// TLG_VKB_SHADER_PREBUILD_JOBS of them, default half the CPU threads, at most 8), which fill the folder from the list while the
// game runs. The store reads their files at each stage load (Rescan) and when the build ends. Every stage load, the session's first (the title)
// too, waits for the build and the pipeline warm-up (at most TLG_VKB_SHADER_PREBUILD_WAIT_S, default 120 s): the Lua stage-load hook of
// port/app/tlg_lua.cpp, shared with the Classic Engine's pre-build. A complete build writes list-built.txt into the folder (naming the
// list and the game files), so the next start builds nothing; the launcher's "clear shader cache" removes the folder and with it the marker.
// The build processes end with the game (Linux: a parent-death signal; Windows: a job object).
//
// A build process never stops the game: one that crashes, fails an assertion or makes no progress on one entry for
// TLG_VKB_SHADER_PREBUILD_ENTRY_S (default 30 s) is started again without that entry (list-build-left-out.txt, so it costs one restart once per
// folder), at most 32 times per part; one that runs longer than TLG_VKB_SHADER_PREBUILD_PART_S (default 600 s) is stopped and its part ends
// without blaming an entry (the next start goes on with it: no marker). Everything is
// counted and logged: entries built, already there, and skipped by reason (programs the game files lack, entries the build could not make).
//
// Before the list, the same background build imports the player's recorded shader recipes whose stage the folder does not hold
// (native_vkb_shader_recipe.h: tlg-shader-build FOLDER --recipes RECIPES PART PARTS, one process per 64 recipes, at most the
// list's count), each part supervised as the list's (a recipe a process stops on is left out: recipes-build-left-out.txt). Stage loads wait
// for it as for the list. That is the Classic Engine's recipe import (ImportMissing): it also repairs the store (a stage file that is gone is
// built again). The list's marker keeps how many stage files the folder held when the list build ended (store_files); a start that finds
// fewer builds the list again, so list stages that are gone come back too. TLG_VKB_SHADER_RECIPES=0: no recipes recorded, none imported and
// no list repair (the old behaviour).
//
// With the player's "Build shaders ahead" off nothing here runs (the store still keeps every stage the game asked for). TLG_VKB_SHADER_LIST=0:
// no list (the store and the recipe import alone).

#include <filesystem>
#include <nlohmann/json_fwd.hpp>

#include "base/types.h"

namespace Core::Vkb::Prebuild {

/// The pre-build runs: the stage-load hook is needed (read once)
[[nodiscard]] bool HookWanted();

/// From the store's opening in the game (its folder): starts the background build when the list needs one. Once.
void Start(const std::filesystem::path& store_folder);

/// A stage load (the Lua hook): reads the files the build wrote so far and waits for the build and the pipeline warm-up to end,
/// at most TLG_VKB_SHADER_PREBUILD_WAIT_S together. At once when neither runs. The screen thread keeps showing the last picture with the progress note.
void StageLoad(const char* what);

/// The background build runs
[[nodiscard]] bool Running();
/// The program is named by the list (build statistics)
[[nodiscard]] bool Listed(u64 pgm_hash);
/// Waits that hit the limit
[[nodiscard]] u32 WaitsGivenUp();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::Prebuild
