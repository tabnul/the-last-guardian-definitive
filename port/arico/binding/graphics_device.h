// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: graphics device. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// the used labels of one group of 128
struct LabelMask {
    u64 low;
    u64 high;
};
static_assert(offsetof(LabelMask, low) == 0x0);
static_assert(offsetof(LabelMask, high) == 0x8);
static_assert(sizeof(LabelMask) == 0x10);

/// the graphics device (the global at GraphicsLibraryDevice)
struct GraphicsDevice {
    u8 unused_000[0x10090];
    u64 live_views; ///< count of the views and fetch objects alive
    u64 live_card_blocks; ///< count of the blocks of memory for the graphics card alive
    u8 unused_100a0[0x8];
    u64 live_shared_blocks; ///< the same for memory both sides use
    u8 unused_100b0[0x8];
    u64 garlic_heap;
    u8 unused_100c0[0x10];
    u64 garlic_free[2]; ///< free bytes, and how many of them lie in the list for long lives
    u8 unused_100e0[0x8];
    u64 onion_heap;
    u8 unused_100f0[0x10];
    u64 onion_free[2];
    u8 unused_10110[0x8];
    u64 labels; ///< address of the 8-byte labels
    LabelMask label_masks[0x10];
    u64 full_label_groups[2]; ///< a bit per group without a free label
    u8 unused_10230[0x4];
    u8 mover_off;
    u8 unused_10235[0x3];
    u64 frame_memory; ///< the FrameMemory: small blocks of memory for one frame (labels, constants)
    u32 frame; ///< counts up every frame
    u8 unused_10244[0x20014];
    u64 async_context; ///< the context of the async compute queue
    u8 unused_30260[0x18];
    u64 default_rasterizer_state; ///< the three states of a draw whose context has none bound
    u64 default_blend_state;
    u64 default_depth_stencil_state;
    u8 unused_30290[0x10];
    s64 constant_buffer_version; ///< counts up with every update of a constant buffer
};
static_assert(offsetof(GraphicsDevice, live_views) == 0x10090);
static_assert(offsetof(GraphicsDevice, live_card_blocks) == 0x10098);
static_assert(offsetof(GraphicsDevice, live_shared_blocks) == 0x100a8);
static_assert(offsetof(GraphicsDevice, garlic_heap) == 0x100b8);
static_assert(offsetof(GraphicsDevice, garlic_free) == 0x100d0);
static_assert(offsetof(GraphicsDevice, onion_heap) == 0x100e8);
static_assert(offsetof(GraphicsDevice, onion_free) == 0x10100);
static_assert(offsetof(GraphicsDevice, labels) == 0x10118);
static_assert(offsetof(GraphicsDevice, label_masks) == 0x10120);
static_assert(offsetof(GraphicsDevice, full_label_groups) == 0x10220);
static_assert(offsetof(GraphicsDevice, mover_off) == 0x10234);
static_assert(offsetof(GraphicsDevice, frame_memory) == 0x10238);
static_assert(offsetof(GraphicsDevice, frame) == 0x10240);
static_assert(offsetof(GraphicsDevice, async_context) == 0x30258);
static_assert(offsetof(GraphicsDevice, default_rasterizer_state) == 0x30278);
static_assert(offsetof(GraphicsDevice, default_blend_state) == 0x30280);
static_assert(offsetof(GraphicsDevice, default_depth_stencil_state) == 0x30288);
static_assert(offsetof(GraphicsDevice, constant_buffer_version) == 0x302a0);

} // namespace Core::Binding
