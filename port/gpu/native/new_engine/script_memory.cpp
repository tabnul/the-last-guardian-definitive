// SPDX-License-Identifier: GPL-2.0-or-later
// The scripts make and drop objects all the time (a vector handed over, a small table). Each one goes through 0x01d5c630 to a general heap (0x01d67ef0): a lock, then the free pieces of that size,
// whose neighbours in the list have to be written to as well: memory nobody has touched for long. In spears that was about 50 us of a picture in the heap itself, without its lock.
//
// Here a dropped piece stays on a list of its size and the next object of that size gets it: the piece dropped last, so the one most likely still in the cache.
//   - The pieces are the heap's own, with its header (16 bytes before the object: 10, whose heap (u16), size, size + 16), so any of them can go back to it at any time.
//   - The sizes are the heap's: it hands out multiples of 32 bytes with 24 of them for itself. No object takes more room than before.
//   - The scripts have one state and one lock, and nobody else uses this function: no lock here.
// Not the same as the game's in one thing: objects lie at other addresses. The order in which `pairs` walks a table hangs on the addresses of its keys, but it does with the game's heap too, where
// an address hangs on everything that was made and dropped before, by threads whose order changes from start to start.

#include "native/new_engine/script_memory.h"

#include <array>
#include <atomic>
#include <string_view>

#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_hooks.h"

namespace Core::NewEngine::ScriptMemory {
namespace {
using namespace Core::NativeGuest;

using AllocateFn = u64(PS4_SYSV_ABI*)(u64 heap, u64 object, u64 old_size, u64 size);
constexpr u32 Sizes = 34;             ///< up to 1064 bytes for the object
constexpr u32 KeptBytes = 256 * 1024; ///< of one size at most

struct List {
    u64 first = 0; ///< a dropped object: its first eight bytes lead to the next
    u32 number = 0;
};
std::array<List, Sizes> lists{};
u64 heap_of_lists = 0;
bool any = false;
std::atomic<bool> on{false};
u64 c_again = 0, c_new = 0, c_kept = 0, c_back = 0, c_two = 0;
std::atomic<u32> inside{0}; ///< (no lock, only a look: were two threads in here at once? Then what is said about the scripts' lock above is wrong)

u32 SizeOf(u64 bytes) { ///< the heap's piece for an object, in units of 32 bytes
    return static_cast<u32>((bytes + 0x37) >> 5);
}
void GiveBack(AllocateFn game) {
    any = false;
    for (List& list : lists) {
        while (list.first != 0) {
            const u64 next = R<u64>(list.first);
            game(heap_of_lists, list.first, 0, 0);
            list.first = next;
        }
        list.number = 0;
    }
}
struct Inside {
    Inside() {
        if (inside.load(std::memory_order_relaxed) != 0) {
            ++c_two;
        }
        inside.store(1, std::memory_order_relaxed);
    }
    ~Inside() {
        inside.store(0, std::memory_order_relaxed);
    }
};
/// 0x01d5c630 (heap, object, old size, size): size 0 drops it, else a new one, the old one's bytes copied
u64 PS4_SYSV_ABI Allocate(u64 heap, u64 object, u64 old_size, u64 size) {
    static const auto game = reinterpret_cast<AllocateFn>(GuestHooks::OriginalEntry("HksAllocate"));
    if (!on.load(std::memory_order_relaxed)) {
        if (any) { // (switched off a moment ago)
            GiveBack(game);
        }
        return game(heap, object, old_size, size);
    }
    if (heap_of_lists == 0) {
        heap_of_lists = heap;
    }
    if (heap != heap_of_lists) {
        return game(heap, object, old_size, size);
    }
    const Inside here;
    const u32 low = static_cast<u32>(size); // (the game looks at the lower half)
    if (object == 0 && low != 0 && size == low && SizeOf(low) < Sizes) {
        List& list = lists[SizeOf(low)];
        if (const u64 piece = list.first; piece != 0) {
            list.first = R<u64>(piece), --list.number;
            W<u32>(piece - 0xc, low), W<u32>(piece - 8, low + 0x10);
            ++c_again;
            return piece;
        }
        ++c_new;
    } else if (object != 0 && size == 0) {
        const u32 piece = SizeOf(R<u32>(object - 0xc));
        if (R<u32>(object - 8) == R<u32>(object - 0xc) + 0x10 && piece < Sizes && lists[piece].number < KeptBytes / 32 / piece) {
            List& list = lists[piece];
            W<u64>(object, list.first);
            list.first = object, ++list.number;
            any = true;
            ++c_kept;
            return 0;
        }
        ++c_back;
    }
    const u64 made = game(heap, object, old_size, size);
    if (made == 0 && object == 0 && low != 0 && any) { // the heap is full: with what waits here it may do
        GiveBack(game);
        return game(heap, object, old_size, size);
    }
    return made;
}
} // namespace

void Switch(bool wanted) {
    on.store(wanted, std::memory_order_relaxed);
}
u64 FindHandler(const char* name) {
    return std::string_view{name} == "new_engine_script_memory" ? reinterpret_cast<u64>(&Allocate) : 0;
}
nlohmann::json Report() {
    u64 number = 0, bytes = 0;
    for (u32 i = 0; i < Sizes; ++i) {
        number += lists[i].number, bytes += 32ull * i * lists[i].number;
    }
    return {{"on", on.load()}, {"used_again", c_again}, {"from_the_heap", c_new}, {"kept", c_kept}, {"back_to_the_heap", c_back}, {"two_at_once", c_two}, {"waiting", number}, {"waiting_bytes", bytes}};
}

} // namespace Core::NewEngine::ScriptMemory
