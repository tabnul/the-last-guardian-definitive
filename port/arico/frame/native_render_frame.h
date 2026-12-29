// SPDX-License-Identifier: GPL-2.0-or-later
// The render device's RenderFrame (render device virtual slot 0x28),
// taken over section by section through mid hooks (native_hooks.h, mode "mid": the handler does the section's work and the code continues after it).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeRenderFrame {

/// The dynamic resource updates at the start of the frame (A4d): mid hook, continues at DynamicResourcesEnd (the A4a hook).
u64 PS4_SYSV_ABI DynamicResources(GuestHooks::MidContext* context);

/// The view scan and the frame parity (A4e): mid hook, continues (or at the end of RenderFrame, RenderFrameEnd, without a main view).
u64 PS4_SYSV_ABI ViewScan(GuestHooks::MidContext* context);

/// The engine's render jobs (A4f): mid hook at LabelAEnd, continues at RenderJobsEnd.
u64 PS4_SYSV_ABI RenderJobs(GuestHooks::MidContext* context);

/// The default environment's auto-exposure (A4g): mid hook, continues at AutoExposureEnd.
u64 PS4_SYSV_ABI AutoExposure(GuestHooks::MidContext* context);

/// The spot shadow atlas (A4h): mid hook at QueryResultsEnd, continues (the RenderScene call).
u64 PS4_SYSV_ABI ShadowAtlas(GuestHooks::MidContext* context);
/// Decoupling prototype (/test_delay?extra_frames=N, TLG_EXTRA_FRAMES): mid hook at the top of the render thread's loop (after SubmitAndFlip): while
/// no new frame request is posted, up to N extra frames of the tick just flipped (RenderScene again, into the next back buffer) are submitted and presented.
u64 PS4_SYSV_ABI ExtraFrames(GuestHooks::MidContext* context);

/// The main view's compute list (A4i): mid hook at EnvPingPongEnd, continues at ComputeListEnd.
u64 PS4_SYSV_ABI ComputeList(GuestHooks::MidContext* context);

/// The environment texture ping-pong (A4j): mid hook at EnvCheckEnd, continues at EnvPingPongEnd (the A4i hook).
u64 PS4_SYSV_ABI EnvPingPong(GuestHooks::MidContext* context);

/// The occlusion query results and the delayed releases (A4k): mid hook at MotionHistoryEnd (A4b's end), continues at QueryResultsEnd (the A4h hook).
u64 PS4_SYSV_ABI QueryResults(GuestHooks::MidContext* context);

/// The light records (A4a): mid hook at DynamicResourcesEnd, continues at FrameLightRecordsEnd.
u64 PS4_SYSV_ABI LightRecords(GuestHooks::MidContext* context);

/// The constants of the secondary views (A4c): mid hook at LabelBEnd, continues at SecondaryViewsEnd.
u64 PS4_SYSV_ABI SecondaryViews(GuestHooks::MidContext* context);

/// The per-object history for motion vectors (A4b): mid hook, continues at MotionHistoryEnd.
u64 PS4_SYSV_ABI MotionHistory(GuestHooks::MidContext* context);

/// A4 rest: the dynamic textures (mid hook FrameLightRecordsEnd), the first label (ComputeListEnd), the second label + instance compute (AutoExposureEnd).
u64 PS4_SYSV_ABI DynamicTextures(GuestHooks::MidContext* context);

u64 PS4_SYSV_ABI LabelBeforeJobs(GuestHooks::MidContext* context);

u64 PS4_SYSV_ABI LabelInstancesWait(GuestHooks::MidContext* context);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeRenderFrame
