// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/output/frame_hooks.h"

#include "arico/device/frame_features.h"
#include "arico/output/native_vkb_aa.h"
#include "arico/output/native_vkb_fg_camera.h"
#include "arico/output/vkb_reflex.h"

namespace Core::Output {
namespace {

namespace Aa = Vkb::Aa;
namespace FgCamera = Vkb::FgCamera;
namespace Reflex = VkbVulkan::Reflex;

struct LatencyMarks final : Device::FrameMarkers {
    void TickStart() override { Reflex::SimStart(); }
    void TickEnd() override { Reflex::SimEnd(); }
    void FrameDataFilled(u64 frame_data) override { Reflex::NoteFrameData(frame_data); }
    void RenderStart(u64 frame_data) override { Reflex::RenderBegin(frame_data); }
};

struct AaFrame final : Device::FrameRules {
    bool WantsCamera() override { return FgCamera::Wanted(); }
    void MainView(const Device::ViewMatrices& matrices) override { FgCamera::Note(matrices); }
    void OtherView() override { FgCamera::CountOtherView(); }
    Device::PassFrame TakePassFrame() override { return Aa::TakeFrameState(); }
    void UsePassFrame(const Device::PassFrame* frame) override { Aa::UseFrameState(frame); }
    float BlurLength(float length) override { return Aa::BlurLength(length); }
};

} // namespace

Device::FrameMarkers& ReflexMarkers() {
    static LatencyMarks marks;
    return marks;
}

Device::FrameRules& AntialiasingFrameRules() {
    static AaFrame rules;
    return rules;
}

} // namespace Core::Output
