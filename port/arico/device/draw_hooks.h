// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arico/device/device.h"

/// The hook side of the device interface for the calls that depend on everything the game has bound: the state is read from the context at the call itself.
namespace Core::Device::Hooks {

/// `context`: a GraphicsContext; `device`: the game's GraphicsDevice, which holds the states of a draw that has none bound. `kind`: 0 indexed (index count, first index, vertex
/// offset), 1 auto (vertex count, first vertex), 2 indexed indirect (the record of the arguments' buffer, byte offset). May come from several threads at once
Result Draw(u64 context, u64 device, u32 kind, u64 a1, u64 a2, u64 a3);
/// `context`: a GraphicsContext; `arguments`: the address of three group counts, or zero for x, y and z
Result Dispatch(u64 context, u32 x, u32 y, u32 z, u64 arguments);
/// `context`: an AsyncContext. Call it before the hook resets the start values of the context's counters
Result DispatchAsync(QueueId queue, u64 context, u32 x, u32 y, u32 z);

} // namespace Core::Device::Hooks
