// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "arico/vk/key_pictures.h"

/// Button icons: keyboard and mouse (issue #136). The game draws every button hint from one pad
/// picture plus a glow on the button to press. With keys shown, each hint gets a picture of its
/// own (a "slot": game/textures/ui/alert/tlg_guide_NN, an empty BC7 picture with a mark that
/// native_vkb_xbox_pad.cpp swaps for the drawing made here) showing just that hint's keys, labelled
/// with the keys the player bound (key_map), and the glow goes on those keys (tlg_lua.cpp).
namespace TlgKeycaps {

constexpr int Slots = Core::Vk::KeyPictures::Slots;
constexpr int Width = Core::Vk::KeyPictures::Width, Height = Core::Vk::KeyPictures::Height; ///< drawing size: twice the game picture (256x128)

/// The remaps from runtime_pad.c: keys "Hint\tsource\t..\n", pad "Hint\tPlace\n".
void SetMaps(const std::string& keys, const std::string& pad);
/// Changes with every new key or pad map (the hints are rebuilt then).
uint32_t Version();
/// Lua table of the pad remap: the button each hint button glows on ({Cross='Circle'}), "{}"
/// when nothing moved.
std::string PadRemapLua();
/// The slot of a hint's button set ("Cross+StickBaseL", sorted) as a Lua chunk:
/// "return n,{Cross={x,y,stick},..}" with the glow places in game picture space; "return nil"
/// when the slots are used up.
std::string SlotLua(std::string_view set);
/// The drawing for a slot (RGBA, Width x Height); false for a slot without a set yet.
bool Picture(int slot, std::vector<uint8_t>& rgba);

} // namespace TlgKeycaps
