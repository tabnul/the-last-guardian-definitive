// SPDX-License-Identifier: GPL-2.0-or-later
// What the drawing code gets to hear about antialiasing and HDR: nothing changes without a feature, and the set object is asked with one.
#include <array>
#include <cassert>
#include <cstdio>

#include "arico/vk/scene_rules.h"

using namespace Core::Vk;

namespace {

void NothingSet() {
    std::array<float, 2> shift{3, 4};
    assert(!Scene().On());
    assert(Scene().LookFor(0xff).bias_q == 0 && Scene().LookFor(0xff).aniso == 0);
    Scene().SeeDraw(1, 2);
    assert(!Scene().IsSceneDepth(2));
    assert(!Scene().DrawShift(2, true, true, false, 5, shift) && shift[0] == 3 && shift[1] == 4);
    assert(!Scene().LeavesOutGameSmaa());

    vk::Image source{};
    vk::ImageView enlarged{};
    HdrUiTargets targets;
    assert(!Hdr().Enlarges());
    assert(!Hdr().OutputPass({}, {}, source, enlarged) && !source && !enlarged);
    assert(!Hdr().TakesInterfaceDraw(3840, false, true));
    assert(!Hdr().InterfaceTargets({}, {}, {}, targets) && !targets.color);
}

void Set() {
    struct Rules final : SceneRules {
        bool On() override { return true; }
        SamplerLook LookFor(u32 mask) override { return {-static_cast<s32>(mask), 16}; }
    } rules;
    struct Picture final : HdrPicture {
        bool Enlarges() override { return true; }
    } picture;
    SetSceneRules(&rules);
    assert(Scene().On() && Scene().LookFor(2).bias_q == -2 && !Hdr().Enlarges());
    SetHdrPicture(&picture);
    assert(Hdr().Enlarges());
    SetSceneRules(nullptr), SetHdrPicture(nullptr);
    NothingSet();
}

void DepthReadsKeepTheirMips() {
    static_assert(ForSampler({-2, 8}, false).bias_q == -2 && ForSampler({-2, 8}, false).aniso == 8);
    static_assert(ForSampler({-2, 8}, true).bias_q == 0 && ForSampler({-2, 8}, true).aniso == 8);
}

} // namespace

int main() {
    NothingSet();
    Set();
    DepthReadsKeepTheirMips();
    std::puts("scene-rules-test: ok");
}
