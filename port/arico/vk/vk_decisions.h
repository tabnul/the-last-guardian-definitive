// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <optional>

#include "arico/vk/scene_rules.h"

/// What the antialiasing changes about one draw or dispatch, decided inside the device in the order of the game's calls. A recorded frame needs these decisions: the replay draws
/// without an antialiasing of its own (tools/replay/README.md).
namespace Core::Device::Decisions {

struct Look {
    s32 bias_quarters = 0; ///< the sharper mips of the scene, in quarter steps
    u32 anisotropy = 0;    ///< the filter setting of the player, 0: the game's own
    bool jittered = false; ///< the picture shift, in pixels
    std::array<float, 2> jitter{};
    s8 smaa_left_out = -1; ///< a draw of the game's own antialiasing: 1 it only clears, 0 it is drawn; -1: not such a draw

    bool operator==(const Look&) const = default;
};

/// The decisions of the last call on this thread. The recorder empties it before a call and reads it after.
inline thread_local Look noted;
/// Set: every call uses these and decides nothing itself. Only the replay sets it, and it makes its calls on one thread.
inline std::optional<Look> given;

/// The sampler settings of a call; `color_mask`: the colour outputs of the pixel program, 0 for a dispatch
[[nodiscard]] inline Vk::SamplerLook Samplers(u32 color_mask) {
    const Vk::SamplerLook look = given ? Vk::SamplerLook{given->bias_quarters, given->anisotropy} : Vk::Scene().LookFor(color_mask);
    noted.bias_quarters = look.bias_q, noted.anisotropy = look.aniso;
    return look;
}

} // namespace Core::Device::Decisions
