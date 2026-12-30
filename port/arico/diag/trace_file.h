// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <string>
#include <vector>

#include "base/types.h"

/// The file one recorded frame is kept in (tools/replay/README.md): a header, then blocks. Every number is little-endian, as on every machine the game runs on.
///
///     header: Header, 32 bytes
///     block:  BlockHead, 24 bytes, then `bytes` bytes of contents, filled up with zeros to a multiple of 8
///
/// The blocks stand in the order the replay needs them. The last one is End, with the number of blocks before it: a file without it was cut off.
/// Any change to what a block holds needs a new Version; there is no reader for old versions (record the frame again).
namespace Core::Trace {

constexpr std::array<char, 8> Magic{'A', 'R', 'I', 'C', 'O', 'T', 'R', 'C'};
constexpr u32 Version = 3;

struct Header {
    std::array<char, 8> magic{};
    u32 version{};
    u32 header_bytes{};
    u64 frame{};    ///< the game's frame number
    u64 reserved{}; ///< zero
};
static_assert(sizeof(Header) == 32);

enum class Block : u32 {
    Info = 1,   ///< text: the graphics card and driver it was recorded on, one "name=value" a line
    Object,     ///< an object as the game described it, before its first use in the frame
    Memory,     ///< bytes of game memory
    Texture,    ///< contents of a texture
    Program,    ///< a translated shader pair, or a compute shader, with its pipeline
    Counters,   ///< the memory all counters share
    Call,       ///< a call on the device interface
    Picture,    ///< the finished picture of the frame as the game's card made it
    Look,       ///< what our antialiasing changed about the calls that follow: how pictures are read, the shift of the view, a draw that is left out
    Scene,      ///< the picture of the 3D scene just before our antialiasing went over it; laid out as Picture
    Smoothed,   ///< the same texture just after it, which the rest of the frame goes on with; laid out as Texture
    End,        ///< u64: how many blocks came before it
};
[[nodiscard]] const char* Name(Block kind);

struct BlockHead {
    Block kind{};
    u32 check{}; ///< Crc32 of the contents
    u64 bytes{}; ///< of the contents
    u64 number{}; ///< counts up from 0
};
static_assert(sizeof(BlockHead) == 24);

/// The usual CRC-32 (as zip and png have it)
[[nodiscard]] u32 Crc32(const void* data, u64 bytes, u32 before = 0);

struct Record {
    Block kind{};
    std::vector<u8> bytes;
};

/// Writes the whole file; the End block is added here. Under another name first, so that a file with the right name is always whole. False: `error` says why.
[[nodiscard]] bool WriteFile(const std::string& path, u64 frame, const std::vector<Record>& records, std::string& error);

} // namespace Core::Trace
