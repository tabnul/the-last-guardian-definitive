// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/frame_features.h"

namespace Core::Device {

namespace {
FrameMarkers no_markers;
FrameRules game_rules;
}
namespace Detail {
FrameMarkers* frame_markers = &no_markers;
FrameRules* frame_rules = &game_rules;
}

void SetFrameMarkers(FrameMarkers* markers) { Detail::frame_markers = markers != nullptr ? markers : &no_markers; }
void SetFrameRules(FrameRules* rules) { Detail::frame_rules = rules != nullptr ? rules : &game_rules; }

} // namespace Core::Device
