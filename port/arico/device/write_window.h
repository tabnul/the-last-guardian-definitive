// SPDX-License-Identifier: GPL-2.0-or-later

// Which part of a buffer one dispatch can write. The tracker would otherwise have to take the
// whole binding as written and make dispatches wait for each other that write next to each other.
//
// The shader tool proves the window from the finished program (its `Analyze`): the buffer is only
// stored to, and every store goes to the dword
//     a_wg * group.x + a_lid * local.x + k * constants[cb_binding][cb_index] + c
// with nothing negative in it and at most one value from the constants. (The global number of a
// thread counts as a_wg = local size, a_lid = 1.) If the index is a multiple of the global number
// and every store sits under an `if` that says "global number < bound", the bound counts as well.
// What cannot be proved keeps the whole binding.
//
// The renderer works the window out when it records the dispatch, from the constants the game
// bound (`Evaluate`).

#pragma once

#include <algorithm>

#include "base/types.h"

namespace Core::Program::WriteWindow {

inline constexpr u32 NoBinding = ~0u;

struct Window {
    bool valid{};
    u64 a_wg{}, a_lid{}, k{};              ///< in dwords
    u32 cb_binding{NoBinding}, cb_index{}; ///< the value from the constants
    u64 c_min{}, c_max{};                  ///< over all stores; c_max with the last word of the widest
    bool guarded{};                        ///< every store is under global number < bound
    bool guard_immediate{};                ///< the bound is `guard_value`, not from the constants
    bool guard_signed{};
    u32 guard_binding{NoBinding}, guard_index{}, guard_value{};

    bool operator==(const Window&) const = default;
};

/// The dwords [lo, hi) that a dispatch of `groups_x` groups (0: not known, indirect) of `local_x`
/// threads can write. `read_constant(binding, index, u64& value)` reads one of the constants of
/// this dispatch. False: not known, the whole binding. True with lo == hi: nothing is written.
template <typename ReadConstant>
bool Evaluate(const Window& window, u32 local_x, u32 groups_x, ReadConstant&& read_constant, u64& lo,
              u64& hi) {
    if (!window.valid) {
        return false;
    }
    u64 from_constants = 0;
    if (window.cb_binding != NoBinding &&
        !read_constant(window.cb_binding, window.cb_index, from_constants)) {
        return false;
    }

    // How many threads, counted from the first one, may store.
    const bool counted = groups_x != 0;
    u64 threads = u64{groups_x} * local_x;
    if (window.guarded) {
        u32 bound = window.guard_value;
        if (!window.guard_immediate) {
            u64 value = 0;
            if (!read_constant(window.guard_binding, window.guard_index, value)) {
                return false;
            }
            bound = static_cast<u32>(value);
            if (window.guard_signed && static_cast<s32>(bound) < 0) {
                bound = 0;
            }
        }
        threads = counted ? std::min<u64>(threads, bound) : bound;
    } else if (!counted) {
        return false;
    }
    if (threads == 0) {
        lo = hi = 0;
        return true;
    }

    u64 reach; // from the first thread's dword to the last one's
    if (window.a_wg == window.a_lid * local_x) {
        reach = window.a_lid * (threads - 1);
    } else if (counted) {
        reach = window.a_wg * (groups_x - 1) + window.a_lid * (local_x - 1);
    } else {
        return false;
    }
    const u64 first = window.k * from_constants;
    lo = first + window.c_min;
    hi = first + window.c_max + reach + 1;
    return true;
}

} // namespace Core::Program::WriteWindow
