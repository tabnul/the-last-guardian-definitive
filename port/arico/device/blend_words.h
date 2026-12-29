// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/device/draw_state.h"
#include "base/types.h"

/// Blending as the shipped list of pipelines holds it: one word per target, in the console's own numbers.
namespace Core::Device {

/// Fills the blending part of `out` from the word, in the numbers of `DrawState`. A number that means nothing stops the program with a message.
void ReadBlendWord(u32 word, NativeDraw::DrawState::Target& out);

/// The word for "write the colour as it is" of the console's operation on whole pixels. The game never uses another one.
inline constexpr u32 PlainPixelWrite = 0xcc;

} // namespace Core::Device
