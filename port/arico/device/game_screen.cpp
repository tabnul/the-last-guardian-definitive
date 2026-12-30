// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/game_screen.h"

namespace Core::Device {

namespace {
GameScreen no_screen;
}
namespace Detail {
GameScreen* game_screen = &no_screen;
}

void SetGameScreen(GameScreen* screen) { Detail::game_screen = screen != nullptr ? screen : &no_screen; }

} // namespace Core::Device
