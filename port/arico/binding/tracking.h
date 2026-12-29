// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: tracking. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct PointTrackerManager {
    u8 unused_000[0x10];
    GameArray trackers; ///< addresses of PointTracker
};
static_assert(offsetof(PointTrackerManager, trackers) == 0x10);

struct PointTracker {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x114];
    u64 point; ///< address of the TrackedPoint
};
static_assert(offsetof(PointTracker, references) == 0x8);
static_assert(offsetof(PointTracker, point) == 0x120);

struct TrackedPoint {
    u8 unused_000[0x38];
    u32 active;
};
static_assert(offsetof(TrackedPoint, active) == 0x38);

struct TrackingManager {
    u8 unused_000[0x10];
    u64 holder; ///< address of the TrackingHolder
    GameArray trackers; ///< addresses of NodeTracker
    s32 list_lock;
};
static_assert(offsetof(TrackingManager, holder) == 0x10);
static_assert(offsetof(TrackingManager, trackers) == 0x18);
static_assert(offsetof(TrackingManager, list_lock) == 0x30);

struct TrackingHolder {
    u8 unused_000[0x10];
    u64 component; ///< address of the skin's tracking component
    u8 unused_018[0x18];
    u64 records; ///< address of the first TrackingRecord
};
static_assert(offsetof(TrackingHolder, component) == 0x10);
static_assert(offsetof(TrackingHolder, records) == 0x30);

struct NodeTracker {
    u8 unused_000[0x8];
    u32 references; ///< 1: only the manager still holds it
    u8 unused_00c[0x1c];
    u64 node; ///< address of the SceneNode that follows
    u8 unused_030[0x4];
    u8 stop_bits; ///< bit 0: the node is left alone
};
static_assert(offsetof(NodeTracker, references) == 0x8);
static_assert(offsetof(NodeTracker, node) == 0x28);
static_assert(offsetof(NodeTracker, stop_bits) == 0x34);

struct TrackingRecord {
    float position[4];
    float first_axis[4];
    float second_axis[4];
    u8 unused_030[0xc0];
};
static_assert(offsetof(TrackingRecord, position) == 0x0);
static_assert(offsetof(TrackingRecord, first_axis) == 0x10);
static_assert(offsetof(TrackingRecord, second_axis) == 0x20);
static_assert(sizeof(TrackingRecord) == 0xf0);

} // namespace Core::Binding
