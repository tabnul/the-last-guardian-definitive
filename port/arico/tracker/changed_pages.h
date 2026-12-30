// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstring>
#include <vector>

#include "base/types.h"

/// Which part of a large buffer really changed, for the buffers the game maps and unmaps every frame while it writes only a little of them.
namespace Core::Tracker {

struct ByteRun {
    u64 offset{}, bytes{};
    bool operator==(const ByteRun&) const = default;
};

/// Compares `now` with `before` page by page, brings `before` up to date, and gives the changed pages, neighbours as one run. Another size than before: all of it.
[[nodiscard]] inline std::vector<ByteRun> ChangedPages(std::vector<u8>& before, const u8* now, u64 bytes) {
    constexpr u64 Page = 4096;
    if (before.size() != bytes) {
        before.assign(now, now + bytes);
        return {{0, bytes}};
    }
    std::vector<ByteRun> runs;
    for (u64 offset = 0; offset < bytes; offset += Page) {
        const u64 n = std::min(Page, bytes - offset);
        if (std::memcmp(before.data() + offset, now + offset, n) == 0) {
            continue;
        }
        std::memcpy(before.data() + offset, now + offset, n);
        if (!runs.empty() && runs.back().offset + runs.back().bytes == offset) {
            runs.back().bytes += n;
        } else {
            runs.push_back({offset, n});
        }
    }
    return runs;
}

} // namespace Core::Tracker
