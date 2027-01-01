// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_draw_rows.h"

#include <array>
#include <atomic>
#include <cstring>
#include <memory>

#include <nlohmann/json.hpp>

#include "arico/vk/native_vkb_indexed.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/tracker/draw_rules.h"
#include "arico/tracker/resource_table.h"
#include "arico/vk/vk_buffers.h"
#include "arico/vk/vk_card_memory.h"
#include "arico/vk/vk_decisions.h"
#include "arico/vk/vk_images.h"
#include "arico/vk/vk_samplers.h"

namespace Core::Device::Draws {

namespace {

using Vkb::Stream::Use;
namespace Stream = Vkb::Stream;
namespace Global = Vkb::Indexed;

struct BufferEntry {
    u64 view{}, buffer{}, memory{}, offset{}, bytes{};
    u64 epoch{};
    vk::Buffer handle{};
    u64 place{};
    u32 slot{};
    u64 group{};
};
struct ImageEntry {
    u64 view{};
    u32 kind{};
    u32 slot{};
    vk::Image image{};
    u64 epoch{};
    u64 group{};
};
struct SamplerEntry {
    u64 sampler{};
    u32 look{};
    u32 slot{};
};
struct Known {
    std::array<BufferEntry, 65536> buffers;
    std::array<ImageEntry, 16384> images;
    std::array<SamplerEntry, 4096> samplers;
    std::array<BufferEntry, 32768> indices;
    std::atomic<u64> hits{0}, misses{0}; ///< written by this thread only
};
/// A thread's tables are never freed: the report reads them, and few threads draw
std::array<std::atomic<Known*>, 64> threads{};

Known& Mine() {
    thread_local Known& known = *[] {
        auto* made = new Known;
        for (auto& slot : threads) {
            if (Known* none = nullptr; slot.compare_exchange_strong(none, made)) {
                break;
            }
        }
        return made;
    }();
    return known;
}
void Add(std::atomic<u64>& counter) { counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }

template <class Table>
auto& EntryOf(Table& table, u64 id, u64 kind = 0) {
    const u64 mixed = ((id ^ kind * 0x9E3779B97F4A7C15ull) * 0xFF51AFD7ED558CCDull) >> 40;
    return table[mixed & (table.size() - 1)];
}

/// Rows and copied constants come out of larger pieces of the frame's memory, so that a draw needs no lock for them. A piece belongs to the frame it was taken in.
Stream::Slice RowMemory(u64 bytes) {
    constexpr u64 Piece = 256 * 1024;
    thread_local Stream::Slice piece{};
    thread_local Tracker::Steps steps;
    thread_local u64 generation = ~0ull;
    if (bytes > Piece) {
        return Stream::HostRing(bytes, Tracker::Steps::Step);
    }
    u64 offset = 0;
    if (generation != Stream::HostRingGeneration() || !steps.Take(bytes, offset)) {
        piece = Stream::HostRing(Piece, Tracker::Steps::Step);
        generation = Stream::HostRingGeneration();
        steps.Restart(Piece);
        (void)steps.Take(bytes, offset);
    }
    return {piece.buffer, piece.offset + offset, static_cast<u8*>(piece.data) + offset};
}

class Row {
public:
    Row(u32* words_, u64 group_, Uses& uses_, Vk::SamplerLook settings_) : words{words_}, group{group_}, uses{uses_}, settings{settings_} {}

