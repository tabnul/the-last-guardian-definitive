// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

#include "arico/device/stage_rate_rules.h"
#include "arico/device/write_window.h"
#include "arico/vk/vk_common.h"
#include "arico/vk/vk_places.h"

/// Compute work of the draw path: finds what a dispatch has bound in our own stores, and records it into the frame's command stream.
namespace Core::Device::Dispatches {

/// A translated compute shader with its pipeline. In the pipeline's one descriptor set come the buffers, then the images, then the samplers.
struct Program {
    vk::Pipeline pipeline{};
    vk::PipelineLayout layout{};
    u64 hash{};
    std::vector<BufferPlace> buffers;
    std::vector<ImagePlace> images;
    std::vector<SamplerPlace> samplers;
    std::vector<Core::Program::WriteWindow::Window> windows; ///< per buffer: the part one dispatch can write, where that is proved
    u32 group_width{};                             ///< threads of a group along x
    u32 shared_bytes{};                            ///< scratch memory of one group
    u32 wide_groups{};                             ///< the shader's loop was split: a dispatch of one group runs as this many (0: as the game asks)
    const Core::Program::RateRules::Program* rate{}; ///< its module has the corrections for frame rates above 30: a dispatch gets the frame's factor
    bool async{};                                  ///< from the game's compute queues
    bool arrays{};                                 ///< an image takes more than one descriptor: not supported
};

/// What the order of the game's calls decides, taken at the call: a dispatch may be recorded later, on another thread
struct Turn {
    u64 normals{}; ///< the game's scratch buffer of the normals gets one of ours in its place (0: it does not)
    u32 body{};    ///< whose
};
[[nodiscard]] Turn TurnOf(const Program& program, const StageBindings& stage);
/// It writes buffers of the card only. (Contents for the game's memory have to be known to the store before the game's next call.)
[[nodiscard]] bool StaysOnCard(const Program& program, const StageBindings& stage);

[[nodiscard]] Result Run(const Program& program, const DispatchState& state, const DispatchArguments& arguments, const Turn& turn);
/// A dispatch of a compute queue that is left out: the game takes the start values of its counters away after the call all the same, so the counters get them here
void OnlyCounters(const DispatchState& state);
/// How often each reason kept a dispatch from being recorded; every reason is there, also at 0
[[nodiscard]] nlohmann::json Refusals();
void Publish();

} // namespace Core::Device::Dispatches
