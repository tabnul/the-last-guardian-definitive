// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/frame_stream_calls.h"

#include "arico/device/frame_stream.h"
#include "arico/tracker/native_vkb.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/native_vkb_graphics.h"

namespace Core::Vk {
namespace {

namespace Stream = Vkb::Stream;

struct RecordedStream final : Device::FrameStream {
    bool KeepsPlaces() override { return Stream::RecorderOn(); }
    Device::PassPlace* OpenPlace(u32 kind) override {
        Stream::Splice* const splice = Stream::OpenSplice();
        splice->label = kind;
        return splice;
    }
    void DrawInto(Device::PassPlace* place) override { Stream::SinkTo(static_cast<Stream::Splice*>(place)); }
    void ClosePlace(Device::PassPlace* place) override { Stream::CloseSplice(static_cast<Stream::Splice*>(place)); }
    void EndBatch() override { Vkb::Graphics::FlushBatch(); }
    void WaitRecorded() override { Stream::Drain(); }
    void NoteWait(u64 label) override { Vkb::Census::GraphicsWait(label); }
    void TestTickCopy() override { Stream::TestTickCopy(); }
};

} // namespace

Device::FrameStream& StreamForFrame() {
    static RecordedStream stream;
    return stream;
}

} // namespace Core::Vk
