// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the ring a frame's short-lived blocks come from. Known only from what our own code in port/arico does with it.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct FrameRing {
    u32 bytes;
    u8 unused_004[4];
    u32 frame_index; ///< 0 to 2, moves at the end of a frame
    u8 unused_00c[0xc];
    u64 start; ///< address of the ring's memory; ours once it is placed
};
static_assert(offsetof(FrameRing, bytes) == 0x0);
static_assert(offsetof(FrameRing, frame_index) == 0x8);
static_assert(offsetof(FrameRing, start) == 0x18);

} // namespace Core::Binding
