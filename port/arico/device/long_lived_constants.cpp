// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/long_lived_constants.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <immintrin.h>

#include "arico/binding/frame_ring.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/device/frame_blocks.h"
#include "arico/device/hook_calls.h"
#include "arico/diag/native_debug_server.h"
#include "base/guest_memory.h"

namespace Core::NativeDraw {

namespace {

constexpr u64 SmallestPlace = 256;
constexpr u64 ChunkBytes = 64ull << 10; ///< also the largest block that moves: the largest constant buffer a shader can read
constexpr u32 Classes = 9;              ///< places of 256 bytes to 64 KB, each twice the one before
static_assert(SmallestPlace << (Classes - 1) == ChunkBytes);
constexpr u64 RestFrames = 16;         ///< pictures before a place that was given back is written again: the card may still read it
constexpr u64 BytesPerFrame = 128 << 10; ///< what moves in one picture, unless it is urgent

// Where the ring is, counted on over its laps. Written under the allocator's lock.
std::atomic<u64> ring_head{0};
u64 ring_lap = 0, ring_last_offset = 0;

struct Noted {
    u64 buffer, block;
    u64 position; ///< of the block, on the scale of ring_head
    u64 order;    ///< the how manieth note this is
    u32 size;
};
struct Place {
    u64 buffer, address;
    u32 size_class;
};
struct Resting {
    u64 address, since;
    u32 size_class;
};

/// Everything below. Taken before the allocator's lock, never while holding it.
std::mutex mutex;
std::deque<Noted> noted; // oldest block first
u64 notes = 0;
std::unordered_map<u64, u64> deleted; // object -> `notes` at its deletion: older notes mean the deleted object, not a new one at the same address
std::vector<Place> places;
std::unordered_map<u64, u32> place_of; // buffer -> index in `places`
std::array<std::vector<u64>, Classes> free_places;
std::deque<Resting> resting;
u64 area_next = 0, area_end = 0;
u64 frame = 0, head_before = 0;
std::array<u64, 16> frame_bytes{};
size_t check_next = 0;
struct {
    u64 moved, moved_bytes, lost, no_room, outside_ring, too_large, raced, late_frames;
} counts{};

const Binding::FrameRing* Ring() {
    return reinterpret_cast<const Binding::FrameRing*>(OpenFrameBlocks().memory);
}

u64 BlockOf(u64 buffer) {
    return Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[0])) |
           static_cast<u64>(Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[1])) & 0xfffu) << 32;
}

bool IsBuffer(u64 object) {
    return Rd<u32>(object, offsetof(Binding::GraphicsTexture, kind)) == 1;
}

/// Ordinary reads of card memory fetch every few bytes on their own; these fetch a line of 64 at a time.
__attribute__((target("sse4.1"))) void ReadCardMemory(u8* to, u64 from, u64 bytes) {
    if ((from & 15) != 0) [[unlikely]] {
        std::memcpy(to, reinterpret_cast<const void*>(from), bytes);
        return;
    }
    for (u64 at = 0; at < bytes; at += 16) {
        _mm_store_si128(reinterpret_cast<__m128i*>(to + at), _mm_stream_load_si128(reinterpret_cast<__m128i*>(from + at)));
    }
}

/// The address in the buffer's descriptor becomes `to`, unless another thread has updated the buffer since `from` was read.
bool Repoint(u64 buffer, u64 from, u64 to) {
    std::atomic_ref<u64> words{*reinterpret_cast<u64*>(buffer + offsetof(Binding::GraphicsTexture, buffer_descriptor))};
    constexpr u64 AddressBits = (1ull << 44) - 1;
    u64 was = words.load(std::memory_order_relaxed);
    return (was & AddressBits) == from && words.compare_exchange_strong(was, (was & ~AddressBits) | to);
}

void GiveBack(const Place& place) {
    resting.push_back({place.address, frame, place.size_class});
}
void RemovePlace(u32 index) {
    GiveBack(places[index]);
    place_of.erase(places[index].buffer);
    if (index + 1 != places.size()) {
        places[index] = places.back();
        place_of[places[index].buffer] = index;
    }
    places.pop_back();
}

