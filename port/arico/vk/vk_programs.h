// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/vk/vk_dispatch.h"
#include "arico/vk/vk_draw.h"

/// Where the draw path gets the program behind a ProgramId from. In the game that is the shader translator's store; the recorder of a frame (vk_trace.cpp) looks on, and a
/// replayed frame (tools/replay) brings its own programs.
namespace Core::Device::Programs {

using DrawStore = const Draws::Program* (*)(ProgramId);
using DispatchStore = const Dispatches::Program* (*)(ProgramId);

class Source {
public:
    virtual ~Source() = default;
    virtual const Draws::Program* Draw(ProgramId id, DrawStore store) = 0;
    /// The quicker form of the same program; null: the draw goes with the other one
    virtual const Draws::Program* Row(ProgramId id, DrawStore store) = 0;
    virtual const Dispatches::Program* Dispatch(ProgramId id, DispatchStore store) = 0;
};
/// Set once, before the first draw; null in a normal run
inline Source* source = nullptr;

[[nodiscard]] inline const Draws::Program* Draw(ProgramId id, DrawStore store) { return source == nullptr ? store(id) : source->Draw(id, store); }
[[nodiscard]] inline const Draws::Program* Row(ProgramId id, DrawStore store) { return source == nullptr ? store(id) : source->Row(id, store); }
[[nodiscard]] inline const Dispatches::Program* Dispatch(ProgramId id, DispatchStore store) { return source == nullptr ? store(id) : source->Dispatch(id, store); }

} // namespace Core::Device::Programs
