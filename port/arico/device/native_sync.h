// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>
#include <array>
#include <span>

#include "base/types.h"

/// Synchronization records: what a fence, a wait, a label write and a CP DMA copy do, built by the hooks of the engine functions that write them (typed producers).
///
/// What the engine does with them (read in the game program, 2026-10-30):
///  - `FenceEop`: takes 8 bytes of the frame ring, stores 0x11 there, writes an end-of-pipe packet that stores 0x10 there when the GPU has finished all earlier
///    work, and returns the address; the CPU polls it until it reads 0x10. That is a `Fence` with an immediate 32 bit value.
///  - `SubmitAndFlip`: an end-of-pipe write of the frame's fence value before the submit and one with the interrupt bit after it, then the
///    flip through the console's graphics driver.
///  - the barrier units around transitions (end-of-pipe, wait on the label, cache acquire) only order the GPU against itself and are taken out before they get here.
namespace Core::NativeSync {

enum class Source : u8 {
    None,         ///< no data is written (an interrupt only)
    Immediate32,  ///< the low 32 bits of `value`
    Immediate64,  ///< `value`
    GpuClock,     ///< the GPU clock at the time of the signal
    PerfCounter,  ///< the GPU performance counter at the time of the signal
    GdsCopy,      ///< release memory only: `gds_dwords` dwords of GDS from byte `gds_index` to `address`
};

/// An end-of-pipe signal: graphics end-of-pipe event write or compute release memory.
struct Fence {
    u64 address{};
    u64 value{};
    Source source{Source::None};
    bool interrupt{};     ///< raise the interrupt of the queue after the write
    bool valid{true};     ///< false: a combination of fields the game never used (not executed, reported as a rare event)
    u16 gds_index{};
    u16 gds_dwords{};

    [[nodiscard]] u32 Bytes() const noexcept {
        return source == Source::Immediate32 ? 4u : source == Source::Immediate64 ? 8u : 0u;
    }

    /// Runs the signal: `write(void* address, u64 data, u32 bytes)` for the data, then `irq()` for the interrupt, `gds_to_mem(address, gds_index, dwords)` for a GDS copy.
    template <typename Write, typename Irq, typename Gds>
    void Signal(Write&& write, Irq&& irq, Gds&& gds_to_mem) const {
        switch (source) {
        case Source::None:
            break;
        case Source::Immediate32:
            write(reinterpret_cast<void*>(address), value & 0xffffffffull, 4u);
            break;
        case Source::Immediate64:
            write(reinterpret_cast<void*>(address), value, 8u);
            break;
        case Source::GpuClock:
            write(reinterpret_cast<void*>(address), GpuClock64(), 8u);
            break;
        case Source::PerfCounter:
            write(reinterpret_cast<void*>(address), GpuPerfCounter(), 8u);
            break;
        case Source::GdsCopy:
            gds_to_mem(static_cast<VAddr>(address), gds_index, gds_dwords);
            break;
        }
        if (interrupt) {
            irq();
        }
    }
    template <typename Write, typename Irq>
    void Signal(Write&& write, Irq&& irq) const {
        Signal(write, irq, [](VAddr, u16, u16) {});
    }

    static u64 GpuClock64();
    static u64 GpuPerfCounter();
};

/// A CP DMA copy or fill.
struct DmaCopy {
    enum class Kind : u8 { FillGds, MemoryToGds, FillGuest, GdsToMemory, MemoryToMemory, Ignored, Unknown };
    Kind kind{Kind::Unknown};
    u64 destination{}; ///< a guest address, or a GDS byte offset
    u64 source{};      ///< a guest address, or a GDS byte offset
    u32 fill{};        ///< the fill value
    u32 bytes{};
};

} // namespace Core::NativeSync
