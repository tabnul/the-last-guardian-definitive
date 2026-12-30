// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// Where the game keeps its own variables and functions, as addresses of the unpacked game program (which starts).

#pragma once

#include "arico/binding/game_constants.h"
#include "arico/binding/game_function_tables.h"
#include "arico/binding/game_functions.h"
#include "arico/binding/game_image.h"
#include "arico/binding/game_variables.h"
#include "base/types.h"

namespace Core::Binding {

/// Where an address of the game program lies in this run
[[nodiscard]] inline u64 InGame(u64 address) {
    return NativeDraw::ImageBase() + (address - 0x1000000);
}

/// The address in the game program of a place in this run (for a log line: the return address of a call)
[[nodiscard]] inline u64 GameAddressOf(u64 place) {
    return place - NativeDraw::ImageBase() + 0x1000000;
}

/// True for a place inside the game program: its code or its data
[[nodiscard]] inline bool IsInGame(u64 place) {
    const u64 image = NativeDraw::ImageBase();
    return image != 0 && place >= image && place - image < 0x6000000;
}

/// True for a place in the game program's code: a return address can stand there
[[nodiscard]] inline bool IsGameCode(u64 place) {
    const u64 image = NativeDraw::ImageBase();
    return image != 0 && place >= image && place - image < 0x14f0000;
}

/// The game's own variable at an address of the game program
template <typename T>
[[nodiscard]] inline T GameVariable(u64 address) {
    return *reinterpret_cast<const T*>(InGame(address));
}

} // namespace Core::Binding
