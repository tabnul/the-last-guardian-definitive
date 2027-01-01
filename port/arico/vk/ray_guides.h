// SPDX-License-Identifier: GPL-2.0-or-later
// Pictures of what the surfaces are like (ray_guides.comp), for an antialiasing that also cleans the ray traced light. It asks for them each picture; the ray passes make them and
// then leave more of the cleaning to it.
#pragma once

#include <optional>

#include "arico/vk/ray_tools.h"

namespace Core::Vk::RayGuides {

inline constexpr vk::Format ColourFormat = vk::Format::eB10G11R11UfloatPack32, NormalFormat = vk::Format::eR16G16B16A16Sfloat;

struct Pictures {
    RayTools::Picture albedo, shine, normal; ///< the roughness is the fourth part of `normal`
};

/// The antialiasing can use them. Holds for the next few pictures. From any thread
void Ask();
/// Once per picture, from the ray passes: whether somebody asked
[[nodiscard]] bool Asked();

/// In the job that fills them: they belong to the picture being made
void Give(const Pictures& pictures);
/// In a later job of the same picture; nothing when none were made for it
[[nodiscard]] std::optional<Pictures> Take();

} // namespace Core::Vk::RayGuides
