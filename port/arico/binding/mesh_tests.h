// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: mesh tests. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// one ray; the same layout in the game's list and in the GPU buffer
struct TestRay {
    float start[4];
    float direction[3]; ///< of any length in the game's list, normalised in the GPU buffer
    float length; ///< GPU buffer only
};
static_assert(offsetof(TestRay, start) == 0x0);
static_assert(offsetof(TestRay, direction) == 0x10);
static_assert(offsetof(TestRay, length) == 0x1c);
static_assert(sizeof(TestRay) == 0x20);

/// one box
struct TestBox {
    u8 unused_000[0x20];
};
static_assert(sizeof(TestBox) == 0x20);

/// rays tested against meshes on the graphics card
struct RayTestGroup {
    u8 unused_000[0x10];
    GameArray rays; ///< TestRay entries
    GameArray meshes; ///< addresses of DrawItem
    u8 unused_040[0x10];
    u64 filter; ///< function that says whether a hit counts, 0 = every hit does
    GameArray results; ///< RayTestResult entries
};
static_assert(offsetof(RayTestGroup, rays) == 0x10);
static_assert(offsetof(RayTestGroup, meshes) == 0x28);
static_assert(offsetof(RayTestGroup, filter) == 0x50);
static_assert(offsetof(RayTestGroup, results) == 0x58);
static_assert(sizeof(RayTestGroup) == 0x70);

/// boxes against a list of meshes
struct BoxTestGroup {
    u8 unused_000[0x10];
    GameArray boxes; ///< TestBox entries
    GameArray meshes; ///< addresses of DrawItem
    u64 filter;
    GameArray results; ///< BoxTestResult entries
};
static_assert(offsetof(BoxTestGroup, boxes) == 0x10);
static_assert(offsetof(BoxTestGroup, meshes) == 0x28);
static_assert(offsetof(BoxTestGroup, filter) == 0x40);
static_assert(offsetof(BoxTestGroup, results) == 0x48);

/// one item of an ItemTestGroup
struct TestItem {
    float corners[0xc]; ///< three points with w = 1, moved by the first pass
    u32 copied_word_b; ///< the three words go to the card as they are
    u32 copied_word_c;
    u32 copied_word_a;
    u32 second_pass; ///< not 0: the group runs the second pass
    float segment_start[4]; ///< the later segment, its start relative to the first corner
    float segment_end[4];
    u32 has_hit;
    u8 unused_064[0xc];
    float hit_point[4];
    u8 hit_record[0x20]; ///< the start of the NearestHit
    u32 hit_words[2]; ///< copied from the NearestHit
    u32 hit_mesh_index;
    u32 hit_mesh_part; ///< the low half of the hit's mesh_word
    u32 third_pass; ///< not 0: the group runs the third pass
    u8 unused_0b4[0xc];
    float copied_four_a[4]; ///< go to the card as they are
    float copied_four_b[4];
    u8 unused_0e0[0x10];
};
static_assert(offsetof(TestItem, corners) == 0x0);
static_assert(offsetof(TestItem, second_pass) == 0x3c);
static_assert(offsetof(TestItem, segment_start) == 0x40);
static_assert(offsetof(TestItem, segment_end) == 0x50);
static_assert(offsetof(TestItem, has_hit) == 0x60);
static_assert(offsetof(TestItem, hit_point) == 0x70);
static_assert(offsetof(TestItem, hit_record) == 0x80);
static_assert(offsetof(TestItem, hit_words) == 0xa0);
static_assert(offsetof(TestItem, hit_mesh_index) == 0xa8);
static_assert(offsetof(TestItem, hit_mesh_part) == 0xac);
static_assert(offsetof(TestItem, third_pass) == 0xb0);
static_assert(offsetof(TestItem, copied_word_b) == 0x30);
static_assert(offsetof(TestItem, copied_word_c) == 0x34);
static_assert(offsetof(TestItem, copied_word_a) == 0x38);
static_assert(offsetof(TestItem, copied_four_a) == 0xc0);
static_assert(offsetof(TestItem, copied_four_b) == 0xd0);
static_assert(sizeof(TestItem) == 0xf0);

/// a TestItem as the GPU gets it
struct TestItemRecord {
    u32 copied_word_a;
    u32 copied_word_b;
    u32 copied_word_c;
    u32 second_pass;
    u32 third_pass;
    u8 unused_014[0xc];
    float segment_start[4];
    float segment_end[4];
    float copied_four_a[4];
    float copied_four_b[4];
    float first_corner[4];
};
static_assert(offsetof(TestItemRecord, second_pass) == 0xc);
static_assert(offsetof(TestItemRecord, third_pass) == 0x10);
static_assert(offsetof(TestItemRecord, copied_word_a) == 0x0);
static_assert(offsetof(TestItemRecord, copied_word_b) == 0x4);
static_assert(offsetof(TestItemRecord, copied_word_c) == 0x8);
static_assert(offsetof(TestItemRecord, segment_start) == 0x20);
static_assert(offsetof(TestItemRecord, segment_end) == 0x30);
static_assert(offsetof(TestItemRecord, copied_four_a) == 0x40);
static_assert(offsetof(TestItemRecord, copied_four_b) == 0x50);
static_assert(offsetof(TestItemRecord, first_corner) == 0x60);
static_assert(sizeof(TestItemRecord) == 0x70);

