// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the constant block of the forward passes. Known only from what our own code in port/arico/frame does with it.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// the block a forward pass keeps for one light mask: two constant buffers and two texture descriptors in a row
struct ForwardBlock {
    u8 frame_constants[0x2b0]; ///< copy of RenderDevice.frame_constants
    u8 light_mask[0x50];
    u32 texture_descriptors[8];
    u32 other_texture_descriptors[8];
};
static_assert(offsetof(ForwardBlock, frame_constants) == 0x0);
static_assert(offsetof(ForwardBlock, light_mask) == 0x2b0);
static_assert(offsetof(ForwardBlock, texture_descriptors) == 0x300);
static_assert(offsetof(ForwardBlock, other_texture_descriptors) == 0x320);
static_assert(sizeof(ForwardBlock) == 0x340);

} // namespace Core::Binding
