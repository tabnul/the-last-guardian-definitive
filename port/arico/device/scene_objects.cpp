// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/scene_objects.h"

namespace Core::Device {

namespace {
SceneReader no_reader;
}
namespace Detail {
SceneReader* scene_reader = &no_reader;
}

void SetSceneReader(SceneReader* reader) { Detail::scene_reader = reader != nullptr ? reader : &no_reader; }

} // namespace Core::Device