/// 0: the area is full, or there is none.
u64 TakePlace(u32 size_class) {
    std::vector<u64>& free = free_places[size_class];
    if (free.empty() && area_next + ChunkBytes <= area_end) {
        for (u64 at = ChunkBytes; at != 0; at -= SmallestPlace << size_class) {
            free.push_back(area_next + at - (SmallestPlace << size_class));
        }
        area_next += ChunkBytes;
    }
    if (free.empty()) {
        return 0;
    }
    const u64 address = free.back();
    free.pop_back();
    return address;
}

/// The places whose buffer the game has updated since (it reads from the ring again) are given back: a part of them per picture.
void CheckPlaces() {
    for (size_t left = std::min(places.size(), std::max<size_t>(64, places.size() / 16)); left != 0 && !places.empty(); --left) {
        check_next = check_next < places.size() ? check_next : 0;
        if (BlockOf(places[check_next].buffer) != places[check_next].address) {
            RemovePlace(static_cast<u32>(check_next)); // (another one is at this index now)
        } else {
            ++check_next;
        }
    }
    while (!resting.empty() && resting.front().since + RestFrames <= frame) {
        free_places[resting.front().size_class].push_back(resting.front().address);
        resting.pop_front();
    }
}

void Push(u64 buffer, u64 block, u32 size, const Binding::FrameRing& ring) {
    const u64 head = ring_head.load(std::memory_order_acquire);
    const u64 behind = (head % ring.bytes + ring.bytes - (block - ring.start)) % ring.bytes;
    noted.push_back({buffer, block, head - std::min(head, behind), ++notes, size});
}

/// The bytes of a block that is still in use go to memory the ring does not reach. Returns how many.
u64 Move(const Noted& note, const FrameBlocks& blocks, const Binding::FrameRing& ring) {
    alignas(64) static u8 bytes[ChunkBytes]; // (under the mutex)
    const u64 whole = (note.size + 15ull) & ~15ull;
    ReadCardMemory(bytes, note.block, whole);
    const u32 size_class = static_cast<u32>(std::bit_width((std::max(whole, SmallestPlace) - 1) / SmallestPlace));
    const u64 place = TakePlace(size_class);
    // no room: a new block of the ring, which is noted again and moves on when its time comes
    const u64 to = place != 0 ? place : LockedFrameAlloc(blocks.allocate, blocks.memory, whole, 0x10);
    if (to == 0) {
        ++counts.lost;
        return 0;
    }
    std::memcpy(reinterpret_cast<void*>(to), bytes, whole);
    if (!Repoint(note.buffer, note.block, to)) {
        ++counts.raced;
        if (place != 0) {
            free_places[size_class].push_back(place); // (nothing was ever pointed at it)
        }
        return whole;
    }
    NewBufferVersion(blocks, note.buffer);
    if (const auto it = place_of.find(note.buffer); it != place_of.end()) {
        RemovePlace(it->second);
    }
    if (place != 0) {
        place_of[note.buffer] = static_cast<u32>(places.size());
        places.push_back({note.buffer, place, size_class});
    } else {
        ++counts.no_room;
        Push(note.buffer, to, note.size, ring);
    }
    ++counts.moved;
    counts.moved_bytes += whole;
    return whole;
}

} // namespace

void KeepLongLivedConstants(u64 base, u64 bytes) {
    const std::scoped_lock lock{mutex};
    area_next = base;
    area_end = base + bytes;
}

void NoteFrameBlock(u64 allocator, u64 address) {
    const auto* ring = Ring();
    if (ring == nullptr || reinterpret_cast<u64>(ring) != allocator || address < ring->start || address - ring->start >= ring->bytes) {
        return;
    }
    const u64 offset = address - ring->start;
    ring_lap += offset < ring_last_offset ? 1 : 0;
    ring_last_offset = offset;
    ring_head.store(ring_lap * ring->bytes + offset, std::memory_order_release);
}

