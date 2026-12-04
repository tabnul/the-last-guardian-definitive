// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A4 (2026-11-28, documents/tlg/native plan/engine/engine-ownership-plan.md): the render device's RenderFrame (render device virtual slot 0x28,
// ghidra 0x01c55690) taken over section by section through mid hooks (native_hooks.h, mode "mid": the handler does the section's work and the code continues after it).
// TLG_LEGACY_ENGINE_RENDER_FRAME=1 gives every section back to the engine.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeRenderFrame {

/// The dynamic resource updates at the start of the frame (A4d): mid hook at 0x01c556c5, continues at 0x01c5571d (the A4a hook).
u64 PS4_SYSV_ABI DynamicResources(GuestHooks::MidContext* context);

/// The view scan and the frame parity (A4e): mid hook at 0x01c55b95, continues at 0x01c55ce0 (or at the end of RenderFrame, 0x01c58e0d, without a main view).
u64 PS4_SYSV_ABI ViewScan(GuestHooks::MidContext* context);

/// The engine's render jobs (A4f): mid hook at 0x01c57372, continues at 0x01c57462.
u64 PS4_SYSV_ABI RenderJobs(GuestHooks::MidContext* context);

/// The default environment's auto-exposure (A4g): mid hook at 0x01c574e9, continues at 0x01c576f0.
u64 PS4_SYSV_ABI AutoExposure(GuestHooks::MidContext* context);

/// The spot shadow atlas (A4h): mid hook at 0x01c584e6, continues at 0x01c58df1 (the RenderScene call).
u64 PS4_SYSV_ABI ShadowAtlas(GuestHooks::MidContext* context);
/// Decoupling prototype (/test_delay?extra_frames=N, TLG_EXTRA_FRAMES): mid hook at the top of the game's render-thread loop (after the frame's submit and flip): while
/// no new frame request is posted, up to N extra frames of the tick just flipped (RenderScene again, into the next back buffer) are submitted and presented.
u64 PS4_SYSV_ABI ExtraFrames(GuestHooks::MidContext* context);

/// The main view's compute list (A4i): mid hook at 0x01c56d1c, continues at 0x01c5728c.
u64 PS4_SYSV_ABI ComputeList(GuestHooks::MidContext* context);

/// The environment texture ping-pong (A4j): mid hook at 0x01c56cdd, continues at 0x01c56d1c (the A4i hook).
u64 PS4_SYSV_ABI EnvPingPong(GuestHooks::MidContext* context);

/// The occlusion query results and the delayed releases (A4k): mid hook at 0x01c580c3 (A4b's end), continues at 0x01c584e6 (the A4h hook).
u64 PS4_SYSV_ABI QueryResults(GuestHooks::MidContext* context);

/// The light records (A4a): mid hook at 0x01c5571d, continues at 0x01c55a87.
u64 PS4_SYSV_ABI LightRecords(GuestHooks::MidContext* context);

/// The constants of the secondary views (A4c): mid hook at 0x01c57805, continues at 0x01c57908.
u64 PS4_SYSV_ABI SecondaryViews(GuestHooks::MidContext* context);

/// The per-object history for motion vectors (A4b): mid hook at 0x01c5790f, continues at 0x01c580c3.
u64 PS4_SYSV_ABI MotionHistory(GuestHooks::MidContext* context);

/// A4 rest: the dynamic textures (mid hook 0x01c55a87), the first label (0x01c5728c), the second label + instance compute (0x01c576f0).
u64 PS4_SYSV_ABI DynamicTextures(GuestHooks::MidContext* context);

u64 PS4_SYSV_ABI LabelBeforeJobs(GuestHooks::MidContext* context);

u64 PS4_SYSV_ABI LabelInstancesWait(GuestHooks::MidContext* context);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeRenderFrame
