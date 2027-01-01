// SPDX-License-Identifier: GPL-2.0-or-later
// Fills the shared list of the world's objects (arico/device/scene_objects.h) from the game's scene.
#pragma once

#include "base/types.h"

namespace Core::Frame {

/// The render thread, while it holds the scene's lock. Does nothing when nobody reads the list.
void GatherSceneObjects(u64 scene);

} // namespace Core::Frame
