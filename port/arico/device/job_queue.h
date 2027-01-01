// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "base/types.h"

/// To which queue of the game the work belongs that this thread makes now, and whether it may only go to the card with the game's submit.
namespace Core::Device {

/// Queue numbers: 0 the graphics queue, otherwise the Gnm virtual queue id of a compute queue (1..64, the value sceGnmMapComputeQueue returned).
///
/// Issue 74: the queue a job of the frame stream belongs to. The hook of a
/// context's call (a draw, dispatch, copy, fill, clear or query of the device context, or of an async compute context) sets it for the jobs it makes while it runs; such a
/// job goes to the GPU only after the game's submit of that queue (on the console the work of a queue runs only after its submit, so the game may still write what it
/// reads until then). NoQueue: our copies of what the CPU wrote (uploads), image layouts, deletions, the objects tick and the submits; they go at the next cut, as a CPU
/// write on the console is seen at once. UnknownQueue: a context's call whose queue could not be read (counted, sent at the next cut).
constexpr u8 NoQueue = 0xff;
constexpr u8 UnknownQueue = 0xfe;
struct QueueScope {
    explicit QueueScope(u32 queue);
    ~QueueScope();
    QueueScope(const QueueScope&) = delete;
    QueueScope& operator=(const QueueScope&) = delete;
    u8 saved;
};
/// The queue the jobs this thread makes now belong to (NoQueue outside a QueueScope)
[[nodiscard]] u8 CurrentQueue();
/// The jobs this thread makes inside it read memory the game may still write: they wait for the game's submit
struct LateDataScope {
    LateDataScope();
    ~LateDataScope();
    LateDataScope(const LateDataScope&) = delete;
    LateDataScope& operator=(const LateDataScope&) = delete;
};
[[nodiscard]] bool LateDataNow();

} // namespace Core::Device
