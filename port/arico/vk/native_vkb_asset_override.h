// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <nlohmann/json_fwd.hpp>
#include "base/types.h"
#include "arico/vk/vk_common.h"

namespace Core::Vk {
class Context;
}

/// The one hook through which our own pictures take the place of the game's textures: hint images and button icons (native_vkb_xbox_pad.h) and texture packs
/// (native_vkb_texture_pack.h). The texture objects (native_vkb_objects.cpp) know nothing else of them:
///  - a texture whose contents arrive (at its creation or from a file read) gets its keys (Wants, KeysOf, Set); a GPU copy or move into its top level carries or
///    clears them (Set); its end gives them back (Release);
///  - a lookup of one of its views asks View first; button pictures go before packs;
///  - Tick once a frame follows the settings.
namespace Core::Vkb::AssetOverride {

/// What a texture holds of the game's own pictures, by the contents of its top level; 0: nothing we replace
struct Keys {
    u64 button{}; ///< one of the game's pad pictures or a keyboard slot
    u64 pack{};   ///< its texture pack key, while a pack is installed
    [[nodiscard]] bool Any() const {
        return button != 0 || pack != 0;
    }
};

/// The kind of a texture
struct Kind {
    vk::Format format{};
    bool is_2d{};
    u32 layers{}, width{}, height{};
};

/// Which keys a texture of this kind can have (its top level is looked at when any)
struct Wanted {
    bool button{}, pack{};
    [[nodiscard]] bool Any() const {
        return button || pack;
    }
};
[[nodiscard]] Wanted Wants(const Kind& kind);
/// The keys of a texture's top level (`top`: its bytes as the game holds them)
[[nodiscard]] Keys KeysOf(Wanted wanted, std::span<const u8> top);
/// The texture's keys become `now` (the objects lock held). True when a lookup answer of it may change (the caller moves the swap epoch).
[[nodiscard]] bool Set(Keys& held, Keys now, const Kind& kind);
/// The texture goes (the objects lock held)
void Release(const Keys& held);
/// New contents gave a texture another button picture key (counted; outside the objects lock)
void NoteButton(u64 key);
/// Our picture's view in place of a view of texture `texture_id` (its view type, format, channels and range; `image_mips`: the texture's levels). Null: the game's.
[[nodiscard]] vk::ImageView View(const Keys& held, u64 texture_id, vk::ImageViewType type, vk::Format format, const vk::ComponentMapping& components,
                                 const vk::ImageSubresourceRange& range, u32 image_mips, vk::Image* image);
/// Once a frame (the objects tick): `changed` is called after each part whose lookup answers may have changed
void Tick(const Core::Vk::Context& instance, void (*changed)());
[[nodiscard]] nlohmann::json ButtonReport();
[[nodiscard]] nlohmann::json PackReport();

} // namespace Core::Vkb::AssetOverride
