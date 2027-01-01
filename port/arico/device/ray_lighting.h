// SPDX-License-Identifier: GPL-2.0-or-later
// What the frame code hands to ray tracing: where the camera is, which pictures of the game take part, and the lamps. Plain data; the pass itself is made elsewhere
// (arico/vk/ray_recorder.cpp), and with nobody there the game's own picture stays.
#pragma once

#include <array>
#include <vector>
#include <vector>

#include "arico/device/device_interface.h"
#include "base/types.h"

namespace Core::Device {

/// The camera of a pass. Places are metres from the eye, so they stay exact far away from the world's middle
struct RayCamera {
    std::array<float, 16> to_place{}; ///< columns: (x, y, depth, 1) on the screen, from -1 to 1 with y up, to a place from the eye
    std::array<float, 16> to_screen{}; ///< and back
    std::array<float, 3> eye{};       ///< in the world
    std::array<float, 2> jitter{};    ///< pixels the picture is shifted for the antialiasing
    std::array<u32, 2> size{};        ///< pixels
};

struct SunPass {
    RayCamera camera;
    ViewId depth;
    ViewId mask;                   ///< the game's picture of where the sun is blocked, already filled in by its own shadow maps
    std::array<float, 3> to_sun{}; ///< length 1
    u32 channel{};                 ///< the part of the mask that is the sun's: 0 red to 3 alpha
    bool again{};                  ///< the same camera a second time in this picture: the game draws its mask anew for what comes late
};

/// A plane past which a lamp shines less: bright = (1 - dot(way, place - lamp) / reach) / edge, 0 to 1. As it stands: cuts nothing off
struct LampCut {
    std::array<float, 3> way{};
    float edge{1e-9f};
    bool operator==(const LampCut&) const = default;
};

/// A lamp of the game as it is lit with in this picture
struct RayLamp {
    std::array<float, 3> position{}; ///< in the world
    float reach{};                   ///< metres; from there on it gives nothing
    std::array<float, 3> direction{}; ///< the way it shines, length 1
    float cone_end{-2};              ///< cosine of half the cone; -2: it shines all around
    float cone_slope{};              ///< 1 / (cosine where the fade starts - cone_end)
    std::array<float, 3> colour{};
    float falloff{2};                ///< the power of (1 - distance / reach)
    float nearest{};                 ///< metres: closer by a point lamp gets no brighter, and one with a cone fades out
    float limit{1e9f};               ///< metres: a lamp with a cone stops there
    std::array<LampCut, 2> cuts{};   ///< point lamps only
    float cut_floor{};               ///< what is left of the light behind the planes
    float cut_both{};                ///< 0: lit where one plane lets it through; otherwise both have to, times this
    bool fill{};                     ///< a light that only fills the dark in: the game gives it no strength through thin surfaces
    bool shadow{};                   ///< the game has a shadow map for it
    s32 slot{-1};                    ///< the part of the mask that is its shadow: 0 red to 3 alpha; -1: none, the game lights through everything
    [[nodiscard]] bool Point() const { return cone_end < -1; }
};

struct LampPass {
    RayCamera camera;
    ViewId depth;
    ViewId light;   ///< the lit picture, with all lamps in it
    ViewId surface; ///< the colour of the surfaces
    ViewId mask;    ///< the game's picture of where its lamps with a shadow map are blocked
    std::vector<RayLamp> lamps;
};

/// Shade in corners. Comes after the bounced light, whose rays also find how open every place is
struct CornerPass {
    RayCamera camera;
    ViewId depth;
    ViewId shade; ///< the game's own corner shading, finished: red, 1 open to 0 closed. May be smaller than the screen
};

/// Light that reaches a surface by way of another one. Comes after the lamps, and uses the ones that pass chose
struct BouncePass {
    RayCamera camera;
    ViewId depth;
    ViewId light;                      ///< the lit picture
    ViewId surface;                    ///< the colour of the surfaces
    std::array<float, 3> to_sun{0, 1, 0}; ///< length 1
    std::array<float, 3> sun_colour{};    ///< black: no sun here
};

/// Who traces the rays. As it stands: nobody, and nothing changes
/// What the surfaces are like, for an antialiasing that cleans the traced light
struct GuidePass {
    RayCamera camera;
    ViewId depth;
    ViewId normal;  ///< the way the surfaces face
    ViewId surface; ///< their colour
    ViewId matter;  ///< red: their roughness
};

struct RayLighting {
    virtual ~RayLighting() = default;
    /// The render thread, before it puts a pass together
    virtual bool WantsSun() { return false; }
    /// The render thread, at the place in the frame where the game made its own version of the same
    virtual void Sun(const SunPass& /*pass*/) {}
    virtual bool WantsLamps() { return false; }
    virtual void Lamps(const LampPass& /*pass*/) {}
    virtual bool WantsCorners() { return false; }
    virtual void Corners(const CornerPass& /*pass*/) {}
    virtual bool WantsBounce() { return false; }
    virtual void Bounce(const BouncePass& /*pass*/) {}
    virtual bool WantsGuides() { return false; }
    virtual void Guides(const GuidePass& /*pass*/) {}
};

/// Set once before the game's threads run; null puts the "nobody" object back. The object must live as long as the game runs
void SetRayLighting(RayLighting* lighting);

namespace Detail {
extern RayLighting* ray_lighting;
}
[[nodiscard]] inline RayLighting& Rays() { return *Detail::ray_lighting; }

} // namespace Core::Device
