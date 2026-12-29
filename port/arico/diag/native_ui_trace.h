// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "base/types.h"

/// UI draw trace (2026-11-07): the title menu entry "Continue" is sometimes not visible (random, any depth). To find the cause, not the effect, every draw of the user interface text
/// (pixel programs named in TLG_UI_TRACE_PS, default bb4d66bf) keeps what it reads from guest memory: each read's kind, address, size, a hash of the bytes and the first 64 bytes as
/// hex and floats (the vertex data of a glyph quad names its screen position, so each draw can be tied to a menu line). The newest 8 presented frames are kept. A frame where the entry
/// is missing can then be compared with one where it shows: which draw, which address, which bytes differ.
/// Switches: TLG_UI_TRACE=1 arms it from the start; `/uitrace?arm=1&ps=hex,hex` and `/uitrace?arm=0` at run time; `/uitrace` returns the JSON; every frame walk freeze writes uitrace.json.
namespace Core::UiTrace {

/// Anyone: armed at all (cheap check before BeginDraw).
[[nodiscard]] bool Armed();

void Arm(bool on, const std::string& ps_list = {});

/// The kept frames as JSON.
[[nodiscard]] std::string Json();

} // namespace Core::UiTrace
