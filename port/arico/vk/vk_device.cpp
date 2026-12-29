// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/vk/vk_device.h"

#include <atomic>

#include "arico/device/device.h"
#include "arico/diag/native_debug_server.h"
#include "arico/vk/vk_dispatch.h"
#include "arico/vk/vk_draw.h"
#include "arico/vk/vk_trace.h"
#include "arico/vk/vk_transfer.h"

namespace Core::Device {

Interface& Current() {
    static VulkanDevice device;
    static Interface& used = Tracing::WantedFrame() != 0 ? Tracing::Recorder(device) : device; // TLG_TRACE_FRAME
    return used;
}

void PublishCalls() {
    static std::atomic<u64> calls{0};
    if ((calls.fetch_add(1, std::memory_order_relaxed) & 63) != 0) {
        return;
    }
    nlohmann::json report = nlohmann::json::object();
    for (u32 i = 0; i < static_cast<u32>(Call::Count_); ++i) {
        const CallCounts c = Counts(static_cast<Call>(i));
        if ((c.done | c.failed | c.not_built | c.nothing) != 0) {
            report[c.name] = {{"done", c.done}, {"failed", c.failed}, {"current_path", c.not_built}, {"nothing_to_do", c.nothing}};
        }
    }
    DebugServer::Publish("device_calls", std::move(report));
    Transfer::Publish();
    Dispatches::Publish();
    Draws::Publish();
}

} // namespace Core::Device
