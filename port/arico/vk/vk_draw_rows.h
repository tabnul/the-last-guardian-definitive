// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <boost/container/small_vector.hpp>

#include "arico/device/device_interface.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/vk_draw.h"

/// Draws that read their resources through the global descriptor set: each has a row of numbers instead of a descriptor set of its own. A number is a place in one of the global
/// arrays; a buffer has its offset and size behind it. What a view, sampler or index buffer comes to is remembered per thread, so most rows are made without any lock.
namespace Core::Device::Draws {

using Uses = boost::container::small_vector<Vkb::Stream::Use, 64>;

/// The next number for a group of draws whose waits are looked up together: a resource is named in `uses` once per group
[[nodiscard]] u64 NewGroup();

/// Makes the draw's row. False: a resource cannot be reached this way, and the draw takes a descriptor set of its own.
/// `first`: where the row begins, in words of the frame's memory
[[nodiscard]] bool MakeRow(const Program& program, const DrawState& state, u64 group, Uses& uses, u32& first);

struct IndexPlace {
    vk::Buffer buffer{};
    u64 offset{};
    const u8* in_game{}; ///< where it is in the game's memory, when the card reads a copy of `bytes` bytes of that (else null)
    u64 bytes{};
};
/// The first `bytes` of an index buffer
[[nodiscard]] bool FindIndex(const BufferBinding& index, u64 bytes, u64 group, Uses& uses, IndexPlace& out);

[[nodiscard]] nlohmann::json ReportRows();

} // namespace Core::Device::Draws
