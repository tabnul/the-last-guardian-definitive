// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_landings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <vector>

#include <nlohmann/json.hpp>
#include <vk_mem_alloc.h>

#include "base/log.h"
#include "arico/tracker/landings.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"

namespace Core::Device::Landings {

namespace {

namespace Stream = Core::Vkb::Stream;
using Tracker::LandingList;
using Landing = LandingList::Landing;

constexpr u64 SmallestRoom = 4096;
constexpr u64 MostIdle = 64ull << 20;
/// Work that found a delivered landing may still be on its way to the card for this many frames (as in vk_retire)
constexpr u64 FramesInUse = 3;
constexpr u64 FramesToRecord = 60;

LandingList list;

struct Buffer {
    u64 buffer{}, memory{};
    u8* host{};
    u64 room{};
    u64 free_at{}; ///< the frame from which on it may be used again
};
std::mutex mutex;
std::vector<Buffer> idle;
u64 idle_bytes{0}, frame{0};

std::atomic<u64> made{0}, made_bytes{0}, buffers_made{0}, failed{0}, delivered{0}, delivered_bytes{0}, reads{0}, only_a_part{0}, too_late{0}, on_top{0}, abandoned{0}, parcel_waits{0};
void Count(std::atomic<u64>& counter, u64 n = 1) {
    counter.fetch_add(n, std::memory_order_relaxed);
}

VmaAllocator Allocator() {
    return Vkb::Device::Instance().GetAllocator();
}
VkBuffer Handle(u64 buffer) {
    return reinterpret_cast<VkBuffer>(buffer);
}
VmaAllocation Memory(u64 memory) {
    return reinterpret_cast<VmaAllocation>(memory);
}

bool Take(u64 bytes, Buffer& out) {
    {
        const std::scoped_lock lock{mutex};
        auto best = idle.end();
        for (auto it = idle.begin(); it != idle.end(); ++it) {
            if (it->free_at <= frame && it->room >= bytes && it->room <= 4 * std::max(bytes, SmallestRoom) && (best == idle.end() || it->room < best->room)) {
                best = it;
            }
        }
        if (best != idle.end()) {
            out = *best;
            idle_bytes -= best->room;
            idle.erase(best);
            return true;
        }
    }
    const u64 room = std::max((bytes + SmallestRoom - 1) / SmallestRoom * SmallestRoom, SmallestRoom);
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                .size = room,
                                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                         VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                .sharingMode = Vkb::Device::Instance().BufferSharing(), .queueFamilyIndexCount = Vkb::Device::Instance().BufferFamilyCount(), .pQueueFamilyIndices = Vkb::Device::Instance().BufferFamilies()};
    const VmaAllocationCreateInfo want{.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST};
    VkBuffer buffer{};
    VmaAllocation memory{};
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(Allocator(), &ci, &want, &buffer, &memory, &info) != VK_SUCCESS) {
        return false;
    }
    Count(buffers_made);
    out = {reinterpret_cast<u64>(buffer), reinterpret_cast<u64>(memory), static_cast<u8*>(info.pMappedData), room, 0};
    return true;
}

void GiveBack(const std::vector<Landing>& done) {
    const std::scoped_lock lock{mutex};
    for (const Landing& l : done) {
        idle.push_back({l.buffer, l.memory, l.host, l.room, frame + FramesInUse});
        idle_bytes += l.room;
    }
}

} // namespace

bool Make(const MemoryRange& range, const Storage::Memory& game, bool partly, Storage::Memory& out) {
    static std::once_flag once;
    std::call_once(once, [] { Stream::OnFinished(Deliver); });
    // the landing keeps the address modulo 256, so whatever alignment the game's address had still holds
    const u64 rest = game.offset, whole = rest + range.bytes;
    Buffer buffer;
    if (!Take(partly ? LandingList::BeforeAt(whole) + whole : whole, buffer)) {
        if (failed.fetch_add(1, std::memory_order_relaxed) < 16) {
            LOG_ERROR(Render_Vulkan, "no memory for {} bytes the card makes for the game: the work is left out", range.bytes);
        }
        return false;
    }
    const u64 id = list.Add({.address = range.address, .bytes = range.bytes, .game = game.game, .buffer = buffer.buffer, .memory = buffer.memory, .host = buffer.host, .rest = rest,
                             .room = buffer.room, .partial = partly});
    Count(made);
    Count(made_bytes, range.bytes);
    out = {.buffer = vk::Buffer{Handle(buffer.buffer)}, .offset = rest, .own = true, .passing = true, .landing = id};
    return true;
}

