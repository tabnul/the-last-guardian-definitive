// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "common/types.h"

/// Sensitivity test switches (skill perf-leads, 2026-12-01; causal profiling in the style of Coz). Each adds a fixed amount of work to ONE part of the frame:
/// if the frame time grows by about that amount, the part is on the critical path; if it does not move, the part has slack and making it faster gains nothing.
/// Test only: never a default; all off unless set. CPU parts busy-wait (the thread stays on its core), the GPU part spins one invocation between two full barriers.
///
///   TLG_TEST_DELAY_RENDER_US=<us>    the engine's render thread, once a frame (the flip, before it waits for the recording side)
///   TLG_TEST_DELAY_RESOLVER_US=<us>  the resolver thread (vkb:Recorder), once a frame (a job of the frame's first graphics submit after the flip)
///   TLG_TEST_DELAY_RECORD_US=<us>    the recording thread that records that submission (vkb:Record1 / 2), once a frame
///   TLG_TEST_DELAY_GPU_US=<us>       the GPU, once a frame: a serial spin in that submission (SM clock cycles at TLG_TEST_DELAY_GPU_MHZ, default 2250: the 4090 under the 270 W cap)
///   TLG_TEST_DELAY_PRESENT_US=<us>   the presenter thread, before each present
///   TLG_TEST_DELAY_TASK=<name>@<us>[+<name>@<us>...]   an engine task (a span of the spans file: copy CUSA03627.spans.json.study to .spans.json), at each run's end;
///                                    <name> with or without "Task:"
/// The environment gives the start values; /test_delay on the debug server changes them live (?render=us&resolver=us&record=us&gpu=us&present=us&task=name@us,
/// ?off=1 clears all) and reports what is on and how often each ran, so one run can take base and delayed windows in turn (perf-leads tools/delay_sweep.ps1).
namespace Core::TestDelay {

void BusyWaitUs(u64 us);

/// The render thread at the engine's flip (native_vkb.cpp Flip): its own delay, and the frame's delays for the recording side armed for the next graphics submit
void AtFlip();
/// The render thread at the engine's graphics submit, before the submission job is enqueued: the armed recording side / GPU delays go into the stream
void AtGraphicsSubmit();
/// The presenter thread, before a present
void AtPresent();

/// The spans file's tasks: `id` registered with `name` (native_hooks.cpp InstallSpans); its delay is looked up once
void RegisterTask(u32 id, const char* name);
/// A task span ends (every run, capture or not)
void AtTaskEnd(u32 id);

/// K2 (design review 2026-12-01): /test_delay?no_capture=1 makes every engine draw return before our capture, live (TLG_VKB_TEST_NO_CAPTURE=1 does it from
/// the start); ?off=1 clears it. Kill experiment only: nothing is drawn.
[[nodiscard]] bool NoCapture();

} // namespace Core::TestDelay
