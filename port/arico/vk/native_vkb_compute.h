// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <nlohmann/json_fwd.hpp>
#include <string>
#include <utility>
#include <vector>
#include "base/types.h"
#include "arico/device/bindings.h"
#include "arico/vk/vk_common.h"

namespace Core::Device::Dispatches {
struct Program;
}
namespace Core::Program {
struct StageInfo;
}

/// V3 of the engine-to-Vulkan backend: the engine's compute shaders as our own pipelines.
/// V3a: a dispatch of the device context finds (or compiles, once per variant) our pipeline for the bound compute shader: the program from the shader's Gnm block, the user data its
/// input usage table describes, our pipeline layout, and the slot map (which engine slot every resource the module reads is). Nothing is dispatched yet.
namespace Core::Vkb::Compute {

/// The same dispatch in two halves, for the device interface (arico/device/draw_hooks.cpp). The first half still reads the game's records: which translated shader it is.
struct Choice {
    Core::Device::ProgramId program;
    Core::Device::ShaderDescription shader;
    std::span<const Core::Device::Hooks::SlotUse> uses; ///< the binding places the shader reads
    u32 counters{};                               ///< a bit per write view whose counter the shader uses
};
/// False: nothing to run (counted with its reason). `user_words` gets the values of StageBindings::user_words. `indirect`: the group counts are not known yet
[[nodiscard]] bool Choose(u64 context, bool async, u32 x, u32 y, u32 z, bool indirect, std::vector<u32>& user_words, Choice& out);
/// The shader Choose picked, with all the draw path needs to run it (vk/vk_dispatch.h); null: it was not translated
[[nodiscard]] const Core::Device::Dispatches::Program* ProgramOf(Core::Device::ProgramId id);
/// The debug frame dump and the GPU time per shader, for a dispatch the draw path records: the views to dump after it, and its time stamp
[[nodiscard]] std::vector<std::pair<u64, std::string>> FrameDumpViews(const Core::Device::DispatchState& state);
void NoteTimed(u64 shader, u64 hash, u32 stamp, u32 x, u32 y, u32 z, bool indirect);

/// The pipeline warm-up (native_vkb_pipeline_warm.h): makes the pipeline of a stored compute stage before the game's first dispatch of it, which then
/// takes it. For stages without an image with a dynamic mip index (that one needs the dispatch's user data). False: it could not be made
bool Warm(const Core::Program::StageInfo& info, std::vector<u32> spv);

/// The player's setting for fewer feathers (feather_count): the culling program that visits only every second or third one, always the same ones, in the game's own order (it runs as the
/// one group the game asks for). Null: this program is not the culling one, or all feathers are drawn.
[[nodiscard]] vk::Pipeline FewerFeathers(u64 program);

/// The constant buffer `buffer` was just updated from `source` (the game gave it new memory and a new version): the particle block's (0x1f0 bytes) record count and first record are kept
/// for the dispatches that follow on this thread. The memory they went to is slow to read right after.
void NoteConstants(u64 buffer, u64 source);
/// They were noted for the buffer with this id, in this memory
[[nodiscard]] bool NotedConstants(u64 buffer_id, u64 address, u32& count, u32& first);

/// The same for a dispatch that is recorded later, on another thread: asked at the game's call, given to that thread while it records (null: over)
struct GivenConstants {
    bool known{};
    u32 count{}, first{};
};
[[nodiscard]] GivenConstants NotedFor(const Core::Device::Dispatches::Program& program, const Core::Device::StageBindings& stage);
void GiveConstants(const GivenConstants* constants);

/// The two programs of the game's physics question (rays and boxes): the game waits for their answers
[[nodiscard]] constexpr bool IsQuestion(u64 hash) {
    return hash == 0xe15f3156 || hash == 0x9369a7f3;
}
/// The debug dump of a frame's images is asked for
[[nodiscard]] bool FrameDumpArmed();

/// After the frame's submission has finished (SubmitGraphics): the GPU time of its dispatches, by shader
void FrameDone();

/// Debug (tint hunt, 2026-11-16; /vkb_dump_frame): over the next `submits` graphics submissions, every dispatch dumps each image of at least `min_width` wide
/// it reads or writes, once per image, right after the dispatch, at most `max_images` (log/vkb_image_dump, names in dispatch order). Returns what was armed.
[[nodiscard]] nlohmann::json ArmFrameDump(u32 submits, u32 min_width, u32 max_images);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::Compute
