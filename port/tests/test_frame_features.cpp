// SPDX-License-Identifier: GPL-2.0-or-later
// What the game's frame tells and asks the features of the picture: nothing changes without one, and the set object is called with one.
#include <cassert>
#include <cstdio>
#include <string>

#include "arico/device/frame_features.h"

using namespace Core::Device;

namespace {

void NothingSet() {
    Markers().TickStart(), Markers().TickEnd(), Markers().FrameDataFilled(1), Markers().RenderStart(1);
    assert(!Rules().WantsCamera());
    Rules().MainView({}), Rules().OtherView();
    const PassFrame frame = Rules().TakePassFrame();
    assert(frame.frame == 0 && frame.jitter[0] == 0 && frame.jitter[1] == 0 && frame.scene_depth == 0 && frame.scene_depth_other == 0);
    Rules().UsePassFrame(&frame), Rules().UsePassFrame(nullptr);
    assert(Rules().BlurLength(0.75f) == 0.75f);
}

void Set() {
    struct Marks final : FrameMarkers {
        std::string seen;
        void TickStart() override { seen += "start "; }
        void TickEnd() override { seen += "end "; }
        void FrameDataFilled(u64 data) override { seen += "filled" + std::to_string(data) + " "; }
        void RenderStart(u64 data) override { seen += "render" + std::to_string(data) + " "; }
    } marks;
    struct Half final : FrameRules {
        const PassFrame* used{};
        PassFrame TakePassFrame() override { return {.frame = 7, .jitter = {0.25f, -0.25f}, .scene_depth = 3}; }
        void UsePassFrame(const PassFrame* frame) override { used = frame; }
        float BlurLength(float length) override { return length * 0.5f; }
    } half;
    SetFrameMarkers(&marks);
    assert(Rules().BlurLength(1.0f) == 1.0f); // the two are set apart
    SetFrameRules(&half);
    Markers().TickStart(), Markers().FrameDataFilled(5), Markers().TickEnd(), Markers().RenderStart(5);
    assert(marks.seen == "start filled5 end render5 ");
    const PassFrame frame = Rules().TakePassFrame();
    assert(frame.frame == 7 && frame.jitter[1] == -0.25f && frame.scene_depth == 3);
    Rules().UsePassFrame(&frame);
    assert(half.used == &frame);
    Rules().UsePassFrame(nullptr);
    assert(half.used == nullptr && Rules().BlurLength(1.0f) == 0.5f && !Rules().WantsCamera());
    SetFrameMarkers(nullptr), SetFrameRules(nullptr);
    NothingSet();
}

} // namespace

int main() {
    NothingSet();
    Set();
    std::puts("frame-features-test: ok");
}
