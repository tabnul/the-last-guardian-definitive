// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include "arico/device/device_interface.h"

/// The draw path's own recording of clears, copies and fills, as jobs of the command stream in the order the game makes them.
namespace Core::Device::Transfer {

/// Why a call was not recorded (counted, in /stats "device_transfer")
enum class Refused : u8 {
    Nothing,     ///< no bytes, or no part of the target was named
    NoTexture,   ///< a texture or view we do not have
    WrongTarget, ///< a colour clear of a depth texture or the other way round
    WrongKind,
    OutOfRange,
    OtherExtent,
    OtherFormat,
    SameTexture,
    NoMemory,  ///< a memory range that is not ours
    Unaligned, ///< not in whole 32 bit words
    Overlap,
    Count,
};

Result ClearColor(ViewId view, const std::array<float, 4>& color);
Result ClearDepthStencil(ViewId view, bool depth, bool stencil, float depth_value, u8 stencil_value);
Result Fill(const MemoryRange& destination, u32 value);
Result FillPattern(const MemoryRange& destination, const MemoryRange& pattern);
Result CopyMemory(u64 destination, const MemoryRange& source);
Result CopyCounterMemory(u64 destination, const MemoryRange& counters); ///< `counters.address`: the byte offset into the memory all counters share
Result CopySubresource(TextureId to, u32 to_subresource, TextureId from, u32 from_subresource);
Result CopyTexture(TextureId to, TextureId from);
Result CopyLayer(TextureId to, u32 to_layer, TextureId from, u32 from_layer, u32 mip);

/// Puts the counters into /stats
void Publish();

} // namespace Core::Device::Transfer
