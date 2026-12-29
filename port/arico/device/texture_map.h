// SPDX-License-Identifier: GPL-2.0-or-later
// A Map of a texture for writing. The game's own Map hands the processor a block of plain rows and writes a dispatch into the command buffer that copies the block into
// the texture later. We make that copy: when the game is done with the block (its Unmap, this thread's next Map, or its next work for the card) the rows go into our image.
#pragma once

#include "arico/device/driver_work.h"
#include "base/types.h"

namespace Core::Device {

struct TextureMap {
    u64 resource{};      ///< the game's object
    u64 texture{};       ///< its id
    const u8* block{};
    u32 subresource{}, row_bytes{}, slice_bytes{};
    u32 width{}, height{}; ///< of the texture (mip 0)
};

inline constinit thread_local bool t_texture_map_open = false;

/// This thread's Map; `copies` are the game's own dispatches this stands for. A Map that is still open is finished first.
void OpenTextureMap(const TextureMap& map, const DriverWork::Held& copies);
/// The thread's open Map is the one of this object.
[[nodiscard]] bool TextureMapOpenFor(u64 resource);

void WriteOpenTextureMap();
/// Takes the rows of the thread's open Map, if there is one.
inline void FinishTextureMap() {
    if (t_texture_map_open) [[unlikely]] {
        WriteOpenTextureMap();
    }
}

} // namespace Core::Device
