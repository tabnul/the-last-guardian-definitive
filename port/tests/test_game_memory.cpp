// SPDX-License-Identifier: GPL-2.0-or-later
// The card never touches the game's memory: copies of it for the card (arico/tracker/snapshots.h) and the card's results for it (arico/tracker/landings.h)
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

#include "arico/tracker/landings.h"
#include "arico/tracker/snapshots.h"

using Core::Tracker::LandingList;
using Core::Tracker::SnapshotList;
using Core::Tracker::SnapshotMemory;

namespace {

struct Card {
    SnapshotMemory memory;
    std::map<u64, std::vector<u8>> buffers;
    u64 completed = 0, next = 1;

    Card() {
        memory.make = [this](u64 size, SnapshotMemory::Block& out) {
            std::vector<u8>& bytes = buffers[next];
            bytes.resize(size);
            out = {.buffer = next++, .bytes = bytes.data(), .size = size};
            return true;
        };
        memory.destroy = [this](const SnapshotMemory::Block& block) { assert(buffers.erase(block.buffer) == 1); };
        memory.completed = [this] { return completed; };
    }
    [[nodiscard]] const u8* At(const SnapshotList::Slice& s) { return buffers.at(s.buffer).data() + s.offset; }
};

void TestSnapshots() {
    Card card;
    SnapshotList list;
    alignas(256) u8 game[1024];
    std::memset(game, 1, sizeof(game));

    SnapshotList::Slice a, b;
    assert(list.Take(card.memory, game + 4, 100, a) && list.Take(card.memory, game + 300, 50, b));
    assert(a.offset % 256 == 4 && b.offset % 256 == 300 % 256 && a.buffer == b.buffer && b.offset >= a.offset + 100);
    // the game may write until the work is submitted
    std::memset(game, 2, sizeof(game));
    assert(list.Fill() == 150);
    std::memset(game, 3, sizeof(game));
    assert(card.At(a)[0] == 2 && card.At(a)[99] == 2 && card.At(b)[49] == 2);
    list.Submitted(card.memory, 5);

    // the card still reads that block: the next work gets another one, and the first again once the card is done
    SnapshotList::Slice c, d;
    assert(list.Take(card.memory, game, 16, c) && c.buffer != a.buffer);
    (void)list.Fill();
    list.Submitted(card.memory, 6);
    card.completed = 5;
    assert(list.Take(card.memory, game, 16, d) && d.buffer == a.buffer);
    (void)list.Fill();
    list.Submitted(card.memory, 7);
}

void TestLargeSnapshot() {
    Card card;
    SnapshotList list;
    std::vector<u8> large(SnapshotMemory::BlockBytes + 1000, 9);
    u8 small[64] = {};
    SnapshotList::Slice a, b, c;
    assert(list.Take(card.memory, small, 64, a) && list.Take(card.memory, large.data(), large.size(), b) && list.Take(card.memory, small, 64, c));
    assert(b.buffer != a.buffer && c.buffer == a.buffer); // the block that was being filled stays in use
    assert(list.Fill() == large.size() + 128);
    assert(std::memcmp(card.At(b), large.data(), large.size()) == 0);
}

struct Room {
    std::vector<u8> bytes = std::vector<u8>(4096);
    LandingList::Landing For(u8* game, u64 count, bool partial = false) {
        return {.address = reinterpret_cast<u64>(game), .bytes = count, .game = game, .host = bytes.data(), .room = bytes.size(), .partial = partial};
    }
};
std::vector<LandingList::Landing> Deliver(LandingList& list, u64 completed) {
    std::vector<LandingList::Landing> done;
    list.Deliver(completed, done, [](const LandingList::Landing&) {});
    return done;
}

void TestLandings() {
    LandingList list;
    LandingList::Landing found;
    Room one, two;
    u8 game[256] = {};
    const u64 address = reinterpret_cast<u64>(game);

    const u64 first = list.Add(one.For(game, 128));
    std::memset(one.bytes.data(), 7, 128);
    // the game's thread finds it at once; the recording side only when it was recorded
    assert(list.Find(address, 64, false, found) == LandingList::Found::Whole && found.id == first);
    assert(list.Find(address, 64, true, found) == LandingList::Found::Waiting);
    assert(list.Find(address + 100, 64, false, found) == LandingList::Found::Part);
    assert(list.Find(address + 128, 64, false, found) == LandingList::Found::None);
    assert(Deliver(list, 100).empty() && game[0] == 0);

    list.Recorded(first, 10);
    assert(list.Find(address, 64, true, found) == LandingList::Found::Whole);
    assert(Deliver(list, 9).empty() && game[0] == 0);
    // a later one of the same range waits for the first, whatever submission it is in
    const u64 second = list.Add(two.For(game, 64));
    std::memset(two.bytes.data(), 8, 64);
    list.Recorded(second, 9);
    assert(Deliver(list, 9).empty());
    assert(Deliver(list, 10).size() == 2 && game[0] == 8 && game[64] == 7 && game[128] == 0 && list.Size() == 0);
}

void TestPartialLanding() {
    LandingList list;
    Room room;
    u8 game[64];
    std::memset(game, 1, sizeof(game));
    const u64 id = list.Add(room.For(game, 64, true));
    u8* const now = room.bytes.data();
    std::memset(now, 1, 64);
    std::memset(now + LandingList::BeforeAt(64), 1, 64);
    now[8] = 5;     // the card writes here
    game[32] = 6;   // the game writes there meanwhile
    list.Recorded(id, 1);
    assert(Deliver(list, 1).size() == 1 && game[8] == 5 && game[32] == 6 && game[0] == 1);
}

void TestAbandoned() {
    LandingList list;
    Room one, two;
    u8 game[64] = {};
    (void)list.Add(one.For(game, 64)); // its work never comes
    const u64 second = list.Add(two.For(game, 64));
    two.bytes[0] = 3;
    list.Recorded(second, 1);
    std::vector<LandingList::Landing> dropped;
    list.DropAbandoned(1, dropped);
    assert(dropped.empty() && Deliver(list, 1).empty());
    list.DropAbandoned(1, dropped);
    assert(dropped.size() == 1 && Deliver(list, 1).size() == 1 && game[0] == 3);
}

} // namespace

int main() {
    TestSnapshots();
    TestLargeSnapshot();
    TestLandings();
    TestPartialLanding();
    TestAbandoned();
    std::puts("game memory: ok");
}
