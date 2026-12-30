// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Places on the stack of the game's loading functions, counted down from the frame pointer. Known only from what our own hooks in port/arico read there.

#pragma once

#include "base/types.h"

namespace Core::Binding {

/// the function that reads a texture file: how many bytes it asks for
inline constexpr u64 TextureFileBytesBelowFrame = 0x298;
/// the function that makes an index buffer: its size in bytes
inline constexpr u64 IndexBufferBytesBelowFrame = 0x1050;

} // namespace Core::Binding
