// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstring>

#include "base/guest_memory.h"
#include "arico/diag/native_log.h"
#include "base/types.h"

/// The game's program in memory: where it was loaded, its graphics device, and safe reads of its objects.
namespace Core::NativeDraw {

void SetImageBase(VAddr base);
/// Load address of the game's main module (0 until known).
VAddr ImageBase();

/// The graphics device and two tables of the program the state of a draw is read through (all 0 until the program is known).
struct DeviceAddresses {
    u64 device{}; ///< JsDevice (global pointer in the eboot)
    u64 topology_table{};
    u64 depth_stencil_table{};
};
DeviceAddresses ResolveDevice();

/// Reads and writes of game memory: `offset` bytes into the object at `base`.
template <typename T>
inline T Rd(u64 base, u64 offset = 0) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(base + offset), sizeof(T));
    return value;
}
template <typename T>
inline void Wr(u64 base, u64 offset, T value) {
    std::memcpy(reinterpret_cast<void*>(base + offset), &value, sizeof(T));
}
template <typename T>
inline void Wr(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}

/// Argument `index` of those a game function gets on the stack; `stack` is where its caller put them.
template <typename T>
inline T StackArgument(u64 stack, u64 index) {
    return Rd<T>(stack, index * sizeof(u64));
}

/// Runs `fn(argument)` so that a fault inside it (a stale pointer in one of the game's objects) ends the call instead of the program; false when it faulted.
bool GuardedCall(void (*fn)(void*), void* argument);

using GuardedThunk = u64 (*)(void*);
u64 RunGuarded(GuardedThunk thunk, void* argument, bool* faulted);
extern std::atomic<u64> guarded_faults;
/// The same for a body that gives a value: 0 when it faulted.
template <typename F>
u64 Guarded(F&& body) {
    bool faulted = false;
    const u64 result = RunGuarded([](void* argument) -> u64 { return (*static_cast<F*>(argument))(); }, &body, &faulted);
    if (faulted) {
        if (guarded_faults.fetch_add(1) < 8) {
            TLG_LOG(CP, Warn, "native record builder: an engine object held a stale pointer, this draw's records are left out");
        }
        return 0;
    }
    return result;
}

/// A game function as a hook calls the original: six whole-number arguments.
using GuestFunction6 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64);

} // namespace Core::NativeDraw
