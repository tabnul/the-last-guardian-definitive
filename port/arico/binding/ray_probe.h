// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: ray probe. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// a ray the physics side tests; the same record as in a ProbeCell from 0x10 on
struct RayProbe {
    float start[4];
    float end[4];
    u8 unused_020[0x10];
    float hit_fraction; ///< place of the hit between start and end, -1 = none
    s32 hit_triangle; ///< -1 = none
    u8 unused_038[0x8];
    float hit_corners[3][4];
    u8 unused_070[0x10];
    u64 hit_words[2]; ///< cleared with result; the second is copied only
    u64 hit_extra;
    u64 result; ///< the ObjectComponent that was hit, 0 = none
    u64 asker; ///< whatever the asker wants back with the answer
    u8 unused_0a8[0x8];
};
static_assert(offsetof(RayProbe, start) == 0x0);
static_assert(offsetof(RayProbe, end) == 0x10);
static_assert(offsetof(RayProbe, hit_fraction) == 0x30);
static_assert(offsetof(RayProbe, hit_triangle) == 0x34);
static_assert(offsetof(RayProbe, hit_corners) == 0x40);
static_assert(offsetof(RayProbe, hit_words) == 0x80);
static_assert(offsetof(RayProbe, hit_extra) == 0x90);
static_assert(offsetof(RayProbe, result) == 0x98);
static_assert(offsetof(RayProbe, asker) == 0xa0);
static_assert(sizeof(RayProbe) == 0xb0);

/// an AiEntity that probes the ground around it, cell by cell
struct ProbeGrid {
    u8 unused_000[0x40];
    float center[4];
    float direction[4];
    float spacing; ///< between two cells
    u32 columns;
    u32 rows;
    u32 running; ///< 1 = it is being probed
    u32 finished;
    u8 unused_074[0x4];
    GameArray cells; ///< ProbeCell entries
    u32 cells_per_tick;
    u32 probe_tag; ///< tells the answers of this grid from others
    u32 redo_tag; ///< the same for the second try
    float half_height; ///< the probe goes this far up and down
    float redo_half_height;
};
static_assert(offsetof(ProbeGrid, center) == 0x40);
static_assert(offsetof(ProbeGrid, direction) == 0x50);
static_assert(offsetof(ProbeGrid, spacing) == 0x60);
static_assert(offsetof(ProbeGrid, columns) == 0x64);
static_assert(offsetof(ProbeGrid, rows) == 0x68);
static_assert(offsetof(ProbeGrid, running) == 0x6c);
static_assert(offsetof(ProbeGrid, finished) == 0x70);
static_assert(offsetof(ProbeGrid, cells) == 0x78);
static_assert(offsetof(ProbeGrid, cells_per_tick) == 0x90);
static_assert(offsetof(ProbeGrid, probe_tag) == 0x94);
static_assert(offsetof(ProbeGrid, redo_tag) == 0x98);
static_assert(offsetof(ProbeGrid, half_height) == 0x9c);
static_assert(offsetof(ProbeGrid, redo_half_height) == 0xa0);

/// one question to the physics side
struct ProbeCell {
    float position[4];
    RayProbe probe;
    u32 state; ///< 0 = new, 1 = asked, 2 = to be asked again, 3 = asked again, 4 = done
    u32 was_hit;
    u8 unused_0c8[0x8];
};
static_assert(offsetof(ProbeCell, position) == 0x0);
static_assert(offsetof(ProbeCell, probe) == 0x10);
static_assert(offsetof(ProbeCell, state) == 0xc0);
static_assert(offsetof(ProbeCell, was_hit) == 0xc4);
static_assert(sizeof(ProbeCell) == 0xd0);

struct ProbeResult {
    u8 unused_000[0x8];
    u32 references;
    u8 unused_00c[0x1c];
    u64 node; ///< the SceneNode that was hit
    u32 has_hit;
    u8 unused_034[0x1c];
    u32 no_stick; ///< not 0: a spear may not stick in it
};
static_assert(offsetof(ProbeResult, references) == 0x8);
static_assert(offsetof(ProbeResult, node) == 0x28);
static_assert(offsetof(ProbeResult, has_hit) == 0x30);
static_assert(offsetof(ProbeResult, no_stick) == 0x50);

/// the command that asks the physics side for a row of ray probes
struct RayProbeCommand {
    u64 functions;
    u32 kind;
    u32 size;
    u64 probes; ///< address of the first RayProbe
    u32 count;
    u32 settings[4]; ///< the third is the tag of the asker
    u8 unused_02c[0x4];
};
static_assert(offsetof(RayProbeCommand, functions) == 0x0);
static_assert(offsetof(RayProbeCommand, kind) == 0x8);
static_assert(offsetof(RayProbeCommand, size) == 0xc);
static_assert(offsetof(RayProbeCommand, probes) == 0x10);
static_assert(offsetof(RayProbeCommand, count) == 0x18);
static_assert(offsetof(RayProbeCommand, settings) == 0x1c);
static_assert(sizeof(RayProbeCommand) == 0x30);

} // namespace Core::Binding
