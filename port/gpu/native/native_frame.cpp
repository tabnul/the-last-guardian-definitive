// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A16: see native_frame.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_frame.h"

namespace Core::NativeFrame {
namespace {

template <class T>
T R(u64 address) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
    return value;
}
template <class T>
void W(u64 address, T value) {
    std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
}
u64 Global(u64 ghidra) {
    return NativeDraw::ImageBase() + (ghidra - 0x1000000);
}
u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_FRAME"); return e != nullptr && e[0] == '1'; }();
    return on;
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}

constexpr u64 NodeAnnounce = 0x01e4a5d0, NodeStart = 0x01e4a6f0, NodeRelease = 0x01e4a8a0, GraphFinish = 0x01e49580;

std::atomic<u64> graph_runs{0}, graph_nodes{0}, graph_ran{0}, graph_polls{0}, graph_failed{0};

void Call1(u64 ghidra, u64 a) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(ghidra))(a);
}
void CallSlot(u64 object, u64 slot) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, slot))(object);
}
} // namespace

u64 PS4_SYSV_ABI TaskGraphRun(u64 manager, u64 flag_a, u64 flag_b, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    const u32 a = static_cast<u32>(flag_a), b = static_cast<u32>(flag_b);
    const u32 nodes = R<u32>(manager + 0x30);
    for (u32 i = 0; i < nodes; ++i) {
        const u64 node = R<u64>(R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
        W<u32>(node + 0x80, 0);
        if (b == 0) {
            W<u32>(node + 0x24, 0);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(NodeAnnounce))(manager, node);
    }
    u32 all_ok = 1;
    for (;;) {
        u64 node = R<u64>(manager + 0x68);
        while (node == 0 && R<u64>(manager + 0x58) != 0) { // nothing ready, nodes still waiting: the manager polls
            CallSlot(manager, 0x78);
            graph_polls.fetch_add(1, std::memory_order_relaxed);
            node = R<u64>(manager + 0x68);
        }
        if (node == 0) {
            break;
        }
        W<u64>(manager + 0x68, R<u64>(node + 0x90));
        W<u64>(node + 0x90, 0);
        if (R<u64>(manager + 0x68) == 0) {
            W<u64>(manager + 0x70, 0);
        }
        Call1(NodeStart, node);
        if (R<u32>(node + 0x24) == 0) {
            const u32 ran = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u32, u32)>(Virtual(node, 0x30))(node, a, b)) != 0 ? 1u : 0u;
            all_ok &= ran;
            W<u32>(node + 0x24, ran);
            graph_ran.fetch_add(1, std::memory_order_relaxed);
            if (ran == 0) {
                graph_failed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        W<u64>(GuestTcb() - 0x18, 0); // no current task on this thread
        W<u32>(node + 0x80, 4);
        Call1(NodeRelease, node + 0x58);
        if ((R<u8>(node + 0x84) & 6) == 0) {
            if (const u64 tail = R<u64>(manager + 0x80); tail != 0) {
                W<u64>(tail + 0x90, node);
            } else {
                W<u64>(manager + 0x78, node);
            }
            W<u64>(manager + 0x80, node);
            W<u64>(node + 0x90, 0);
        }
        graph_nodes.fetch_add(1, std::memory_order_relaxed);
    }
    while (R<u64>(manager + 0x78) != 0) { // the done list drained
        CallSlot(manager, 0x80);
    }
    Call1(GraphFinish, manager);
    graph_runs.fetch_add(1, std::memory_order_relaxed);
    return (1ull << 63) | all_ok;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "frame_graph_run") {
        return reinterpret_cast<u64>(&TaskGraphRun);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"graph", {{"runs", graph_runs.load()}, {"nodes", graph_nodes.load()}, {"ran", graph_ran.load()}, {"polls", graph_polls.load()},
                       {"failed", graph_failed.load()}}}};
}

} // namespace Core::NativeFrame
