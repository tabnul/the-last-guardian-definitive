// SPDX-License-Identifier: GPL-2.0-or-later
// Where the frame's copies of the object constants (SlotRingCopy, native_draw.cpp) lie, and whether they are checked (issue 81). Both live:
// /test_delay?slot_vram=0|1 and /test_delay?slot_check=0|1.
// vram:  1 = in the frame ring in graphics memory, so a draw binds the copy itself; 0 = in normal memory (before issue 81), so every draw copies it once more.
// check: 1 = every copy is compared with its slot before the next call (a test tool: it reads the copies back, which is very slow from graphics memory: use it with vram 0).
#pragma once
#include <atomic>
#include <cstdlib>
namespace Core::SlotBlocks {
inline bool AtStart(const char* name, bool otherwise) {
    const char* e = std::getenv(name);
    return e != nullptr && *e != 0 ? *e == '1' : otherwise;
}
inline const bool check_at_start = AtStart("TLG_SLOT_RING_CHECK", false);
inline const bool vram_at_start = AtStart("TLG_SLOT_RING_VRAM", !check_at_start);
inline std::atomic<bool> check{check_at_start}, vram{vram_at_start};
/// Frozen-moment test only (/test_delay?slot_again=1 with freeze_sim=1): the blocks of the moment that is drawn again are copied afresh, to where `vram` says now
inline std::atomic<bool> again{false};
} // namespace Core::SlotBlocks
