// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: graphics memory. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// memory handed out in a circle, one part per frame
struct FrameMemory {
    u32 size;
    u32 write_offset;
    u32 frame;
    u32 segments[3];
    u64 memory;
};
static_assert(offsetof(FrameMemory, size) == 0x0);
static_assert(offsetof(FrameMemory, write_offset) == 0x4);
static_assert(offsetof(FrameMemory, frame) == 0x8);
static_assert(offsetof(FrameMemory, segments) == 0xc);
static_assert(offsetof(FrameMemory, memory) == 0x18);

} // namespace Core::Binding
