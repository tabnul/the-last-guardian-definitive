// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

/// A Map that throws the old contents of a buffer away hands out a new block of the frame memory and records the copy of that block into the buffer at once, before the caller
/// has filled it. The console runs that copy after the game's submit. Our work goes to the card in the order of the calls, so the copy waits here instead and is made at the
/// first draw, dispatch or copy the thread makes after the Map: nothing of its work lies between, so the order is the same.
namespace Core::NativeDraw {

/// The game's buffer copy, called from `ret`: true when it belongs to a Map and is made later (or, on a thread that may never make one, was made to wait for the submit).
[[nodiscard]] bool KeepMapCopy(u64 destination, u64 source, u64 bytes, u64 ret);
/// This thread's waiting copies are made now: before the first work that can read them.
void TakePendingMapCopies();
[[nodiscard]] bool MapCopiesWaiting();
/// The same at the game's graphics submit; its thread is the only one whose copies may wait.
void TakeMapCopiesAtSubmit();
[[nodiscard]] nlohmann::json MapCopyReport();

} // namespace Core::NativeDraw
