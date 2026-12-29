// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: frame stack. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// stack of the game's frame function
struct FrameStack {
    u8 unused_000[0x3c];
    u32 targets_ready; ///< low byte: not the first frame after the targets were made again
    u64 thread_block;
    u64 main_view;
    u64 render_device;
    u8 unused_058[0x48];
    u32 shared_words[0xa]; ///< the game's function uses these for one value after another
    u64 frame_data;
    u64 secondary_count;
    u8 unused_0d8[0x18];
    u64 mapped_or_mode[4]; ///< the mapped light buffer, later the display mode
    u64 secondary_views[0x20];
    u8 display_attributes[0x30];
    u64 shared_block[8]; ///< views, a mapped buffer or a query answer, one after another
};
static_assert(offsetof(FrameStack, targets_ready) == 0x3c);
static_assert(offsetof(FrameStack, thread_block) == 0x40);
static_assert(offsetof(FrameStack, main_view) == 0x48);
static_assert(offsetof(FrameStack, render_device) == 0x50);
static_assert(offsetof(FrameStack, shared_words) == 0xa0);
static_assert(offsetof(FrameStack, frame_data) == 0xc8);
static_assert(offsetof(FrameStack, secondary_count) == 0xd0);
static_assert(offsetof(FrameStack, mapped_or_mode) == 0xf0);
static_assert(offsetof(FrameStack, secondary_views) == 0x110);
static_assert(offsetof(FrameStack, display_attributes) == 0x210);
static_assert(offsetof(FrameStack, shared_block) == 0x240);
static_assert(sizeof(FrameStack) == 0x280);

/// "stack of the game's light volume pass"
struct LightVolumeStack {
    u8 unused_000[0x80];
    u32 first_vertex;
    u8 unused_084[0xac];
    u64 shared_words[2]; ///< the addresses of the light object's two outputs, later the four float shadow weights
    u64 pixel_inputs[3]; ///< the views bound as pixel inputs 6 to 8
    u8 unused_158[0x8];
    u64 view_output[8]; ///< second output of the light object: the second and third word are views; cleared from here
    u8 shader_output[0x20]; ///< first output of the light object, sent to the shader as it is
    u8 unused_1c0[0x50];
};
static_assert(offsetof(LightVolumeStack, first_vertex) == 0x80);
static_assert(offsetof(LightVolumeStack, shared_words) == 0x130);
static_assert(offsetof(LightVolumeStack, pixel_inputs) == 0x140);
static_assert(offsetof(LightVolumeStack, view_output) == 0x160);
static_assert(offsetof(LightVolumeStack, shader_output) == 0x1a0);
static_assert(sizeof(LightVolumeStack) == 0x210);

/// "stack of the game's function that starts recording a frame"
struct RecordingStartStack {
    u8 unused_000[0x78];
    u64 async_context;
    u8 unused_080[0x28];
    u64 render_device;
    u64 frame_data;
    u8 unused_0b8[0x10];
    u64 mapped_items;
    u8 unused_0d0[0x10];
    u64 bound_views[3]; ///< the second one: the index view bound last
    u8 unused_0f8[0x8];
    u64 first_block[8]; ///< views, a mapped buffer or a GameArray of meshes, one after another
    u64 second_block[8]; ///< the same
};
static_assert(offsetof(RecordingStartStack, async_context) == 0x78);
static_assert(offsetof(RecordingStartStack, render_device) == 0xa8);
static_assert(offsetof(RecordingStartStack, frame_data) == 0xb0);
static_assert(offsetof(RecordingStartStack, mapped_items) == 0xc8);
static_assert(offsetof(RecordingStartStack, bound_views) == 0xe0);
static_assert(offsetof(RecordingStartStack, first_block) == 0x100);
static_assert(offsetof(RecordingStartStack, second_block) == 0x140);

/// the values a new view is made from; only one row is used
struct ViewShiftStack {
    u8 unused_000[0x250];
    float row[4]; ///< what GraphicsOwnerFunctions.write_view_row gives
    u8 unused_260[0xa0];
};
static_assert(offsetof(ViewShiftStack, row) == 0x250);
static_assert(sizeof(ViewShiftStack) == 0x300);

/// the display mode the system library fills in at FrameStack::mapped_or_mode
struct DisplayMode {
    u8 unused_000[0x6];
    u8 range_byte; ///< we write 0xc for HDR
    u8 unused_007[0x19];
};
static_assert(offsetof(DisplayMode, range_byte) == 0x6);
static_assert(sizeof(DisplayMode) == 0x20);

} // namespace Core::Binding
