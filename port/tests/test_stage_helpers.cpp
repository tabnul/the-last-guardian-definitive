// SPDX-License-Identifier: GPL-2.0-or-later
// What the game does itself around a shader the tool built: reading the fetch code (arico/device/vertex_layout.h), running the walk of the resource tables
// (arico/device/table_walk.h) and the small stages it adds (arico/vk/vk_extra_stages.h).
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif

#include "arico/device/table_walk.h"
#include "arico/device/vertex_layout.h"
#include "arico/vk/vk_extra_stages.h"

using namespace Core::Vkb;

namespace {

constexpr u32 LoadTable(u32 target, u32 pair, u32 words) {
    return 0b11000u << 27 | 2u << 22 | target << 15 | (pair / 2) << 9 | 1u << 8 | words;
}
constexpr u32 AddStart(u32 vector, u32 scalar) {
    return 37u << 25 | vector << 17 | vector << 9 | scalar;
}
constexpr u32 Wait = 0b101111111u << 23 | 12u << 16;
constexpr u32 JumpBack = 0b101111101u << 23 | 32u << 8;
constexpr u32 Load(u32 elements, u32 bytes) {
    return 0b111000u << 26 | (elements - 1) << 18 | 1u << 13 | bytes;
}
constexpr u32 LoadTyped(u32 elements, u32 data_format, u32 num_format) {
    return 0b111010u << 26 | num_format << 23 | data_format << 19 | (elements - 1) << 16 | 1u << 13;
}
constexpr u32 LoadTo(u32 vector, u32 table, u32 step) {
    return 128u << 24 | (table / 4) << 16 | vector << 8 | step;
}

void FetchCode() {
    const std::array code{AddStart(0, 5),  AddStart(3, 6),  LoadTable(8, 2, 0),  LoadTable(12, 2, 4), Wait,    Load(4, 0), LoadTo(4, 8, 0),
                          Load(2, 12),     LoadTo(8, 12, 3), LoadTable(8, 2, 16), Wait,                LoadTyped(3, 13, 7), LoadTo(12, 8, 1), JumpBack, 0u};
    Core::Program::VertexLayout layout;
    assert(Core::Program::ReadVertexLayout(code.data(), layout));
    assert(layout.size == (code.size() - 1) * sizeof(u32) && !layout.Empty());
    assert(layout.vertex_offset_sgpr == 5 && layout.instance_offset_sgpr == 6);
    assert(layout.attributes.size() == 3);
    assert((layout.attributes[0] == Core::Program::VertexAttribute{4, 4, 2, 0, 0, 0, 0, 0}));
    assert((layout.attributes[1] == Core::Program::VertexAttribute{8, 2, 2, 4, 3, 12, 0, 0}));
    assert((layout.attributes[2] == Core::Program::VertexAttribute{12, 3, 2, 16, 1, 0, 13, 7})); // the table loaded last into the same registers counts
    assert(layout.attributes[1].GetStepRate() == Core::Program::VertexAttribute::Plain);

    // the same layout from other code is the same layout
    Core::Program::VertexLayout other = layout;
    other.size = 4;
    assert(other == layout);

    // the game's memory can hold anything by the time it is read: no crash, no half layout
    for (const u32 wrong : {0x7fffffffu, 0b111000u << 26 | 4u << 18, 0b101111111u << 23, AddStart(1, 5), 0b11000u << 27, 0b0111111u << 25 | 1u << 9 | 128u}) {
        const std::array bad{AddStart(0, 5), LoadTable(8, 2, 0), Load(4, 0), LoadTo(4, 8, 0), wrong, JumpBack, JumpBack};
        assert(!Core::Program::ReadVertexLayout(bad.data(), layout));
        assert(layout.Empty() && layout.attributes.empty() && layout.vertex_offset_sgpr == -1);
    }
    const std::vector<u32> endless(4096, Wait);
    assert(!Core::Program::ReadVertexLayout(endless.data(), layout));
}

#ifdef _WIN32
LONG CALLBACK Fault(EXCEPTION_POINTERS* e) {
    return e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && Core::Program::TableWalk::OnFault(e, reinterpret_cast<void*>(e->ExceptionRecord->ExceptionInformation[1]))
               ? EXCEPTION_CONTINUE_EXECUTION
               : EXCEPTION_CONTINUE_SEARCH;
}
void CatchFaults() {
    AddVectoredExceptionHandler(1, Fault);
}
#else
void CatchFaults() {
    struct sigaction action{};
    action.sa_flags = SA_SIGINFO;
    action.sa_sigaction = [](int, siginfo_t* info, void* context) {
        if (!Core::Program::TableWalk::OnFault(context, info->si_addr)) {
            std::signal(SIGSEGV, SIG_DFL);
        }
    };
    sigaction(SIGSEGV, &action, nullptr);
}
#endif

void Walk() {
    // follow the pointer in the user data, copy two words of the table behind it
    const std::vector<u8> code{0x57,                   // push rdi
                               0x48, 0x8b, 0x7f, 0x08, // mov rdi, [rdi + 8]
                               0x44, 0x8b, 0x57, 0x04, // mov r10d, [rdi + 4]
                               0x44, 0x89, 0x16,       // mov [rsi], r10d
                               0x44, 0x8b, 0x17,       // mov r10d, [rdi]
                               0x44, 0x89, 0x56, 0x04, // mov [rsi + 4], r10d
                               0x5f, 0xc3};            // pop rdi; ret
    const Core::Program::TableWalk::Function walk = Core::Program::TableWalk::Keep(code);
    assert(walk != nullptr && Core::Program::TableWalk::CodeOf(walk) == code);
    const u32 table[2]{11, 22};
    struct {
        u64 unused = 0;
        const void* table;
    } user{0, table};
    u32 flat[2]{};
    walk(reinterpret_cast<const u32*>(&user), flat);
    assert(flat[0] == 22 && flat[1] == 11);

    // a table that is not there reads as zero, and the store still gets the code as it was made
    CatchFaults();
    user.table = reinterpret_cast<const void*>(0x10);
    walk(reinterpret_cast<const u32*>(&user), flat);
    assert(flat[0] == 0 && flat[1] == 0);
    assert(Core::Program::TableWalk::CodeOf(walk) == code);

    assert(Core::Program::TableWalk::Keep({}) == nullptr && Core::Program::TableWalk::CodeOf(nullptr).empty());
    assert(Core::Program::TableWalk::CodeOf(reinterpret_cast<Core::Program::TableWalk::Function>(&Walk)).empty());

    u8 zero[8];
    const auto size = [&](std::array<u8, 8> at) { return Core::Program::TableWalk::ZeroInstead(at.data(), zero); };
    assert(size({0x48, 0x8b, 0x3f}) == 3);                               // mov rdi, [rdi]
    assert(size({0x48, 0x8b, 0xbf, 0, 1, 0, 0}) == 7);                   // mov rdi, [rdi + 256]
    assert(size({0x46, 0x8b, 0x14, 0x17}) == 4);                         // mov r10d, [rdi + r10]
    assert(size({0x4a, 0x8b, 0x3c, 0x17}) == 4);                         // mov rdi, [rdi + r10]
    assert(size({0x44, 0x89, 0x16}) == 0 && size({0x90, 0x90, 0x90}) == 0); // a write, no read at all
}

void Stages() {
    const std::array<u32, 3> varyings{0, 2, 7};
    const std::array<ExtraStages::ClipDistance, 2> clip{{{1, 0}, {2, 3}}};
    const std::vector<std::vector<u32>> stages{ExtraStages::RectangleControl(varyings), ExtraStages::QuadControl(varyings), ExtraStages::CornerEvaluation(varyings),
                                               ExtraStages::RectangleControl({}),       ExtraStages::ClipPixels(clip),      ExtraStages::ClipPixels({})};
    const auto count = [](const std::vector<u32>& spirv, u32 operation, auto&& matches) {
        u32 found = 0;
        for (size_t at = 5; at < spirv.size(); at += spirv[at] >> 16) {
            assert(spirv[at] >> 16 != 0);
            found += (spirv[at] & 0xffff) == operation && matches(&spirv[at]);
        }
        return found;
    };
    for (const auto& spirv : stages) {
        assert(spirv.size() > 5 && spirv[0] == 0x07230203);
        assert(count(spirv, 15, [](const u32*) { return true; }) == 1); // one entry point
    }
    const auto location = [](const u32* w) { return w[2] == 30; };
    assert(count(stages[0], 71, location) == 6 && count(stages[1], 71, location) == 6 && count(stages[2], 71, location) == 6); // in and out
    assert(count(stages[3], 71, location) == 0 && count(stages[4], 71, location) == 2);
}

} // namespace

int main() {
    FetchCode();
    Walk();
    Stages();
    std::puts("stage helpers ok");
}
