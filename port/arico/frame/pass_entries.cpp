// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The start of each pass of the frame.

#include <atomic>
#include <chrono>
#include <cstring>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_debug_server.h"
#include "arico/binding/native_hooks.h"
#include "arico/device/frame_features.h"
#include "arico/device/frame_stream.h"
#include "arico/frame/native_zpass_gen.h"
#include "arico/binding/game_image.h"
#include "arico/binding/environment.h"
#include "arico/binding/pass_description.h"
#include "arico/device/work_counters.h"
#include "arico/frame/pass_entries.h"

namespace Core::NativeDraw {

/// Note 106 bound (debug, TLG_VKB_PASS_TIMES=1): each engine pass function (Z, G-buffer, forward, decal) runs inside its hook, timed from entry to exit on the calling thread,
/// with the draws and dispatches taken while it ran. What a rewrite of a pass's submission could remove at most. /stats key pass_times (cumulative).
bool PassTimesOn() {
    static const bool on = Core::Diag::On("TLG_VKB_PASS_TIMES", false, Core::Diag::Off::NotOne);
    return on;
}
struct PassStat {
    std::atomic<u64> calls{0}, ns{0}, draws{0}, dispatches{0};
};
PassStat g_pass_stats[4];
constexpr const char* PassNames[4] = {"zpass", "gbuffer", "forward", "decal"};
template <typename Run>
u64 MeasurePass(u32 pass, Run&& run) {
    const auto [d0, x0] = DrawAndDispatchCounts();
    const auto t0 = std::chrono::steady_clock::now();
    const u64 result = run();
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    PassStat& s = g_pass_stats[pass];
    const u64 n = s.calls.fetch_add(1, std::memory_order_relaxed) + 1;
    s.ns.fetch_add(ns, std::memory_order_relaxed);
    const auto [d1, x1] = DrawAndDispatchCounts();
    s.draws.fetch_add(d1 - d0, std::memory_order_relaxed);
    s.dispatches.fetch_add(x1 - x0, std::memory_order_relaxed);
    if ((n & 63) == 1) {
        nlohmann::json out = nlohmann::json::object();
        for (u32 i = 0; i < 4; ++i) {
            out[PassNames[i]] = {{"calls", g_pass_stats[i].calls.load()}, {"ms", static_cast<double>(g_pass_stats[i].ns.load()) / 1e6},
                                 {"draws", g_pass_stats[i].draws.load()}, {"dispatches", g_pass_stats[i].dispatches.load()}};
        }
        Core::DebugServer::Publish("pass_times", std::move(out));
    }
    return result;
}
template <typename Run>
u64 TimedPass(u32 pass, Run&& run) {
    return 0x8000000000000000ull | (MeasurePass(pass, run) & 0x7fffffffffffffffull);
}
using GuestFn7 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
using GuestFn9 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64);

/// DrawZPass(render device, pass description): the cascade generator takes the pass over when it can; otherwise the engine's loop runs.
u64 RunZPassHook(u64 render_device, u64 desc, u64 a2, u64 a3, u64 a4, u64 a5) {
    if (NativeZPassGen::Enabled()) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("DrawZPass");
        const bool handled = NativeZPassGen::HandlePass(render_device, desc, loop_entry);
        if (const u32 view = Rd<u32>(desc, offsetof(Binding::PassDescription, view_type)); view == 1 || view == 2) { // the shadow cascades: their batch ends with the pass
            Core::Device::Stream().EndBatch();
        }
        if (handled) {
            return 1;
        }
    }
    const u32 view = Rd<u32>(desc, offsetof(Binding::PassDescription, view_type));
    if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawZPass"); (view == 1 || view == 2) && original != 0) { // the shadow cascades: their batch ends with the pass
        reinterpret_cast<GuestFunction6>(original)(render_device, desc, a2, a3, a4, a5);
        Core::Device::Stream().EndBatch();
        return 0x8000000000000000ull;
    }
    return 0;
}

u64 PS4_SYSV_ABI ZPassEnter(u64 render_device, u64 desc, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    if (!PassTimesOn()) {
        return RunZPassHook(render_device, desc, a2, a3, a4, a5);
    }
    // Include generated and recorded cascades, including the end-of-pass batch flush.
    return MeasurePass(0, [&]() -> u64 {
        const u64 handled = RunZPassHook(render_device, desc, a2, a3, a4, a5);
        if (handled != 0) {
            return handled;
        }
        static const u64 original = Core::GuestHooks::OriginalEntry("DrawZPass");
        if (original == 0) {
            return 0;
        }
        const u64 result = reinterpret_cast<GuestFunction6>(original)(render_device, desc, a2, a3, a4, a5);
        return result | 0x8000000000000000ull;
    });
}

