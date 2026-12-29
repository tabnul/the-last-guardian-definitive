// SPDX-License-Identifier: GPL-2.0-or-later
// The engine's GPU read-backs done by our code (call hooks).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeReadbacks {

/// A11a, the staging readback reader (StagingReadbackWorker): waits the async queue's label, then turns the three read-back
/// families of BeginRecording (rays: FrameData + 0x31e30, boxes: + 0x31e60, items: + 0x31e48) into the groups' records. Arguments: render device, frame data.
/// Call hook "readback_reader"; verify TLG_VKB_RB_VERIFY=sr (end hook "readback_reader_end": our run after the engine's into a dry sink).
u64 PS4_SYSV_ABI StagingReader(u64 device, u64 frame, u64, u64, u64, u64, u64 return_address, u64 caller_rsp);
u64 PS4_SYSV_ABI StagingReaderEnd(GuestHooks::MidContext* context);

/// A11b, the fur results read-back (WriteFurWords, `Fur_MapReadGpuResults`): when the fur object's read-back is pending, Map READ of its staging buffer into the
/// engine buffer's CPU data, the pending word cleared, and with an output array the results packed into bytes. Returns 0 or the element count + 1. Call hook
/// "readback_fur"; verify TLG_VKB_RB_VERIFY=fur (end hook "readback_fur_end").
u64 PS4_SYSV_ABI FurReadResults(u64 fur, u64 out, u64 channel, u64, u64, u64, u64 return_address, u64 caller_rsp);

u64 FindHandler(const char* name);

/// Issue 295: each read-back family's records name their group by its index in the family's table as it was when BeginRecording made them. The reader resolves
/// that index against a copy of the table taken then (one reference per group, given back the engine's way when a newer copy replaces it), not against the
/// table as it is at the read. The engine's own reader resolves against the table at the read.
/// BeginRecording (our B2-B4), the family's table lock held, where it issues the copies of the family's records for the CPU: `family` 0 rays (+ 0x31e30),
/// 1 boxes (+ 0x31e60), 2 items (+ 0x31e48); `table` is the engine array {ptr, u32 count, ...}.
void NoteRecordedTable(u32 family, u64 table);
/// BeginRecording's submit of the async queue with the shared label (our B5): the copies noted since belong to the records the reader reads after that label.
void NoteRecordingSubmitted();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativeReadbacks
