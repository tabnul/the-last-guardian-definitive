// SPDX-License-Identifier: GPL-2.0-or-later
// Spatial queries
// and navigation done by our code.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativeSpatial {

/// Task:PointTrackerManagerTick: every live point tracker (manager at the game globals + 0x90) whose point has a
/// target hands its point to the current view's point list. Call hook "spatial_point_tracker".
u64 PS4_SYSV_ABI PointTrackerTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:TrackingExtManagerTick: Trico's tracking component found once (Condor -> condorA_model -> cdrA_skin_low),
/// then each frame handed to the view's point list while trackers exist, and finished trackers (+ 8 == 1) removed. Call hook
/// "spatial_tracking_tick".
u64 PS4_SYSV_ABI TrackingTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:TrackingExtManagerUpdate: each tracked node gets the frame built from its record's two axes (finite, not
/// tiny; the third axis their normalised cross product) and its position, then its world transform refreshed. Call hook
/// "spatial_tracking_update".
u64 PS4_SYSV_ABI TrackingUpdate(u64, u64, u64, u64, u64, u64, u64, u64);

/// PathManager's run (rdi = the manager task): path settings loaded on the first run when asked, then every path
/// stepped (vtable + 0x58) or removed once dead; the manager's clock advanced. Call hook "spatial_path_manager".
u64 PS4_SYSV_ABI PathManagerRun(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// VolumeManager's run (rdi = the manager task): the volumes' managed lists settled, then the live volumes stepped in
/// jobs (our batch body). Call hook "spatial_volume_manager".
u64 PS4_SYSV_ABI VolumeManagerRun(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// navmeshmanager's run (rdi = the manager task): when the NavmeshUpdater thread is idle, the bodies that block
/// navigation and the live navmeshes are handed to it and its semaphore signalled. Call hook "spatial_navmesh_manager".
u64 PS4_SYSV_ABI NavmeshManagerRun(u64 manager, u64, u64, u64, u64, u64, u64, u64);

/// Task:MeshSectionNearestQueryTick: one job (engine body NearestPointJobEntry) per queued nearest-point query. Call hook
/// "spatial_mesh_nearest".
u64 PS4_SYSV_ABI MeshNearestTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:MeshSectionAfterQueryTick: for each queried mesh section of a known mesh, its first usable node, the probe
/// points resolved against it, the hit pairs sized and cleared, one job (engine body QueryMeshJobEntry) per hit. Call hook "spatial_mesh_after".
u64 PS4_SYSV_ABI MeshAfterTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:MeshSectionBeforeQueryTick: the query lock and the empty frame are ours; with query meshes the engine runs the
/// tick (handed back before any write). Call hook "spatial_mesh_before".
u64 PS4_SYSV_ABI MeshBeforeTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// The hook handler for a name, or 0.
u64 FindHandler(const char* name);

/// Counters for the zpassgen report ("spatial").
nlohmann::json Report();

} // namespace Core::NativeSpatial
