// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <span>

#include "base/types.h"

/// What one dispatch of the lantern particle shaders writes, read on the processor before it runs.
///
/// These shaders pick the entries they change from data, so two dispatches name the same buffers without touching the same entries. Every dispatch works on a run of emitter
/// records; its constants say which. A record names the particle slot it changes. With both known, a wait is needed only between dispatches that share a record or a slot.
namespace Core::Tracker {

constexpr u32 RecordWords = 60;        ///< the size of an emitter record
constexpr u32 RecordSlotWord = 6;      ///< the word of a record that names its particle slot; zero is the slot nobody reads
constexpr u32 RecordCountWord = 104;   ///< the words of the constants that hold the number of records and the first one
constexpr u32 RecordFirstWord = 106;
constexpr u32 MostRecords = 4096;

struct ParticleWrites {
    bool known{}; ///< false: the dispatch keeps its wait
    u32 first{}, end{};
    u32 slot_count{};
    std::array<u32, 16> slots{};
};

/// The answer may name more than the dispatch touches, never less: every record the shader's own check lets through is in it
[[nodiscard]] inline ParticleWrites ParticleWritesOf(std::span<const u32> constants, std::span<const u32> records) {
    ParticleWrites out;
    if (constants.size() <= RecordFirstWord) {
        return out;
    }
    const u32 count = constants[RecordCountWord], first = constants[RecordFirstWord];
    if (count > MostRecords || (u64{first} + count) * RecordWords > records.size()) {
        return out;
    }
    out.first = first, out.end = first + count;
    for (u32 record = first; record < out.end; ++record) {
        const u32 slot = records[u64{record} * RecordWords + RecordSlotWord];
        if (slot == 0) {
            continue;
        }
        if (out.slot_count == out.slots.size()) {
            return out; // more slots than there is room for
        }
        out.slots[out.slot_count++] = slot;
    }
    out.known = true;
    return out;
}

} // namespace Core::Tracker