/// items against their own mesh and a list of other meshes; the test of the place a spear hangs in has the same start
struct ItemTestGroup {
    u8 unused_000[0x10];
    u64 own_mesh; ///< the DrawItem of the first pass
    GameArray meshes; ///< addresses of DrawItem, for the later passes
    GameArray items; ///< TestItem entries
    GameArray results; ///< ItemTestResult entries
};
static_assert(offsetof(ItemTestGroup, own_mesh) == 0x10);
static_assert(offsetof(ItemTestGroup, meshes) == 0x18);
static_assert(offsetof(ItemTestGroup, items) == 0x30);
static_assert(offsetof(ItemTestGroup, results) == 0x48);
static_assert(sizeof(ItemTestGroup) == 0x60);

/// our list of the groups that have something to test
struct ItemTestJob {
    u64 group; ///< the ItemTestGroup
    u32 group_index;
    u32 first_item;
    u32 item_count;
    u32 second_pass;
    u32 third_pass;
    u8 unused_01c[0x4];
};
static_assert(offsetof(ItemTestJob, group) == 0x0);
static_assert(offsetof(ItemTestJob, group_index) == 0x8);
static_assert(offsetof(ItemTestJob, first_item) == 0xc);
static_assert(offsetof(ItemTestJob, item_count) == 0x10);
static_assert(offsetof(ItemTestJob, second_pass) == 0x14);
static_assert(offsetof(ItemTestJob, third_pass) == 0x18);
static_assert(sizeof(ItemTestJob) == 0x20);

/// what the frame tested, for the readback
struct TestResults {
    u8 unused_000[0x28];
    u32 box_group_count;
    u32 box_count;
    u32 box_hit_count;
    u32 box_hit_limit;
    s32 box_hit_share; ///< the count times a constant of the game; the others too
    u8 unused_03c[0x4];
    GameArray meshes; ///< every DrawItem the tests touched, referenced
    u32 ray_group_count;
    u32 ray_count;
    u32 ray_hit_count;
    u32 ray_hit_limit;
    s32 ray_hit_share;
    u8 unused_06c[0x1c];
    u32 item_group_count;
    u32 item_count;
    u32 third_pass_count; ///< items with a third pass
    u32 third_pass_hit_count;
    u32 third_pass_hit_limit;
    s32 third_pass_hit_share;
    u32 second_pass_count; ///< items with a second pass
    u32 second_pass_hit_count;
    u32 second_pass_hit_limit;
    s32 second_pass_hit_share;
};
static_assert(offsetof(TestResults, box_group_count) == 0x28);
static_assert(offsetof(TestResults, box_count) == 0x2c);
static_assert(offsetof(TestResults, box_hit_count) == 0x30);
static_assert(offsetof(TestResults, box_hit_limit) == 0x34);
static_assert(offsetof(TestResults, box_hit_share) == 0x38);
static_assert(offsetof(TestResults, meshes) == 0x40);
static_assert(offsetof(TestResults, ray_group_count) == 0x58);
static_assert(offsetof(TestResults, ray_count) == 0x5c);
static_assert(offsetof(TestResults, ray_hit_count) == 0x60);
static_assert(offsetof(TestResults, ray_hit_limit) == 0x64);
static_assert(offsetof(TestResults, ray_hit_share) == 0x68);
static_assert(offsetof(TestResults, item_group_count) == 0x88);
static_assert(offsetof(TestResults, item_count) == 0x8c);
static_assert(offsetof(TestResults, third_pass_count) == 0x90);
static_assert(offsetof(TestResults, third_pass_hit_count) == 0x94);
static_assert(offsetof(TestResults, third_pass_hit_limit) == 0x98);
static_assert(offsetof(TestResults, third_pass_hit_share) == 0x9c);
static_assert(offsetof(TestResults, second_pass_count) == 0xa0);
static_assert(offsetof(TestResults, second_pass_hit_count) == 0xa4);
static_assert(offsetof(TestResults, second_pass_hit_limit) == 0xa8);
static_assert(offsetof(TestResults, second_pass_hit_share) == 0xac);

/// the running thread's choice of allocator
struct ThreadAllocatorSlot {
    u8 unused_000[0x18];
    u32 allocator; ///< index of the allocator
};
static_assert(offsetof(ThreadAllocatorSlot, allocator) == 0x18);

