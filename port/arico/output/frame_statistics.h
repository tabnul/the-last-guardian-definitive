// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/// The lines "Frame stats:", "Stall:", "Frame pacing:", "CPU stats:" and "GPU memory:" in the log, every few seconds with TLG_FRAME_STATS=1
/// (TLG_FRAME_STATS_MS: how often). The bench, the scene checks and the launcher's report read them, so their wording stays.
namespace Core::FrameStatistics {

/// A flip of the game is being shown (the screen thread).
void NoteFlip();

} // namespace Core::FrameStatistics
