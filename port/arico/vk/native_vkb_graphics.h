// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <nlohmann/json_fwd.hpp>
#include <vector>
#include "base/types.h"
#include "arico/device/bindings.h"

namespace Core::Program {
struct StageInfo;
}
namespace Core::Device::Draws {
struct Program;
}

/// V4 of the engine-to-Vulkan backend: the engine's draws as our own graphics pipelines and passes.
/// V4a: a draw of the device context finds (or compiles, once per variant) our pipeline for the bound vertex and pixel shaders: the programs from their Gnm blocks, the shader
/// environments from the shader objects, the user data their input usage tables describe (the fetch shader and the vertex buffer table included), the fixed-function state from the
/// engine's state objects, the colour and depth target descriptions from the bound views; the slot map of both stages and of the vertex attributes. Nothing is drawn yet.
namespace Core::Vkb::Graphics {

/// The same draw in two halves, for the device interface (arico/device/draw_hooks.cpp). The first half still reads the game's records: which translated shaders and
/// fixed-function state it is.
struct Choice {
    Core::Device::ProgramId program;
    Core::Device::ShaderDescription vertex, pixel;
    bool has_pixel{};
    bool has_vertex_inputs{}; ///< false: the vertex shader reads its vertices itself, from the buffers its views name
    std::span<const Core::Device::Hooks::SlotUse> vertex_uses, pixel_uses; ///< the binding places the shaders read
};
/// False: nothing to draw (counted with its reason). The two lists get the values of StageBindings::user_words
[[nodiscard]] bool Choose(u64 ctx, u32 kind, std::vector<u32>& vertex_words, std::vector<u32>& pixel_words, Choice& out);

/// The chosen program in the terms of the draw path (arico/vk/vk_draw.h); null: it has no pipeline
[[nodiscard]] const Core::Device::Draws::Program* ProgramOf(Core::Device::ProgramId id);
/// Its twin that reads its resources through the global set; null: this draw has none
[[nodiscard]] const Core::Device::Draws::Program* RowProgramOf(Core::Device::ProgramId id);

/// the open batch of record-mode draws goes into the stream (the end of a pass)
void FlushBatch();

/// R2: can a record-mode stage's resources all be found through the global set and the draw's row. False: `why` (when given) is the reason's
/// number in the report's record refusals. The game's Compile refuses a record-mode twin by it; the pipeline warm-up skips such twins by it.
[[nodiscard]] bool RecordEligibleStage(const Core::Program::StageInfo& info, u32* why = nullptr);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::Graphics