/// the constants of one collision test dispatch (rays, boxes or items against one mesh)
struct MeshTestConstants {
    u32 first_vertex; ///< added to every index
    u32 first_index;
    u32 triangle_count;
    u32 is_skinned; ///< boxes only
    u32 first_test; ///< the first ray, box or item in the input buffer
    u32 test_count;
    u32 mesh_index;
    u32 group_index;
    float mesh_matrix[0x10];
};
static_assert(offsetof(MeshTestConstants, first_vertex) == 0x0);
static_assert(offsetof(MeshTestConstants, triangle_count) == 0x8);
static_assert(offsetof(MeshTestConstants, is_skinned) == 0xc);
static_assert(offsetof(MeshTestConstants, first_test) == 0x10);
static_assert(offsetof(MeshTestConstants, test_count) == 0x14);
static_assert(offsetof(MeshTestConstants, mesh_index) == 0x18);
static_assert(offsetof(MeshTestConstants, group_index) == 0x1c);
static_assert(offsetof(MeshTestConstants, mesh_matrix) == 0x20);
static_assert(sizeof(MeshTestConstants) == 0x60);

/// a kept ray hit in its group's list
struct RayTestResult {
    u8 hit[0xc]; ///< the start of the SurfaceRayHit; 0x68 bytes of it are copied here
    float distance;
    u8 unused_010[0x50];
    float u;
    float v;
    u32 ids[3]; ///< place of the mesh, place of the ray, low half of the mesh_word
    u8 leftover[0xc]; ///< whatever the game's stack held
};
static_assert(offsetof(RayTestResult, hit) == 0x0);
static_assert(offsetof(RayTestResult, distance) == 0xc);
static_assert(offsetof(RayTestResult, u) == 0x60);
static_assert(offsetof(RayTestResult, v) == 0x64);
static_assert(offsetof(RayTestResult, ids) == 0x68);
static_assert(offsetof(RayTestResult, leftover) == 0x74);
static_assert(sizeof(RayTestResult) == 0x80);

/// one hit of a box, or of an item's third pass
struct BoxHit {
    u8 unused_000[0x80];
    u16 test_index;
    u16 group_index;
    u32 mesh_word;
    u8 unused_088[0x8];
};
static_assert(offsetof(BoxHit, test_index) == 0x80);
static_assert(offsetof(BoxHit, group_index) == 0x82);
static_assert(offsetof(BoxHit, mesh_word) == 0x84);
static_assert(sizeof(BoxHit) == 0x90);

/// an item after the first pass
struct MovedItem {
    float corners[9]; ///< three points
    u16 test_index;
    u16 group_index;
};
static_assert(offsetof(MovedItem, corners) == 0x0);
static_assert(offsetof(MovedItem, test_index) == 0x24);
static_assert(offsetof(MovedItem, group_index) == 0x26);
static_assert(sizeof(MovedItem) == 0x28);

/// a hit of an item's second pass
struct NearestHit {
    u8 unused_000[0xc];
    float distance; ///< along the item's segment, 0 to 1
    u8 unused_010[0x10];
    u32 words[2]; ///< copied to the item
    u16 test_index;
    u16 group_index;
    u32 mesh_word;
};
static_assert(offsetof(NearestHit, distance) == 0xc);
static_assert(offsetof(NearestHit, words) == 0x20);
static_assert(offsetof(NearestHit, test_index) == 0x28);
static_assert(offsetof(NearestHit, group_index) == 0x2a);
static_assert(offsetof(NearestHit, mesh_word) == 0x2c);
static_assert(sizeof(NearestHit) == 0x30);

struct BoxTestResult {
    u8 hit[0x80]; ///< the start of the BoxHit
    u8 name[0x20]; ///< always the text "knN knN knN"
    u32 ids[3];
    u8 leftover[0xc];
    u8 cleared[8];
};
static_assert(offsetof(BoxTestResult, hit) == 0x0);
static_assert(offsetof(BoxTestResult, name) == 0x80);
static_assert(offsetof(BoxTestResult, ids) == 0xa0);
static_assert(offsetof(BoxTestResult, leftover) == 0xac);
static_assert(offsetof(BoxTestResult, cleared) == 0xb8);
static_assert(sizeof(BoxTestResult) == 0xc0);

struct ItemTestResult {
    u8 hit[0x80];
    u8 name[0x20];
    u32 ids[3]; ///< place of the item, place of the mesh, low half of the mesh_word
    u8 cleared[4];
};
static_assert(offsetof(ItemTestResult, hit) == 0x0);
static_assert(offsetof(ItemTestResult, name) == 0x80);
static_assert(offsetof(ItemTestResult, ids) == 0xa0);
static_assert(offsetof(ItemTestResult, cleared) == 0xac);
static_assert(sizeof(ItemTestResult) == 0xb0);

} // namespace Core::Binding
