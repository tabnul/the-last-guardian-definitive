// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17e (2026-11-30, documents/tlg/native plan/engine/engine-ownership-plan.md, a17-breakdown.md): spatial queries
// and navigation done by our code. TLG_LEGACY_ENGINE_SPATIAL=1 gives them back to the engine; TLG_SPATIAL_OFF=<part,...> per part.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeSpatial {

/// Task:PointTrackerManagerTick (ghidra 0x0124deb0): every live point tracker (manager at the game globals + 0x90) whose point has a
/// target hands its point to the current view's point list. Call hook "spatial_point_tracker".
u64 PS4_SYSV_ABI PointTrackerTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:TrackingExtManagerTick (ghidra 0x01251a70): Trico's tracking component found once (Condor -> condorA_model -> cdrA_skin_low),
/// then each frame handed to the view's point list while trackers exist, and finished trackers (+ 8 == 1) removed. Call hook
/// "spatial_tracking_tick".
u64 PS4_SYSV_ABI TrackingTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:TrackingExtManagerUpdate (ghidra 0x01252330): each tracked node gets the frame built from its record's two axes (finite, not
/// tiny; the third axis their normalised cross product) and its position, then its world transform refreshed. Call hook
/// "spatial_tracking_update".
u64 PS4_SYSV_ABI TrackingUpdate(u64, u64, u64, u64, u64, u64, u64, u64);

/// The hook handler for a name, or 0.
u64 FindHandler(const char* name);

/// Counters for the zpassgen report ("spatial").
nlohmann::json Report();

} // namespace Core::NativeSpatial
