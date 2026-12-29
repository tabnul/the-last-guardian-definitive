// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"

/// The draw path looks up a vertex layout's formats in a table of the game's program. There is no game here, so the replay brings that table.
namespace Core::Replay::Formats {

/// Gives the draw path the table; before the first draw
void Open();

/// Whether the table has this DXGI format
[[nodiscard]] bool Known(u32 dxgi);

} // namespace Core::Replay::Formats
