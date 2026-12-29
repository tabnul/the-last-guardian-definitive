// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <span>
#include <string_view>

#include "base/types.h"

/// What the game's calls into the console's graphics driver accept, and what the note at the end of a frame's last command buffer asks for. Plain rules without any
/// state: device/graphics_driver.cpp answers the calls with them, tests/test_driver_rules.cpp checks them.
///
/// No call writes anything into the game's command buffer. The engine's draws, copies and signals come from the hooks on the game's own device; nothing reads the
/// buffers the game still hands over. The game only checks the answers.
namespace Core::DriverRules {

/// The answers of the driver that the game may compare with.
constexpr s32 Ok = 0;
constexpr s32 Refused = -1;
constexpr s32 NotEnoughRoom = static_cast<s32>(0x80D11001u);
constexpr s32 WrongArgument = static_cast<s32>(0x80D11000u);
constexpr s32 FlipQueueFull = static_cast<s32>(0x80D11081u);
constexpr s32 ValidationOff = static_cast<s32>(0x80D13FFFu);
constexpr s32 CaptureToolMissing = static_cast<s32>(0x80D15001u);
constexpr s32 CaptureFailed = static_cast<s32>(0x80D1500Fu);
constexpr s32 WrongPipe = static_cast<s32>(0x80D17000u);
constexpr s32 WrongQueue = static_cast<s32>(0x80D17001u);
constexpr s32 WrongRingSize = static_cast<s32>(0x80D17002u);
constexpr s32 WrongRingAddress = static_cast<s32>(0x80D17003u);
constexpr s32 WrongReadPointer = static_cast<s32>(0x80D17004u);
constexpr s32 NotAvailable = static_cast<s32>(0x8EEE00FFu); ///< what only a development console has

/// The answer to a call that is accepted when `good` holds.
[[nodiscard]] constexpr s32 When(bool good) { return good ? Ok : Refused; }

constexpr u32 SetupWords = 0x100;             ///< the room the driver's start state takes in a command buffer (words)
constexpr u32 LargestBufferBytes = 0x3ffffc;  ///< of one command buffer in a submit

/// Stage numbers of the indirect draw calls.
enum Stage : u32 { Compute, Pixel, Vertex, Geometry, Export, Hull, Local, StageCount };

[[nodiscard]] constexpr bool DrawFlags(u32 flags) { return (flags & 0x1ffffffeu) == 0; }
[[nodiscard]] constexpr bool IndexAddress(u64 address) { return address != 0 && (address & 1) == 0; }
/// The first user words the driver would put the vertex and the instance offset into.
[[nodiscard]] constexpr bool OffsetWords(u32 vertex, u32 instance) { return vertex < 0x10 && instance < 0x10; }
/// Indexed draws with several records take only the stages that read vertices.
[[nodiscard]] constexpr bool ReadsVertices(u32 stage) { return stage == Vertex || stage == Export || stage == Local; }

/// A shader record: `words` of command room, the stage's register words (word 1 is the high half of the program address, always 0) and the allowed modifier bits.
[[nodiscard]] constexpr bool ShaderRecord(const u32* commands, u32 words, u32 least_words, const u32* registers, u32 modifier = 0, u32 forbidden = 0) {
    return commands != nullptr && words >= least_words && registers != nullptr && (modifier & forbidden) == 0 && registers[1] == 0;
}
constexpr u32 ForbiddenModifier = 0xfcfffc3fu;
constexpr u32 ForbiddenModifierCompute = 0xfffffc3fu;

/// The room (words) a debug marker with this text takes; a coloured one is 4 bytes longer.
[[nodiscard]] constexpr u32 MarkerWords(std::string_view text, bool coloured) {
    const size_t length = text.size() + (coloured ? 4 : 0);
    return static_cast<u32>(((length + 8) >> 2) + ((length + 0xc) >> 3) * 2 + 2);
}

/// Geometry ring sizes: 4 to 8 MB in steps of 1 MB.
[[nodiscard]] constexpr bool GeometryRing(u32 bytes) { return bytes >= 0x400000 && bytes <= 0x800000 && (bytes & 0xfffff) == 0; }

/// The checks on a compute queue the game sets up; Ok when it may be used.
[[nodiscard]] constexpr s32 ComputeQueue(u32 pipe, u32 queue, u64 ring_address, u32 ring_words, u64 read_pointer) {
    if (pipe >= 7) return WrongPipe; // the eighth belongs to the console's system
    if (queue >= 8) return WrongQueue;
    if (ring_address % 256 != 0) return WrongRingAddress;
    if (ring_words == 0 || (ring_words & (ring_words - 1)) != 0) return WrongRingSize;
    if (read_pointer % 4 != 0) return WrongReadPointer;
    return Ok;
}

/// The last 64 words of a frame's last command buffer hold the game's own note "prepare the flip" (written by the game, never by us): its first word, then the kind,
/// then for some kinds an address (two words) and a value.
constexpr size_t FlipNoteWords = 64;
constexpr u32 FlipNoteStart = 0xc03e1000u;
enum FlipKind : u32 {
    FlipPlain = 0x68750777u,
    FlipLabel = 0x68750778u,             ///< also write a value after the flip
    FlipInterrupt = 0x68750780u,         ///< also raise the end-of-frame interrupt
    FlipInterruptLabel = 0x68750781u,    ///< both, as one signal
};
struct FlipNote {
    bool found{};
    u32 kind{};
    bool has_label{};
    bool has_signal{};
    u64 address{}; ///< of the label or of the signal's value; 0 for a signal that is only the interrupt
    u32 value{};
};
[[nodiscard]] constexpr FlipNote ReadFlipNote(std::span<const u32, FlipNoteWords> words) {
    FlipNote note;
    note.found = words[0] == FlipNoteStart;
    note.kind = words[1];
    note.has_label = note.kind == FlipLabel;
    note.has_signal = note.kind == FlipInterrupt || note.kind == FlipInterruptLabel;
    if (note.kind == FlipLabel || note.kind == FlipInterruptLabel) {
        // the signal's address has 16 bits in its high word, the label's 32
        const u64 high = note.has_signal ? words[3] & 0xffffu : words[3];
        note.address = (words[2] & 0xfffffffcu) | (high << 32);
        note.value = words[4];
    }
    return note;
}

} // namespace Core::DriverRules
