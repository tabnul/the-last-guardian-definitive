// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"
#include "arico/device/native_sync.h"

/// The flip as a typed record. The game ends its frame with a submit that names the screen, the display buffer, the flip mode and an argument, and leaves a note at the
/// end of its last command buffer that says what else the flip needs: nothing, a label write, the end-of-frame interrupt, or both (device/driver_rules.h reads it). The
/// graphics driver entry puts all of it into one `Request` for the device.
namespace Core::NativeFlip {

struct Request {
    u32 video_out_handle{};
    u32 buffer_index{};
    u32 flip_mode{};
    s64 flip_arg{};
    u64 display_label{};         ///< the display buffer's label in guest memory: written 1 when the flip is queued (the GPU may not draw into the buffer any more)
    bool has_label{};            ///< the game also wants a label written after the flip ...
    u64 label_address{};
    u32 label_value{};
    bool has_fence{};            ///< ... and/or an end-of-pipe signal (with its interrupt)
    NativeSync::Fence fence{};
};

/// The kind of the game's note: counted, so the report says which of the four kinds the game really uses.
void NoteVariant(u32 kind);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeFlip
