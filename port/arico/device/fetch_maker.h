// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// The fetch object: the small program that reads the vertices of a vertex shader with the input layout it is drawn with. The game made one inside its own draw; our
// draws make it here, the same way and in the same place, so no draw has to run the game's own code first.

#pragma once

#include "base/types.h"

namespace Core::Device {

/// Makes the fetch object of the vertex shader and input layout bound to `context` when both are there and the shader has none yet. Safe from every recording thread.
void EnsureFetchObject(u64 context);

/// How many were made since the start
[[nodiscard]] u64 FetchObjectsMade();

} // namespace Core::Device
