// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"

namespace Core::Device {

/// The game's render thread, when a scene is set up: `view` is the view record about to be drawn. Hands the main view's matrices to FrameRules
/// (frame_features.h) if it wants the camera
void NoteView(u64 view);

} // namespace Core::Device
