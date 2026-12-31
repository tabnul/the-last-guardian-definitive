// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"

/// The game's drawing thread: the one that makes the calls of a picture. The frame side says so once a picture; the device behind the interface asks.
namespace Core::Device {

/// The calling thread is the drawing thread, and it is about to draw a picture
void NoteDrawingThread();
[[nodiscard]] bool OnDrawingThread() noexcept;

/// How much of the time it worked, looked at every 0.7 s
struct DrawingLoad {
    u32 percent{};
    u32 looks{}; ///< goes up with every new look
};
[[nodiscard]] DrawingLoad LoadOfDrawingThread() noexcept;

} // namespace Core::Device
