// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <mutex>
#include <vector>

#include "base/types.h"

namespace Core::NativeDraw {

/// An area of card memory, given out in places: one for each version of a constant buffer. A place belongs to its owner until the owner gives it back, and is given out again only when
/// the card has finished the pictures that could still read it. Each thread takes and gives at a desk of its own (Desk), without a lock; what one desk has too much of, and what comes back
/// without an update, goes through the shared shelves. Offsets into the area; its memory is never touched here. An owner is updated by one thread at a time (the game's own rule).
class PlacePool {
public:
    static constexpr u64 None = ~0ull;
    static constexpr u32 Step = 64;             ///< a line of the processor's cache: no two places share one
    static constexpr u32 ChunkBytes = 16 << 10; ///< the area is cut into these, each for places of one size (larger places take several)
    static constexpr u32 Largest = 64 << 10;    ///< the largest constant buffer a shader can read
    static constexpr u32 SmallClasses = 16;     ///< 64 bytes to 1 KB in steps of 64; then 2 KB to 64 KB, each twice the one before
    static constexpr u32 Classes = SmallClasses + 6;
    static constexpr u32 LeastRest = 3;   ///< pictures a place rests at least, however quick the card was
    static constexpr u32 MostAtDesk = 8192; ///< resting places of one size a desk keeps for itself

    explicit PlacePool(u64 bytes) : chunk_class(bytes / ChunkBytes), owners(bytes / Step) {}

    static constexpr u32 ClassOf(u32 size) {
        return size <= SmallClasses * Step ? (std::max(size, 1u) - 1) / Step : SmallClasses + static_cast<u32>(std::bit_width((size - 1) / (SmallClasses * Step))) - 1;
    }
    static constexpr u32 SizeOf(u32 of_class) { return of_class < SmallClasses ? (of_class + 1) * Step : (SmallClasses * Step) << (of_class - SmallClasses + 1); }

private:
    struct Rest {
        u32 step;  ///< offset / Step
        u32 since; ///< the picture it was given back in
    };
    struct Queue { ///< oldest first
        std::vector<Rest> items = std::vector<Rest>(64);
        u32 mask{63}, head{}, tail{};
        [[nodiscard]] u32 Count() const { return tail - head; }
        [[nodiscard]] const Rest& Oldest() const { return items[head & mask]; }
        void Push(const Rest& rest) {
            if (Count() == items.size()) {
                std::vector<Rest> more(items.size() * 2);
                for (u32 i = head; i != tail; ++i) {
                    more[i - head] = items[i & mask];
                }
                tail -= head, head = 0;
                items.swap(more);
                mask = static_cast<u32>(items.size()) - 1;
            }
            items[tail++ & mask] = rest;
        }
    };
    struct Shelf {
        std::mutex mutex;
        Queue queue;
        std::atomic<u32> count{0};
    };
    static constexpr u64 Suspect = 1; ///< in an owner entry: the last sweep found that its owner does not point to it

public:
    class Desk {
    public:
        explicit Desk(PlacePool& pool_) : pool{pool_} {}
        ~Desk() {
            for (u32 c = 0; c < Classes; ++c) {
                for (; resting[c].Count() != 0; ++resting[c].head) {
                    pool.ToShelf(c, resting[c].Oldest());
                }
            }
        }
        Desk(const Desk&) = delete;
        Desk& operator=(const Desk&) = delete;

        /// A place of at least `size` bytes, or None: the area is full, or the size is none a place can have.
        u64 Take(u32 size, u64 owner) {
            if (size == 0 || size > Largest) {
                return None;
            }
            const u32 c = ClassOf(size), before = pool.usable_before.load(std::memory_order_relaxed);
            u64 offset = None;
            if (Queue& queue = resting[c]; (queue.Count() != 0 && queue.Oldest().since < before) || (pool.shelves[c].count.load(std::memory_order_relaxed) != 0 && FromShelf(c, before))) {
                offset = u64{queue.items[queue.head++ & queue.mask].step} * Step;
            } else if (Cut& cut = cuts[c]; cut.next != cut.end || pool.NewChunk(c, cut.next, cut.end)) {
                offset = cut.next;
                cut.next += SizeOf(c);
            } else {
                return None;
            }
            pool.owners[offset / Step].store(owner, std::memory_order_relaxed);
            return offset;
        }
        /// `owner` does not use this place any more. False: it was not its place (nothing happens).
        bool GiveBack(u64 offset, u64 owner) {
            if (!pool.Free(offset, owner)) {
                return false;
            }
            const u32 c = pool.chunk_class[offset / ChunkBytes].load(std::memory_order_relaxed);
            const Rest rest{static_cast<u32>(offset / Step), pool.picture.load(std::memory_order_relaxed)};
            if (resting[c].Count() < MostAtDesk) {
                resting[c].Push(rest);
            } else {
                pool.ToShelf(c, rest);
            }
            return true;
        }