    bool Stage(const Draws::Stage& stage, const StageBindings& bound) {
        at = stage.row_start;
        return std::ranges::all_of(stage.buffers, [&](const BufferPlace& place) { return Buffer(place, bound); }) &&
               std::ranges::all_of(stage.images, [&](const ImagePlace& place) { return Image(place, bound); }) &&
               std::ranges::all_of(stage.samplers, [&](const SamplerPlace& place) { return Sampler(place, bound); });
    }

private:
    bool Buffer(const BufferPlace& place, const StageBindings& bound) {
        switch (place.from) {
        case From::Counters:
            words[at++] = Global::BufferSlot(Stream::GdsBuffer());
            uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, VK_WHOLE_SIZE, place.written));
            return true;
        case From::Empty: words[at++] = Global::BufferSlot(Stream::NullBuffer()); return true;
        case From::Shader: {
            Storage::Memory found;
            return place.constants.bytes != 0 && Buffers::Find(place.constants, found) && found.own && Put(found, place.constants.bytes);
        }
        case From::Slot: break;
        default: return false;
        }
        if (place.slot.kind == SlotKind::Constant) {
            return Constants(At(bound.constants, place.slot.slot));
        }
        const ViewBinding* view = place.slot.kind == SlotKind::View ? At(bound.views, place.slot.slot) : nullptr;
        return view != nullptr && view->memory.bytes != 0 && View(*view);
    }
    /// The game writes these for every draw: read in this frame's memory, or copied now
    bool Constants(const BufferBinding* bound) {
        if (bound == nullptr || bound->memory.address == 0 || bound->memory.bytes == 0) {
            return false;
        }
        const auto [address, bytes] = bound->memory;
        Storage::Memory found;
        if (!CardMemory::InRing(address, bytes, found)) {
            if (bytes > CardMemory::MostCopiedConstants) {
                return false;
            }
            const Stream::Slice slice = RowMemory(bytes);
            std::memcpy(slice.data, reinterpret_cast<const void*>(address), bytes);
            found = {.buffer = slice.buffer, .offset = slice.offset, .own = true};
        }
        return Put(found, bytes);
    }
    bool View(const ViewBinding& view) {
        const u64 epoch = Buffers::Epoch();
        BufferEntry& entry = EntryOf(known.buffers, view.view.value);
        const bool hit = entry.view == view.view.value && entry.buffer == view.buffer.value && entry.memory == view.memory.address && entry.offset == view.offset &&
                         entry.bytes == view.size && entry.epoch == epoch && entry.slot != 0;
        Add(hit ? known.hits : known.misses);
        if (!hit) {
            Storage::Memory found;
            if (CardMemory::InRing(view.memory.address + view.offset, view.size, found)) { // moves with every write: not remembered
                return Put(found, view.size);
            }
            // a buffer still in the game's memory gets its copy on the card later: not remembered, and not for a row, which cannot be corrected afterwards
            if (!Buffers::Find({view.buffer.value, view.buffer.value, view.memory}, view.offset, view.size, found) || !found.own || (found.offset & 3) != 0) {
                return false;
            }
            if (found.passing) {
                return Put(found, view.size);
            }
            const u32 slot = Global::BufferSlot(found.buffer);
            if (slot == 0) {
                return false;
            }
            entry = {view.view.value, view.buffer.value, view.memory.address, view.offset, view.size, epoch, found.buffer, found.offset, slot, 0};
        }
        words[at++] = entry.slot, words[at++] = static_cast<u32>(entry.place), words[at++] = static_cast<u32>(entry.bytes);
        Name(entry.group, Stream::BufferUse(entry.handle, entry.place, entry.bytes, false));
        return true;
    }
    bool Put(const Storage::Memory& found, u64 bytes) {
        const u32 slot = found.buffer ? Global::BufferSlot(found.buffer) : 0;
        if (slot == 0 || (found.offset & 3) != 0) {
            return false;
        }
        words[at++] = slot, words[at++] = static_cast<u32>(found.offset), words[at++] = static_cast<u32>(bytes);
        uses.push_back(Stream::BufferUse(found.buffer, found.offset, bytes, false));
        return true;
    }
    bool Image(const ImagePlace& place, const StageBindings& bound) {
        const ViewBinding* view = place.known ? ViewAt(bound, place.slot) : nullptr;
        if (view == nullptr || !view->view) {
            return false;
        }
        const u32 kind = static_cast<u32>(place.shape) | place.array_key << 8;
        const u64 epoch = Images::PictureEpoch();
        ImageEntry& entry = EntryOf(known.images, view->view.value, kind);
        const bool hit = entry.view == view->view.value && entry.kind == kind && entry.epoch == epoch && entry.slot != 0;
        Add(hit ? known.hits : known.misses);
        if (!hit) {
            vk::ImageView shown{};
            vk::Image image{};
            if (!Images::Shown(view->view, place.shape, shown, &image)) {
                return false;
            }
            const u32 slot = Global::ImageSlot(place.array_key, shown);
            if (slot == 0) {
                return false;
            }
            entry = {view->view.value, kind, slot, image, epoch, 0};
        }
        words[at++] = entry.slot;
        if (place.written) {
            uses.push_back(Stream::ImageUse(entry.image, true)); // two writes in a row wait for each other
        } else {
            Name(entry.group, Stream::ImageUse(entry.image, false));
        }
        return true;
    }
    bool Sampler(const SamplerPlace& place, const StageBindings& bound) {
        const Vk::SamplerLook look = Vk::ForSampler(settings, place.compare);
        const Samplers::Use use{.compare = place.compare, .bias_quarters = look.bias_q, .anisotropy = look.aniso};
        if (place.constant != nullptr) {
            words[at++] = Global::SamplerSlot(Samplers::ForConstant(*place.constant, use));
            return true;
        }
        const SamplerBinding* sampler = place.known ? At(bound.samplers, place.slot) : nullptr;
        if (sampler == nullptr || !sampler->sampler) {
            return false;
        }
        const u32 key = static_cast<u32>(static_cast<u16>(look.bias_q)) << 16 | (look.aniso & 0x7fffu) << 1 | (place.compare ? 1u : 0u);
        SamplerEntry& entry = EntryOf(known.samplers, sampler->sampler.value, key + 1);
        const bool hit = entry.sampler == sampler->sampler.value && entry.look == key && entry.slot != 0;
        Add(hit ? known.hits : known.misses);
        if (!hit) {
            SamplerDescription description;
            const vk::Sampler made = Tracker::Resources().Get(sampler->sampler.value, description) ? Samplers::For(description, use) : vk::Sampler{};
            const u32 slot = made ? Global::SamplerSlot(made) : 0;
            if (slot == 0) {
                return false;
            }
            entry = {sampler->sampler.value, key, slot};
        }
        words[at++] = entry.slot;
        return true;
    }
    void Name(u64& last_group, const Use& use) {
        if (last_group != group) {
            uses.push_back(use);
            last_group = group;
        }
    }

