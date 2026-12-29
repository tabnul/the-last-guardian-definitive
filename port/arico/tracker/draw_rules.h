// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>

#include "base/types.h"

/// Small decisions of a draw that need no card.
namespace Core::Tracker {

/// What a picture shift of `pixels` is in the coordinates a vertex shader works in, for a viewport of this size. A viewport with a negative height keeps the direction.
[[nodiscard]] constexpr std::array<float, 2> ClipShift(std::array<float, 2> pixels, float width, float height) {
    return {width != 0.f ? 2.f * pixels[0] / width : 0.f, height != 0.f ? 2.f * pixels[1] / height : 0.f};
}

/// A piece of memory handed out in steps from a larger one
class Steps {
public:
    /// The offset for `size` bytes, or none when they do not fit (then the caller gets a new piece of memory and calls Restart)
    [[nodiscard]] constexpr bool Take(u64 size, u64& offset) {
        const u64 rounded = (size + Step - 1) & ~(Step - 1);
        if (rounded > capacity - used) {
            return false;
        }
        offset = used;
        used += rounded;
        return true;
    }
    constexpr void Restart(u64 bytes) { capacity = bytes, used = 0; }

    static constexpr u64 Step = 256; ///< no card asks for more
private:
    u64 capacity{}, used{};
};

} // namespace Core::Tracker
