// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_retire.h"

#include <algorithm>
#include <deque>
#include <mutex>
#include <vector>


#include "arico/diag/switch_reader.h"
#include "arico/tracker/native_vkb.h"
#include "arico/vk/native_vkb_indexed.h"
#include "arico/vk/vk_card.h"
#include "arico/vk/vk_context.h"

namespace Core::Device::Retire {

namespace {

struct Entry {
    u64 due;
    Leaving leaving;
};
std::mutex mutex;
std::deque<Entry> waiting; ///< oldest first
Counts counts;

/// Graphics submits an object lives on after its end. Never less than 3: the submit after the delete is the last that can use it, and our recording may be one behind.
u64 Delay() {
    static const u64 delay = static_cast<u64>(std::clamp(Core::Diag::Int("TLG_VKB_DESTROY_DELAY", 3), 3, 600));
    return delay;
}

} // namespace

void Later(const Leaving& leaving) {
    const std::scoped_lock lock{mutex};
    waiting.push_back({Vkb::GraphicsSubmits() + Delay(), leaving});
}
void Later(vk::ImageView view) {
    if (view) {
        Later(Leaving{.view = view});
    }
}
void Later(vk::Image image, VmaAllocation memory) {
    if (image) {
        Later(Leaving{.image = image, .memory = memory});
    }
}
void Later(vk::Buffer buffer, VmaAllocation memory) {
    if (buffer) {
        Later(Leaving{.buffer = buffer, .memory = memory});
    }
}

void Tick() {
    if (!Vkb::Device::Ready()) {
        return;
    }
    std::vector<Leaving> due;
    {
        const std::scoped_lock lock{mutex};
        // the count says which submit the game has made, the card must also have done the last one that can use the object
        while (!waiting.empty() && waiting.front().due <= Vkb::GraphicsSubmits() && Vkb::GraphicsSubmitDone(waiting.front().due - 2)) {
            due.push_back(waiting.front().leaving);
            waiting.pop_front();
        }
        for (const Leaving& l : due) {
            counts.views += l.view ? 1 : 0, counts.images += l.image ? 1 : 0, counts.buffers += l.buffer ? 1 : 0;
        }
    }
    const Vk::Context& instance = Vkb::Device::Instance();
    for (const Leaving& l : due) {
        if (l.view) {
            Vkb::Indexed::ForgetView(l.view); // its place in the shaders' tables is free again
            instance.GetDevice().destroyImageView(l.view);
        }
        if (l.image) {
            vmaDestroyImage(instance.GetAllocator(), static_cast<VkImage>(l.image), l.memory);
        }
        if (l.tree) {
            instance.GetDevice().destroyAccelerationStructureKHR(l.tree);
        }
        if (l.buffer) {
            Vkb::Indexed::ForgetBuffer(l.buffer);
            vmaDestroyBuffer(instance.GetAllocator(), static_cast<VkBuffer>(l.buffer), l.memory);
        }
    }
}

Counts Report() {
    const std::scoped_lock lock{mutex};
    Counts now = counts;
    now.waiting = waiting.size();
    return now;
}

} // namespace Core::Device::Retire
