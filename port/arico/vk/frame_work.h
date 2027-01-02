// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"
#include "arico/vk/vk_common.h"

/// What the output code needs to know about the work of the frame it adds its own passes to. The tracker, which orders that work, answers these calls
/// (arico/tracker/native_vkb_stream.cpp); the output code knows nothing else of it.
namespace Core::Vk::FrameWork {

/// Ends the open render pass, if any: before a barrier or any command that is not a draw.
void BreakPass(vk::CommandBuffer cmd);
/// The value that is reached when the work being recorded on this thread is done.
[[nodiscard]] u64 RecordingValue();
/// The last value handed out.
[[nodiscard]] u64 LastValue();
/// The value the graphics card has reached.
[[nodiscard]] u64 CompletedValue();
/// Waits until the graphics card has reached `value`.
void Wait(u64 value);
/// Waits until the card has done everything it was given, and keeps every queue alone meanwhile. Nobody calls vkDeviceWaitIdle himself: work that is kept back, and queues whose threads
/// take no lock, would make that a wait without an end or a lost device. `Locked`: the caller holds Core::Vk::queue_mutex; the other one takes it.
[[nodiscard]] vk::Result WaitForCard(vk::Device device);
[[nodiscard]] vk::Result WaitForCardLocked(vk::Device device);
/// The presenter, before it takes the graphics queue: when the game's physics question is on its way to the card it goes first (at most 0.3 ms)
void LetQuestionGo();
/// Whether this thread records work ahead of its place in the frame.
[[nodiscard]] bool RecordsAhead();
/// Waits until all earlier work is recorded and on its way to the card; false when there was nothing to wait for.
bool WaitEarlierRecorded();

} // namespace Core::Vk::FrameWork
