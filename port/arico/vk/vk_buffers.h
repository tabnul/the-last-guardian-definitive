// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "arico/vk/vk_storage.h"

/// The game's buffers on the card. Which of them live in the card's memory, and since when, is tracked in tracker/buffer_table.h; here are the Vulkan buffers and the jobs that
/// give them their first contents. What the processor writes later goes through vk_writes.
///
/// As with the images, no job is made while the store's lock is held.
namespace Core::Device::Buffers {

/// False: there is no memory for this buffer (it is then bound by its address, where that is possible)
bool Create(const BufferDescription& buffer);
/// False: no buffer of ours has this id
bool Erase(u64 id);
/// The processor reads and writes this buffer directly from now on: it goes back to the game's memory, unless the card writes it
void Share(BufferId id);
/// Once a frame
void Tick();

/// Where a range of the game's memory is for a use on the card. A buffer that does not change gets its copy on the card at this moment, filled in front of the work that is
/// being made or prepared. Answers are remembered per thread.
[[nodiscard]] bool Find(const MemoryRange& range, Storage::Memory& out);
/// The same without the memory per thread, for ranges that are asked for once
[[nodiscard]] bool FindOnce(const MemoryRange& range, Storage::Memory& out);
/// Where the card may write a range (Storage::OutputOf)
[[nodiscard]] bool FindOutput(const MemoryRange& range, bool partly, Storage::Memory& out);
/// What stands in the game's memory, in the order of the game's calls: also what the card made for it and the processor did not copy yet. `recording`: from a job.
[[nodiscard]] Storage::Memory GameContents(const MemoryRange& memory, bool recording);
/// In a job, before the card reads `from`: a range in the game's memory gets a buffer that holds a copy of it. False: there is none.
bool ForReading(Storage::Memory& from, u64 bytes);
/// A part of a game buffer as its object describes it at this moment
struct Object {
    u64 object{}; ///< the game's object: only a number here
    u64 id{};
    MemoryRange memory;
};
[[nodiscard]] bool Find(const Object& buffer, u64 offset, u64 bytes, Storage::Memory& out);

[[nodiscard]] bool HasCopy(const MemoryRange& range);      ///< the buffer there moved to a copy on the card
/// The card writes this range from here on
void CardWrote(const MemoryRange& range);
/// The card has, or is going to have, newer contents of a part of this range than the game's memory
[[nodiscard]] bool NewerOnCard(const MemoryRange& range);

/// A part of a buffer of the card and the game's memory it stands for
struct Part {
    vk::Buffer buffer{};
    u64 offset{};
    MemoryRange memory;
};
/// The processor wrote `range`: the part of the card's buffer that must get it. False: nothing on the card holds it (any more).
[[nodiscard]] bool ProcessorWrote(const MemoryRange& range, Part& into);
/// What of the range is in copies on the card, and what in buffers that live there
[[nodiscard]] std::vector<Part> Copies(const MemoryRange& range);
[[nodiscard]] std::vector<Part> Owned(const MemoryRange& range);
/// The ids of all buffers that have a part of the range, on the card or not
[[nodiscard]] std::vector<u64> Ids(const MemoryRange& range);

/// Goes up when an earlier answer of Find may have become wrong
[[nodiscard]] u64 Epoch() noexcept;

[[nodiscard]] nlohmann::json Report();

} // namespace Core::Device::Buffers
