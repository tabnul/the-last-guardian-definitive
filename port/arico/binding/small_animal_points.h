// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: small animal points. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

struct NaviPointManager {
    u8 unused_000[0x98];
    GameArray live_points; ///< addresses of objects
    GameArray animals; ///< addresses of objects
    float clock;
    u8 unused_0cc[0x4];
    float cooldown;
    u8 unused_0d4[0x24];
    GameArray listeners; ///< addresses of objects told about the area
    u64 area; ///< address of the NaviPointArea
    u8 unused_118[0x18];
    u32 request_lock;
    u8 unused_134[0x4];
    GameArray requests; ///< addresses of PointQuery
    u8 unused_150[0x18];
    GameArray blocking_boxes; ///< entries of 0x20 bytes
    u8 unused_180[0x4];
    u32 debug_wanted;
    u64 debug_child; ///< address of the NaviPointDebug
};
static_assert(offsetof(NaviPointManager, live_points) == 0x98);
static_assert(offsetof(NaviPointManager, animals) == 0xb0);
static_assert(offsetof(NaviPointManager, clock) == 0xc8);
static_assert(offsetof(NaviPointManager, cooldown) == 0xd0);
static_assert(offsetof(NaviPointManager, listeners) == 0xf8);
static_assert(offsetof(NaviPointManager, area) == 0x110);
static_assert(offsetof(NaviPointManager, request_lock) == 0x130);
static_assert(offsetof(NaviPointManager, requests) == 0x138);
static_assert(offsetof(NaviPointManager, blocking_boxes) == 0x168);
static_assert(offsetof(NaviPointManager, debug_wanted) == 0x184);
static_assert(offsetof(NaviPointManager, debug_child) == 0x188);

struct NaviPointDebug {
    u8 unused_000[0x100];
    u32 debug_bits;
    u8 unused_104[0x4];
    u32 drawn_items; ///< the map of drawn items starts here
    u8 unused_10c[0x4];
    u64 buckets[0x80]; ///< addresses of HashNode
};
static_assert(offsetof(NaviPointDebug, debug_bits) == 0x100);
static_assert(offsetof(NaviPointDebug, drawn_items) == 0x108);
static_assert(offsetof(NaviPointDebug, buckets) == 0x110);

struct NaviPointArea {
    u8 unused_000[0x10];
    GameArray points; ///< NaviPoint entries
    GameArray links; ///< addresses
    u8 unused_040[0x18];
    GameArray nodes; ///< NaviNode entries
};
static_assert(offsetof(NaviPointArea, points) == 0x10);
static_assert(offsetof(NaviPointArea, links) == 0x28);
static_assert(offsetof(NaviPointArea, nodes) == 0x58);

struct NaviPoint {
    float position[4];
    float direction[4];
};
static_assert(offsetof(NaviPoint, position) == 0x0);
static_assert(offsetof(NaviPoint, direction) == 0x10);
static_assert(sizeof(NaviPoint) == 0x20);

struct NaviNode {
    float first_axis[3];
    float along; ///< distance from the point along its direction
    float second_axis[4];
    u8 unused_020[0x40];
    u32 place_words[2];
    s32 link_index;
    s32 point;
    u32 last_place_word;
    u8 unused_074[0xc];
};
static_assert(offsetof(NaviNode, first_axis) == 0x0);
static_assert(offsetof(NaviNode, along) == 0xc);
static_assert(offsetof(NaviNode, second_axis) == 0x10);
static_assert(offsetof(NaviNode, place_words) == 0x60);
static_assert(offsetof(NaviNode, link_index) == 0x68);
static_assert(offsetof(NaviNode, point) == 0x6c);
static_assert(offsetof(NaviNode, last_place_word) == 0x70);
static_assert(sizeof(NaviNode) == 0x80);

struct PointCurve {
    u8 unused_000[0x18];
    GameArray parts;
    GameArray frames; ///< CurveFrame entries
    GameArray ends;
};
static_assert(offsetof(PointCurve, parts) == 0x18);
static_assert(offsetof(PointCurve, frames) == 0x30);
static_assert(offsetof(PointCurve, ends) == 0x48);

