// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

namespace VkbVulkan {
class Instance;
}

/// Button icons: Xbox (issue #61) and keyboard and mouse (issue #136), tlg.ini button_icons, in the new engine. The game draws its button hints from one picture of a PlayStation pad and the
/// Options > Controls screen from a second one; with Xbox icons on, the hint glow is moved in Lua (tlg_lua.cpp ButtonIcons) and the pictures are swapped on the
/// PC side, as the normal renderer does (vk_texture_pack.cpp XboxPictures: the same keys, the same built-in pictures, made by scripts/make_xbox_pad.py).
///  - Key: where a texture's contents arrive (its upload from the game's memory or from a file read), the texture gets the XXH3 of its top level, as the game holds
///    it; only tops of 2D BC7 textures of one layer whose length is that of a game picture's top are hashed. A texture move carries the key, any other GPU copy into the top level clears it.
///  - Swap: the one bind lookup of sampled views (Core::Vkb::ViewForCompute) gives our picture's view for a keyed texture while Xbox icons are on. Our picture can be
///    larger than the game's (the hint pad is 512x256 against 256x128): shaders sample it by normalized coordinates, as in the normal renderer.
///  - Keyboard: each hint has a picture of its own, an empty "slot" texture with a mark (tlg_keycaps.h; the mark is its key). A lookup of a slot asks for its drawing,
///    the next Tick makes it from the player's keys (and again when those change). The Controls screen gets the picture with the default keys.
///  - Mirror: once the boy has the mirror (TlgSettings::MirrorControls) the game adds a label and a line of its own to where a DualShock has its d-pad. The Controls
///    screens are then a second set with a line to the Xbox d-pad, and the game's line (a small RGBA8 picture with a key of its own) is swapped for an empty one.
///  - Live: the setting is read once a frame; a change clears the bind memo, so the next binds follow it.
/// Counted and named: the engine report's `xbox_pad` and one log line per swapped texture. LEGACY(xbox_pad): TLG_VKB_XBOX_PAD=0 = no key, no swap (the old behaviour).
namespace Core::Vkb::XboxPad {

/// The switch (TLG_VKB_XBOX_PAD, default on)
[[nodiscard]] bool On();
/// Whether a texture of this kind can be a game pad picture (its top level is then looked at)
[[nodiscard]] bool Candidate(vk::Format format, bool is_2d, u32 layers, u32 width, u32 height);
/// The key of a texture's top level (`top`: its bytes as the game holds them); 0 when it is not one of the game pictures or a keyboard slot (a top of another length is not hashed)
[[nodiscard]] u64 Key(std::span<const u8> top);
/// Once a frame (the objects tick): follows the setting, makes our pictures at the first need (through the upload batch). True when the icons were switched or a keyboard drawing changed
/// (the caller clears the bind memo).
bool Tick(const VkbVulkan::Instance& instance);
/// Whether binds are swapped now (Xbox or keyboard icons on)
[[nodiscard]] bool Active();
/// Our picture's view in place of a view of keyed texture `texture_id` (its view type, format, channels and range; `image_mips`: the texture's levels). Null (counted):
/// no picture for the key, or a view our picture cannot stand in for (a part of the levels or layers, a format other than the game picture's), as the normal renderer refuses them.
vk::ImageView View(u64 key, u64 texture_id, vk::ImageViewType type, vk::Format format, const vk::ComponentMapping& components, const vk::ImageSubresourceRange& range,
                   u32 image_mips, vk::Image* image);
/// A texture got a key (counted once per texture and key)
void NoteKeyed(u64 key);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::XboxPad
