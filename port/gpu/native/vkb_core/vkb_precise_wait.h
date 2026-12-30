// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>

namespace VkbVulkan {

/// Waits until `target` without holding a core: a high-resolution waitable timer (Windows) sleeps until about half a millisecond before, the rest is a
/// short yield loop. F2b G4: the real frame's present after the generated one.
void WaitUntil(std::chrono::steady_clock::time_point target);

/// The shortest sleep there is, for a wait on a word nobody will wake us for. Windows: a high-resolution waitable timer, about half a millisecond at best
/// (std::this_thread::sleep_for and Sleep wait 1 ms or more). Linux: 50 us and the system's slack.
void Nap();

} // namespace VkbVulkan