void Begin(vk::CommandBuffer cmd, const Storage::Memory& to) {
    if (to.landing == 0) {
        return;
    }
    Landing landing, older;
    if (!list.Get(to.landing, landing)) {
        return;
    }
    if (landing.partial) {
        const u64 before = LandingList::BeforeAt(landing.rest + landing.bytes) + landing.rest;
        const auto found = list.Find(landing.address, landing.bytes, true, older);
        if (found == LandingList::Found::Whole) { // the game's memory does not have the contents from before yet
            Count(on_top);
            const vk::Buffer from{Handle(older.buffer)};
            const u64 at = older.rest + (landing.address - older.address);
            Stream::Hazard(cmd, {Stream::BufferUse(from, at, landing.bytes, false), Stream::BufferUse(to.buffer, 0, before + landing.bytes, true)});
            const std::array<vk::BufferCopy, 2> both{{{at, landing.rest, landing.bytes}, {at, before, landing.bytes}}};
            cmd.copyBuffer(from, to.buffer, both);
        } else {
            if (found == LandingList::Found::Part) {
                Count(only_a_part);
            }
            // nothing in this submission used our memory yet: the contents go there in front of it
            (void)Stream::CopyAhead(landing.game, to.buffer, landing.rest, landing.bytes);
            (void)Stream::CopyAhead(landing.game, to.buffer, before, landing.bytes);
        }
    }
    list.Recorded(to.landing, Stream::NoteLanding({.id = to.landing, .buffer = to.buffer, .host = landing.host}));
}

bool Any() {
    return list.Size() != 0;
}

bool Find(const MemoryRange& range, bool recording, Storage::Memory& out) {
    Landing landing;
    switch (list.Find(range.address, range.bytes, recording, landing)) {
    case LandingList::Found::None: return false;
    case LandingList::Found::Whole:
        out = {.buffer = vk::Buffer{Handle(landing.buffer)}, .offset = landing.rest + (range.address - landing.address), .own = true, .passing = true};
        Count(reads);
        return true;
    case LandingList::Found::Part:
        if (only_a_part.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Render_Vulkan, "{} bytes are read of which the card is still making a part: the contents from before are used", range.bytes);
        }
        return false;
    case LandingList::Found::Waiting: Count(too_late); return false;
    }
    return false;
}

void Deliver(u64 value) {
    if (!Any()) {
        return;
    }
    std::vector<Landing> done;
    list.Deliver(value, done, [](const Landing& l) { vmaInvalidateAllocation(Allocator(), Memory(l.memory), 0, VK_WHOLE_SIZE); });
    for (const Landing& l : done) {
        Count(delivered);
        Count(delivered_bytes, l.bytes);
    }
    GiveBack(done);
}

void MakeVisible(u64 id) {
    Landing landing;
    if (list.Get(id, landing)) {
        vmaInvalidateAllocation(Allocator(), Memory(landing.memory), 0, VK_WHOLE_SIZE);
    }
}

void DeliverParcel(std::span<const LandingList::Piece> pieces) {
    if (pieces.empty()) {
        return;
    }
    for (u32 round = 0; round < 4; ++round) {
        std::vector<Landing> done;
        const u64 wait_for = list.DeliverParcel(pieces, Stream::CompletedValue(), round < 3 ? Stream::LastValue() : 0, done,
                                                [](const Landing& l) { vmaInvalidateAllocation(Allocator(), Memory(l.memory), 0, VK_WHOLE_SIZE); });
        for (const Landing& l : done) {
            Count(delivered);
            Count(delivered_bytes, l.bytes);
        }
        GiveBack(done);
        if (wait_for == 0) {
            return;
        }
        Count(parcel_waits);
        Stream::Wait(wait_for); // older work of the same memory: it is in front of the parcel on the card, so this is short
    }
}

void GoWith(u64 id, u64 value) {
    list.Recorded(id, value);
}

void Tick() {
    Deliver(Stream::CompletedValue());
    std::vector<Landing> dropped;
    list.DropAbandoned(FramesToRecord, dropped);
    if (!dropped.empty() && abandoned.fetch_add(dropped.size(), std::memory_order_relaxed) < 16) {
        LOG_WARNING(Render_Vulkan, "{} results for the game's memory were never made: their work was left out", dropped.size());
    }
    GiveBack(dropped);
    const std::scoped_lock lock{mutex};
    ++frame;
    for (auto it = idle.begin(); it != idle.end() && idle_bytes > MostIdle;) {
        if (it->free_at > frame) {
            ++it;
            continue;
        }
        vmaDestroyBuffer(Allocator(), Handle(it->buffer), Memory(it->memory));
        idle_bytes -= it->room;
        it = idle.erase(it);
    }
}

nlohmann::json Report() {
    nlohmann::json report{{"made", made.load()}, {"made_mb", made_bytes.load() >> 20}, {"buffers_made", buffers_made.load()}, {"no_memory", failed.load()},
                          {"delivered", delivered.load()}, {"delivered_mb", delivered_bytes.load() >> 20}, {"waiting", list.Size()}, {"read_before_delivery", reads.load()},
                          {"read_a_part_only", only_a_part.load()}, {"read_before_recorded", too_late.load()}, {"on_top_of_another", on_top.load()}, {"never_made", abandoned.load()}, {"parcel_waited_for_older", parcel_waits.load()}};
    const std::scoped_lock lock{mutex};
    report["idle_mb"] = idle_bytes >> 20;
    return report;
}

} // namespace Core::Device::Landings
