// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/ray_guides.h"

#include <atomic>
#include <mutex>
#include <utility>

namespace Core::Vk::RayGuides {
namespace {

constexpr int WishHolds = 4;
std::atomic<int> wish{};
std::mutex guard;
std::optional<Pictures> given;

} // namespace

void Ask() { wish.store(WishHolds, std::memory_order_relaxed); }

bool Asked() {
    int left = wish.load(std::memory_order_relaxed);
    while (left > 0 && !wish.compare_exchange_weak(left, left - 1, std::memory_order_relaxed)) {
    }
    return left > 0;
}

void Give(const Pictures& pictures) {
    const std::scoped_lock lock{guard};
    given = pictures;
}

std::optional<Pictures> Take() {
    const std::scoped_lock lock{guard};
    return std::exchange(given, std::nullopt);
}

} // namespace Core::Vk::RayGuides
