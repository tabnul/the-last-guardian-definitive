// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/output/menu_layer.h"

namespace Core::Output {

namespace {
MenuLayer no_menu;
}
namespace Detail {
MenuLayer* menu_layer = &no_menu;
}

void SetMenuLayer(MenuLayer* menu) { Detail::menu_layer = menu != nullptr ? menu : &no_menu; }

} // namespace Core::Output
