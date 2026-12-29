// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstddef>

#include "arico/binding/game_image.h"
#include "arico/binding/render_view.h"
#include "arico/device/frame_features.h"
#include "arico/device/view_camera.h"

/// Reads the camera out of the game's view record for the feature that asked for it (frame_features.h).
namespace Core::Device {

void NoteView(u64 view) {
    if (!Rules().WantsCamera() || view == 0) {
        return;
    }
    const auto& record = *reinterpret_cast<const Binding::RenderView*>(view);
    // kind 0 is the main view; the others are shadow, reflection or secondary views
    const bool main_view = record.output != 0 && NativeDraw::Rd<u32>(record.output + offsetof(Binding::ViewOutput, view_kind)) == 0;
    if (!main_view) {
        Rules().OtherView();
        return;
    }
    Rules().MainView({
        .record = view,
        .view = record.view,
        .projection = record.plain_projection,
        .view_projection = record.plain_view_projection,
        .camera_matrix = record.camera_matrix,
        .jittered_projection = record.projection,
        .jittered_view_projection = record.view_projection,
    });
}

} // namespace Core::Device
