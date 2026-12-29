// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: mask read. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// a compute pass that reads the cascade shadow with two buffers, and writes two buffers
struct MaskReadJob {
    u64 outputs[2];
    u64 inputs[2];
    u8 unused_020[0x10];
    u64 constant_buffer;
};
static_assert(offsetof(MaskReadJob, outputs) == 0x0);
static_assert(offsetof(MaskReadJob, inputs) == 0x10);
static_assert(offsetof(MaskReadJob, constant_buffer) == 0x30);

struct MaskReadSystem {
    u8 unused_000[0x248];
    u64 owner;
};
static_assert(offsetof(MaskReadSystem, owner) == 0x248);

struct MaskReadOwner {
    u8 unused_000[0x48];
    u32 element_count; ///< 256 per group
};
static_assert(offsetof(MaskReadOwner, element_count) == 0x48);

} // namespace Core::Binding
