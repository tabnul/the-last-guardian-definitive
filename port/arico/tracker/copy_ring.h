// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <optional>

#include "base/types.h"

/// Which of a texture's three read-back copies is written next and which one is read.
namespace Core::Tracker {

class CopyRing {
public:
    static constexpr u32 Count = 3;
    static constexpr u64 NotRecorded = ~0ull;

    struct Slot {
        u64 serial{};           ///< which copy it holds, counted from 1 (0: none yet)
        u64 value{NotRecorded}; ///< the point on the card's timeline at which that copy is done
    };

    /// The slot for the next copy. The card may still be busy with what it held: `value` as it was, for the caller to wait for.
    struct Next {
        u32 slot{};
        u64 serial{};
        u64 busy_until{NotRecorded};
    };
    Next Begin() {
        const u64 number = ++serial;
        const u32 i = static_cast<u32>(number % Count);
        const u64 busy = slots[i].value;
        slots[i] = {number, NotRecorded};
        return {i, number, busy};
    }
    /// The copy is in a command buffer that is done at `value`. Does nothing when the slot was taken for a later copy since.
    void Recorded(u32 slot, u64 number, u64 value) {
        if (slots[slot].serial == number) {
            slots[slot].value = value;
        }
    }
    /// The newest copy that is on its way to the card for sure (`sent`: the last point that was submitted)
    [[nodiscard]] std::optional<u32> Newest(u64 sent) const {
        std::optional<u32> best;
        for (u32 i = 0; i < Count; ++i) {
            const Slot& s = slots[i];
            if (s.serial != 0 && s.value != NotRecorded && s.value <= sent && (!best || s.serial > slots[*best].serial)) {
                best = i;
            }
        }
        return best;
    }
    [[nodiscard]] const Slot& At(u32 slot) const {
        return slots[slot];
    }

private:
    std::array<Slot, Count> slots;
    u64 serial{};
};

} // namespace Core::Tracker
