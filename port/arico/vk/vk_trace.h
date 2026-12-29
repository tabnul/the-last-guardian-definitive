// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <memory>
#include <string>

#include "arico/device/device_interface.h"
#include "arico/vk/vk_common.h"

namespace Core::Trace {
struct Recipe;
}

/// The recorder of one frame (TLG_TRACE_FRAME; tools/replay/README.md). It stands between the hooks and the device: every call goes through it, and in the wanted frame it writes
/// down the call and everything the call needs. With the switch not set there is no recorder at all, and nothing here runs.
namespace Core::Device::Tracing {

/// The frame to record, counted in presented pictures; 0: none
[[nodiscard]] u64 WantedFrame();
/// The recorder in front of `next`
[[nodiscard]] Interface& Recorder(Interface& next);

/// A picture of the game went to the screen: `texture` holds it
void NoteShown(TextureId texture);
/// The dispatch that puts the frame together goes to the card next, and our antialiasing will write over the scene it reads. The recorder does not see that
/// work: it takes the scene now, and once more after the dispatch.
void NoteCombine(const DispatchState& state);

/// From here on, what every pipeline is made of is remembered (nothing when no frame is wanted). Call it once, right after the dispatcher got its functions.
void WatchPrograms();
/// What a pipeline was made from; null: `why` says what is in the way
[[nodiscard]] std::shared_ptr<const Trace::Recipe> RecipeOf(vk::Pipeline pipeline, std::string& why);

} // namespace Core::Device::Tracing
