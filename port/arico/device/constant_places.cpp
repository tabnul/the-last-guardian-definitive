// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/constant_places.h"

#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <vector>

#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/device/frame_blocks.h"
#include "arico/device/native_frame_gate.h"
#include "arico/device/place_pool.h"
#include "arico/diag/native_debug_server.h"
#include "arico/diag/ring_age.h"
#include "arico/diag/switch_reader.h"

namespace Core::NativeDraw {

namespace {

constexpr u64 AreaBytes = 16ull << 20;
constexpr u32 SweepSteps = 256; ///< looked at in a picture, once a quarter of the area or less is left

PlacePool* pool{}; // made once, never given back: any thread may have a desk at it
std::atomic<u64> area{0};
std::mutex picture_mutex; ///< NextPictureOfPlaces
s64 last_frame{-1};

/// A thread's desk and what it counted
struct Clerk {
    PlacePool::Desk desk{*pool};
    std::atomic<u64> updates{0}, no_room{0};
};
std::mutex clerks_mutex; ///< everything below
std::vector<const Clerk*> clerks;
u64 updates_before{0}, no_room_before{0}; ///< of threads that have ended
std::atomic<u64> deleted{0};

struct Employment {
    Clerk clerk;
    Employment() {
        const std::scoped_lock lock{clerks_mutex};
        clerks.push_back(&clerk);
    }
    ~Employment() {
        const std::scoped_lock lock{clerks_mutex};
        std::erase(clerks, &clerk);
        updates_before += clerk.updates.load(std::memory_order_relaxed), no_room_before += clerk.no_room.load(std::memory_order_relaxed);
    }
};
thread_local Clerk* mine = nullptr; // (the thread's Employment, without its guard at every use)
Clerk& Mine() {
    if (mine == nullptr) [[unlikely]] {
        thread_local Employment employment;
        mine = &employment.clerk;
    }
    return *mine;
}
void CountOne(std::atomic<u64>& counter) { counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); } // (only its thread writes it)

u64 BlockOf(u64 buffer) {
    return Binding::BufferAddress(Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[0])), Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor[1])));
}

void Publish() {
    u64 updates = 0, no_room = 0, threads = 0;
    {
        const std::scoped_lock lock{clerks_mutex};
        updates = updates_before, no_room = no_room_before, threads = clerks.size();
        for (const Clerk* clerk : clerks) {
            updates += clerk->updates.load(std::memory_order_relaxed), no_room += clerk->no_room.load(std::memory_order_relaxed);
        }
    }
    DebugServer::Publish("constant_places", {{"pictures", pool->Pictures()}, {"updates", updates}, {"no_room", no_room}, {"threads", threads}, {"deleted", deleted.load(std::memory_order_relaxed)},
                                             {"found_again", pool->FoundAgain()}, {"area_bytes", AreaBytes}, {"area_used_bytes", (pool->Chunks() - pool->ChunksLeft()) * PlacePool::ChunkBytes}});
}

} // namespace

u64 ConstantPlacesBytes() {
    static const u64 bytes = Diag::On("TLG_CONSTANT_PLACES", true) ? AreaBytes : 0;
    return bytes;
}

void KeepConstantPlaces(u64 base) {
    if (ConstantPlacesBytes() != 0 && pool == nullptr) {
        pool = new PlacePool{AreaBytes};
        area.store(base, std::memory_order_release);
    }
}

void NextPictureOfPlaces() {
    const u64 base = area.load(std::memory_order_acquire);
    if (base == 0) {
        return;
    }
    const std::scoped_lock lock{picture_mutex};
    const s64 frame = Rd<s64>(Binding::GameVariable<u64>(Binding::At::GraphicsLibraryDevice), offsetof(Binding::GraphicsDevice, frame));
    if (frame == last_frame) {
        return; // (the recording starts more than once in a picture)
    }
    last_frame = frame;
    pool->NewPicture(FrameGate::Unfinished() + 1); // (one more: work of a picture on the card's other queues may end after the picture)
    if (pool->ChunksLeft() * 4 <= pool->Chunks()) {
        (void)Guarded([&]() -> u64 {
            pool->Sweep(SweepSteps, [&](u64 buffer, u64 offset) { return IsHeapPointer(buffer) && BlockOf(buffer) == base + offset; });
            return 0;
        });
    }
    if (pool->Pictures() % 64 == 0) {
        Publish();
    }
}

u64 NewConstantPlace(u64 buffer, u32 size) {
    const u64 base = area.load(std::memory_order_acquire);
    if (base == 0) {
        return 0;
    }
    Clerk& clerk = Mine();
    const u64 offset = clerk.desk.Take(size, buffer);
    if (offset == PlacePool::None) {
        CountOne(clerk.no_room);
        return 0;
    }
    if (const u64 before = BlockOf(buffer) - base; before < AreaBytes) {
        (void)clerk.desk.GiveBack(before, buffer);
    }
    if (RingAge::on.load(std::memory_order_relaxed)) [[unlikely]] {
        RingAge::PlaceGivenOut(base + offset, size);
    }
    CountOne(clerk.updates);
    return base + offset;
}

bool UpdateInPlace(u64 buffer, u64 data, u32 stamp) {
    const u32 size = Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, width));
    const u64 place = NewConstantPlace(buffer, size);
    if (place == 0) {
        return false;
    }
    // the new version's number is taken before the copy: a locked instruction waits for every earlier store to card memory
    const u64 device = Binding::GameVariable<u64>(Binding::At::GraphicsLibraryDevice);
    const s64 version = reinterpret_cast<std::atomic<s64>*>(device + offsetof(Binding::GraphicsDevice, constant_buffer_version))->fetch_add(1);
    std::memcpy(reinterpret_cast<void*>(place), reinterpret_cast<const void*>(data), size);
    Wr<u32>(buffer, offsetof(Binding::GraphicsTexture, frame_stamp), stamp);
    DescribeConstantBuffer(buffer, place, size);
    Wr<s64>(buffer, offsetof(Binding::GraphicsTexture, version), version);
    return true;
}

void ForgetConstantPlace(u64 object) {
    const u64 base = area.load(std::memory_order_acquire);
    if (base == 0 || !IsHeapPointer(object) || Rd<u32>(object, offsetof(Binding::GraphicsTexture, kind)) != 1) {
        return;
    }
    if (const u64 offset = BlockOf(object) - base; offset < AreaBytes && pool->GiveBack(offset, object)) {
        deleted.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace Core::NativeDraw
