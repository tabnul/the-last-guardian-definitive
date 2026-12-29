// SPDX-License-Identifier: GPL-2.0-or-later
// The few calls to features above this layer that belong to no single draw, dispatch or device: the start, the debug report and the id of a frame's work.
//
// When to register: as a pass listener (pass_listener.h), so before the Vulkan context is made. The lists have no lock.
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "base/types.h"

namespace Core::Vk {

class Context;

/// Called once, when the renderer can take work: the queues, the memory and the stream of recorded work are there, and nothing of the game is recorded yet.
struct StartCall {
    const char* name; ///< unique
    int order;        ///< lower comes first; equal: by name
    void (*start)(const Context&);
};
/// False: one of that name is there already. The object is not owned.
[[nodiscard]] bool Register(StartCall& call);
void Unregister(StartCall& call);
void CallStarts(const Context& context);

/// A part of the renderer's debug report. `name` is its key in it.
struct ReportPart {
    const char* name;
    int order;
    nlohmann::json (*make)();
};
[[nodiscard]] bool Register(ReportPart& part);
void Unregister(ReportPart& part);
/// Puts all parts into `report`
void AddReportParts(nlohmann::json& report);

/// The low-latency id that work sent to the card now belongs to; 0: none, and the work is sent without one. Asked on the thread that sends the work.
using SubmitIdSource = u64 (*)();
void SetSubmitIdSource(SubmitIdSource source); ///< null: always 0
[[nodiscard]] u64 SubmitId();

} // namespace Core::Vk
