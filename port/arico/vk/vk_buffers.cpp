// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_buffers.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>

#include <nlohmann/json.hpp>

#include "base/log.h"
#include "arico/device/native_a18_phantom.h"
#include "arico/diag/frame_costs.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/tracker/buffer_table.h"
#include "arico/tracker/copy_rules.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_landings.h"
#include "arico/vk/vk_retire.h"

namespace Core::Device::Buffers {

namespace {

namespace Stream = Core::Vkb::Stream;
using Stream::Work;

struct Card {
    VkBuffer buffer{};
    VmaAllocation memory{};
    bool operator==(const Card&) const = default;
};
using Table = Tracker::BufferTable<Card>;

std::mutex mutex;
Table table;
std::atomic<u64> epoch{1};

/// What the card wrote since the last tick
std::mutex written_mutex;
std::vector<MemoryRange> written;

std::atomic<u64> own_made{0}, own_replaced{0}, own_bytes{0}, in_game_memory{0}, no_memory{0}, failed{0}, outside_pool{0}, copies_made{0}, copy_bytes{0}, copies_dropped{0},
    first_contents_missing{0}, straddled{0}, not_found{0}, past_end{0}, given_back{0}, kept_for_card{0};
void Count(std::atomic<u64>& counter, u64 n = 1) {
    counter.fetch_add(n, std::memory_order_relaxed);
}

void Changed() {
    epoch.fetch_add(1, std::memory_order_acq_rel);
}

constexpr VkBufferUsageFlags AnyUse = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;

/// The buffers have memory blocks of their own: between the textures they left holes no texture fitted in, and the card's memory filled up
VmaPool Pool(const VkBufferCreateInfo& ci) {
    static const VmaPool pool = [&]() -> VmaPool {
        VmaAllocator const vma = Vkb::Device::Instance().GetAllocator();
        const VmaAllocationCreateInfo want{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VmaPoolCreateInfo info{};
        VmaPool made{};
        if (vmaFindMemoryTypeIndexForBufferInfo(vma, &ci, &want, &info.memoryTypeIndex) != VK_SUCCESS || vmaCreatePool(vma, &info, &made) != VK_SUCCESS) {
            LOG_ERROR(Render_Vulkan, "draw path: no memory pool for the buffers: they share the textures' blocks");
            return nullptr;
        }
        return made;
    }();
    return pool;
}

Card Make(u64 bytes) {
    const auto& card_now = Vkb::Device::Instance();
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = AnyUse, .sharingMode = card_now.BufferSharing(), .queueFamilyIndexCount = card_now.BufferFamilyCount(), .pQueueFamilyIndices = card_now.BufferFamilies()};
    VmaAllocator const vma = card_now.GetAllocator();
    VmaAllocationCreateInfo want{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .pool = Pool(ci)};
    Card card;
    const FrameCosts::Timer timer{FrameCosts::Kind::CardMemory};
    VkResult result = vmaCreateBuffer(vma, &ci, &want, &card.buffer, &card.memory, nullptr);
    if (result != VK_SUCCESS && want.pool != nullptr) {
        if (outside_pool.fetch_add(1, std::memory_order_relaxed) == 0) {
            LOG_WARNING(Render_Vulkan, "draw path: a buffer of {} bytes does not fit in the buffers' memory pool (result {}): it goes with the textures", bytes, static_cast<int>(result));
        }
        want.pool = nullptr;
        result = vmaCreateBuffer(vma, &ci, &want, &card.buffer, &card.memory, nullptr);
    }
    if (result != VK_SUCCESS) {
        Count(failed);
        return {};
    }
    return card;
}

void Drop(const std::optional<Card>& card) {
    if (card) {
        Retire::Later(vk::Buffer{card->buffer}, card->memory);
    }
}

/// Gives a new buffer of the card the game's bytes, or zeros where there are none
void RecordFill(vk::CommandBuffer cmd, Storage::Memory from, vk::Buffer to, u64 bytes) {
    if (ForReading(from, bytes)) {
        Stream::Hazard(cmd, {Stream::BufferUse(from.buffer, from.offset, bytes, false), Stream::BufferUse(to, 0, bytes, true)});
        cmd.copyBuffer(from.buffer, to, vk::BufferCopy{from.offset, 0, bytes});
    } else {
        Stream::Hazard(cmd, {Stream::BufferUse(to, 0, bytes, true)});
        cmd.fillBuffer(to, 0, VK_WHOLE_SIZE, 0);
    }
}
/// What RecordFill reads and writes (a copy of the game's memory is taken by the processor: no buffer of the card)
std::vector<Stream::Use> FillUses(const Storage::Memory& from, vk::Buffer to, u64 bytes) {
    std::vector<Stream::Use> uses{Stream::BufferUse(to, 0, bytes, true)};
    if (from.game == nullptr && from.buffer) {
        uses.push_back(Stream::BufferUse(from.buffer, from.offset, bytes, false));
    }
    return uses;
}
Storage::Memory FirstContents(const MemoryRange& memory, bool recording) {
    const Storage::Memory from = GameContents(memory, recording);
    if (!from.Found() && first_contents_missing.fetch_add(1, std::memory_order_relaxed) < 64) {
        LOG_WARNING(Render_Vulkan, "draw path: a buffer has no first contents in the game's memory ({} bytes): it starts as zeros", memory.bytes);
    }
    return from;
}

/// Fills the copy a first use made, in front of that use
void FillCopy(const Table::Part& copy, bool recording) {
    const vk::Buffer to{copy.card.buffer};
    const Storage::Memory from = FirstContents({copy.begin, copy.bytes}, recording);
    Count(copies_made);
    Count(copy_bytes, copy.bytes);
    Stream::NoteBytes(Work::Upload, copy.bytes);
    if (recording) { // goes with the job being prepared, or is recorded at once
        Stream::CopyInStream({.game = from.game, .source = from.buffer, .source_offset = from.offset, .destination = to, .bytes = copy.bytes});
        return;
    }
    const auto ran = [begin = copy.begin, card = copy.card] {
        const std::scoped_lock lock{mutex};
        if (table.Filled(begin, card)) {
            Changed();
        }
    };
    Stream::DeferPrepared(Work::Upload, FillUses(from, to, copy.bytes), ran, [ran, from, to, bytes = copy.bytes](vk::CommandBuffer cmd) {
        ran(); // with one recording thread there is no preparation
        RecordFill(cmd, from, to, bytes);
    });
    if (Stream::PlaceNow() == 0) {
        const u64 place = Stream::NextPlace();
        const std::scoped_lock lock{mutex};
        table.FillPlaced(copy.begin, copy.card, place);
    }
}

Part ToPart(const Table::Part& part) {
    return {vk::Buffer{part.card.buffer}, part.offset, {part.begin, part.bytes}};
}
std::vector<Part> ToParts(const std::vector<Table::Part>& parts) {
    std::vector<Part> out;
    out.reserve(parts.size());
    for (const Table::Part& part : parts) {
        out.push_back(ToPart(part));
    }
    return out;
}

} // namespace

u64 Epoch() noexcept {
    return epoch.load(std::memory_order_acquire);
}

bool Create(const BufferDescription& buffer) {
    if (!CardMemory::Open()) {
        return false;
    }
    const auto [address, bytes] = buffer.memory;
    if (address == 0 || bytes == 0) {
        Count(no_memory);
        return false;
    }
    constexpr u32 ProcessorReads = 0x20000, ProcessorWrites = 0x10000; // the processor's access as the game asked for it
    const bool card_writes = (buffer.bind & BindUnorderedAccess) != 0;
    const bool refilled = buffer.usage == Usage::Dynamic && (buffer.cpu_access & ProcessorReads) == 0;
    if (!card_writes && !refilled && !A18::IsPhantom(address)) {
        if (!CardMemory::GameMemory(address, bytes).Found()) {
            Count(no_memory);
            return false;
        }
        Count(in_game_memory);
        const bool changes = buffer.usage == Usage::Staging || buffer.usage == Usage::Dynamic || (buffer.cpu_access & ProcessorWrites) != 0;
        const std::scoped_lock lock{mutex};
        if (const std::optional<Card> old = table.PutShared(address, bytes, buffer.id.value, !changes)) {
            Drop(old);
        }
        Changed();
        return true;
    }
    const Card card = Make(bytes);
    if (card == Card{}) {
        return false;
    }
    {
        const std::scoped_lock lock{mutex};
        if (const std::optional<Card> old = table.PutOwn({.begin = address, .end = address + bytes, .id = buffer.id.value, .card = card, .card_writes = card_writes})) {
            Drop(old);
            Count(own_replaced);
        }
        Changed();
    }
    Count(own_made);
    Count(own_bytes, bytes);
    Stream::NoteBytes(Work::UploadInitial, bytes);
    const Storage::Memory from = FirstContents(buffer.memory, false);
    const vk::Buffer to{card.buffer};
    Stream::DeferSaid(Work::UploadInitial, FillUses(from, to, bytes), [from, to, bytes = bytes](vk::CommandBuffer cmd) { RecordFill(cmd, from, to, bytes); });
    return true;
}

bool Erase(u64 id) {
    std::optional<Card> card;
    const std::scoped_lock lock{mutex};
    if (!table.Erase(id, card)) {
        return false;
    }
    Drop(card);
    Changed();
    return true;
}

void Share(BufferId id) {
    std::optional<Card> card;
    const std::scoped_lock lock{mutex};
    switch (table.GiveBack(id.value, card)) {
    case Table::Given::NotOwn: return;
    case Table::Given::CardWritesIt: Count(kept_for_card); return;
    case Table::Given::Back: break;
    }
    Drop(card);
    Changed();
    Count(given_back);
}

void Tick() {
    std::vector<MemoryRange> ranges;
    {
        const std::scoped_lock lock{written_mutex};
        ranges.swap(written);
    }
    const std::scoped_lock lock{mutex};
    for (const MemoryRange& range : ranges) {
        table.CardWrote(range.address, range.bytes);
    }
}

namespace {
/// `output`: the card is going to write it
bool Locate(const MemoryRange& range, bool output, bool partly, Storage::Memory& out) {
    if (range.bytes == 0 || !CardMemory::IsOpen()) {
        return false;
    }
    if (CardMemory::InRing(range.address, range.bytes, out)) {
        return true;
    }
    const u64 worker = Stream::RunnerSeq();
    const Table::Asker asker{.recording = Stream::OnRecorder() && Stream::RecorderOn(), .worker = worker, .ahead = worker == 0 ? Stream::AheadSeqNow() : 0, .place = Stream::PlaceNow()};
    Table::Answer answer;
    {
        const std::scoped_lock lock{mutex};
        answer = table.Use(range.address, range.bytes, asker, Make);
        if (answer.kind == Table::Answer::Kind::FillFirst) {
            Changed();
        }
    }
    switch (answer.kind) {
    case Table::Answer::Kind::Straddles: Count(straddled); return false;
    case Table::Answer::Kind::FillFirst: FillCopy(answer.fill, asker.recording); [[fallthrough]];
    case Table::Answer::Kind::OnCard: out = {vk::Buffer{answer.part.card.buffer}, answer.part.offset, true}; return true;
    case Table::Answer::Kind::InGameMemory: break;
    }
    if (!output) {
        out = GameContents(range, asker.recording);
        if (!out.Found()) {
            Count(not_found);
            return false;
        }
        return true;
    }
    const Storage::Memory game = CardMemory::GameMemory(range.address, range.bytes);
    if (!game.Found()) {
        Count(not_found);
        return false;
    }
    return Landings::Make(range, game, partly, out);
}
} // namespace

bool ForReading(Storage::Memory& from, u64 bytes) {
    if (from.game != nullptr && !Stream::Snapshot(from.game, bytes, from.buffer, from.offset)) {
        return false;
    }
    return static_cast<bool>(from.buffer);
}
Storage::Memory GameContents(const MemoryRange& memory, bool recording) {
    Storage::Memory from;
    if (!Landings::Any() || !Landings::Find(memory, recording, from)) {
        from = CardMemory::GameMemory(memory.address, memory.bytes);
    }
    return from;
}

bool FindOnce(const MemoryRange& range, Storage::Memory& out) {
    return Locate(range, false, false, out);
}
bool FindOutput(const MemoryRange& range, bool partly, Storage::Memory& out) {
    return Locate(range, true, partly, out);
}

bool Find(const MemoryRange& range, Storage::Memory& out) {
    struct Remembered {
        MemoryRange range;
        u64 epoch{};
        Storage::Memory memory;
    };
    constexpr size_t Slots = 1024;
    thread_local const auto memo = std::make_unique<std::array<Remembered, Slots>>();
    if (range.bytes == 0) {
        return false;
    }
    const u64 now = Epoch(); // before the lookup: a change while it runs makes this answer old
    Remembered& slot = (*memo)[((range.address ^ (range.bytes << 40)) * 0x9E3779B97F4A7C15ull) >> 54];
    if (slot.epoch == now && slot.range == range) {
        out = slot.memory;
        return true;
    }
    if (!FindOnce(range, out)) {
        return false;
    }
    if (out.own && !out.passing) { // (a place in the game's memory can still change without a sign here)
        slot = {range, now, out};
    }
    return true;
}

bool Find(const Object& buffer, u64 offset, u64 bytes, Storage::Memory& out) {
    if (buffer.object == 0 || bytes == 0) {
        return false;
    }
    if (buffer.memory.address != 0 && CardMemory::InRing(buffer.memory.address + offset, bytes, out)) {
        return true; // the game's renamed buffers: another place at every map, so never remembered
    }
    struct Remembered {
        Object buffer;
        u64 epoch{};
        Storage::Memory whole;
        bool found{};
    };
    constexpr size_t Slots = 4096;
    thread_local const auto memo = std::make_unique<std::array<Remembered, Slots>>();
    Remembered& slot = (*memo)[((buffer.object >> 4) ^ (buffer.object >> 16) ^ buffer.id) & (Slots - 1)];
    // the memory is part of the key: the game moves a buffer to other memory without a new id
    if (slot.epoch != Epoch() || slot.buffer.object != buffer.object || slot.buffer.id != buffer.id || slot.buffer.memory != buffer.memory) {
        const u64 before = Epoch();
        slot = {.buffer = buffer};
        slot.found = buffer.memory.address != 0 && buffer.memory.bytes != 0 && FindOnce(buffer.memory, slot.whole);
        slot.epoch = Epoch() == before && !slot.whole.passing ? before : 0; // 0 is never an epoch
    }
    if (slot.found && !slot.whole.own && Landings::Any()) {
        return FindOnce({buffer.memory.address + offset, bytes}, out); // the card may be making a part of it
    }
    if (!slot.found) {
        return buffer.memory.address != 0 && Find(MemoryRange{buffer.memory.address + offset, bytes}, out);
    }
    if (offset + bytes > buffer.memory.bytes) {
        Count(past_end);
    }
    out = slot.whole;
    out.offset += offset;
    if (out.game != nullptr) {
        out.game += offset;
        out.offset &= 255;
    }
    return true;
}

bool HasCopy(const MemoryRange& range) {
    const std::scoped_lock lock{mutex};
    const Table::Shared* const shared = std::as_const(table).SharedAt(range.address, range.bytes);
    return shared != nullptr && !(shared->card == Card{});
}

void CardWrote(const MemoryRange& range) {
    const std::scoped_lock lock{written_mutex};
    if (written.empty() || written.back() != range) {
        written.push_back(range);
    }
}

bool NewerOnCard(const MemoryRange& range) {
    {
        const std::scoped_lock lock{mutex};
        if (table.NewerOnCard(range.address, range.bytes)) {
            return true;
        }
    }
    const std::scoped_lock lock{written_mutex};
    return std::ranges::any_of(written, [&](const MemoryRange& w) { return Tracker::Overlap(w.address, w.bytes, range.address, range.bytes); });
}

bool ProcessorWrote(const MemoryRange& range, Part& into) {
    std::optional<Table::Part> part;
    std::optional<Card> retired;
    {
        const std::scoped_lock lock{mutex};
        table.ProcessorWrote(range.address, range.bytes, part, retired);
        if (retired) {
            Drop(retired);
            Changed();
            Count(copies_dropped);
        }
    }
    if (!part) {
        return false;
    }
    into = ToPart(*part);
    return true;
}

std::vector<Part> Copies(const MemoryRange& range) {
    const std::scoped_lock lock{mutex};
    return ToParts(table.Copies(range.address, range.bytes));
}
std::vector<Part> Owned(const MemoryRange& range) {
    const std::scoped_lock lock{mutex};
    return ToParts(table.Owned(range.address, range.bytes));
}
std::vector<u64> Ids(const MemoryRange& range) {
    const std::scoped_lock lock{mutex};
    return table.Ids(range.address, range.bytes);
}

nlohmann::json Report() {
    nlohmann::json report{{"on_card_made", own_made.load()}, {"on_card_made_mb", own_bytes.load() >> 20}, {"on_card_replaced", own_replaced.load()},
                          {"left_in_game_memory", in_game_memory.load()}, {"no_memory", no_memory.load()}, {"failed", failed.load()}, {"outside_the_pool", outside_pool.load()},
                          {"copies_at_first_use", copies_made.load()}, {"copies_mb", copy_bytes.load() >> 20}, {"copies_dropped_after_a_write", copies_dropped.load()},
                          {"first_contents_missing", first_contents_missing.load()}, {"range_past_a_buffer", straddled.load()}, {"range_not_found", not_found.load()},
                          {"part_past_its_buffer", past_end.load()}, {"given_back_to_the_processor", given_back.load()}, {"kept_for_the_card", kept_for_card.load()}};
    const std::scoped_lock lock{mutex};
    report["on_card"] = table.OwnCount(), report["in_game_memory"] = table.SharedCount();
    return report;
}

} // namespace Core::Device::Buffers
