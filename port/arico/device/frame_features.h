// SPDX-License-Identifier: GPL-2.0-or-later
// What a feature of the picture has to hear from, or change in, the game's frame: the marks of a low-latency mode, the main camera, the state of the frame a
// pass worker draws for, and the length of the motion blur. The frame code calls these objects; the feature that needs them lives in arico/output/.
#pragma once

#include <array>

#include "base/types.h"

namespace Core::Device {

/// The marks one game frame passes on its way: the tick on the main thread, then its frame data on the render thread
struct FrameMarkers {
    virtual ~FrameMarkers() = default;
    /// The top of a tick, before input is read. May wait (that is how a low-latency mode holds the game back)
    virtual void TickStart() {}
    /// After the tick's update; its frame data is filled by then
    virtual void TickEnd() {}
    /// `frame_data` now holds what this tick wants drawn
    virtual void FrameDataFilled(u64 /*frame_data*/) {}
    /// The render thread starts on `frame_data`
    virtual void RenderStart(u64 /*frame_data*/) {}
};

/// The main view's matrices as they stand in its record: 16 floats each, row-major for row vectors
struct ViewMatrices {
    u64 record;                            ///< where the record lies (for the report)
    const float* view;                     ///< world -> view
    const float* projection;               ///< view -> clip, without the antialiasing's shift
    const float* view_projection;          ///< world -> clip, without the shift
    const float* camera_matrix;            ///< the camera's world matrix: rows right, up, back, position
    const float* jittered_projection;      ///< with the shift, for the report only
    const float* jittered_view_projection; ///< the same
};

/// What a draw needs to know about the frame it belongs to: which frame, how far its picture is shifted, and which views hold the scene's depth
struct PassFrame {
    u64 frame{};
    std::array<float, 2> jitter{};
    u64 scene_depth{}, scene_depth_other{};
};

/// What the frame asks the antialiasing and frame generation. As it stands: no camera wanted, no shift, the game's own blur
struct FrameRules {
    virtual ~FrameRules() = default;
    /// Is the camera read at all this frame
    virtual bool WantsCamera() { return false; }
    /// The render thread, when a scene is set up: the main view, or one of the shadow, reflection and secondary views
    virtual void MainView(const ViewMatrices& /*matrices*/) {}
    virtual void OtherView() {}
    /// The render thread, where it hands a pass to a worker: the state the worker's draws use while the render thread goes on to the next frame
    virtual PassFrame TakePassFrame() { return {}; }
    /// The worker, before its pass with that state and after it with null
    virtual void UsePassFrame(const PassFrame* /*frame*/) {}
    /// The motion blur's length, from the one the game chose
    virtual float BlurLength(float length) { return length; }
};

/// Set once before the game's threads run; null puts the "nothing changes" object back. The object must live as long as the game runs
void SetFrameMarkers(FrameMarkers* markers);
void SetFrameRules(FrameRules* rules);

namespace Detail {
extern FrameMarkers* frame_markers;
extern FrameRules* frame_rules;
}
[[nodiscard]] inline FrameMarkers& Markers() { return *Detail::frame_markers; }
[[nodiscard]] inline FrameRules& Rules() { return *Detail::frame_rules; }

} // namespace Core::Device
