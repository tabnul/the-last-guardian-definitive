// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Debug readings of single game objects.

#include <algorithm>
#include <array>
#include <set>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include "arico/diag/native_debug_server.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/readbacks.h"
#include "arico/diag/game_watch.h"

namespace Core::NativeDraw {

namespace {

/// The game can ask that draws and dispatches are left out depending on an earlier answer (predication). We do not follow that: they always run. Any such request is
/// logged with its caller and the scene (user/log/open_items_hits.txt).
u64 PS4_SYSV_ABI OpenItemPredication(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a2, (void)a3, (void)a4, (void)a5;
    Guarded([&]() -> u64 {
        Core::RareEvents::OpenItem("Q1", fmt::format("predication call from {:#x} (args {:#x} {:#x}): predicated draws are always drawn", Binding::GameAddressOf(ret), a0, a1));
        return 0;
    });
    return 0;
}
/// Called when the game reads back its fur results: it writes them with plain stores into the memory of four buffers. If we draw one of those from our own device
/// copy, the writes never reach the card (stale fur). Logged once per buffer that is seen with a device copy.
u64 PS4_SYSV_ABI OpenItemFurResults(u64 fur, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    (void)a1, (void)a2, (void)a3, (void)a4, (void)a5, (void)ret;
    if (!IsHeapPointer(fur)) {
        return 0;
    }
    Guarded([&]() -> u64 {
        const auto memory_of = [](u64 b) -> u64 {
            const u64 buffer = Rd<u64>(b + offsetof(Binding::GpuBufferObject, buffer));
            const bool own = buffer == 0 || Rd<u32>(b + offsetof(Binding::GpuBufferObject, kind)) - 1u < 2u;
            const u64 cell = own ? b + offsetof(Binding::GpuBufferObject, memory) : Rd<u64>(buffer + offsetof(Binding::GraphicsView, owner_link)) + offsetof(Binding::GraphicsTexture, memory);
            return IsHeapPointer(cell) ? Rd<u64>(cell) : 0;
        };
        const u64 owner = Rd<u64>(fur + offsetof(Binding::FurSimulation, readback));
        const std::array<std::pair<const char*, u64>, 4> buffers{{{"results", Rd<u64>(fur + offsetof(Binding::FurSimulation, results))},
                                                                  {"second results", Rd<u64>(fur + offsetof(Binding::FurSimulation, second_results))},
                                                                  {"readback of the first channel", IsHeapPointer(owner) ? Rd<u64>(owner + offsetof(Binding::FurReadback, results[0])) : 0},
                                                                  {"readback of the second channel", IsHeapPointer(owner) ? Rd<u64>(owner + offsetof(Binding::FurReadback, results[1])) : 0}}};
        static std::mutex m;
        static std::set<u64> logged;
        for (const auto& [what, b] : buffers) {
            if (!IsHeapPointer(b)) {
                continue;
            }
            const u64 memory = memory_of(b);
            const u64 size = std::max<u64>(Rd<u32>(b + offsetof(Binding::GpuBufferObject, memory_size)), 16);
            if (memory == 0 || !Core::Vkb::BufferHasDeviceCopy(memory, size)) {
                continue;
            }
            {
                std::scoped_lock lock{m};
                if (!logged.insert(b).second) {
                    continue;
                }
            }
            Core::RareEvents::OpenItem("N94b", fmt::format("fur object {:#x}: buffer {} {:#x} (memory {:#x}, {} bytes) is drawn from our device copy; the fur code's plain writes "
                                                           "into its memory do not reach the GPU",
                                                           fur, what, b, memory, size));
        }
        return 0;
    });
    return 0;
}

} // namespace

u64 FindWatchHandler(const std::string& name) {
    if (name == "open_item_predication") {
        return reinterpret_cast<u64>(&OpenItemPredication);
    }
    if (name == "open_item_fur_results") {
        return reinterpret_cast<u64>(&OpenItemFurResults);
    }
    return 0;
}

} // namespace Core::NativeDraw
