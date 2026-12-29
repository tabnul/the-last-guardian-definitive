// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/hook_calls.h"
#include "arico/device/work_counters.h"

namespace Core::Device::Hooks {
namespace {
constexpr u64 Handled = 0x8000000000000000ull; // the game's own function is not run
}

u64 PS4_SYSV_ABI OcclusionBegin(u64 context, u64 address, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (address == 0) {
        return NativeDraw::NothingToDo("the start of an occlusion query", ret);
    }
    (void)Route(
        Call::BeginOcclusionQuery, [&] { return Current().BeginOcclusionQuery(GraphicsQueue, address); });
    return Handled;
}

u64 PS4_SYSV_ABI OcclusionEnd(u64 context, u64 address, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (address == 0) {
        return NativeDraw::NothingToDo("the end of an occlusion query", ret);
    }
    (void)Route(
        Call::EndOcclusionQuery, [&] { return Current().EndOcclusionQuery(GraphicsQueue, address); });
    return Handled;
}

} // namespace Core::Device::Hooks