void NoteLongLived(u64 buffer, u64 block, u32 size) {
    const auto* ring = Ring();
    if (ring == nullptr || ring->bytes == 0 || size == 0) {
        return;
    }
    const std::scoped_lock lock{mutex};
    if (block < ring->start || block - ring->start >= ring->bytes) {
        ++counts.outside_ring;
    } else if (size > ChunkBytes) {
        ++counts.too_large;
    } else if (!noted.empty() && noted.back().buffer == buffer) {
        noted.pop_back(); // updated twice in a row: only the last block counts
        Push(buffer, block, size, *ring);
    } else {
        Push(buffer, block, size, *ring);
    }
}

void NoteUpdatedConstants(u64 buffer) {
    NoteLongLived(buffer, BlockOf(buffer), Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, width)));
}

void ForgetLongLived(u64 object) {
    if (!IsHeapPointer(object) || !IsBuffer(object)) {
        return;
    }
    const std::scoped_lock lock{mutex};
    deleted[object] = notes;
    if (const auto it = place_of.find(object); it != place_of.end()) {
        RemovePlace(it->second);
    }
}

void RenewLongLived() {
    const FrameBlocks blocks = OpenFrameBlocks();
    if (blocks.memory == 0) {
        return;
    }
    const auto& ring = *reinterpret_cast<const Binding::FrameRing*>(blocks.memory);
    if (ring.bytes == 0) {
        return;
    }
    const std::scoped_lock lock{mutex};
    const u64 head = ring_head.load(std::memory_order_acquire);
    frame_bytes[frame++ % frame_bytes.size()] = head - head_before;
    head_before = head;
    const u64 largest = *std::max_element(frame_bytes.begin(), frame_bytes.end());
    CheckPlaces();

    // A block moves while there is room for four more of the largest recent pictures before the ring reaches it: the card may be that far behind with the old one.
    const u64 whole = ring.bytes, room = std::min(4 * largest, whole);
    const u64 limit = std::clamp(whole - room, whole / 16, whole / 8 * 3), urgent = whole / 8 * 5;
    u64 moved = 0;
    while (!noted.empty()) {
        const Noted note = noted.front();
        const u64 age = head - std::min(head, note.position);
        if (age < limit) {
            break;
        }
        if (moved >= BytesPerFrame && age < urgent) {
            ++counts.late_frames;
            break;
        }
        noted.pop_front();
        if (!noted.empty()) {
            _mm_prefetch(reinterpret_cast<const char*>(noted[std::min<size_t>(8, noted.size() - 1)].buffer + offsetof(Binding::GraphicsTexture, buffer_descriptor)), _MM_HINT_T0);
        }
        if (const auto it = deleted.find(note.buffer); it != deleted.end() && note.order <= it->second) {
            continue;
        }
        if (!IsHeapPointer(note.buffer) || BlockOf(note.buffer) != note.block || !IsBuffer(note.buffer)) {
            continue; // updated since (the normal case)
        }
        if (note.block < ring.start || note.block - ring.start >= whole) {
            continue; // the ring itself has moved: nothing overwrites its old memory
        }
        if (age + note.size >= whole) {
            ++counts.lost; // overwritten already
            continue;
        }
        moved += Move(note, blocks, ring);
    }
    if (frame % 64 == 0) {
        const u64 oldest = noted.empty() ? notes + 1 : noted.front().order;
        std::erase_if(deleted, [&](const auto& entry) { return entry.second < oldest; });
        Core::DebugServer::Publish("long_lived_constants",
                                   {{"frames", frame}, {"notes", notes}, {"waiting", noted.size()}, {"moved", counts.moved}, {"moved_bytes", counts.moved_bytes},
                                    {"places", places.size()}, {"lost", counts.lost}, {"no_room", counts.no_room}, {"outside_ring", counts.outside_ring},
                                    {"too_large", counts.too_large}, {"raced", counts.raced}, {"late_frames", counts.late_frames}, {"ring_bytes", whole},
                                    {"largest_frame_bytes", largest}, {"move_after_bytes", limit}});
    }
}

} // namespace Core::NativeDraw
