// SPDX-License-Identifier: GPL-2.0-or-later
// What the frame code asks the stream of recorded work, in which the game's calls stand in order: a place for a pass that another thread draws, the end of a batch,
// and waiting until everything is recorded. The frame code calls this object; the stream itself lives in arico/vk/ and arico/tracker/.
#pragma once

#include "base/types.h"

namespace Core::Device {

/// A place kept in the stream for a pass that another thread draws
struct PassPlace {};

/// As it stands: nothing keeps a place, so every pass is drawn on the game's own thread
struct FrameStream {
    virtual ~FrameStream() = default;
    /// Can a pass be drawn on another thread (the work is recorded on a thread of its own)
    virtual bool KeepsPlaces() { return false; }
    /// The game's thread: a new place, in the stream now. `kind` says what it holds, for the report. The pointer stays valid until ClosePlace
    virtual PassPlace* OpenPlace(u32 /*kind*/) { return nullptr; }
    /// The drawing thread: its work goes into `place` from here on (null: into the stream again)
    virtual void DrawInto(PassPlace* /*place*/) {}
    /// The drawing thread, after its last work and its EndBatch
    virtual void ClosePlace(PassPlace* /*place*/) {}
    /// The end of a pass: this thread's open batch of draws goes into the stream
    virtual void EndBatch() {}
    /// Waits until all work so far is recorded
    virtual void WaitRecorded() {}
    /// Test only: told of an inline wait on the graphics queue for `label`
    virtual void NoteWait(u64 /*label*/) {}
    /// Test only: a copy per tick of what the tick's work wrote
    virtual void TestTickCopy() {}
};

/// Set once before the game's threads run; null puts the "nothing" object back. The object must live as long as the game runs
void SetFrameStream(FrameStream* stream);

namespace Detail {
extern FrameStream* frame_stream;
}
[[nodiscard]] inline FrameStream& Stream() { return *Detail::frame_stream; }

} // namespace Core::Device
