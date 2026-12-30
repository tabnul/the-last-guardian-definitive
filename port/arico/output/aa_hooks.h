// SPDX-License-Identifier: GPL-2.0-or-later
// Our antialiasing and upscaling (native_vkb_aa.h) as the objects the drawing code calls. RegisterRenderFeatures (app/tlggpu.cpp) hands them out.
#pragma once

#include <array>

namespace Core::Vk {
struct PassListener;
struct SceneRules;
struct HdrPicture;
struct StartCall;
struct ReportPart;
}

namespace Core::Output {

/// One listener for all techniques: which of DLSS, XeSS, FSR and TAA runs is chosen inside, per frame
[[nodiscard]] Vk::PassListener& AntialiasingListener();
[[nodiscard]] Vk::SceneRules& AntialiasingRules();
[[nodiscard]] Vk::HdrPicture& AntialiasingHdrPicture();
[[nodiscard]] Vk::StartCall& AntialiasingStart();
/// What the antialiasing ("aa") and the menu's filters ("postfx") say in the debug report
[[nodiscard]] std::array<Vk::ReportPart*, 2> ReportParts();

} // namespace Core::Output
