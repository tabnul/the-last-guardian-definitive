// SPDX-License-Identifier: GPL-2.0-or-later
// place_pool.h without the game: what a card that is some pictures behind reads must be what was written for it, whatever is updated, deleted or forgotten in between.
#include <atomic>
#include <cassert>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <thread>

#include "arico/device/place_pool.h"

using namespace Core::NativeDraw;

int main() {
    { // the sizes: each size fits its class and not the one below
        for (u32 size = 1; size <= PlacePool::Largest; ++size) {
            const u32 c = PlacePool::ClassOf(size);
            assert(c < PlacePool::Classes && PlacePool::SizeOf(c) >= size && (c == 0 || PlacePool::SizeOf(c - 1) < size));
        }
        PlacePool pool{1 << 20};
        PlacePool::Desk desk{pool};
        assert(desk.Take(0, 1) == PlacePool::None && desk.Take(PlacePool::Largest + 1, 1) == PlacePool::None && desk.Take(PlacePool::Largest, 1) == 0);
    }
    { // 400 buffers, random updates at three desks, deletions, a card up to 5 pictures behind: every read finds its own version; a place is never with two
        constexpr u64 Area = 4 << 20;
        PlacePool pool{Area};
        std::vector<std::unique_ptr<PlacePool::Desk>> desks;
        for (int i = 0; i < 3; ++i) {
            desks.push_back(std::make_unique<PlacePool::Desk>(pool));
        }
        std::vector<u64> memory(Area / PlacePool::Step);
        std::mt19937 r{251};
        struct Buffer {
            u64 offset = PlacePool::None, version = 0;
            u32 size = 0;
        };
        std::map<u64, Buffer> buffers;
        struct Read {
            u64 offset, version;
        };
        std::deque<std::vector<Read>> card; // pictures the card has not done yet
        u64 version = 0, reads = 0, taken = 0;
        for (u64 id = 1; id <= 400; ++id) {
            buffers[id * 64].size = 1 + r() % (id % 20 == 0 ? 9000 : 600);
        }
        for (u32 picture = 0; picture < 4000; ++picture) {
            pool.NewPicture(static_cast<u32>(card.size()));
            std::vector<Read> recorded;
            for (auto& [id, buffer] : buffers) {
                if (buffer.offset == PlacePool::None || r() % (1 + id / 64 % 40) == 0) { // (some are updated all the time, some almost never)
                    PlacePool::Desk& desk = *desks[r() % 8 == 0 ? r() % 3 : id / 64 % 3]; // (mostly the same one)
                    for (u32 times = 1 + r() % 3; times != 0; --times) {
                        if (buffer.offset != PlacePool::None) {
                            recorded.push_back({buffer.offset, buffer.version});
                            if (r() % 50 == 0) {
                                assert(pool.GiveBack(buffer.offset, id) && !pool.GiveBack(buffer.offset, id)); // (deleted)
                            } else {
                                assert(desk.GiveBack(buffer.offset, id) && !desk.GiveBack(buffer.offset, id));
                            }
                        }
                        buffer.offset = desk.Take(buffer.size, id);
                        assert(buffer.offset != PlacePool::None && buffer.offset % PlacePool::Step == 0 && buffer.offset + buffer.size <= Area);
                        buffer.version = ++version, memory[buffer.offset / PlacePool::Step] = version, ++taken;
                    }
                }
                recorded.push_back({buffer.offset, buffer.version});
            }
            card.push_back(std::move(recorded));
            while (card.size() > r() % 6) { // the card does some pictures, or none
                for (const Read& read : card.front()) {
                    assert(memory[read.offset / PlacePool::Step] == read.version);
                    ++reads;
                }
                card.pop_front();
            }
            std::set<u64> places;
            for (const auto& [id, buffer] : buffers) {
                assert(places.insert(buffer.offset).second && pool.OwnerOf(buffer.offset) == id);
            }
            if (picture % 500 == 499) { // a thread ends, another one comes
                desks[picture / 500 % 3] = std::make_unique<PlacePool::Desk>(pool);
            }
        }
        assert(reads > 1'000'000 && taken > 100'000);
    }
    { // full: no place, and the sweep finds what was lost without a word, in its second round
        PlacePool pool{2 * PlacePool::Largest};
        PlacePool::Desk desk{pool};
        u32 places = 0;
        while (desk.Take(256, 64) != PlacePool::None) {
            ++places;
        }
        assert(places == 512 && pool.ChunksLeft() == 0);
        const auto sweep = [&] {
            pool.Sweep(1 << 20, [&](u64, u64 offset) { return offset % 512 != 0; }); // every other one is not pointed to any more
            for (u32 i = 0; i <= PlacePool::LeastRest; ++i) {
                pool.NewPicture(0);
            }
            pool.Sweep(0, [](u64, u64) { return true; }); // (the next round may begin)
        };
        sweep();
        assert(pool.FoundAgain() == 0 && desk.Take(256, 128) == PlacePool::None);
        pool.Sweep(1 << 20, [&](u64, u64 offset) { return offset % 512 != 0; });
        assert(pool.FoundAgain() == 256 && desk.Take(256, 128) == PlacePool::None); // (they rest first)
        sweep();
        assert(desk.Take(256, 128) % 512 == 0 && desk.Take(300, 128) == PlacePool::None);
    }
    { // what one desk has too much of reaches the others
        PlacePool pool{4 << 20};
        PlacePool::Desk takes{pool}, gives{pool};
        for (u32 i = 0; i < 400'000; ++i) {
            const u64 offset = takes.Take(64, 64);
            assert(offset != PlacePool::None && gives.GiveBack(offset, 64));
            if (i % 1000 == 0) {
                pool.NewPicture(2);
            }
        }
    }
    { // threads at once, each with its own owners: no place is with two
        PlacePool pool{8 << 20};
        std::atomic<u32> full{0}, shared{0}, not_ours{0}, done{0};
        std::vector<std::atomic<u64>> holds((8 << 20) / PlacePool::Step);
        std::vector<std::jthread> threads;
        for (u64 n = 0; n < 4; ++n) {
            threads.emplace_back([&, n] {
                PlacePool::Desk desk{pool};
                std::mt19937 r{static_cast<u32>(n)};
                std::vector<u64> own(500, PlacePool::None);
                for (u32 i = 0; i < 300'000; ++i) {
                    const u64 k = r() % own.size(), owner = (n * 1000 + k + 1) * 64, before = own[k];
                    u64 now = desk.Take(64 + k % 200, owner);
                    for (; now == PlacePool::None; now = desk.Take(64 + k % 200, owner)) { // all rest until the next picture, which the other thread starts when it gets to run
                        ++full;
                        std::this_thread::yield();
                    }
                    shared += holds[now / 64].exchange(owner) != 0;
                    if (before != PlacePool::None) {
                        shared += holds[before / 64].exchange(0) != owner;
                        not_ours += !(r() % 20 == 0 ? pool.GiveBack(before, owner) : desk.GiveBack(before, owner));
                    }
                    own[k] = now;
                }
                ++done;
            });
        }
        while (done != 4) {
            pool.NewPicture(1);
            pool.Sweep(5000, [](u64, u64) { return true; });
            std::this_thread::yield();
        }
        threads.clear();
        std::printf("threads: %u times full\n", full.load());
        assert(shared == 0 && not_ours == 0);
    }
    std::puts("place pool: ok");
}
