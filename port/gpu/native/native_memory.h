// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17a (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the engine's GPU memory heap ("Gomalloc", the
// chunk allocator over the PS4 GPU memory block) done by our code. TLG_LEGACY_ENGINE_MEMORY=1 gives it back to the engine.
//
// The heap's layout, kept because the engine's other code (set-up, stats, our heap sample) reads it: + 4 name; + 0x50 total size, + 0x58 long-life
// size, + 0x60 size from which an allocation goes bottom-up, + 0x68 the long-life range start; + 0x70 / + 0x78 head and tail of the free list (address
// order, + 0x10 next / + 0x18 previous, sentinels at both ends), + 0x80 the long-life free list; + 0x90 the record pool (0x28 bytes: address, size,
// next, previous, kind + 0x20; a record with address 0 is unused), + 0x98 its count, + 0x9c its search cursor; + 0xa0 the heap mutex; + 0xf0 the
// allocated records, 0x200 address buckets ((address >> 6) & 0x1ff), linked by + 0x10.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeMemory {

/// A17a, allocate (ghidra 0x0248fb10: heap, size, alignment, kind): size rounded up to 64 (0 = 64), alignment at least 64; kind 2 (long-life) takes the
/// long-life list first, then the main list; other kinds take the main list bottom-up when the size reaches + 0x60 (and the thread has no top-down
/// flag, TCB - 8 bit 0), else top-down from its tail, then the long-life list. The record goes into its address bucket. 0 when nothing fits.
u64 PS4_SYSV_ABI Alloc(u64 heap, u64 size, u64 alignment, u64 kind, u64, u64);

/// A17a, free (ghidra 0x0248fd20: heap, address): the record taken from its bucket and put back in address order into the free list of its range,
/// merged with free neighbours.
u64 PS4_SYSV_ABI Free(u64 heap, u64 address, u64, u64, u64, u64);

/// A17a, free space (ghidra 0x0246d6e0: heap, out[3]): free bytes in both lists, of them in the long-life list, free chunk count.
u64 PS4_SYSV_ABI FreeSpace(u64 heap, u64 out, u64, u64, u64, u64);

/// The three are reached through the backend's existing hooks on those addresses (native_device.cpp: GomallocAlloc / GomallocFree / GomallocStats,
/// the free hold and the pool figures), which used to call the engine's original: `Entry(hook name)` gives ours (guest calling convention, 6 arguments,
/// plain result) unless TLG_LEGACY_ENGINE_MEMORY=1, then the engine's original entry.
bool Owned();
u64 Entry(const char* hook);

/// A17a, the engine's malloc-backed allocator class (vtable 0x026ea090; allocator table 0x069ac2c0 entries of that kind): allocate (+ 0x20, 0x01d723f0),
/// reallocate (+ 0x28, 0x01d72470), free (+ 0x30, mid hook after its null test 0x01d72555), owns (+ 0x38, 0x01d72570), re-home (+ 0x18, 0x01d72390),
/// destroy (+ 0, 0x01d72330) and delete (+ 8, 0x01d72350). The other kind (vtable 0x026ea040) is Doug Lea's dlmalloc (an mspace in a block of its
/// own): third-party code like Havok, entry / exit only; it stays.
/// A18 step 5: the bytes the garlic heap lost when the PS4 GPU block was removed (its size asked minus 256 MB; 0 when it keeps its full size).
/// The garlic heap's free-space answer (FreeSpace) adds them back, so the loader and the mip budget see the room they saw with the full heap.
u64 GarlicRemovedBytes();
u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativeMemory
