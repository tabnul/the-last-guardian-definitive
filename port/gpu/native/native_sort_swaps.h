// SPDX-License-Identifier: GPL-2.0-or-later
// The PS4 C library's sort function (libc.prx, qsort) with quicker swaps. See native_sort_swaps.cpp.

#pragma once

#include "common/types.h"

namespace Core::SortSwaps {
/// Once, before the game starts: `base` is where the image is loaded (the library is linked behind the eboot)
void Install(u64 base);
} // namespace Core::SortSwaps
