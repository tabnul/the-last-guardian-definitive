// SPDX-License-Identifier: GPL-2.0-or-later
// ring_age_ledger.h without the game: a ring that comes round, values written for every picture and values written every eighth picture.
#include <cassert>
#include <cstdio>

#include "arico/diag/ring_age_ledger.h"

using namespace Core::RingAge;

namespace {
constexpr u64 Ring = 64 << 10, Block = 1024;
constexpr ReaderName Often{0x1, 0x2, true}, Seldom{0x3};

/// `per_picture` blocks a picture; the first is read in its own picture, the other reader's block is written again only every `every` pictures. Returns the ledger.
Ledger& Play(Ledger& ledger, u32 pictures, u32 per_picture, u32 every) {
    u64 head = 0, kept = 0;
    for (u32 p = 0; p < pictures; ++p) {
        for (u32 b = 0; b < per_picture; ++b) {
            head = head + Block > Ring ? 0 : head;
            ledger.GivenOut(head, Block, p % 3);
            if (b == 0) {
                ledger.Read(head + 16, 48, Often);
            }
            if (b == 1 && p % every == 0) {
                kept = head;
            }
            head += Block;
        }
        ledger.Read(kept, 48, Seldom);
    }
    return ledger;
}
} // namespace

int main() {
    { // written again in every picture: nothing to report, however often the ring comes round
        Ledger ledger{Ring};
        Play(ledger, 200, 10, 1);
        assert(ledger.OldReads().empty() && ledger.LostBlocks().empty() && ledger.Pictures() == 201 && ledger.Reads() == 400);
    }
    { // every third picture: two pictures old at most, which the game allows
        Ledger ledger{Ring};
        Play(ledger, 200, 10, 3);
        assert(ledger.OldReads().empty() && ledger.LostBlocks().empty());
    }
    { // every eighth picture, and a ring that comes round after about 21: old, but never lost
        Ledger ledger{Ring};
        Play(ledger, 200, 3, 8);
        const auto old = ledger.OldReads();
        assert(old.size() == 1 && old.contains(Seldom) && old.at(Seldom).oldest == 7 && ledger.LostBlocks().empty());
    }
    { // the same with a ring that comes round after about 6: given out again while the other still reads it
        Ledger ledger{Ring};
        Play(ledger, 200, 10, 8);
        const auto lost = ledger.LostBlocks();
        assert(ledger.OldReads().contains(Seldom) && lost.size() == 1 && lost.contains(Seldom) && lost.at(Seldom).since_read < Ledger::Protected && lost.at(Seldom).times >= 20);
    }
    { // the first old read of a program is told once; a range beyond the ring is not looked at
        Ledger ledger{Ring};
        ledger.GivenOut(0, Block, 0);
        for (u32 p = 1; p <= 4; ++p) {
            ledger.GivenOut(p * Block, Block, p % 3);
        }
        assert(ledger.Read(0, 48, Seldom) && !ledger.Read(0, 48, Seldom) && !ledger.Read(Ring + 64, 48, Seldom));
    }
    { // a buffer bound with more bytes than its block has: the blocks behind it do not count as read
        Ledger ledger{Ring};
        for (u32 p = 0; p < 200; ++p) {
            for (u32 b = 0; b < 16; ++b) {
                ledger.GivenOut((u64{p} * 16 + b) % 64 * Block, Block, p % 3);
            }
            ledger.Read(u64{p} * 16 % 64 * Block, 32 * Block, Often);
        }
        assert(ledger.OldReads().empty() && ledger.LostBlocks().empty());
    }
    { // memory behind the ring: read for as long as its owner likes, but not given out again while it is read
        Ledger ledger{2 * Ring, Ring};
        ledger.GivenOut(Ring, 64);
        ledger.GivenOut(Ring + 64, 64);
        for (u32 p = 0; p < 50; ++p) {
            ledger.GivenOut(u64{p} * Block % Ring, Block, p % 3);
            assert(!ledger.Read(Ring, 48, Seldom));
        }
        ledger.GivenOut(Ring + 64, 64);
        assert(ledger.OldReads().empty() && ledger.LostBlocks().empty());
        ledger.GivenOut(Ring, 64);
        assert(ledger.LostBlocks().size() == 1 && ledger.LostBlocks().contains(Seldom));
    }
    std::puts("ring age: ok");
}
