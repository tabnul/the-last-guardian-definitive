// SPDX-FileCopyrightText: Copyright 2026 TLG PC port
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/vk/native_vkb_asset_override.h"

#include <nlohmann/json.hpp>

#include "arico/vk/native_vkb_texture_pack.h"
#include "arico/vk/native_vkb_xbox_pad.h"

namespace Core::Vkb::AssetOverride {

Wanted Wants(const Kind& kind) {
    return {.button = XboxPad::Candidate(kind.format, kind.is_2d, kind.layers, kind.width, kind.height),
            .pack = TexturePack::Candidate(kind.format, kind.is_2d, kind.layers)};
}

Keys KeysOf(Wanted wanted, std::span<const u8> top) {
    return {.button = wanted.button ? XboxPad::Key(top) : 0, .pack = wanted.pack ? TexturePack::Key(top) : 0};
}

bool Set(Keys& held, Keys now, const Kind& kind) {
    if (now.pack != 0 && !TexturePack::Candidate(kind.format, kind.is_2d, kind.layers)) {
        now.pack = 0; // a copy or move into a texture packs do not replace (more layers, another format): no pack image would fit it
    }
    const bool changed = held.button != now.button || held.pack != now.pack;
    if (held.pack != now.pack) {
        TexturePack::Hold(held.pack, now.pack);
    }
    held = now;
    return changed;
}

void Release(const Keys& held) {
    TexturePack::Hold(held.pack, 0); // a pack image goes with the last texture holding its key
}

void NoteButton(u64 key) {
    XboxPad::NoteKeyed(key);
}

vk::ImageView View(const Keys& held, u64 texture_id, vk::ImageViewType type, vk::Format format, const vk::ComponentMapping& components,
                   const vk::ImageSubresourceRange& range, u32 image_mips, vk::Image* image) {
    if (held.button != 0 && XboxPad::Active()) {
        if (const vk::ImageView ours = XboxPad::View(held.button, texture_id, type, format, components, range, image_mips, image)) {
            return ours;
        }
    }
    if (held.pack != 0 && TexturePack::Active()) {
        return TexturePack::View(held.pack, texture_id, type, format, components, range, image_mips, image);
    }
    return {};
}

void Tick(const Core::Vk::Context& instance, void (*changed)()) {
    if (XboxPad::Tick(instance)) {
        changed(); // button icons switched
    }
    if (TexturePack::Tick(instance)) {
        changed(); // a pack switched, a pack image ready or freed
    }
}

nlohmann::json ButtonReport() {
    return XboxPad::Report();
}

nlohmann::json PackReport() {
    return TexturePack::Report();
}

} // namespace Core::Vkb::AssetOverride
