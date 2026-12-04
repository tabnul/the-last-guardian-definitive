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

/// Texture packs (docs/texture-pack.md, tlg.ini texture_pack) in the new engine, loaded the way the normal renderer loads them (vk_texture_pack.cpp TexturePack):
///  - Pack: texpack/<name>/index.txt (ps4-texturepack-generator) maps the XXH3 of a texture's top level, as the game holds it, to a DDS (BC7 colour, BC5 normal
///    map, BC4 single channel) with a full chain of levels. The game files and the game's memory are never changed.
///  - Key: where a texture's contents arrive (its upload from the game's memory, a file read, a move), the same place as the Xbox pad key (native_vkb_xbox_pad.h):
///    2D block-compressed textures of one layer get the XXH3 of their top level while a pack is installed (with no pack folder nothing is hashed), so a pack
///    switched on later finds the textures already loaded.
///  - Swap: the one bind lookup of sampled views (Core::Vkb::ViewForCompute) gives the pack image's view for a keyed texture with a pack entry, for whole-texture
///    views only (a part of the levels or layers, or a format the pack image cannot stand in for, keeps the game's texture), as the normal renderer refuses them.
///  - Loading: on the first lookup of an entry, the file is read on a worker thread; once a frame (the objects tick) read files are uploaded (at most 256 MB a
///    frame), outside this module's lock so lookups go on meanwhile. Until then the game's texture is shown. A load put off for room is tried again by the tick
///    (binds are memoized, so a still scene would not look the texture up again). A broken file keeps the game's texture for good (one warning line).
///  - Memory: as the normal renderer, the pack only takes video memory the game leaves free: it loads while the process uses less than 65% of the driver's
///    budget and frees its least recently looked-up images above 70% (TLG_TEXPACK_BUDGET_MB=N: act as if the budget were N MB). A pack image is freed when the
///    last game texture holding its key goes (the game's own lifetime, instead of the normal renderer's 30 s timer: a still scene does not re-bind, so a timer
///    would free images in use).
///  - Live: the setting is read once a frame; a switch frees the loaded images; every change of an answer moves Core::Vkb::SwapEpoch.
/// Counted and named: the engine report's `texture_pack`, a log line per switch and once a minute while a pack is on. LEGACY(texture_pack):
/// TLG_VKB_TEXTURE_PACK=0 = no key, no swap (the old behaviour: the setting has no effect in the new engine and the menu row is greyed).
namespace Core::Vkb::TexturePack {

/// The switch (TLG_VKB_TEXTURE_PACK, default on)
[[nodiscard]] bool On();
/// Whether a texture of this kind gets a key (On, a pack folder installed, a 2D block-compressed texture of one layer in a format packs replace)
[[nodiscard]] bool Candidate(vk::Format format, bool is_2d, u32 layers);
/// The key of a texture's top level (`top`: its bytes as the game holds them); 0 when it could not be read
[[nodiscard]] u64 Key(std::span<const u8> top);
/// A texture's key changed from `before` to `after` (0: none; called with the objects lock held): a pack image is kept while a texture holds its key
void Hold(u64 before, u64 after);
/// Once a frame (the objects tick): follows the setting, uploads read files, frees what is no longer held or what the game needs the memory for. True when a
/// lookup answer may have changed (the caller moves the swap epoch).
bool Tick(const VkbVulkan::Instance& instance);
/// Whether a pack is on
[[nodiscard]] bool Active();
/// The pack image's view in place of a view of keyed texture `texture_id` (its view type, format, channels and range; `image_mips`: the texture's levels). Null:
/// no entry for the key, not loaded yet (the load is started), or a view the pack image cannot stand in for (counted by reason).
vk::ImageView View(u64 key, u64 texture_id, vk::ImageViewType type, vk::Format format, const vk::ComponentMapping& components, const vk::ImageSubresourceRange& range,
                   u32 image_mips, vk::Image* image);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Vkb::TexturePack
