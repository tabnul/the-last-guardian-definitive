// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: readbacks. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// fur simulated on the GPU, of which the CPU reads the result
struct FurSimulation {
    u8 unused_000[0x38];
    u64 readback; ///< the FurReadback, 0 = none
    u8 unused_040[0x418];
    u32 result_word; ///< goes in front of the results handed out
    u8 unused_45c[0x14];
    u64 results; ///< the GpuBufferObject the results are read into
    u8 unused_478[0x8];
    u64 second_results; ///< the other channel's
};
static_assert(offsetof(FurSimulation, readback) == 0x38);
static_assert(offsetof(FurSimulation, result_word) == 0x458);
static_assert(offsetof(FurSimulation, results) == 0x470);
static_assert(offsetof(FurSimulation, second_results) == 0x480);

struct FurReadback {
    u8 unused_000[0x2a0];
    u64 gpu_copies[2]; ///< what is mapped, one per channel
    u8 unused_2b0[0x10];
    u64 results[2]; ///< the GpuBufferObject the mapped bytes go to
    u32 pending; ///< not 0: a copy waits to be read
};
static_assert(offsetof(FurReadback, gpu_copies) == 0x2a0);
static_assert(offsetof(FurReadback, results) == 0x2c0);
static_assert(offsetof(FurReadback, pending) == 0x2d0);

/// the object the game asks for compute readbacks
struct ComputeInterface {
    u8 unused_000[0x600];
    u64 flip_staging; ///< texture the flipped picture is copied to, made when first needed
    u64 dispatch_result; ///< buffer the 512K dispatch writes
    u64 dispatch_readback; ///< its copy the CPU reads
    u64 dispatch_write_view;
    u32 dispatch_constants[4];
    u64 dispatch_constant_buffer;
};
static_assert(offsetof(ComputeInterface, flip_staging) == 0x600);
static_assert(offsetof(ComputeInterface, dispatch_result) == 0x608);
static_assert(offsetof(ComputeInterface, dispatch_readback) == 0x610);
static_assert(offsetof(ComputeInterface, dispatch_write_view) == 0x618);
static_assert(offsetof(ComputeInterface, dispatch_constants) == 0x620);
static_assert(offsetof(ComputeInterface, dispatch_constant_buffer) == 0x630);

struct ReadbackRequest {
    u8 unused_000[0x60];
    u64 selector; ///< the TargetSelector
    u8 unused_068[0x38];
    u32 flags; ///< bit 1 = the asked level is copied, not level 0
};
static_assert(offsetof(ReadbackRequest, selector) == 0x60);
static_assert(offsetof(ReadbackRequest, flags) == 0xa0);

struct TargetSelector {
    u8 unused_000[0x38];
    u64 target_key; ///< which target, 0 = none
};
static_assert(offsetof(TargetSelector, target_key) == 0x38);

/// where a readback puts its bytes
struct ReadbackDestination {
    u64 data;
    u32 width;
    u32 height;
    u32 pitch; ///< bytes of a row
};
static_assert(offsetof(ReadbackDestination, data) == 0x0);
static_assert(offsetof(ReadbackDestination, width) == 0x8);
static_assert(offsetof(ReadbackDestination, height) == 0xc);
static_assert(offsetof(ReadbackDestination, pitch) == 0x10);

/// what the render device finds for a TargetSelector
struct SelectedTarget {
    u8 unused_000[0x8];
    u64 size; ///< the TargetSet it belongs to, for the size
    u8 unused_010[0x8];
    u64 textures; ///< the TargetSet with the textures
};
static_assert(offsetof(SelectedTarget, size) == 0x8);
static_assert(offsetof(SelectedTarget, textures) == 0x18);

} // namespace Core::Binding
