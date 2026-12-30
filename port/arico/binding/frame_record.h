// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: frame record. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

struct FrameRecord {
    u8 unused_000[0x168];
    u64 buffers; ///< the GpuBuffers filled for this frame
    u8 unused_170[0x78];
    u32 cleared_word; ///< 0 at the start of every frame
    u8 unused_1ec[0x64];
    float vertex_fill; ///< used share of the vertex buffer, 0 to 1
    u32 set_word; ///< 0xffffffff at the start of every frame
};
static_assert(offsetof(FrameRecord, cleared_word) == 0x1e8);
static_assert(offsetof(FrameRecord, set_word) == 0x254);
static_assert(offsetof(FrameRecord, buffers) == 0x168);
static_assert(offsetof(FrameRecord, vertex_fill) == 0x250);

} // namespace Core::Binding