    Known& known = Mine();
    u32* words;
    u64 group;
    Uses& uses;
    Vk::SamplerLook settings;
    u32 at{};
};

} // namespace

u64 NewGroup() {
    static std::atomic<u64> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

bool MakeRow(const Program& program, const DrawState& state, u64 group, Uses& uses, u32& first) {
    const Stream::Slice slice = RowMemory(std::max(program.row_words, 1u) * sizeof(u32));
    first = static_cast<u32>(slice.offset / sizeof(u32));
    Row row{static_cast<u32*>(slice.data), group, uses, Decisions::Samplers(program.color_mask)};
    return (!program.has_pixel || row.Stage(program.pixel, state.pixel)) && row.Stage(program.vertex, state.vertex);
}

bool FindIndex(const BufferBinding& index, u64 bytes, u64 group, Uses& uses, IndexPlace& out) {
    Known& known = Mine();
    const u64 epoch = Buffers::Epoch();
    BufferEntry& entry = EntryOf(known.indices, index.buffer.value, 3);
    const bool hit = entry.buffer == index.buffer.value && entry.memory == index.memory.address && entry.epoch == epoch && entry.handle && bytes <= entry.bytes;
    Add(hit ? known.hits : known.misses);
    if (!hit) {
        Storage::Memory found;
        if (!CardMemory::InRing(index.memory.address, bytes, found) &&
            !Buffers::Find({index.buffer.value, index.buffer.value, index.memory}, 0, bytes, found)) {
            return false;
        }
        if (!found.own) { // in the game's memory: it may get its copy on the card later, so it is not remembered
            out = {{}, found.offset, found.game, bytes};
            return true;
        }
        if (found.passing) {
            uses.push_back(Stream::BufferUse(found.buffer, found.offset, bytes, false));
            out = {found.buffer, found.offset};
            return true;
        }
        entry = {0, index.buffer.value, index.memory.address, 0, std::max(index.memory.bytes, bytes), epoch, found.buffer, found.offset, 0, 0};
    }
    if (entry.group != group) {
        uses.push_back(Stream::BufferUse(entry.handle, entry.place, entry.bytes, false));
        entry.group = group;
    }
    out = {entry.handle, entry.place};
    return true;
}

nlohmann::json ReportRows() {
    u64 hits = 0, misses = 0;
    for (const auto& slot : threads) {
        if (const Known* known = slot.load(std::memory_order_acquire); known != nullptr) {
            hits += known->hits.load(std::memory_order_relaxed), misses += known->misses.load(std::memory_order_relaxed);
        }
    }
    return {{"remembered", hits}, {"looked_up", misses}};
}

} // namespace Core::Device::Draws
