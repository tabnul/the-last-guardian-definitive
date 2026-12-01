// tlg-native: where the guest's heap lies in the host address space. The native render path reads the engine's objects through pointers it must not trust,
// and accepts only pointers into the heap. shadPS4 keeps the game's memory at 8 to 16 GiB (wide: up to 64 GiB); the port's runtime maps it from 64 GiB.
#pragma once
#include "common/types.h"

namespace Core {
struct GuestHeapRange {
    u64 heap_low = 0x200000000ull;  ///< engine objects live in [heap_low, heap_high)
    u64 heap_high = 0x400000000ull;
    u64 wide_low = 0x200000000ull;  ///< any guest data (tables, command buffers, records) lives in [wide_low, wide_high)
    u64 wide_high = 0x1000000000ull;
    u64 own_low = 0;                ///< A18 step 3: our arena (engine GPU memory we own, outside the guest block): engine objects and guest data too
    u64 own_high = 0;
};
inline GuestHeapRange g_guest_heap;
} // namespace Core

inline bool IsHeapPointer(u64 pointer) {
    return (pointer >= Core::g_guest_heap.heap_low && pointer < Core::g_guest_heap.heap_high) ||
           (pointer >= Core::g_guest_heap.own_low && pointer < Core::g_guest_heap.own_high);
}
/// A18 level 7: [address, address + size) lies in our arena (engine GPU memory we own: fetch shaders, rings, heaps). The PS4 memory manager does
/// not know it, so its IsValidMapping says no for these; readers of engine GPU memory ask this too.
inline bool IsOwnArena(u64 address, u64 size) {
    return Core::g_guest_heap.own_low != 0 && address >= Core::g_guest_heap.own_low && address + size <= Core::g_guest_heap.own_high;
}
inline bool IsGuestAddress(u64 address) {
    return (address >= Core::g_guest_heap.wide_low && address < Core::g_guest_heap.wide_high) ||
           (address >= Core::g_guest_heap.own_low && address < Core::g_guest_heap.own_high);
}
