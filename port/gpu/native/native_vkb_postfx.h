// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>

/// The menu's filters on the finished picture under the engine-to-Vulkan backend (TLG_VKB=1), run by its presenter before the post process pass
/// (vkb_core/vkb_postfx.h), as the normal renderer's presenter runs them (shadps4 postfx_pass.cpp). Light header: the in-game menu asks it too.
namespace Core::Vkb::PostFx {

/// SMAA 1x (tlg.ini `smaa`, the menu's "SMAA 1x" row): `TLG_VKB_SMAA=0` keeps the old behaviour (the backend draws no SMAA and the menu greys the row).
/// Default on. Read once.
[[nodiscard]] bool SmaaSwitch();
/// The presenter's note of one frame: SMAA ran at width x height, or the menu asked for it while the switch was off (printed once)
void CountSmaa(bool ran, unsigned width, unsigned height);
/// Frames with SMAA, frames where the menu asked for it while the switch was off, the size it last ran at
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::PostFx
