// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A18 step 2 (2026-12-01): address-less textures. A file texture without the UAV flag (the loader 0x01c982e0 -> 0x02495f20 with
// flags 0x08) that is a plain 2D texture (one layer, not a cube, one sample, no initial data) gets no PS4 guest memory: its T# base is an address in a
// reserved, never committed range below 1 TB (256-aligned, so the engine's T# accepts it), the engine's zero fill of it is skipped, the loader's payload
// read goes to a host buffer, and our Vulkan image (owned by engine object id) gets its contents from that buffer only. Freeing the texture returns the
// address to our range. Opt-in: TLG_VKB_A18_NO_GUEST=1.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::A18 {

/// TLG_VKB_A18_NO_GUEST=1 (plain 2D file textures), =2 also 2D arrays and cubes, =3 also 3D textures
bool NoGuestOn();
int NoGuestLevel();

/// An address of our range (the texture owns no memory there).
bool IsPhantom(u64 address);
/// A 256-aligned (or `alignment`) address of `size` bytes in our range; 0 when the range is full.
u64 PhantomAlloc(u64 size, u64 alignment);
/// The address back to the range; false when it is not ours.
bool PhantomFree(u64 address);

/// The loader's texture creation (0x02495f20 from 0x01c984be) for a file without the UAV flag is running on this thread.
void SetFileTexture(bool on);
bool FileTexture();
/// The 2D initialization of such a texture qualifies: the next garlic allocation on this thread is a phantom one (taken once).
void SetPhantomNext(bool on);
bool TakePhantomNext();

/// Debug stages: 0 loader create calls seen, 1 marked file textures, 2 2D inits under the mark, 3 2D inits that qualify, 4 phantom allocations asked
void CountStage(int stage);
/// Why a marked file texture is not plain 2D: 0 array, 1 cube, 2 samples, 3 UAV bind, 4 external memory, 5 initial data, 6 a 1D / 3D creation,
/// 7 an array or cube taken address-less (level 2), 8 a 3D texture taken address-less (level 3)
void CountReason(int reason);
void CountMemsetSkipped();
void CountPayload(u64 bytes, bool whole);
void CountUpload(bool matched);
void CountGuestReadRefused();

[[nodiscard]] nlohmann::json Report();

} // namespace Core::A18
