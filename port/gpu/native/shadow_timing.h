// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"

/// Shadow timing: which sun shadow maps are drawn in a frame and which keep the picture of an earlier frame. The rule alone, without the game.
namespace Core::ShadowTiming {

/// The map was not chosen for this frame by its rate: map `cascade` is drawn on every `rate`-th frame, the maps spread over the frames.
[[nodiscard]] constexpr bool OffFrame(u32 cascade, u64 frame, u32 rate) {
    return (cascade + frame) % rate != 0;
}

/// Keep the map of an earlier frame instead of drawing it. `have`: the map holds a picture drawn with a view we saved.
/// `once`: a map the level holds still. The game asks for its drawing in one single frame and never again, so that frame may not be skipped.
[[nodiscard]] constexpr bool Keep(bool have, bool once, u32 cascade, u64 frame, u32 rate) {
    return have && !once && OffFrame(cascade, frame, rate);
}

} // namespace Core::ShadowTiming
