// SPDX-License-Identifier: GPL-2.0-or-later
// The PS4 C library's qsort (libc.prx) swaps two elements byte by byte: an entry of a draw list (16 bytes) takes 16 rounds of a loop. The draw lists of every view, the animation's and
// the particles' lists go through it, some 0.2 ms a picture in the heaviest scene. The game's comparisons never say "equal", so the order of equal entries hangs on the exact steps of
// this very algorithm: it stays the library's, only its loops that swap (seven) or rotate (one) elements take 8 bytes a round when the element's size allows it. Same steps, same bytes.
// TLG_TRIMS bit 256 (default on, live). /sort_check sorts random lists both ways and compares every byte.

#include "arico/binding/native_sort_swaps.h"

#include <array>
#include <cstring>
#include <random>
#include <vector>
#include <nlohmann/json.hpp>
#include <xbyak/xbyak.h>

#include "base/log.h"
#include "arico/diag/native_debug_server.h"
#include "arico/binding/native_guest.h"
#include "arico/diag/trims.h"

namespace Core {
bool EmitInTrampolineArea(const void* code_ptr, const std::function<bool(Xbyak::CodeGenerator&)>& emit);
}

namespace Core::SortSwaps {
namespace {
struct Loop {
    u32 at;               ///< (game address) the loop's first instruction; the index is 0 there, the round counter 1
    int a, b, size, temp; ///< registers: the two elements, the size, the loop's own scratch
    std::array<u8, 32> bytes;
    u32 length;
};
constexpr u32 Rotate = 0x06b4f3e0; ///< the loop that rotates three elements: r15 to rbx, r12 to r15, rbx to r12
const Loop loops[] = {
    {0x06b4e9b0, Xbyak::Operand::R15, Xbyak::Operand::RSI, Xbyak::Operand::R13, Xbyak::Operand::RDX, {0x41, 0x8a, 0x14, 0x0f, 0x8a, 0x1c, 0x0e, 0x41, 0x88, 0x1c, 0x0f, 0x88, 0x14, 0x0e, 0x89, 0xc1, 0xff, 0xc0, 0x4c, 0x39, 0xe9, 0x72, 0xe9}, 23},
    {0x06b4eab0, Xbyak::Operand::R8, Xbyak::Operand::RSI, Xbyak::Operand::R13, Xbyak::Operand::RDX, {0x41, 0x8a, 0x14, 0x08, 0x8a, 0x1c, 0x0e, 0x41, 0x88, 0x1c, 0x08, 0x88, 0x14, 0x0e, 0x89, 0xc1, 0xff, 0xc0, 0x4c, 0x39, 0xe9, 0x72, 0xe9}, 23},
    {0x06b4ec00, Xbyak::Operand::R12, Xbyak::Operand::RSI, Xbyak::Operand::R13, Xbyak::Operand::RDX, {0x41, 0x8a, 0x14, 0x0c, 0x8a, 0x1c, 0x0e, 0x41, 0x88, 0x1c, 0x0c, 0x88, 0x14, 0x0e, 0x89, 0xc1, 0xff, 0xc0, 0x4c, 0x39, 0xe9, 0x72, 0xe9}, 23},
    {0x06b4ed70, Xbyak::Operand::R12, Xbyak::Operand::R8, Xbyak::Operand::R13, Xbyak::Operand::RDX, {0x41, 0x8a, 0x14, 0x0c, 0x41, 0x8a, 0x1c, 0x08, 0x41, 0x88, 0x1c, 0x0c, 0x41, 0x88, 0x14, 0x08, 0x89, 0xc1, 0xff, 0xc0, 0x4c, 0x39, 0xe9, 0x72, 0xe7}, 25},
    {0x06b4edd0, Xbyak::Operand::R8, Xbyak::Operand::R15, Xbyak::Operand::R13, Xbyak::Operand::RDX, {0x41, 0x8a, 0x14, 0x08, 0x41, 0x8a, 0x1c, 0x0f, 0x41, 0x88, 0x1c, 0x08, 0x41, 0x88, 0x14, 0x0f, 0x89, 0xc1, 0xff, 0xc0, 0x4c, 0x39, 0xe9, 0x72, 0xe7}, 25},
    {0x06b4f0c0, Xbyak::Operand::R15, Xbyak::Operand::RSI, Xbyak::Operand::R13, Xbyak::Operand::RDX, {0x41, 0x8a, 0x14, 0x0f, 0x8a, 0x1c, 0x0e, 0x41, 0x88, 0x1c, 0x0f, 0x88, 0x14, 0x0e, 0x89, 0xc1, 0xff, 0xc0, 0x4c, 0x39, 0xe9, 0x72, 0xe9}, 23},
    {0x06b4f3e0, Xbyak::Operand::R15, Xbyak::Operand::RBX, Xbyak::Operand::RCX, Xbyak::Operand::RDX, {0x41, 0x8a, 0x14, 0x07, 0x40, 0x8a, 0x34, 0x03, 0x88, 0x14, 0x03, 0x41, 0x8a, 0x14, 0x04, 0x41, 0x88, 0x14, 0x07, 0x41, 0x88, 0x34, 0x04, 0x89, 0xf8, 0xff, 0xc7, 0x48, 0x39, 0xc8, 0x72, 0xe0}, 32},
    {0x06b4f5a0, Xbyak::Operand::R12, Xbyak::Operand::R9, Xbyak::Operand::R14, Xbyak::Operand::RDI, {0x41, 0x8a, 0x3c, 0x0c, 0x41, 0x8a, 0x1c, 0x09, 0x41, 0x88, 0x1c, 0x0c, 0x41, 0x88, 0x3c, 0x09, 0x89, 0xc1, 0xff, 0xc0, 0x4c, 0x39, 0xf1, 0x72, 0xe7}, 25},
};
u32 patched = 0;
u64 qsort_at = 0;

bool Patch(u64 base, const Loop& l) {
    using namespace Xbyak::util;
    u8* const at = reinterpret_cast<u8*>(base + (l.at - 0x1000000u));
    if (std::memcmp(at, l.bytes.data(), l.length) != 0) {
        return false;
    }
    const u8* stub = nullptr;
    const bool emitted = EmitInTrampolineArea(at, [&](Xbyak::CodeGenerator& c) {
        stub = c.getCurr<const u8*>();
        const bool rotate = l.at == Rotate;
        const Xbyak::Reg64 a(l.a), b(l.b), size(l.size), temp(l.temp), index = rotate ? rax : rcx, count = rotate ? rdi : rax;
        Xbyak::Label words, bytes;
        c.mov(count, reinterpret_cast<u64>(&Trims::bits));
        c.test(dword[count], u32{Trims::SortWords});
        c.jz(bytes);
        c.test(size, 7);
        c.jnz(bytes);
        c.L(words);
        if (rotate) {
            c.mov(rdx, ptr[r15 + index]);
            c.mov(rsi, ptr[rbx + index]);
            c.mov(ptr[rbx + index], rdx);
            c.mov(rdx, ptr[r12 + index]);
            c.mov(ptr[r15 + index], rdx);
            c.mov(ptr[r12 + index], rsi);
        } else {
            c.mov(temp, ptr[a + index]);
            c.mov(count, ptr[b + index]);
            c.mov(ptr[a + index], count);
            c.mov(ptr[b + index], temp);
        }
        c.add(index, 8);
        c.cmp(index, size);
        c.jb(words);
        c.lea(count.cvt32(), ptr[index + 1]); // (as the library's loop leaves it)
        c.jmp(at + l.length, Xbyak::CodeGenerator::T_NEAR);
        c.L(bytes);
        c.mov(count.cvt32(), 1);
        c.db(l.bytes.data(), l.length); // (its jump goes back to its own first instruction)
        c.jmp(at + l.length, Xbyak::CodeGenerator::T_NEAR);
        return true;
    });
    const s64 rel = reinterpret_cast<s64>(stub) - reinterpret_cast<s64>(at + 5);
    if (!emitted || rel < INT32_MIN || rel > INT32_MAX) {
        return false;
    }
    const s32 rel32 = static_cast<s32>(rel);
    at[0] = 0xe9;
    std::memcpy(at + 1, &rel32, 4);
    std::memset(at + 5, 0x90, l.length - 5);
    return true;
}

int PS4_SYSV_ABI NeverEqual(u64 a, u64 b) {
    return NativeGuest::R<u16>(a) < NativeGuest::R<u16>(b) ? 1 : -1;
}
int PS4_SYSV_ABI ThreeWay(u64 a, u64 b) {
    return static_cast<int>(NativeGuest::R<u16>(a)) - static_cast<int>(NativeGuest::R<u16>(b));
}
nlohmann::json Check() {
    std::mt19937 rng{20261229};
    u64 lists = 0, different = 0, elements = 0;
    const u32 before = Trims::bits.load();
    for (const u32 size : {2u, 4u, 7u, 8u, 12u, 16u, 24u, 32u, 40u, 48u, 56u, 63u, 64u, 72u}) {
        for (const u32 n : {0u, 1u, 2u, 3u, 5u, 9u, 17u, 31u, 32u, 33u, 40u, 41u, 64u, 100u, 333u, 1000u, 3000u}) {
            for (u32 kind = 0; kind < 6; ++kind) { // random, many equal, sorted, sorted backwards; the last two with a comparison that can say "equal"
                std::vector<u8> start(static_cast<std::size_t>(n) * size + 1);
                for (u32 i = 0; i < n; ++i) {
                    for (u32 k = 0; k < size; ++k) {
                        start[static_cast<std::size_t>(i) * size + k] = static_cast<u8>(rng());
                    }
                    const u16 key = static_cast<u16>(kind == 1 || kind == 4 ? rng() % 7 : kind == 2 ? i : kind == 3 ? n - i : rng());
                    std::memcpy(&start[static_cast<std::size_t>(i) * size], &key, 2);
                }
                std::vector<u8> old_way = start, new_way = start;
                const u64 order = kind < 4 ? reinterpret_cast<u64>(&NeverEqual) : reinterpret_cast<u64>(&ThreeWay);
                const auto sort = reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(qsort_at);
                Trims::bits.fetch_and(~u32{Trims::SortWords});
                sort(reinterpret_cast<u64>(old_way.data()), n, size, order);
                Trims::bits.fetch_or(u32{Trims::SortWords});
                sort(reinterpret_cast<u64>(new_way.data()), n, size, order);
                ++lists, elements += n, different += old_way != new_way;
            }
        }
    }
    Trims::bits.store(before);
    return {{"loops_patched", patched}, {"lists", lists}, {"elements", elements}, {"different", different}};
}
} // namespace

void Install(u64 base) {
    for (const Loop& l : loops) {
        patched += Patch(base, l);
    }
    qsort_at = NativeGuest::Global(0x024bd948); // (the eboot's import)
    LOG_INFO(Core, "sort: {} of {} swap loops of the C library take 8 bytes a round", patched, std::size(loops));
    if (patched != std::size(loops)) {
        LOG_WARNING(Core, "sort: only {} of {} swap loops of the C library are as expected (another libc.prx?); the others stay as they are", patched, std::size(loops));
    }
    DebugServer::Register("/sort_check", "sorts random lists with the C library's own swaps and with ours and compares every byte", [](const DebugServer::Params&) -> nlohmann::json { return Check(); });
}
} // namespace Core::SortSwaps
