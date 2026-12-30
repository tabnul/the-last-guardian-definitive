// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/tracker/particle_records.h"

#include <cassert>
#include <vector>

using namespace Core::Tracker;

int main() {
    std::vector<u32> constants(RecordFirstWord + 1), records(40 * RecordWords);
    const auto slot = [&](u32 record, u32 value) { records[record * RecordWords + RecordSlotWord] = value; };
    constants[RecordCountWord] = 3, constants[RecordFirstWord] = 2;
    slot(1, 90), slot(2, 7), slot(3, 0), slot(4, 9), slot(5, 91);
    ParticleWrites w = ParticleWritesOf(constants, records);
    assert(w.known && w.first == 2 && w.end == 5 && w.slot_count == 2 && w.slots[0] == 7 && w.slots[1] == 9); // slot 0 is left out, and nothing outside the run

    // the run reaches past the buffer, or the constants are too short: the wait stays
    constants[RecordFirstWord] = 38;
    assert(!ParticleWritesOf(constants, records).known);
    constants[RecordFirstWord] = 37;
    assert(ParticleWritesOf(constants, records).known);
    constants[RecordFirstWord] = ~0u; // no wrap around
    assert(!ParticleWritesOf(constants, records).known);
    assert(!ParticleWritesOf(std::span{constants}.first(RecordFirstWord), records).known);

    // room for sixteen slots; one more keeps the wait
    constants[RecordFirstWord] = 0, constants[RecordCountWord] = 16;
    for (u32 i = 0; i < 17; ++i) {
        slot(i, i + 1);
    }
    assert(ParticleWritesOf(constants, records).known);
    constants[RecordCountWord] = 17;
    assert(!ParticleWritesOf(constants, records).known);

    constants[RecordCountWord] = 0;
    w = ParticleWritesOf(constants, records);
    assert(w.known && w.slot_count == 0 && w.first == w.end);
    return 0;
}
