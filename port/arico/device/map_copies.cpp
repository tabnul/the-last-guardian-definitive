// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/map_copies.h"

#include <atomic>
#include <vector>

#include <nlohmann/json.hpp>

#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/device/device.h"
#include "arico/tracker/native_vkb.h"

namespace Core::NativeDraw {

namespace {
struct MapCopy {
    u64 destination, source, bytes;
};
thread_local std::vector<MapCopy> t_map_copies;
std::atomic<u32> render_thread{0}; ///< the thread of the last graphics submit
std::atomic<u64> c_map_copies{0}, c_map_copies_other_thread{0}, c_map_copies_at_submit{0};

u32 ThisThread() {
    static std::atomic<u32> next{0};
    thread_local const u32 id = next.fetch_add(1, std::memory_order_relaxed) + 1;
    return id;
}
void Copy(u64 destination, u64 source, u64 bytes) {
    (void)Device::Route(
        Device::Call::CopyRange, [&] { return Device::Current().CopyRange(Device::GraphicsQueue, destination, {source, bytes}); });
}
void TakeNow() {
    std::vector<MapCopy> copies;
    copies.swap(t_map_copies);
    const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue};
    for (const MapCopy& c : copies) {
        Copy(c.destination, c.source, c.bytes);
    }
    copies.clear();
    if (t_map_copies.empty()) {
        t_map_copies.swap(copies); // (its storage is kept)
    }
}
} // namespace

bool KeepMapCopy(u64 destination, u64 source, u64 bytes, u64 ret) {
    if (ret < Binding::InGame(Binding::At::DeviceContextMap) || ret >= Binding::InGame(Binding::At::DeviceContextMapEnd)) {
        return false;
    }
    if (render_thread.load(std::memory_order_relaxed) != ThisThread()) {
        // a thread that is not the game's render thread may never make another call: its copies go at once and wait for the game's submit
        const Core::Vkb::LateDataScope late;
        const Core::Vkb::QueueScope queue_scope{Core::Vkb::GraphicsQueue};
        c_map_copies_other_thread.fetch_add(1, std::memory_order_relaxed);
        Copy(destination, source, bytes);
        return true;
    }
    t_map_copies.push_back({destination, source, bytes});
    c_map_copies.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void TakePendingMapCopies() {
    if (!t_map_copies.empty()) [[unlikely]] {
        TakeNow();
    }
}

bool MapCopiesWaiting() {
    return !t_map_copies.empty();
}

void TakeMapCopiesAtSubmit() {
    render_thread.store(ThisThread(), std::memory_order_relaxed);
    if (!t_map_copies.empty()) {
        c_map_copies_at_submit.fetch_add(t_map_copies.size(), std::memory_order_relaxed);
        TakeNow();
    }
}

nlohmann::json MapCopyReport() {
    return {{"made_before_the_next_work", c_map_copies.load()}, {"made_at_the_submit", c_map_copies_at_submit.load()}, {"of_other_threads", c_map_copies_other_thread.load()}};
}

} // namespace Core::NativeDraw
