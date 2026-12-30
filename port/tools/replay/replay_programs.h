// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <deque>
#include <map>
#include <span>
#include <string>

#include "arico/vk/vk_fixed_state.h"
#include "arico/vk/vk_programs.h"
#include "arico/vk/vk_trace_recipe.h"

/// The programs of a trace, made again from their recipes: the draw path gets them from here instead of from the shader translator's store
namespace Core::Replay {

class TracePrograms final : public Device::Programs::Source {
public:
    /// The addresses in a Program block, told to `place`. False: the block cannot be read.
    [[nodiscard]] static bool Read(std::span<const u8> block, const Trace::Unpack::Place& place);
    /// Makes the program of a block. False: the block cannot be read, or the card's driver does not make it (`error`).
    [[nodiscard]] bool Add(std::span<const u8> block, const Trace::Unpack::Place& place, std::string& error);
    /// The kept form of a draw's fixed-function state, as ProgramId::state wants it; 0: another size than here
    [[nodiscard]] u64 State(std::span<const u8> bytes);

    const Device::Draws::Program* Draw(Device::ProgramId id, Device::Programs::DrawStore) override;
    const Device::Draws::Program* Row(Device::ProgramId, Device::Programs::DrawStore) override { return nullptr; }
    const Device::Dispatches::Program* Dispatch(Device::ProgramId id, Device::Programs::DispatchStore) override;

private:
    std::map<u64, Device::Draws::Program> draws;
    std::map<u64, Device::Dispatches::Program> dispatches;
    std::map<std::string, VkbVulkan::FixedState, std::less<>> states;
};

} // namespace Core::Replay
