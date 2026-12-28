// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A18 step 2 (2026-12-01): address-less textures. A file texture without the UAV flag (the loader 0x01c982e0 -> 0x02495f20 with
// flags 0x08) that is a plain 2D texture (one layer, not a cube, one sample, no initial data) gets no PS4 guest memory: its T# base is an address in a
// reserved, never committed range below 1 TB (256-aligned, so the engine's T# accepts it), the engine's zero fill of it is skipped, the loader's payload
// read goes to a host buffer, and our Vulkan image (owned by engine object id) gets its contents from that buffer only. Freeing the texture returns the
// address to our range. Opt-in: TLG_VKB_A18_NO_GUEST=1.

#pragma once

#include <string>
#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::A18 {

/// TLG_VKB_A18_NO_GUEST=1 (plain 2D file textures), =2 also 2D arrays and cubes, =3 also 3D textures, =4 also render and depth targets,
/// =5 also immutable buffers created without initial data (in our arena), =6 every other texture / buffer in the arena and UAV-only textures address-less, =7 every engine GPU allocation in the arena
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
/// Level 4 (step 3 piece 1): a render / depth target's 2D initialization qualifies; only the main surface's allocation (JsTexture2D_Initialize's calls
/// returning at 0x02499438 colour, 0x024988b3 depth) takes it, the depth's side surfaces keep their memory.
void SetPhantomTargetNext(bool on);
bool TakePhantomTarget(u64 caller);
/// Level 5 (step 3 piece 2): an immutable buffer without initial data (JsDevice_CreateBuffer's garlic allocation, return 0x0246e2eb) gets memory of our own
/// arena instead of the PS4 block: committed host memory (the bottom of our range, up to 1 GB), imported into Vulkan like the block (HostImport), so the
/// engine's CPU readers / writers and the file reads work on it as before and our backend treats it as any buffer memory.
void SetPhantomBufferNext(bool on);
bool TakePhantomBuffer(u64 caller);
/// A file read into address-less buffers: bytes copied into their device buffers (ok) or a read that hit none (bytes 0, !ok)
void CountBufferLoad(u64 bytes, bool ok);
/// The arena (level 5): an aligned block, 0 when full; the block back (false: not the arena's); the arena's range for the host import (false: none)
u64 ArenaAlloc(u64 size, u64 alignment);
bool ArenaFree(u64 address);
bool ArenaRange(u64& base, u64& bytes);
/// Level 6: the engine's texture and buffer allocation sites (JsDevice_CreateBuffer garlic / onion, JsTexture2D_Initialize's surfaces, JsTexture3D_Initialize):
/// whatever of theirs is not address-less takes arena memory
bool ArenaSite(u64 caller);
void CountArenaSite(u32 which);
/// Level 7: every other engine GPU allocation takes arena memory, except callers named in TLG_A18_L7_SKIP=<hex>,<hex>,... (debug: a bisect keeps them in
/// the PS4 heaps). The arena counts as engine memory for the backend's pointer checks (guest_heap.h own_low / own_high).
bool Level7Site(u64 caller);
void CountRedirectedRead(bool async, u64 bytes);

/// Debug stages: 0 loader create calls seen, 1 marked file textures, 2 2D inits under the mark, 3 2D inits that qualify, 4 phantom allocations asked
void CountStage(int stage);
/// Why a marked file texture is not plain 2D: 0 array, 1 cube, 2 samples, 3 UAV bind, 4 external memory, 5 initial data, 6 a 1D / 3D creation,
/// 7 an array or cube taken address-less (level 2), 8 a 3D texture taken address-less (level 3), 9 a render / depth target taken (level 4),
/// 10 an immutable buffer taken (level 5)
void CountReason(int reason);
void CountMemsetSkipped();
void CountPayload(u64 bytes, bool whole);
void CountUpload(bool matched);
/// `what`: the texture and the reason, for the event log
void CountGuestReadRefused(const std::string& what);

/// A18 step 3 census (debug, TLG_A18_CENSUS=1): every engine GPU allocation (0 garlic, 1 onion) by its caller, live bytes kept until the free
void CensusAlloc(u32 which, u64 caller, u64 address, u64 size, u64 type);
void CensusFree(u64 address);
/// A live allocation moved to another census key (buffers by their description: 0xb + usage, CPU access, initial data, bind, misc)
void CensusRetag(u64 address, u64 key);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::A18
