// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: target request. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// description of a texture the game's device makes
struct TargetRequest {
    u32 width;
    u32 height;
    u8 kind_words[0x20];
    u32 bind_bits;
};
static_assert(offsetof(TargetRequest, width) == 0x0);
static_assert(offsetof(TargetRequest, height) == 0x4);
static_assert(offsetof(TargetRequest, kind_words) == 0x8);
static_assert(offsetof(TargetRequest, bind_bits) == 0x28);
static_assert(sizeof(TargetRequest) == 0x2c);

} // namespace Core::Binding
