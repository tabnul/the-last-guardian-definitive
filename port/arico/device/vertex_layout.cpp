// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/vertex_layout.h"

#include <array>
#include <cstring>

#include "arico/formats/descriptors.h"
#include "base/guest_memory.h"
#include "base/game.h"
#include "base/log.h"

namespace Core::Program {
namespace {

/// `count` bits of `word` from bit `first` up
constexpr u32 Bits(u32 word, u32 first, u32 count) {
    return (word >> first) & ((1u << count) - 1u);
}

/// Far more than any fetch code has (a layout has at most 16 attributes): a run through memory that is no code ends here
constexpr u32 MostWords = 512;

// The operation numbers fetch code uses, per kind of instruction
constexpr u32 JumpBack = 32;        // scalar, one source: go to an address in registers
constexpr u32 LoadFourWords = 2;    // scalar memory read: four words
constexpr u32 AddWhole = 37;        // vector, two sources: whole number add
constexpr u32 CopyWord = 1;         // vector, one source: copy
constexpr u32 WaitForReads = 12;    // scalar, no source: wait
constexpr u32 ConstantOne = 242;    // source number of the constant 1.0

} // namespace

bool ReadVertexLayout(const u32* code, VertexLayout& out) {
    struct Table {
        u8 offset; ///< words into the table
        u8 pair;   ///< the register pair with the table's address
    };
    std::array<Table, 128> loaded{}; // per scalar register: the descriptor that was loaded into it

    out = {};
    u32 at = 0;
    const auto refuse = [&](const char* what) {
        LOG_ERROR(Render_Vulkan, "fetch code at {}: {} (word {}: {:#010x}): the draw has no vertex layout", static_cast<const void*>(code), what, at - 1,
                  code[at - 1]);
        out = {};
        return false;
    };
    while (at < MostWords) {
        const u32 word = code[at++];
        if (Bits(word, 23, 9) == 0b101111101) {
            if (Bits(word, 8, 8) != JumpBack) {
                return refuse("not the jump back to the shader");
            }
            out.size = at * sizeof(u32);
            return true;
        }
        if (Bits(word, 23, 9) == 0b101111111) {
            if (Bits(word, 16, 7) != WaitForReads) {
                return refuse("not a wait");
            }
            continue;
        }
        if (Bits(word, 27, 5) == 0b11000) {
            if (Bits(word, 22, 5) != LoadFourWords) {
                return refuse("not the load of a buffer descriptor");
            }
            loaded[Bits(word, 15, 7)] = {.offset = static_cast<u8>(Bits(word, 0, 8)), .pair = static_cast<u8>(Bits(word, 9, 6) * 2)};
            continue;
        }
        const u32 kind = Bits(word, 26, 6);
        const bool typed = kind == 0b111010; // the instruction has a format of its own
        if (typed || kind == 0b111000) {
            const u32 second = code[at++];
            const u32 last_element = typed ? Bits(word, 16, 3) : Bits(word, 18, 7); // operations 0 to 3 load 1 to 4 elements
            if (last_element > 3) {
                return refuse("not the load of an attribute");
            }
            const Table& table = loaded[Bits(second, 16, 5) * 4]; // (its registers are counted in fours)
            out.attributes.push_back(VertexAttribute{
                .dest_vgpr = static_cast<u8>(Bits(second, 8, 8)),
                .num_elements = static_cast<u8>(last_element + 1),
                .sgpr_base = table.pair,
                .dword_offset = table.offset,
                .instance_data = static_cast<u8>(Bits(second, 0, 8)),
                .inst_offset = static_cast<u8>(Bits(word, 0, 12)),
                .data_format = static_cast<u8>(typed ? Bits(word, 19, 4) : 0),
                .num_format = static_cast<u8>(typed ? Bits(word, 23, 3) : 0),
            });
            continue;
        }
        const u32 source = Bits(word, 0, 9);
        const u32 target = Bits(word, 17, 8);
        if (Bits(word, 25, 7) == 0b0111111) {
            if (Bits(word, 9, 8) != CopyWord || source != ConstantOne) {
                return refuse("a copy that is not the constant 1.0");
            }
            LOG_WARNING(Render_Vulkan, "fetch code at {}: register {} = 1.0, not carried over", static_cast<const void*>(code), target);
            continue;
        }
        // the start values of a draw: the vertex number is in register 0, the instance number in register 3
        if (Bits(word, 31, 1) == 0 && Bits(word, 25, 6) == AddWhole && source < 16 && Bits(word, 9, 8) == target && (target == 0 || target == 3)) {
            (target == 0 ? out.vertex_offset_sgpr : out.instance_offset_sgpr) = static_cast<s8>(source);
            continue;
        }
        return refuse("not an instruction of fetch code");
    }
    return refuse("it does not end");
}

Ps4Layout::Buffer VertexAttribute::GetSharp(const StageInfo& info) const {
    auto buffer = info.ReadUdReg<Ps4Layout::Buffer>(sgpr_base, dword_offset);
    buffer.base_address += inst_offset;
    if (data_format != 0) {
        buffer.data_format = data_format;
        buffer.num_format = num_format;
    }
    return buffer;
}

const u32* FetchCodeOf(const StageInfo& info, u32 user_register) {
    const u32* code = nullptr;
    std::memcpy(&code, &info.user_data[user_register], sizeof(code));
    return code;
}

bool VertexLayoutOf(const StageInfo& info, VertexLayout& out) {
    if (!info.has_fetch_shader) {
        return false;
    }
    if (listed_layout != nullptr) [[unlikely]] {
        out = *listed_layout;
        return true;
    }
    out = {};
    const u32* code = FetchCodeOf(info, info.fetch_shader_sgpr_base);
    // In the shader tool the recorded memory answers (guest_valid_hook, info.h).
    // A18 level 7 (2026-12-01 fix): the engine's fetch code is allocated in our arena, which the PS4 memory manager does not know: without the
    // arena check every draw with an input layout lost its pipeline (title text, title brightness, Trico's eyes)
    const u64 address = reinterpret_cast<u64>(code);
    const bool readable = guest_valid_hook != nullptr
                              ? guest_valid_hook(code, sizeof(u32))
                              : IsOwnArena(address, sizeof(u32)) || Base::IsGameMemory(address, sizeof(u32));
    if (!readable || !ReadVertexLayout(code, out)) {
        return false; // not readable: the game freed the code or never set it
    }
    if (guest_read_hook != nullptr) [[unlikely]] {
        guest_read_hook(code, code, out.size); // a shader recipe is being recorded: the code as far as it was read
    }
    return true;
}

} // namespace Core::Program
