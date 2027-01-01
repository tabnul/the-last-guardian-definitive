// SPDX-License-Identifier: GPL-2.0-or-later
// Which lamps are lit again with rays, as what kind, and what the settings make of them.
#include <cassert>
#include <cmath>
#include <vector>

#include "arico/vk/ray_lamps.h"

using namespace Core;
using namespace Core::Vk::RayLamps;

namespace {

constexpr Three Eye{0, 0, 0};

RayLamp Point(float x, float reach, Three colour = {1, .5f, .1f}) {
    RayLamp lamp{};
    lamp.position = {x, 0, 0}, lamp.reach = reach, lamp.colour = colour;
    return lamp;
}

RayLamp Cone(float x, float reach, bool fill = false) {
    RayLamp lamp = Point(x, reach);
    lamp.direction = {0, -1, 0}, lamp.cone_end = 0.8f, lamp.cone_slope = 5, lamp.fill = fill;
    return lamp;
}

bool Near(float a, float b) { return std::abs(a - b) < 1e-3f; }

void Kinds() {
    const RaySettings::Values now;
    assert(KindOf(Point(0, 1.4f), now) == RaySettings::Torch);
    assert(KindOf(Point(0, 1.4f, {.1f, 1, .8f}), now) == RaySettings::Barrel);
    assert(KindOf(Point(0, 4, {.286f, .16f, .202f}), now) == RaySettings::Eye);   // as in Trico's cave
    assert(KindOf(Point(0, 4.5f, {.289f, .159f, .096f}), now) == RaySettings::Torch); // the wide glow of a torch in the nest
    assert(KindOf(Cone(0, 100), now) == RaySettings::Shaft);
    assert(KindOf(Cone(0, 20), now) == RaySettings::Spot);
    assert(KindOf(Cone(0, 100, true), now) == RaySettings::Bounce);
}

void TheChoice() {
    RaySettings::Values now;
    std::vector<RayLamp> lamps{Point(20, 1.4f), Cone(5, 20), Point(3, 1.4f), Point(500, 1.4f)};
    Choice choice = Choose(lamps, lamps, Eye, now);
    // the spot first, then the torches by distance; the far one is out of range
    assert(choice.lamps.size() == 3 && choice.wide == 1 && choice.seen.size() == 3);
    assert(choice.lamps[0].game_place[0] == 5 && choice.lamps[1].game_place[0] == 3 && choice.lamps[2].game_place[0] == 20);
    now.lamps = 1;
    choice = Choose(lamps, lamps, Eye, now);
    assert(choice.lamps.size() == 1 && choice.lamps[0].game_place[0] == 3);
    now.lamps = 1000;
    lamps.assign(200, Point(3, 1.4f));
    assert(Choose(lamps, lamps, Eye, now).lamps.size() == Most);
    now.kind[RaySettings::Torch].on = 0;
    assert(Choose(lamps, lamps, Eye, now).lamps.empty());
}

void MadeUpLight() {
    RaySettings::Values now;
    now.kind[RaySettings::Made].on = 1;
    now.kind[RaySettings::Bounce].on = 1;
    std::vector<RayLamp> lamps{Cone(0, 100)};
    Choice choice = Choose(lamps, lamps, Eye, now);
    assert(choice.lamps.size() == 2 && choice.wide == 1 && (choice.lamps[1].flags & MadeUp) && (choice.lamps[1].flags & Added));
    assert(choice.lamps[1].put_reach == now.kind[RaySettings::Made].reach && choice.lamps[1].inner_reach == 100);
    // the game has one of its own under this shaft
    RayLamp own = Cone(2, 30, true);
    own.position[1] = -10;
    lamps.push_back(own);
    choice = Choose(lamps, lamps, Eye, now);
    for (const CardLamp& lamp : choice.lamps) {
        assert(!(lamp.flags & MadeUp));
    }
}

/// With every setting at "as the game", what is put back is what was taken out
void PlainSettingsChangeNothing() {
    RaySettings::Values now;
    for (RaySettings::Lamp& kind : now.kind) {
        kind.strength = 1, kind.reach = 1, kind.width = 1, kind.warmth = 0, kind.start = 0;
    }
    now.strength = 1, now.reach = 1;
    const std::vector<RayLamp> lamps{Point(3, 1.4f), Cone(5, 20)};
    for (const CardLamp& lamp : Choose(lamps, lamps, Eye, now).lamps) {
        assert(lamp.put_place == lamp.game_place && lamp.put_reach == lamp.game_reach && lamp.put_colour == lamp.game_colour);
        assert(lamp.put_cone_end == lamp.game_cone_end && lamp.put_cone_slope == lamp.game_cone_slope && lamp.start == 0);
    }
    now.kind[RaySettings::Spot].width = 1.5f;
    const CardLamp wide = Choose(lamps, lamps, Eye, now).lamps[0];
    assert(Near(std::acos(wide.put_cone_end), std::acos(0.8f) * 1.5f) && wide.put_cone_slope > 0);
}

void Flicker() {
    Calm calm;
    std::vector<RayLamp> lamps{Point(3, 1.4f)};
    assert(calm.Follow(lamps, 0.016f, 0.25f)[0].position[0] == 3);
    lamps[0].position[0] = 3.1f;
    const float slow = calm.Follow(lamps, 0.016f, 0.25f)[0].position[0];
    assert(slow > 3 && slow < 3.02f);
    // a load or a pause, or no calming asked for: no trailing behind
    assert(calm.Follow(lamps, 2, 0.25f)[0].position[0] == 3.1f);
    lamps[0].position[0] = 3.2f;
    assert(calm.Follow(lamps, 0.016f, 0)[0].position[0] == 3.2f);
    // another lamp, not this one moved
    lamps[0].position[0] = 9;
    assert(calm.Follow(lamps, 0.016f, 0.25f)[0].position[0] == 9);
}

} // namespace

/// What the game says about how a lamp fades and where it is cut off has to reach the shader as it is
void TheGamesOwnShape() {
    RayLamp lamp = Point(3, 4);
    lamp.falloff = 1.3f, lamp.nearest = .7f, lamp.cut_floor = .2f, lamp.cut_both = 1;
    lamp.cuts[1] = {.way = {0, 2, 0}, .edge = .5f};
    const Choice choice = Choose({lamp}, {lamp}, Eye, RaySettings::Values{});
    assert(choice.lamps.size() == 1);
    const CardLamp& card = choice.lamps[0];
    assert(card.falloff == 1.3f && card.nearest == .7f && card.cut_floor == .2f && card.cut_both == 1);
    assert(card.cuts == lamp.cuts && card.cuts[0] == Device::LampCut{});
    assert(card.flags >> SlotAt == 0);
    lamp.slot = 2;
    assert(Choose({lamp}, {lamp}, Eye, RaySettings::Values{}).lamps[0].flags >> SlotAt == 3);
}

int main() {
    Kinds();
    TheChoice();
    TheGamesOwnShape();
    MadeUpLight();
    PlainSettingsChangeNothing();
    Flicker();
}
