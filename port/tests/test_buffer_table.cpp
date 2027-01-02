// SPDX-License-Identifier: GPL-2.0-or-later
// Where the contents of the game's buffers are (arico/tracker/buffer_table.h)
#include <cassert>
#include <cstdio>

#include "arico/tracker/buffer_table.h"

using Table = Core::Tracker::BufferTable<int>;
using Kind = Table::Answer::Kind;

namespace {

int next_card = 100;
int MakeCard(u64) {
    return next_card++;
}
Table::Answer Use(Table& t, u64 begin, u64 bytes, Table::Asker asker = {}) {
    return t.Use(begin, bytes, asker, MakeCard);
}

void TestOwn() {
    Table t;
    assert(!t.PutOwn({.begin = 0x1000, .end = 0x2000, .id = 1, .card = 7, .card_writes = true}));
    const Table::Answer a = Use(t, 0x1100, 0x100);
    assert(a.kind == Kind::OnCard && a.part.card == 7 && a.part.offset == 0x100);
    assert(Use(t, 0x1f00, 0x200).kind == Kind::Straddles && Use(t, 0x2000, 4).kind == Kind::InGameMemory && Use(t, 0xff0, 0x20).kind == Kind::InGameMemory);
    assert(t.NewerOnCard(0x800, 0x900) && !t.NewerOnCard(0x800, 0x800));

    // a new buffer at the same address before the old one's end came through: the old id must not take the new one along
    assert(t.PutOwn({.begin = 0x1000, .end = 0x1800, .id = 2, .card = 8}) == 7);
    std::optional<int> card;
    assert(!t.Erase(1, card) && !card && Use(t, 0x1000, 4).part.card == 8);
    assert(t.GiveBack(2, card) == Table::Given::Back && card == 8 && Use(t, 0x1000, 4).kind == Kind::InGameMemory);
    assert(t.GiveBack(2, card) == Table::Given::NotOwn);
}

void TestFirstUse() {
    Table t;
    t.PutShared(0x1000, 0x1000, 1, true);
    t.PutShared(0x3000, 0x1000, 2, false);
    assert(Use(t, 0x3000, 4).kind == Kind::InGameMemory && Use(t, 0x1800, 0x1000).kind == Kind::InGameMemory);
    const Table::Answer first = Use(t, 0x1800, 0x100);
    assert(first.kind == Kind::FillFirst && first.part.offset == 0x800 && first.fill.begin == 0x1000 && first.fill.bytes == 0x1000);
    // until the filling job ran, work on the recording side is in front of it
    assert(Use(t, 0x1000, 4).kind == Kind::OnCard && Use(t, 0x1000, 4, {.recording = true}).kind == Kind::InGameMemory);
    assert(!t.Filled(0x1000, 1) && t.Filled(0x1000, first.part.card) && !t.Filled(0x1000, first.part.card));
    assert(Use(t, 0x1000, 4, {.recording = true}).kind == Kind::OnCard);

    // the processor writes it after all: it stays in the game's memory for good
    std::optional<Table::Part> into;
    std::optional<int> retired;
    t.ProcessorWrote(0x1000, 0x10, into, retired);
    assert(!into && retired == first.part.card && Use(t, 0x1000, 4).kind == Kind::InGameMemory);
}

/// Work that fills a placeholder of the stream later than its place there says
void TestPlaces() {
    Table t;
    t.PutShared(0x1000, 0x1000, 1, true);
    const Table::Answer first = Use(t, 0x1000, 4); // the first use is at the stream's end, and its filling job gets its place after it
    assert(first.kind == Kind::FillFirst);
    assert(Use(t, 0x1000, 4, {.place = 9}).kind == Kind::InGameMemory); // where that job stands is not known yet
    t.FillPlaced(0x1000, first.part.card, 5);
    assert(Use(t, 0x1000, 4, {.place = 4}).kind == Kind::InGameMemory && Use(t, 0x1000, 4, {.place = 6}).kind == Kind::OnCard && Use(t, 0x1000, 4).kind == Kind::OnCard);
    assert(t.Filled(0x1000, first.part.card) && Use(t, 0x1000, 4, {.place = 4}).kind == Kind::OnCard);

    // the filling job is in a placeholder itself: only the work in the same one is surely behind it
    t.PutShared(0x3000, 0x1000, 2, true);
    const Table::Answer inside = Use(t, 0x3000, 4, {.place = 7});
    assert(inside.kind == Kind::FillFirst && Use(t, 0x3000, 4, {.place = 7}).kind == Kind::OnCard);
    assert(Use(t, 0x3000, 4, {.place = 6}).kind == Kind::InGameMemory && Use(t, 0x3000, 4, {.place = 8}).kind == Kind::InGameMemory);
    assert(t.Filled(0x3000, inside.part.card) && Use(t, 0x3000, 4, {.place = 6}).kind == Kind::OnCard);
}

void TestWorkers() {
    Table t;
    t.PutShared(0x1000, 0x1000, 1, true);
    assert(Use(t, 0x1000, 4, {.recording = true, .ahead = 5}).kind == Kind::FillFirst);
    assert(Use(t, 0x1000, 4, {.recording = true, .worker = 5}).kind == Kind::InGameMemory);
    assert(Use(t, 0x1000, 4, {.recording = true, .worker = 6}).kind == Kind::OnCard);
}

void TestCardWrote() {
    Table t;
    t.PutShared(0x1000, 0x1000, 1, true);
    const int copy = Use(t, 0x1000, 4).part.card;
    t.CardWrote(0x1000, 0x10);
    std::optional<Table::Part> into;
    std::optional<int> retired;
    t.ProcessorWrote(0x1100, 0x10, into, retired);
    assert(into && into->card == copy && into->offset == 0x100 && !retired && t.NewerOnCard(0x1000, 4));

    t.PutShared(0x5000, 0x1000, 2, true); // written before its first use: it stays in the game's memory
    t.CardWrote(0x5000, 4);
    assert(Use(t, 0x5000, 4).kind == Kind::InGameMemory && Use(t, 0x5000, 4).kind == Kind::InGameMemory);
}

void TestParts() {
    Table t;
    t.PutOwn({.begin = 0x1000, .end = 0x2000, .id = 1, .card = 1});
    t.PutOwn({.begin = 0x2000, .end = 0x3000, .id = 2, .card = 2});
    t.PutShared(0x1000, 0x1000, 3, true);
    const std::vector<Table::Part> parts = t.Owned(0x1800, 0x1000);
    assert(parts.size() == 2 && parts[0].offset == 0x800 && parts[0].bytes == 0x800 && parts[1].offset == 0 && parts[1].bytes == 0x800);
    assert(t.Owned(0x800, 0x800).empty() && t.Owned(0x800, 0x801).size() == 1);
    assert(t.Copies(0x1000, 0x1000).empty()); // no copy of its own yet
    assert((t.Ids(0x1800, 0x1000) == std::vector<u64>{1, 2, 3}) && (t.Ids(0x2000, 4) == std::vector<u64>{2}) && t.Ids(0x800, 0x800).empty());
}

} // namespace

int main() {
    TestOwn();
    TestFirstUse();
    TestPlaces();
    TestWorkers();
    TestCardWrote();
    TestParts();
    std::puts("buffer-table-test: ok");
}