/// N6.6: DrawGBufferPrimitives(render device, mode, list, a3, flags, query mode, param 7 on the stack): the G-buffer generator takes the pass over when it can.
u64 PS4_SYSV_ABI GBufferEnter(u64 render_device, u64 mode, u64 list, u64 a3, u64 flags, u64 query_mode, u64 ret, u64 caller_rsp) {
    (void)ret;
    const u64 param7 = StackArgument<u8>(caller_rsp, 0);
    if (NativeZPassGen::GBufferEnabled()) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("DrawGBufferPrimitives");
        if (NativeZPassGen::HandleGBuffer(render_device, mode, list, a3, flags, query_mode, param7, loop_entry)) {
            return 1;
        }
    }
    if (PassTimesOn()) {
        if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawGBufferPrimitives"); original != 0) {
            const u64 stack0 = StackArgument<u64>(caller_rsp, 0);
            return TimedPass(1, [&] { return reinterpret_cast<GuestFn7>(original)(render_device, mode, list, a3, flags, query_mode, stack0); });
        }
    }
    return 0;
}

/// N6.7: DrawForwardPass(render device, a2, a3, list, mode): the forward generator takes the pass over when it can.
u64 PS4_SYSV_ABI ForwardEnter(u64 render_device, u64 a1, u64 a2, u64 list, u64 mode, u64 a5, u64 ret) {
    (void)a5, (void)ret;
    if (NativeZPassGen::ForwardEnabled()) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("DrawForwardPass");
        if (NativeZPassGen::HandleForward(render_device, a1, a2, list, mode, loop_entry)) {
            return 1;
        }
    }
    if (PassTimesOn()) {
        if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawForwardPass"); original != 0) {
            return TimedPass(2, [&] { return reinterpret_cast<GuestFunction6>(original)(render_device, a1, a2, list, mode, a5); });
        }
    }
    return 0;
}

/// A7: the decal pass loop `DrawLightBatch(render device, view, a3, a4, desc, flags, type, width, height)`: the last three arguments are on the stack.
u64 PS4_SYSV_ABI DecalEnter(u64 render_device, u64 view, u64 a3, u64 a4, u64 desc, u64 flags, u64 ret, u64 caller_rsp) {
    (void)ret;
    if (NativeZPassGen::DecalEnabled()) {
        static const u64 loop_entry = Core::GuestHooks::OriginalEntry("DrawDecalPass");
        if (NativeZPassGen::HandleDecal(render_device, view, a3, a4, desc, static_cast<u32>(flags), StackArgument<s32>(caller_rsp, 0), StackArgument<u32>(caller_rsp, 1), StackArgument<u32>(caller_rsp, 2), loop_entry)) {
            return 1;
        }
    }
    if (PassTimesOn()) {
        if (static const u64 original = Core::GuestHooks::OriginalEntry("DrawDecalPass"); original != 0) {
            const u64 s0 = StackArgument<u64>(caller_rsp, 0), s1 = StackArgument<u64>(caller_rsp, 1), s2 = StackArgument<u64>(caller_rsp, 2);
            return TimedPass(3, [&] { return reinterpret_cast<GuestFn9>(original)(render_device, view, a3, a4, desc, flags, s0, s1, s2); });
        }
    }
    return 0;
}

/// Right after the game wrote the length of the motion blur (r13: the EnvironmentConstants): halved while frame generation runs.
u64 PS4_SYSV_ABI MotionBlurLength(Core::GuestHooks::MidContext* context) {
    auto* const length = reinterpret_cast<float*>(context->r13 + offsetof(Binding::EnvironmentConstants, motion_blur_length));
    *length = Core::Device::Rules().BlurLength(*length);
    return 0;
}

u64 FindPassHandler(const std::string& name) {
    if (name == "fg_motion_blur") {
        return reinterpret_cast<u64>(&MotionBlurLength);
    }
    if (name == "forward_enter") {
        return reinterpret_cast<u64>(&ForwardEnter);
    }
    if (name == "decal_enter") {
        return reinterpret_cast<u64>(&DecalEnter);
    }
    if (name == "gbuffer_enter") {
        return reinterpret_cast<u64>(&GBufferEnter);
    }
    if (name == "zpass_enter") {
        return reinterpret_cast<u64>(&ZPassEnter);
    }
    return 0;
}

} // namespace Core::NativeDraw
