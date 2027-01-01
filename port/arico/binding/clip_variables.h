// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: the variables of a character that follow an animation clip. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// the object the step is done for
struct ClipVariableOwner {
    u8 unused_000[0x28];
    u64 variables; ///< the ClipVariables
};
static_assert(offsetof(ClipVariableOwner, variables) == 0x28);

struct ClipVariables {
    u8 unused_000[0x68];
    u64 table; ///< a row of ClipVariable
    u32 count;
    u8 unused_074[0x114];
    u64 block; ///< where the values live
};
static_assert(offsetof(ClipVariables, table) == 0x68);
static_assert(offsetof(ClipVariables, count) == 0x70);
static_assert(offsetof(ClipVariables, block) == 0x188);

struct ClipVariable {
    u32 kind; ///< 2: a float that is blended, 3 and 4: a whole number, 0 and 1: nothing
    u32 outside_block; ///< 0: the value lies in the block
    u8 unused_008[0x10];
    s32 value_place; ///< in the block
    u8 unused_01c[0x4];
    u64 group_name; ///< address of the name's number
    u8 unused_028[0x8];
    u64 channel_name; ///< address of the name's number
    u8 unused_038[0x18];
    u32 out_of_use; ///< 0: the entry is in use
    s32 blend_place; ///< of a float: its ClipBlend in the block
};
static_assert(offsetof(ClipVariable, kind) == 0x0);
static_assert(offsetof(ClipVariable, outside_block) == 0x4);
static_assert(offsetof(ClipVariable, value_place) == 0x18);
static_assert(offsetof(ClipVariable, group_name) == 0x20);
static_assert(offsetof(ClipVariable, channel_name) == 0x30);
static_assert(offsetof(ClipVariable, out_of_use) == 0x50);
static_assert(offsetof(ClipVariable, blend_place) == 0x54);
static_assert(sizeof(ClipVariable) == 0x58);

/// how a float moves to a new value
struct ClipBlend {
    float value;
    float last_value;
    u64 stamp; ///< all bits set: no source
    u64 last_stamp;
    float share; ///< how far blended, 0 to 1
    float speed;
    u32 changed_now;
    u32 always_blend;
    u32 source_just_gone;
    float blend_time;
};
static_assert(offsetof(ClipBlend, value) == 0x0);
static_assert(offsetof(ClipBlend, last_value) == 0x4);
static_assert(offsetof(ClipBlend, stamp) == 0x8);
static_assert(offsetof(ClipBlend, last_stamp) == 0x10);
static_assert(offsetof(ClipBlend, share) == 0x18);
static_assert(offsetof(ClipBlend, speed) == 0x1c);
static_assert(offsetof(ClipBlend, changed_now) == 0x20);
static_assert(offsetof(ClipBlend, always_blend) == 0x24);
static_assert(offsetof(ClipBlend, source_just_gone) == 0x28);
static_assert(offsetof(ClipBlend, blend_time) == 0x2c);
static_assert(sizeof(ClipBlend) == 0x30);

/// what the values are taken from
struct ClipSource {
    u64 clip; ///< the MotionClip, 0 = none
    u64 curves; ///< a GameArray of addresses of ClipCurve that go before the clip's channels, 0 = none
    float time;
};
static_assert(offsetof(ClipSource, clip) == 0x0);
static_assert(offsetof(ClipSource, curves) == 0x8);
static_assert(offsetof(ClipSource, time) == 0x10);

struct ClipCurve {
    u8 unused_000[0x24];
    s32 name; ///< of the channel it stands for
    u64 curve; ///< asked for its value at a frame
};
static_assert(offsetof(ClipCurve, name) == 0x24);
static_assert(offsetof(ClipCurve, curve) == 0x28);

/// the clip the channels come from
struct MotionClip {
    u8 unused_000[0x48];
    u32 lock;
    u8 unused_04c[0x4c];
    u64 timing; ///< the MotionTiming
    u64 data; ///< the MotionData, 0 = none
    u64 group_names; ///< one s32 for each group
    u32 group_count;
    u8 unused_0b4[0xc];
    u64 channel_names; ///< one s32 for each channel
};
static_assert(offsetof(MotionClip, lock) == 0x48);
static_assert(offsetof(MotionClip, timing) == 0x98);
static_assert(offsetof(MotionClip, data) == 0xa0);
static_assert(offsetof(MotionClip, group_names) == 0xa8);
static_assert(offsetof(MotionClip, group_count) == 0xb0);
static_assert(offsetof(MotionClip, channel_names) == 0xc0);

struct MotionTiming {
    s32 frames_a_second;
    u8 unused_004[0x8];
    s32 frames;
};
static_assert(offsetof(MotionTiming, frames_a_second) == 0x0);
static_assert(offsetof(MotionTiming, frames) == 0xc);

/// the places are counted in bytes from the start of this record
struct MotionData {
    u8 unused_000[0x4];
    u32 has_lines;
    u32 ranges_place; ///< one ChannelRange for each group
    u32 channels_place; ///< one MotionChannel for each channel
    u32 lines_place;
    u32 line_bytes; ///< one line holds a frame
};
static_assert(offsetof(MotionData, has_lines) == 0x4);
static_assert(offsetof(MotionData, ranges_place) == 0x8);
static_assert(offsetof(MotionData, channels_place) == 0xc);
static_assert(offsetof(MotionData, lines_place) == 0x10);
static_assert(offsetof(MotionData, line_bytes) == 0x14);

/// the channels of one group
struct ChannelRange {
    u8 unused_000[0x4];
    u16 first;
    u16 count;
};
static_assert(offsetof(ChannelRange, first) == 0x4);
static_assert(offsetof(ChannelRange, count) == 0x6);
static_assert(sizeof(ChannelRange) == 0x8);

struct MotionChannel {
    u8 unused_000[0x6];
    s16 place_in_line; ///< below 0: one value for the whole clip
    float constant; ///< that value: a float, or a byte for a whole number
    u8 unused_00c[0x4];
};
static_assert(offsetof(MotionChannel, place_in_line) == 0x6);
static_assert(offsetof(MotionChannel, constant) == 0x8);
static_assert(sizeof(MotionChannel) == 0x10);

} // namespace Core::Binding
