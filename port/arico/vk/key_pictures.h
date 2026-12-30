// SPDX-License-Identifier: GPL-2.0-or-later
// The pictures with the player's keys that take the place of the game's empty button hints (native_vkb_xbox_pad.cpp shows them). They are drawn in a layer above, which
// hands itself in here.
#pragma once

#include <vector>

#include "base/types.h"

namespace Core::Vk {

/// As it stands: there are no pictures, a hint stays as the game has it
struct KeyPictures {
    static constexpr int Slots = 32;                     ///< hints with a picture of their own
    static constexpr int Width = 512, Height = 256;      ///< drawing size: twice the game picture (256x128)

    virtual ~KeyPictures() = default;
    /// Another number after every change of the keys: the pictures are asked for again then. Asked once a frame
    [[nodiscard]] virtual u32 Version() { return 0; }
    /// The drawing for a hint (RGBA, Width x Height); false for a hint without keys yet. Asked once for each hint after a change
    [[nodiscard]] virtual bool Picture(int /*slot*/, std::vector<u8>& /*rgba*/) { return false; }
};

/// Set once before the Vulkan context is made; null puts the "nothing" object back. The object must live as long as the game runs
void SetKeyPictures(KeyPictures* pictures);

namespace Detail {
extern KeyPictures* key_pictures;
}
[[nodiscard]] inline KeyPictures& Keys() { return *Detail::key_pictures; }

} // namespace Core::Vk
