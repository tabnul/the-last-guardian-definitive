// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

#include "base/types.h"

/// How the card gets the contents of the game's memory: it never reads that memory itself. What a command needs is copied into memory of our own that the card can read.
///
/// The game may write its memory until it submits the work that reads it, so a copy is only *promised* when the command is recorded; the bytes are taken right before our own
/// submission of the command. Only the bookkeeping, without the card; the blocks are made in tracker/native_vkb_stream.cpp.
namespace Core::Tracker {

/// The memory the copies are in: blocks, each used by one recording at a time and used again once the card is done with it. May be used from several threads.
class SnapshotMemory {
public:
    struct Block {
        u64 buffer{}, memory{}; ///< the card's names for it
        u8* bytes{};
        u64 size{};
        u64 busy_until{}; ///< the submission that reads it
    };
    static constexpr u64 BlockBytes = 4ull << 20; ///< every block is a multiple of this
    static constexpr u64 MostIdle = 256ull << 20; ///< more than this unused: blocks go back to the system

    std::function<bool(u64 size, Block& out)> make;
    std::function<void(const Block&)> destroy;
    std::function<u64()> completed; ///< the newest submission the card has finished

    /// A block with room for `bytes`; false: no memory
    bool Take(u64 bytes, Block& out) {
        const u64 size = (bytes + BlockBytes - 1) / BlockBytes * BlockBytes;
        const u64 done = completed();
        const std::scoped_lock lock{mutex};
        auto best = idle.end();
        for (auto it = idle.begin(); it != idle.end(); ++it) {
            if (it->busy_until <= done && it->size >= size && (best == idle.end() || it->size < best->size)) {
                best = it;
            }
        }
        if (best != idle.end()) {
            out = *best;
            idle_bytes -= best->size;
            idle.erase(best);
        } else if (!make(size, out)) {
            return false;
        }
        while (idle_bytes > MostIdle) {
            auto largest = idle.end();
            for (auto it = idle.begin(); it != idle.end(); ++it) {
                if (it->busy_until <= done && (largest == idle.end() || it->size > largest->size)) {
                    largest = it;
                }
            }
            if (largest == idle.end()) {
                break; // the card still reads all of them
            }
            destroy(*largest);
            idle_bytes -= largest->size;
            idle.erase(largest);
        }
        return true;
    }
    /// The submission `value` reads it; after that it is free
    void Give(Block block, u64 value) {
        block.busy_until = value;
        const std::scoped_lock lock{mutex};
        idle_bytes += block.size;
        idle.push_back(block);
    }
    [[nodiscard]] u64 IdleBytes() {
        const std::scoped_lock lock{mutex};
        return idle_bytes;
    }

private:
    std::mutex mutex;
    std::vector<Block> idle;
    u64 idle_bytes{};
};

/// The copies one recording has promised. Used by the thread that records it.
class SnapshotList {
public:
    struct Slice {
        u64 buffer{};
        u64 offset{};
    };
    static constexpr u64 Alignment = 256; ///< a copy keeps its address modulo this, so whatever alignment the game's address had still holds

    /// Promises a copy of `bytes` bytes at `from`; the slice holds them once the recording is submitted
    bool Take(SnapshotMemory& memory, const u8* from, u64 bytes, Slice& out) {
        const u64 rest = reinterpret_cast<u64>(from) & (Alignment - 1);
        u64 at = (used + Alignment - 1) / Alignment * Alignment + rest;
        if (blocks.empty() || at + bytes > blocks.back().size) {
            SnapshotMemory::Block block;
            if (!memory.Take(rest + bytes, block)) {
                return false;
            }
            // a block for one large copy goes behind the one still being filled
            const bool keep = !blocks.empty() && block.size - rest - bytes < blocks.back().size - used;
            blocks.insert(keep ? blocks.end() - 1 : blocks.end(), block);
            out = {block.buffer, rest};
            fills.push_back({block.bytes + rest, from, bytes});
            used = keep ? used : rest + bytes;
            return true;
        }
        out = {blocks.back().buffer, at};
        fills.push_back({blocks.back().bytes + at, from, bytes});
        used = at + bytes;
        return true;
    }
    /// Takes the bytes: right before the submission. Returns how many.
    u64 Fill() {
        u64 bytes = 0;
        for (const Promise& p : fills) {
            std::memcpy(p.to, p.from, p.bytes);
            bytes += p.bytes;
        }
        fills.clear();
        return bytes;
    }
    /// Submitted as `value`: the memory is free again after it
    void Submitted(SnapshotMemory& memory, u64 value) {
        for (const SnapshotMemory::Block& block : blocks) {
            memory.Give(block, value);
        }
        blocks.clear();
        used = 0;
    }

private:
    struct Promise {
        u8* to;
        const u8* from;
        u64 bytes;
    };
    std::vector<SnapshotMemory::Block> blocks; ///< the last one is being filled
    std::vector<Promise> fills;
    u64 used{};
};

} // namespace Core::Tracker