    private:
        struct Cut {
            u64 next{}, end{};
        };
        /// Some places that have rested long enough come to this desk, before its own.
        bool FromShelf(u32 c, u32 before) {
            Shelf& shelf = pool.shelves[c];
            const std::scoped_lock lock{shelf.mutex};
            Queue mixed;
            for (u32 i = 0; i < 64 && shelf.queue.Count() != 0 && shelf.queue.Oldest().since < before; ++i) {
                mixed.Push(shelf.queue.items[shelf.queue.head++ & shelf.queue.mask]);
            }
            shelf.count.store(shelf.queue.Count(), std::memory_order_relaxed);
            if (mixed.Count() == 0) {
                return false;
            }
            for (Queue& own = resting[c]; own.Count() != 0; ++own.head) {
                mixed.Push(own.Oldest());
            }
            resting[c] = std::move(mixed);
            return true;
        }

        PlacePool& pool;
        std::array<Queue, Classes> resting;
        std::array<Cut, Classes> cuts{};
    };

    /// (any thread) The same as at a desk, for an owner that is gone.
    bool GiveBack(u64 offset, u64 owner) {
        if (!Free(offset, owner)) {
            return false;
        }
        ToShelf(chunk_class[offset / ChunkBytes].load(std::memory_order_relaxed), {static_cast<u32>(offset / Step), picture.load(std::memory_order_relaxed)});
        return true;
    }
    /// (one thread) A new picture starts; the card has not finished `unfinished` of the earlier ones.
    void NewPicture(u32 unfinished) {
        const u32 now = picture.load(std::memory_order_relaxed) + 1;
        picture.store(now, std::memory_order_relaxed);
        usable_before.store(now - std::min(now, std::max(LeastRest, unfinished + 1)), std::memory_order_relaxed);
    }
    /// (one thread) Looks at the next `count` steps of the area. A place whose owner does not point to it (`points(owner, offset)`) in two rounds, pictures apart, is given back: the owner got
    /// other memory, or went without a word. (Once is not enough: a thread may have taken the place and not pointed its owner to it yet.)
    template <typename Points>
    void Sweep(u32 count, Points&& points) {
        for (; count != 0 && swept < owners.size(); --count, ++swept) {
            const u64 entry = owners[swept].load(std::memory_order_relaxed), owner = entry & ~Suspect;
            if (owner == 0) {
                continue;
            }
            if (points(owner, u64{swept} * Step)) {
                continue;
            }
            if ((entry & Suspect) == 0) {
                u64 expected = entry;
                owners[swept].compare_exchange_strong(expected, entry | Suspect, std::memory_order_relaxed);
            } else if (GiveBack(u64{swept} * Step, owner)) {
                found_again.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const u32 now = picture.load(std::memory_order_relaxed);
        if (swept == owners.size() && now - round_began >= LeastRest) {
            swept = 0, round_began = now;
        }
    }

    [[nodiscard]] u64 OwnerOf(u64 offset) const { return owners[offset / Step].load(std::memory_order_relaxed) & ~Suspect; }
    [[nodiscard]] u64 FoundAgain() const { return found_again.load(std::memory_order_relaxed); }
    [[nodiscard]] u32 Pictures() const { return picture.load(std::memory_order_relaxed); }
    [[nodiscard]] u64 ChunksLeft() const { return chunk_class.size() - std::min<u64>(next_chunk.load(std::memory_order_relaxed), chunk_class.size()); }
    [[nodiscard]] u64 Chunks() const { return chunk_class.size(); }

private:
    bool Free(u64 offset, u64 owner) {
        std::atomic<u64>& entry = owners[offset / Step];
        if (owner == 0 || (entry.load(std::memory_order_relaxed) & ~Suspect) != owner) {
            return false;
        }
        entry.store(0, std::memory_order_relaxed);
        return true;
    }
    void ToShelf(u32 c, const Rest& rest) {
        const std::scoped_lock lock{shelves[c].mutex};
        // (what a desk leaves behind may be older than what is there: the oldest stands first only by the picture it came to the shelf)
        shelves[c].queue.Push({rest.step, std::max(rest.since, shelves[c].queue.Count() != 0 ? shelves[c].queue.items[(shelves[c].queue.tail - 1) & shelves[c].queue.mask].since : 0)});
        shelves[c].count.store(shelves[c].queue.Count(), std::memory_order_relaxed);
    }
    bool NewChunk(u32 c, u64& next, u64& end) {
        if (next_chunk.load(std::memory_order_relaxed) >= chunk_class.size()) {
            return false;
        }
        const u64 wanted = std::max(SizeOf(c) / ChunkBytes, 1u), chunk = next_chunk.fetch_add(wanted, std::memory_order_relaxed);
        if (chunk + wanted > chunk_class.size()) {
            return false;
        }
        chunk_class[chunk].store(static_cast<u8>(c), std::memory_order_relaxed);
        next = chunk * ChunkBytes, end = next + std::max(ChunkBytes / SizeOf(c), 1u) * SizeOf(c);
        return true;
    }

    std::vector<std::atomic<u8>> chunk_class;
    std::vector<std::atomic<u64>> owners; ///< by offset / Step; 0: nobody's, or not the start of a place
    std::array<Shelf, Classes> shelves;
    std::atomic<u64> next_chunk{0}, found_again{0};
    std::atomic<u32> picture{1}, usable_before{0};
    size_t swept{};
    u32 round_began{};
};

} // namespace Core::NativeDraw
