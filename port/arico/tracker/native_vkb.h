// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"
#include "arico/device/native_flip.h"
#include "arico/device/native_sync.h"

/// The engine-to-Vulkan backend.
///
/// V1b: the game's command buffers are not parsed or run (our command processor gets no work). What the engine's sync sites mean is taken from their hooks, which already
/// build the typed record from the engine's own arguments (native_draw.cpp: FenceEop, the inline fences, the flip fences, the compute units): the record goes to the list
/// of its queue and runs when the game submits that queue, in order. With no GPU work yet a fence is done at its submit; V2 and later sign it at the completion of the
/// Vulkan work recorded before it.
namespace Core::Vkb {

/// Developer dumps (issue 36, log cause C): one-time notes and value dumps that print state for the developer at warning or error level (the scene slot groups'
/// memory, the bindings of each new compute shader, staging read values, copies into staging textures, BeginRecording's device fields, the first AABB read check).
/// None of them reports a skipped, failed or missing step. They are a test tool, off by default: `TLG_VKB_DEV_LOG=1` writes them again, at info level (to see info lines: `TLG_GPU_LOG=info` for the engine log, `TLG_LOG=CP:info` for the BeginRecording and AABB lines).
/// Read once. What each dump is about is counted always (one counter per kind, `vkb.dev_log` in the stats).
namespace DevLog {
[[nodiscard]] bool On();
enum class Kind : u32 { SceneSlotGroupMemory, ComputeShaderBindings, StagingRead, CopyIntoStagingTexture, BeginRecordingDevice, AabbReadCheckGuardOn, AabbReadCheckGuardOff, Count };
void Count(Kind kind);
[[nodiscard]] nlohmann::json Report();
} // namespace DevLog

/// Queue numbers: 0 the graphics queue, otherwise the Gnm virtual queue id of a compute queue (1..64, the value sceGnmMapComputeQueue returned)
constexpr u32 GraphicsQueue = 0;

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
/// Issue 74: the engine made `queue` wait (on the GPU) until `label` holds its fence value (the async context's fence wait, the device context's inline waits)
void QueueWait(u32 queue, u64 label);

/// The engine wrote a sync packet whose meaning is `fence` / `write` / `dma` into a command buffer of `queue`
void Fence(const NativeSync::Fence& fence, u32 queue, u64 unit = 0);
void Write(u64 address, const u32* data, u32 bytes, u32 queue, u64 unit = 0);
/// K1: SubmitAsyncQueue on a shared label (the engine set it to 0x11 just now): this unit becomes the label's newest; the records of an
/// older unit on it (still on our completion thread) no longer write it. Returns the unit's number for its Fence / Write.
u64 BeginLabelUnit(u64 address);
void Dma(const NativeSync::DmaCopy& dma, u32 queue);

/// R6 census (`TLG_VKB_ASYNC_CENSUS=1`): the async compute queue against graphics, in recording order. Work: 0 a graphics draw, 1 a graphics dispatch, 2 an async
/// dispatch. Waits: a graphics wait on a label (`InlineWait*`) and an async wait on a label (`AscWaitFence`). Labels come from `Fence` of each queue.
/// The backend's counters per graphics submit while the frame walk records (Shift+F5); written into the freeze folder
[[nodiscard]] nlohmann::json FrameSnapshots();
/// A line for the current submit's entry (only while recording)
void FrameNote(const std::string& text);

namespace Census {
[[nodiscard]] bool On();
void Work(u32 kind, u64 hash = 0, u32 x = 0, u32 y = 0, u32 z = 0);
void GraphicsWait(u64 label);
void AsyncWait(u64 label);
[[nodiscard]] nlohmann::json Report();
} // namespace Census

/// The game submitted the graphics queue (sceGnmSubmitCommandBuffers, sceGnmSubmitAndFlipCommandBuffers): its list runs
void SubmitGraphics();
/// sceGnmDingDong of `queue` (compute pipe `pipe_id`): its list runs
void SubmitCompute(u32 queue, u32 pipe_id);
/// The frame's flip (after SubmitGraphics of the same call): what the command processor did at the typed flip tail, in the same order
void Flip(const NativeFlip::Request& request);

/// Graphics submits so far (the clock of deferred destruction)
[[nodiscard]] u64 GraphicsSubmits();
/// The ring the game's frame allocator hands its blocks out of (the processor only writes it) becomes our own memory, which the processor writes and the card reads: `start`, the allocator's
/// base points at our mapping, so nothing of it is copied. Once, at the first allocation (blocks handed out before stay where they are). False when it is not possible.
/// The mapping must be below 40 bits (the game's buffer descriptions): with VK_EXT_map_memory_placed (Linux, TLG_VKB_RING_PLACED, default on) it is placed in the runtime's
/// low memory; else the driver's own address is used, and the ring stays in the game's memory when that is above 40 bits.
bool PlaceFrameRing(u32 bytes, u64& start);
/// Our occlusion query around the draws in between. `address`: the block in the game's memory that gets the answer.
void BeginOcclusionQuery(u64 address);
void EndOcclusionQuery(u64 address);
/// V4g: the GPU has done graphics submit `index` (counted from 1; false while it is not submitted yet)
[[nodiscard]] bool GraphicsSubmitDone(u64 index);
/// Note 103 (the free hold's GPU rule): the graphics submits handed to the GPU so far, and how many of them the GPU has finished (every submit up to that number is done).
/// The work the engine thread recorded since the last submit goes with submit GraphicsSubmits() + 1.
[[nodiscard]] u64 GraphicsSubmitted();
[[nodiscard]] u64 GraphicsSubmitsDone();

/// /stats `vkb_sync`
void Publish();

} // namespace Core::Vkb
