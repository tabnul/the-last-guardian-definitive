// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the constants the game hands to its feather and grass simulation programs, one block per dispatch.
// Known only from what those programs read.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct FeatherConstants {
    u8 unused_000[0xcc];
    float step; ///< seconds this run moves the feathers; 0 while the game holds the simulation still
    u8 unused_0d0[0x2c];
    u32 extra_runs; ///< how often the program repeats itself in this dispatch: more than none after a reset, to let the feathers settle
};
static_assert(offsetof(FeatherConstants, step) == 0xcc && offsetof(FeatherConstants, extra_runs) == 0xfc);

struct GrassConstants {
    u8 unused_000[0xcc];
    float step; ///< seconds, less for grass that fades out with distance
};
static_assert(offsetof(GrassConstants, step) == 0xcc);

} // namespace Core::Binding
