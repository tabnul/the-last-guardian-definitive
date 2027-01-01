// SPDX-License-Identifier: GPL-2.0-or-later
// The settings of ray tracing: their values, the rows of the in-game Ray tracing tab, and the saved sets. They are kept in ray_tracing.txt next to tlg.ini and can
// all change while the game runs. The tab makes its rows from Rows(), so a setting added there is on the screen and in the file at once.
#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>

#include "base/types.h"

namespace RaySettings {

/// What a lamp is to the player
enum Kind : u32 { Torch, Barrel, Eye, Shaft, Bounce, Made, Spot, KindCount };

/// The settings a kind of lamp has for itself. All are floats, switches too (0 or 1): one table then describes them all
struct Lamp {
    float on = 1;       ///< off: this kind keeps the game's own light
    float strength = 1;
    float reach = 1;    ///< times its own; the made-up light: metres
    float width = 1;    ///< of the cone, times its own
    float shadow = 1;   ///< off: it shines through everything
    float dark = 1;     ///< up to 1 the share of its light a blocker takes away; above 1 the rest of the picture gets darker there too
    float soft = 1;     ///< times the general softness
    float warmth = 0;   ///< -1 cooler to 1 warmer
    float start = 0;    ///< metres around the light that get none of it
    float gap = -1;     ///< metres next to the light where nothing casts a shadow; below 0 the general one
};

struct Values {
    float strength = 1, reach = 1.7f, extra = 1, soft = 8, calm = 0.25f, clear = 1.2f;
    float markers = 0, split = 1, lamps = 32, range = 80;
    std::array<Lamp, KindCount> kind;
    float shaft_min = 80;  ///< metres: a spot lamp that reaches at least this far is a light shaft
    float made_axis = 15;  ///< metres: a shaft with no bounce light of the game this near its axis gets a made-up one
    float sun = 1, sun_replace = 0, sun_dark = 1, sun_soft = 0.5f, sun_length = 200, sun_fade = 150, sun_offset = 0.05f;
    float corner = 1, corner_dark = 1, corner_reach = 2, corner_fade = 80;
    float indirect = 1, indirect_strength = 0.5f, indirect_reach = 12;
    float reconstruct = 0;

    Values();
};

struct Row {
    std::string key;   ///< in the file
    std::string group, label, help;
    float low{}, high{};
    const char* format{}; ///< null: a switch
    size_t offset{};      ///< of its float in Values

    [[nodiscard]] float& In(Values& values) const {
        return *reinterpret_cast<float*>(reinterpret_cast<std::byte*>(&values) + offset);
    }
};

/// Every setting, in the order of the tab
[[nodiscard]] std::span<const Row> Rows();

/// The values as they are now; read from the file on the first call. Any thread
[[nodiscard]] Values Now();
/// Takes the values over for the next picture. Out of range: the nearest one that is allowed
void Set(const Values& values);
/// Writes the values as they are now to the file
void Save();

/// Saved sets, one letter each ('A', 'B', 'C')
void SaveSet(char slot);
bool LoadSet(char slot);
[[nodiscard]] bool SetExists(char slot);

/// The text of a file with these values, and back. A line that is not understood is skipped, a value that is missing keeps the standard one
[[nodiscard]] std::string Write(const Values& values);
[[nodiscard]] Values Read(std::string_view text);

} // namespace RaySettings
