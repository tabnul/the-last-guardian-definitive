// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project, tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "arico/output/output_frame.h"

namespace Core::Vkb::Output {

/// The last step before the window shows the picture: the port's own menu, dialogs and counters (ui/, through menu_layer.h) drawn over `output`, the window's image with the
/// picture in it (in ColorAttachmentOptimal; left ready to present). Present thread; only when MenuLayer::Visible().
void DrawOverlay(vk::CommandBuffer cmd, const Frame& frame);

} // namespace Core::Vkb::Output