struct CurveFrame {
    float position[4];
    float first_axis[4];
    float second_axis[4];
    u32 place_words[3];
    u32 has_second;
    u8 unused_040[0x20];
    u32 second_state; ///< 1: the second place counts
    u8 unused_064[0xc];
    float second_place[4];
    u8 unused_080[0x20];
    u32 second_place_words[2];
    u8 unused_0a8[0x4];
    u32 second_last_place_word;
    u8 unused_0b0[0x30];
    s32 point;
    u8 unused_0e4[0xc];
};
static_assert(offsetof(CurveFrame, position) == 0x0);
static_assert(offsetof(CurveFrame, first_axis) == 0x10);
static_assert(offsetof(CurveFrame, second_axis) == 0x20);
static_assert(offsetof(CurveFrame, place_words) == 0x30);
static_assert(offsetof(CurveFrame, has_second) == 0x3c);
static_assert(offsetof(CurveFrame, second_state) == 0x60);
static_assert(offsetof(CurveFrame, second_place) == 0x70);
static_assert(offsetof(CurveFrame, second_place_words) == 0xa0);
static_assert(offsetof(CurveFrame, second_last_place_word) == 0xac);
static_assert(offsetof(CurveFrame, point) == 0xe0);
static_assert(sizeof(CurveFrame) == 0xf0);

struct PointQuery {
    u8 unused_000[0xc];
    u8 answered;
    u8 unused_00d[0x43];
    u8 asks_curve; ///< copied to from_curve after an answer
    u8 unused_051[0x3];
    u8 from_curve;
    u8 unused_055[0xb];
    u8 found;
    u8 unused_061[0xf];
    float position[4];
    float first_axis[4];
    float second_axis[4];
    u32 place_words[3];
    u8 unused_0ac[0x4];
    u8 second_found;
    u8 unused_0b1[0xf];
    float second_position[4];
    float second_place_first_axis[4];
    float second_place_second_axis[4];
    u32 second_place_words[3];
    u8 unused_0fc[0x4];
    float move[4]; ///< from the old position to the new one
    float turn[4];
    s32 wanted_point; ///< -1 for none
    u8 unused_124[0x4];
    u64 curve; ///< address of the PointCurve
    u64 link; ///< address of the link of the node found
};
static_assert(offsetof(PointQuery, answered) == 0xc);
static_assert(offsetof(PointQuery, asks_curve) == 0x50);
static_assert(offsetof(PointQuery, from_curve) == 0x54);
static_assert(offsetof(PointQuery, found) == 0x60);
static_assert(offsetof(PointQuery, position) == 0x70);
static_assert(offsetof(PointQuery, first_axis) == 0x80);
static_assert(offsetof(PointQuery, second_axis) == 0x90);
static_assert(offsetof(PointQuery, place_words) == 0xa0);
static_assert(offsetof(PointQuery, second_found) == 0xb0);
static_assert(offsetof(PointQuery, second_position) == 0xc0);
static_assert(offsetof(PointQuery, second_place_first_axis) == 0xd0);
static_assert(offsetof(PointQuery, second_place_second_axis) == 0xe0);
static_assert(offsetof(PointQuery, second_place_words) == 0xf0);
static_assert(offsetof(PointQuery, move) == 0x100);
static_assert(offsetof(PointQuery, turn) == 0x110);
static_assert(offsetof(PointQuery, wanted_point) == 0x120);
static_assert(offsetof(PointQuery, curve) == 0x128);
static_assert(offsetof(PointQuery, link) == 0x130);

struct GatheredObject {
    u64 object; ///< address of the GatheredBody
    u8 unused_008[0x8];
};
static_assert(offsetof(GatheredObject, object) == 0x0);
static_assert(sizeof(GatheredObject) == 0x10);

struct GatheredBody {
    u8 unused_000[0x38];
    u64 body; ///< address of the BlockingBody
};
static_assert(offsetof(GatheredBody, body) == 0x38);

} // namespace Core::Binding
