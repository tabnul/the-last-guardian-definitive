// SPDX-License-Identifier: GPL-2.0-or-later
// Which lamps of a picture are lit again with rays, and how: what kind each one is, its flicker calmed, its settings worked in. Only decisions: no Vulkan, no memory
// of the card. The passes that light with it are in ray_recorder.cpp.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <vector>

#include "arico/device/ray_lighting.h"
#include "base/types.h"
#include "settings/ray_settings.h"

namespace Core::Vk::RayLamps {

using Three = std::array<float, 3>;
using Device::RayLamp;

inline constexpr u32 Most = 64; ///< in one picture

[[nodiscard]] inline float Dot(const Three& a, const Three& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
[[nodiscard]] inline Three Minus(const Three& a, const Three& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
[[nodiscard]] inline float Apart(const Three& a, const Three& b) {
    const Three way = Minus(a, b);
    return std::sqrt(Dot(way, way));
}

/// The game marks no lamp as torch, barrel or eye; reach and colour tell them apart. A torch is a small bright core and a wide faint glow, both orange. The glow of
/// Trico's eyes is about as wide, with far more blue in it.
[[nodiscard]] inline RaySettings::Kind KindOf(const RayLamp& lamp, const RaySettings::Values& now) {
    if (!lamp.Point()) {
        return lamp.fill ? RaySettings::Bounce : lamp.reach >= now.shaft_min ? RaySettings::Shaft : RaySettings::Spot;
    }
    if (lamp.reach > 2 && lamp.colour[2] > 0.5f * lamp.colour[0]) {
        return RaySettings::Eye;
    }
    return lamp.reach <= 1.5f && lamp.colour[1] > 1.3f * lamp.colour[0] ? RaySettings::Barrel : RaySettings::Torch;
}

/// A flame jumps about from picture to picture. Shadows that jump along are tiring, so ours follow it slowly.
class Calm {
public:
    /// `lamps` as the game has them, `passed`: seconds since the last call, `slow`: seconds to follow a change
    [[nodiscard]] std::vector<RayLamp> Follow(const std::vector<RayLamp>& lamps, float passed, float slow) {
        const float take = slow <= 0 || passed <= 0 || passed > 0.5f ? 1 : 1 - std::exp(-passed / slow);
        std::vector<RayLamp> calm = lamps;
        std::vector<bool> used(last.size());
        for (RayLamp& lamp : calm) {
            size_t nearest = last.size();
            float distance = 0.5f;
            for (size_t i = 0; i < last.size(); ++i) {
                const RayLamp& old = last[i];
                const bool alike = !used[i] && old.Point() == lamp.Point() && lamp.reach < old.reach * 1.3f && old.reach < lamp.reach * 1.3f;
                if (const float apart = Apart(old.position, lamp.position); alike && apart < distance) {
                    nearest = i, distance = apart;
                }
            }
            if (nearest == last.size()) {
                continue;
            }
            used[nearest] = true;
            const RayLamp& old = last[nearest];
            for (u32 i = 0; i < 3; ++i) {
                lamp.position[i] = std::lerp(old.position[i], lamp.position[i], take);
                lamp.colour[i] = std::lerp(old.colour[i], lamp.colour[i], take);
            }
            lamp.reach = std::lerp(old.reach, lamp.reach, take);
        }
        last = calm;
        return calm;
    }

private:
    std::vector<RayLamp> last;
};

enum Flags : u32 { Added = 1, Casts = 2, MadeUp = 4 };
constexpr u32 SlotAt = 8; // from this bit on: 1 + the part of the game's shadow mask that is the lamp's, 0 when it has none

/// A lamp as the shaders get it (ray_lamps.glsl). "game" is the light that is in the picture already, "put" what comes instead. Places are metres from the eye
struct CardLamp {
    Three game_place;
    float game_reach;
    Three way;
    float game_cone_end;
    Three game_colour;
    float falloff;
    Three put_place;
    float put_reach;
    Three put_colour;
    float extra; ///< how much of the light outside the lamp's own reach counts
    float put_cone_end, put_cone_slope, game_cone_slope;
    u32 flags;
    float ball; ///< metres: the size of the light itself, which makes the shadow's edge soft
    float gap, dark, start;
    Three marker;
    float inner_reach; ///< its own reach, without the stretch; made up light: how far to look for the spot the shaft falls on
    std::array<Device::LampCut, 2> cuts;
    float nearest, limit, cut_floor, cut_both;
};
static_assert(sizeof(CardLamp) == 176);

/// For the list in the menu
struct SeenLamp {
    RaySettings::Kind kind{};
    float distance{}, reach{};
    Three colour{};
    bool shadow{};
};

struct Choice {
    std::vector<CardLamp> lamps; ///< the wide lights first
    u32 wide{};                  ///< how many of them are shafts and spots; those are smoothed apart from the small ones
    std::vector<SeenLamp> seen;
};

[[nodiscard]] inline Three MarkerColour(RaySettings::Kind kind) {
    constexpr std::array<Three, RaySettings::KindCount> Colours{{{1, .45f, .05f}, {.1f, 1, .8f}, {1, .15f, 1}, {1, 1, .3f}, {.25f, .45f, 1}, {1, .1f, .1f}, {.2f, 1, .2f}}};
    return Colours[kind];
}

namespace Detail {

[[nodiscard]] inline CardLamp Fill(const RayLamp& game, const RayLamp& calm, RaySettings::Kind kind, const Three& eye, const RaySettings::Values& now) {
    const RaySettings::Lamp& mine = now.kind[kind];
    const bool added = kind == RaySettings::Bounce || kind == RaySettings::Made;
    CardLamp out{};
    out.game_place = Minus(game.position, eye), out.game_reach = game.reach, out.game_colour = game.colour, out.falloff = std::max(game.falloff, 1e-5f);
    out.cuts = game.cuts, out.cut_floor = game.cut_floor, out.cut_both = game.cut_both, out.nearest = game.nearest, out.limit = game.limit;
    out.way = game.direction, out.game_cone_end = game.cone_end, out.game_cone_slope = game.cone_slope;
    out.put_place = Minus(calm.position, eye), out.put_cone_end = -2;
    out.inner_reach = calm.reach * mine.reach;
    out.put_reach = out.inner_reach * (game.Point() && game.reach >= 1 && !added ? std::max(now.reach, 1.0f) : 1.0f);
    const float strength = now.strength * mine.strength;
    out.put_colour = {calm.colour[0] * strength * std::max(1 + 0.3f * mine.warmth, 0.0f), calm.colour[1] * strength,
                      calm.colour[2] * strength * std::max(1 - 0.3f * mine.warmth, 0.0f)};
    out.extra = now.extra;
    if (!game.Point()) {
        out.put_cone_end = game.cone_end, out.put_cone_slope = game.cone_slope;
        if (mine.width != 1) {
            constexpr float Half = 3.14159265f;
            const float outside = std::min(std::acos(std::clamp(game.cone_end, -1.0f, 1.0f)) * mine.width, Half);
            const float inside = std::min(std::acos(std::clamp(game.cone_end + 1 / game.cone_slope, -1.0f, 1.0f)) * mine.width, outside * 0.999f);
            out.put_cone_end = std::cos(outside), out.put_cone_slope = 1 / std::max(std::cos(inside) - std::cos(outside), 1e-4f);
        }
    }
    out.flags = (added ? Added : 0u) | (mine.shadow != 0 ? Casts : 0u) | (static_cast<u32>(game.slot + 1) << SlotAt);
    out.ball = std::clamp(game.reach * 0.01f, 0.02f, 0.15f) * mine.soft * now.soft;
    out.gap = mine.gap >= 0 ? mine.gap : now.clear;
    out.dark = mine.dark, out.start = mine.start, out.marker = MarkerColour(kind);
    return out;
}

/// The light a shaft throws back from where it falls on the ground, for shafts the game's makers gave none
[[nodiscard]] inline CardLamp MakeUp(const RayLamp& shaft, const RayLamp& calm, const Three& eye, const RaySettings::Values& now) {
    CardLamp out = Fill(shaft, calm, RaySettings::Made, eye, now);
    const RaySettings::Lamp& mine = now.kind[RaySettings::Made];
    out.flags = (out.flags & Casts) | Added | MadeUp; // the shaft's own shadow is another one
    out.put_reach = mine.reach, out.inner_reach = shaft.reach, out.falloff = 1.5f, out.put_cone_end = -2, out.nearest = 0;
    out.ball = 0.15f * mine.soft * now.soft;
    return out;
}

[[nodiscard]] inline bool HasBounce(const RayLamp& shaft, std::span<const RayLamp> lamps, float axis) {
    return std::ranges::any_of(lamps, [&](const RayLamp& other) {
        if (other.Point() || !other.fill) {
            return false;
        }
        const Three to = Minus(other.position, shaft.position);
        const float along = Dot(to, shaft.direction);
        const Three aside{to[0] - along * shaft.direction[0], to[1] - along * shaft.direction[1], to[2] - along * shaft.direction[2]};
        return along > 0 && std::sqrt(Dot(aside, aside)) < axis;
    });
}

} // namespace Detail

/// `calm`: the same lamps in the same order, from Calm::Follow
[[nodiscard]] inline Choice Choose(const std::vector<RayLamp>& lamps, const std::vector<RayLamp>& calm, const Three& eye, const RaySettings::Values& now) {
    struct Candidate {
        size_t number;
        RaySettings::Kind kind;
        float distance;
    };
    std::vector<Candidate> in_range;
    for (size_t i = 0; i < lamps.size(); ++i) {
        const RayLamp& lamp = lamps[i];
        const RaySettings::Kind kind = KindOf(lamp, now);
        const RaySettings::Lamp& mine = now.kind[kind];
        // the small ones that fill the dark in are for a face or a feather, no light that something throws back
        const bool no_bounce = kind == RaySettings::Bounce && (lamp.reach < 10 || mine.reach <= 0 || mine.strength <= 0);
        const float distance = Apart(lamp.position, eye), stretch = lamp.Point() && lamp.reach >= 1 ? std::max(now.reach, 1.0f) : 1.0f;
        if (mine.on != 0 && !no_bounce && distance - lamp.reach * mine.reach * stretch < now.range) {
            in_range.push_back({i, kind, distance});
        }
    }
    std::ranges::stable_sort(in_range, {}, &Candidate::distance);
    const size_t most = std::min<size_t>(static_cast<size_t>(std::max(now.lamps, 0.0f)), Most);
    in_range.resize(std::min(in_range.size(), most));

    Choice out;
    std::vector<CardLamp> small;
    for (const Candidate& one : in_range) {
        const bool wide = one.kind == RaySettings::Shaft || one.kind == RaySettings::Spot;
        (wide ? out.lamps : small).push_back(Detail::Fill(lamps[one.number], calm[one.number], one.kind, eye, now));
        out.seen.push_back({one.kind, one.distance, lamps[one.number].reach, lamps[one.number].colour, lamps[one.number].shadow});
    }
    out.wide = static_cast<u32>(out.lamps.size());
    const RaySettings::Lamp& made = now.kind[RaySettings::Made];
    for (const Candidate& one : in_range) {
        if (one.kind == RaySettings::Shaft && made.on != 0 && made.strength > 0 && made.reach > 0 && out.lamps.size() + small.size() < Most &&
            !Detail::HasBounce(lamps[one.number], lamps, now.made_axis)) {
            small.push_back(Detail::MakeUp(lamps[one.number], calm[one.number], eye, now));
            out.seen.push_back({RaySettings::Made, one.distance, made.reach, lamps[one.number].colour, false});
        }
    }
    out.lamps.insert(out.lamps.end(), small.begin(), small.end());
    return out;
}

} // namespace Core::Vk::RayLamps
