// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: swing. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// a NodeObject
struct Swing {
    u8 unused_000[0x36];
    u8 step_bits; ///< bit 0: weights set; bit 1: tells hits to the scripts; bit 2: stepped
    u8 unused_037[0x29];
    float force[3];
    u8 unused_06c[0x14];
    float force_amount;
    u8 unused_084[0x10];
    float half_weight; ///< our code sets 0.5
    u8 unused_098[0x4];
    u32 contact_bits; ///< bit 3: hit
    u8 unused_0a0[0x48];
    u64 wind; ///< address of the wind strength, a float
    float segment; ///< index of the current SwingSegment
    float segment_position; ///< follows segment
    float segment_time; ///< seconds since the change
    float segment_duration; ///< -1 before the first step
    float second_row_speed[4];
    float third_row_speed[4];
    float last_position[4];
    float rows[0x10]; ///< the matrix of the last step
    u64 settings; ///< address of the SwingSettings
    u8 swing_bits[4]; ///< bit 0: paused; bit 1: rows measured from the parent; bit 2: own weights
    u8 unused_17c[0x4];
    float stored_rotation[4];
    float stored_position[4];
    float holder_weight; ///< how much the holder's motion counts
    u32 told_contact_bits; ///< contact_bits as last told to the scripts
    u8 unused_1a8[0x8];
    float turned_rotation[4];
    float turn_blend; ///< part of the new rotation taken per step
};
static_assert(offsetof(Swing, step_bits) == 0x36);
static_assert(offsetof(Swing, force) == 0x60);
static_assert(offsetof(Swing, force_amount) == 0x80);
static_assert(offsetof(Swing, half_weight) == 0x94);
static_assert(offsetof(Swing, contact_bits) == 0x9c);
static_assert(offsetof(Swing, wind) == 0xe8);
static_assert(offsetof(Swing, segment) == 0xf0);
static_assert(offsetof(Swing, segment_position) == 0xf4);
static_assert(offsetof(Swing, segment_time) == 0xf8);
static_assert(offsetof(Swing, segment_duration) == 0xfc);
static_assert(offsetof(Swing, second_row_speed) == 0x100);
static_assert(offsetof(Swing, third_row_speed) == 0x110);
static_assert(offsetof(Swing, last_position) == 0x120);
static_assert(offsetof(Swing, rows) == 0x130);
static_assert(offsetof(Swing, settings) == 0x170);
static_assert(offsetof(Swing, swing_bits) == 0x178);
static_assert(offsetof(Swing, stored_rotation) == 0x180);
static_assert(offsetof(Swing, stored_position) == 0x190);
static_assert(offsetof(Swing, holder_weight) == 0x1a0);
static_assert(offsetof(Swing, told_contact_bits) == 0x1a4);
static_assert(offsetof(Swing, turned_rotation) == 0x1b0);
static_assert(offsetof(Swing, turn_blend) == 0x1c0);

struct SwingSettings {
    u8 unused_000[0x28];
    u64 segments; ///< address of the addresses of SwingSegment
    u8 unused_030[0x10];
    float arm_length;
    u8 unused_044[0x18];
    float push_against[3]; ///< per row, for a force against it
    float push_along[3]; ///< per row, for a force along it
};
static_assert(offsetof(SwingSettings, segments) == 0x28);
static_assert(offsetof(SwingSettings, arm_length) == 0x40);
static_assert(offsetof(SwingSettings, push_against) == 0x5c);
static_assert(offsetof(SwingSettings, push_along) == 0x68);

struct SwingSegment {
    u8 unused_000[0x38];
    float pull;
    u8 unused_03c[0x4];
    float second_row_pull; ///< times pull
    float speed_kept; ///< the speeds are multiplied with it each step
    float wind_pull;
    u8 unused_04c[0x4];
    float lowest_angles[3]; ///< degrees
    u8 unused_05c[0x4];
    float highest_angles[3]; ///< degrees
    u8 unused_06c[0x4];
    float bounce; ///< part of the speed that returns at a limit
    u8 unused_074[0x8];
    float force_limit; ///< the force is compared with it before changing to this segment
    float change_time; ///< seconds
};
static_assert(offsetof(SwingSegment, pull) == 0x38);
static_assert(offsetof(SwingSegment, second_row_pull) == 0x40);
static_assert(offsetof(SwingSegment, speed_kept) == 0x44);
static_assert(offsetof(SwingSegment, wind_pull) == 0x48);
static_assert(offsetof(SwingSegment, lowest_angles) == 0x50);
static_assert(offsetof(SwingSegment, highest_angles) == 0x60);
static_assert(offsetof(SwingSegment, bounce) == 0x70);
static_assert(offsetof(SwingSegment, force_limit) == 0x7c);
static_assert(offsetof(SwingSegment, change_time) == 0x80);

} // namespace Core::Binding
