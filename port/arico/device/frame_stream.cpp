// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/frame_stream.h"

namespace Core::Device {

namespace {
FrameStream no_stream;
}
namespace Detail {
FrameStream* frame_stream = &no_stream;
}

void SetFrameStream(FrameStream* stream) { Detail::frame_stream = stream != nullptr ? stream : &no_stream; }

} // namespace Core::Device
