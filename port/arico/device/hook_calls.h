// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/device/device.h"

/// The hook side of the device interface: one function per device call of the game that names game records. Each reads the records (Core::Binding) and makes the typed call on
/// Device::Current(). A record argument is its address in game memory, checked by the hook. No Vulkan here.
///
/// A hook whose arguments are plain values already (an address, a size) calls Device::Current() itself.
namespace Core::Device::Hooks {

/// `view`: a GraphicsView, `color`: four floats
Result ClearColor(u64 view, u64 color);
/// `view`: a GraphicsView; `flags`: bit 0 = the depth, bit 1 = the stencil
Result ClearDepthStencil(u64 view, u32 flags, float depth, u32 stencil);
/// Both GraphicsTextures
Result CopySubresource(QueueId queue, u64 destination, u32 destination_subresource, u64 source, u32 source_subresource);
Result CopyTexture(QueueId queue, u64 destination, u64 source);
Result CopyTextureLayer(QueueId queue, u64 destination, u32 destination_layer, u64 source, u32 source_layer, u32 mip);
/// `context`: a GraphicsContext, `write_view`: a GpuOutputView that has a counter
Result CopyCounter(u64 context, u64 write_view, u64 destination);
/// `context`: an AsyncContext
Result CopyAsyncCounter(QueueId queue, u64 context, u64 write_view, u64 destination);
/// `buffer`: a GraphicsTexture whose contents the game stored at `memory` itself, without a device call; made when the bytes are there
Result WriteBuffer(u64 buffer, u64 memory, u64 bytes, Writer writer);

/// The hooks of the game's two occlusion query calls (query_hooks.cpp).
/// `address`: the memory that gets the answer. The game's own function, which would only write commands nobody reads, does not run.
u64 PS4_SYSV_ABI OcclusionBegin(u64 context, u64 address, u64, u64, u64, u64, u64 ret);
u64 PS4_SYSV_ABI OcclusionEnd(u64 context, u64 address, u64, u64, u64, u64, u64 ret);

} // namespace Core::Device::Hooks
