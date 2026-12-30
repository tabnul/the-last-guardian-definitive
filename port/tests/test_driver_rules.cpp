// SPDX-License-Identifier: GPL-2.0-or-later
// The answers of the graphics driver entry (arico/device/driver_rules.h) and the reading of the game's flip note.
#include <array>
#include <cassert>

#include "arico/device/driver_rules.h"

using namespace Core::DriverRules;

int main() {
    // debug markers: the game computes the room itself, so another answer would make it drop the marker or complain
    static_assert(MarkerWords("", false) == 2 + 2 + 2);
    static_assert(MarkerWords("shadow", false) == (14 >> 2) + (18 >> 3) * 2 + 2);
    static_assert(MarkerWords("shadow", true) == (18 >> 2) + (22 >> 3) * 2 + 2);

    // draws
    static_assert(DrawFlags(0) && DrawFlags(1) && DrawFlags(0xe0000000u) && !DrawFlags(2));
    static_assert(IndexAddress(0x1000) && !IndexAddress(0x1001) && !IndexAddress(0));
    static_assert(OffsetWords(15, 0) && !OffsetWords(16, 0) && !OffsetWords(0, 16));
    static_assert(ReadsVertices(Vertex) && ReadsVertices(Export) && ReadsVertices(Local) && !ReadsVertices(Geometry) && !ReadsVertices(Pixel));

    // shader records
    u32 commands[1]{};
    std::array<u32, 8> registers{0x1234, 0};
    assert(ShaderRecord(commands, 0x1d, 0x1d, registers.data()));
    assert(!ShaderRecord(commands, 0x1c, 0x1d, registers.data()));
    assert(!ShaderRecord(nullptr, 0x1d, 0x1d, registers.data()));
    assert(!ShaderRecord(commands, 0x1d, 0x1d, nullptr));
    assert(ShaderRecord(commands, 0x1d, 0x1d, registers.data(), 0x3c0, ForbiddenModifier));
    assert(ShaderRecord(commands, 0x1d, 0x1d, registers.data(), 0x03000000, ForbiddenModifier));
    assert(!ShaderRecord(commands, 0x1d, 0x1d, registers.data(), 0x03000000, ForbiddenModifierCompute));
    registers[1] = 1;
    assert(!ShaderRecord(commands, 0x1d, 0x1d, registers.data()));

    // ring sizes and compute queues
    static_assert(GeometryRing(0x400000) && GeometryRing(0x800000) && !GeometryRing(0x300000) && !GeometryRing(0x480000) && !GeometryRing(0x900000));
    static_assert(ComputeQueue(0, 0, 0x100, 1024, 4) == Ok);
    static_assert(ComputeQueue(7, 0, 0x100, 1024, 4) == WrongPipe);
    static_assert(ComputeQueue(0, 8, 0x100, 1024, 4) == WrongQueue);
    static_assert(ComputeQueue(0, 0, 0x180, 1024, 4) == WrongRingAddress);
    static_assert(ComputeQueue(0, 0, 0x100, 1000, 4) == WrongRingSize);
    static_assert(ComputeQueue(0, 0, 0x100, 0, 4) == WrongRingSize);
    static_assert(ComputeQueue(0, 0, 0x100, 1024, 6) == WrongReadPointer);

    // the flip note
    std::array<u32, FlipNoteWords> words{};
    assert(!ReadFlipNote(words).found);
    words = {FlipNoteStart, FlipPlain, 0x11111111u, 0x22222222u, 7};
    FlipNote note = ReadFlipNote(words);
    assert(note.found && !note.has_label && !note.has_signal && note.address == 0 && note.value == 0);
    words[1] = FlipLabel;
    note = ReadFlipNote(words);
    assert(note.has_label && !note.has_signal && note.address == 0x2222222211111110ull && note.value == 7);
    words[1] = FlipInterruptLabel;
    note = ReadFlipNote(words);
    assert(!note.has_label && note.has_signal && note.address == 0x222211111110ull && note.value == 7);
    words[1] = FlipInterrupt;
    note = ReadFlipNote(words);
    assert(!note.has_label && note.has_signal && note.address == 0 && note.value == 0);
    return 0;
}
