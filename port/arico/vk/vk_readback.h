// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>

#include "arico/device/device_interface.h"

/// Textures the game copies to a staging texture to read them with the processor. Each such copy also goes to memory the processor sees; there are three of those per
/// texture, taken in turn, so the game reads the newest finished one without waiting for the card.
namespace Core::Device::Readback {

/// The staging texture just got new contents (in the order of the work): copy them out
Result Prepare(TextureId id, u32 subresource);
/// The newest finished contents. Nothing: there are none yet.
Result Read(TextureId id, u32 subresource, u8* out, u32 row_bytes, u32 slice_bytes);
/// The texture is gone, and so are its copies
void Forget(TextureId id);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Device::Readback
