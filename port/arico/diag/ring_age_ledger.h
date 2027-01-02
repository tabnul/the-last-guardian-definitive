// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "base/types.h"

namespace Core::RingAge {

/// Who read: a compute program, or the vertex and pixel program of a draw.
struct ReaderName {
    u64 first{}, second{};
    bool draw{};
    auto operator<=>(const ReaderName&) const = default;
};

/// Keeps for every 64 bytes of a ring in which picture they were given out, and in which picture and by whom they were last read.
/// The game protects what it gave out for the picture it belongs to and the two before the ring may reach it again: `Protected`. Whoever reads a block later than that gets the
/// right bytes only as long as the ring has not come round, which depends on the number of pictures a second. (ring_age.h: the switch and the reports)
class Ledger {
public:
    static constexpr u64 Line = 64;
    static constexpr u32 Protected = 3;
    struct Old {
        u64 times{};
        u32 oldest{}; ///< pictures between giving out and reading
        u64 offset{}, bytes{};
    };
    struct Lost {
        u64 times{};
        u32 age{}, since_read{}; ///< of the last one, in pictures
        u64 offset{};
    };

    /// The first `ring` bytes are the ring; what may follow is given out block by block and kept by whoever has it: an old read there is no fault, a lost block is.
    explicit Ledger(u64 bytes, u64 ring = ~0ull) : lines(bytes / Line), ring_bytes(ring) {}

    /// The ring's allocator stands in a new picture when its index (0 to 2) has moved.
    void GivenOut(u64 offset, u64 bytes, u32 frame_index) {
        if (frame_index != last_index) { // (under the allocator's lock)
            last_index = frame_index;
            picture.fetch_add(1, std::memory_order_relaxed);
        }
        GivenOut(offset, bytes);
    }
    void GivenOut(u64 offset, u64 bytes) {
        const u32 now = picture.load(std::memory_order_relaxed);
        bool told = false;
        const u32 block = blocks.fetch_add(1, std::memory_order_relaxed) + 1;
        for (u64 i = offset / Line, end = End(offset, bytes); i < end; ++i) {
            LineState& line = lines[i];
            const u32 given = line.given.load(std::memory_order_relaxed), read = line.read.load(std::memory_order_relaxed);
            if (!told && given != 0 && read != 0 && read >= given && now - given >= Protected && now - read < Protected) {
                told = true; // once for a block
                const std::scoped_lock lock{mutex};
                Lost& entry = lost[names[line.reader.load(std::memory_order_relaxed)]];
                ++entry.times, entry.age = now - given, entry.since_read = now - read, entry.offset = i * Line;
            }
            line.block.store(block, std::memory_order_relaxed);
            line.given.store(now, std::memory_order_relaxed);
            line.read.store(0, std::memory_order_relaxed);
        }
    }

    /// Returns true when this reader is seen with an old block for the first time.
    bool Read(u64 offset, u64 bytes, const ReaderName& who) {
        if (offset / Line >= lines.size() || bytes == 0) {
            return false;
        }
        const u32 now = picture.load(std::memory_order_relaxed), given = lines[offset / Line].given.load(std::memory_order_relaxed);
        const u32 number = NumberOf(who), age = given == 0 || given > now ? 0 : now - given;
        const u32 block = lines[offset / Line].block.load(std::memory_order_relaxed);
        // (a buffer can be bound with more bytes than the block it points to has: what lies behind the block is not its own)
        for (u64 i = offset / Line, end = End(offset, bytes); i < end && lines[i].block.load(std::memory_order_relaxed) == block; ++i) {
            lines[i].reader.store(number, std::memory_order_relaxed);
            lines[i].read.store(now, std::memory_order_relaxed);
        }
        reads.fetch_add(1, std::memory_order_relaxed);
        if (age < Protected || offset >= ring_bytes) {
            return false;
        }
        const std::scoped_lock lock{mutex};
        Old& entry = old[who];
        entry.oldest = std::max(entry.oldest, age), entry.offset = offset, entry.bytes = bytes;
        return ++entry.times == 1;
    }

    [[nodiscard]] std::map<ReaderName, Old> OldReads() const {
        const std::scoped_lock lock{mutex};
        return old;
    }
    [[nodiscard]] std::map<ReaderName, Lost> LostBlocks() const {
        const std::scoped_lock lock{mutex};
        return lost;
    }
    [[nodiscard]] u32 Pictures() const { return picture.load(std::memory_order_relaxed); }
    [[nodiscard]] u64 Reads() const { return reads.load(std::memory_order_relaxed); }

private:
    struct LineState {
        std::atomic<u32> block{0}, given{0}, read{0}, reader{0};
    };
    [[nodiscard]] u64 End(u64 offset, u64 bytes) const { return std::min<u64>((offset + std::max<u64>(bytes, 1) + Line - 1) / Line, lines.size()); }
    u32 NumberOf(const ReaderName& who) {
        thread_local ReaderName mine{};
        thread_local u32 number = 0;
        thread_local const Ledger* of = nullptr;
        if (of != this || mine != who) {
            const std::scoped_lock lock{mutex};
            const auto [it, is_new] = numbers.try_emplace(who, static_cast<u32>(names.size()));
            if (is_new) {
                names.push_back(who);
            }
            mine = who, number = it->second, of = this;
        }
        return number;
    }

    std::vector<LineState> lines;
    std::atomic<u32> picture{1};
    std::atomic<u64> reads{0};
    std::atomic<u32> blocks{0};
    u64 ring_bytes;
    u32 last_index{~0u};
    mutable std::mutex mutex; ///< everything below
    std::map<ReaderName, u32> numbers;
    std::vector<ReaderName> names;
    std::map<ReaderName, Old> old;
    std::map<ReaderName, Lost> lost;
};

} // namespace Core::RingAge
