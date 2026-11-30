// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A5b: see native_pass_loops.h. Each pass is written from its disassembly. The engine's state writes go into the device context's
// fields as the engine does (render targets + 0x4484.., viewport + 0x44e8.., depth-stencil + 0x46c8, rasterizer + 0x46e0, blend + 0x46f0, topology + 0x4480,
// shaders + 0x4690 / + 0x4698 with their reference counts, SRV table + 0x980), the draws through the engine's draw functions (the backend's hooks).

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_ctx_trace.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_pass_loops.h"

namespace Core::NativePassLoops {
using namespace Core::NativeGuest;
namespace {

constexpr u64 Handled = 1ull << 63;
constexpr u64 DrawAutoFn = 0x02488220, DrawIndexedFn = 0x0248e080, Memset = 0x024bf4e8;

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_PASS_LOOPS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool Listed(const char* env, const char* name) {
    const char* v = std::getenv(env);
    if (v == nullptr) {
        return false;
    }
    const std::string list = std::string(",") + v + ",";
    return list.find(std::string(",") + name + ",") != std::string::npos;
}
bool Off(const char* name) {
    return LegacyOn() || Listed("TLG_PASS_LOOPS_OFF", name);
}
bool Verify(const char* name) {
    return Listed("TLG_PASS_LOOPS_VERIFY", name);
}

// ----- the check -----
struct Snap {
    u32 kind = 0;
    u64 a1 = 0, a2 = 0, a3 = 0;
    std::vector<u8> state;
    bool operator==(const Snap& o) const {
        return kind == o.kind && a1 == o.a1 && a2 == o.a2 && a3 == o.a3 && state == o.state;
    }
};
/// The context state a draw uses (the dirty bytes left out: the backend's draw clears them in the engine's run, not in our dry one).
constexpr std::pair<u32, u32> SnapRegions[] = {{0x60, 0x80},     {0x170, 0x174},   {0x1f0, 0x1f4},   {0x290, 0x298},   {0x2d0, 0x2d8},
                                               {0x310, 0x318},   {0x350, 0x358},   {0x980, 0xa00},   {0x4480, 0x4484}, {0x4484, 0x44c8},
                                               {0x44d0, 0x44d8}, {0x44e8, 0x4504}, {0x4690, 0x46a0}, {0x46a8, 0x46ac}, {0x46c8, 0x46d0},
                                               {0x46e0, 0x46ec}, {0x46f0, 0x470c}};
/// The context state saved and put back around our dry run (dirty bytes included).
constexpr std::pair<u32, u32> SaveRegions[] = {{0x60, 0x80}, {0x170, 0x178}, {0x1f0, 0x1f8}, {0x290, 0x2a0}, {0x2d0, 0x2e0},
                                               {0x310, 0x320}, {0x350, 0x360}, {0x580, 0xd80}, {0x4470, 0x4710}};
Snap TakeSnap(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    Snap s{kind, a1, a2, a3, {}};
    for (const auto& [from, to] : SnapRegions) {
        s.state.insert(s.state.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    return s;
}
std::vector<u8> SaveState(u64 ctx) {
    std::vector<u8> v;
    for (const auto& [from, to] : SaveRegions) {
        v.insert(v.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    return v;
}
void LoadState(u64 ctx, const std::vector<u8>& v) {
    size_t at = 0;
    for (const auto& [from, to] : SaveRegions) {
        std::memcpy(reinterpret_cast<void*>(ctx + from), v.data() + at, to - from);
        at += to - from;
    }
}
thread_local std::vector<Snap>* engine_snaps = nullptr;
thread_local std::vector<Snap>* dry_snaps = nullptr; ///< set: our dry run (draws recorded, reference counts left alone)

struct Counter {
    std::atomic<u64> runs{0}, engine{0}, verify_runs{0}, verify_diffs{0};
};
std::mutex counters_mutex;
std::vector<std::pair<std::string, Counter*>> counters;
std::string first_diff;
Counter& CounterOf(const char* name) {
    std::lock_guard lock{counters_mutex};
    for (auto& [n, c] : counters) {
        if (n == name) {
            return *c;
        }
    }
    counters.emplace_back(name, new Counter);
    return *counters.back().second;
}

using Guest8 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64);
/// A call hook's work: ours (handled), the engine's (off), or the check (the engine's function first, then ours dry, compared).
template <class Body>
u64 Run(const char* name, const char* hook, u64 ctx, const std::array<u64, 8>& a, Body body) {
    Counter& counter = CounterOf(name);
    if (Off(name)) {
        counter.engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (Verify(name) && engine_recording == false && dry_snaps == nullptr && !NativeCtxTrace::Active()) {
        static thread_local std::string current;
        if (const u64 original = GuestHooks::OriginalEntry(hook); original != 0) {
            counter.verify_runs.fetch_add(1, std::memory_order_relaxed);
            const std::vector<u8> start = SaveState(ctx);
            std::vector<Snap> engine;
            engine_snaps = &engine;
            engine_recording = true;
            NativeCtxTrace::BeginEngine(ctx);
            const u64 result = reinterpret_cast<Guest8>(original)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
            engine_recording = false;
            engine_snaps = nullptr;
            const std::vector<u8> end = SaveState(ctx);
            LoadState(ctx, start);
            std::vector<Snap> ours;
            dry_snaps = &ours;
            const bool calls_same = NativeCtxTrace::Finish(name, [&] { body(); });
            dry_snaps = nullptr;
            const std::vector<u8> our_end = SaveState(ctx);
            LoadState(ctx, end);
            if (!(ours == engine) || !calls_same) {
                counter.verify_diffs.fetch_add(1, std::memory_order_relaxed);
                std::lock_guard lock{counters_mutex};
                if (first_diff.empty()) {
                    size_t i = 0;
                    while (i < ours.size() && i < engine.size() && ours[i] == engine[i]) {
                        ++i;
                    }
                    first_diff = std::string(name) + ": draws engine " + std::to_string(engine.size()) + " / ours " + std::to_string(ours.size()) +
                                 ", first different draw " + std::to_string(i) + (calls_same ? "" : ", context calls differ");
                    if (i < ours.size() && i < engine.size()) {
                        for (size_t b = 0; b < ours[i].state.size(); ++b) {
                            if (ours[i].state[b] != engine[i].state[b]) {
                                first_diff += ", state byte " + std::to_string(b);
                                break;
                            }
                        }
                    }
                }
            }
            (void)our_end;
            return Handled | result;
        }
    }
    body();
    counter.runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}

// ----- the context's state, the engine's way -----
/// A Js object reference (64-bit count at + 8; the last one destroys it, virtual + 0x10).
void JsRelease(u64 o) {
    if (std::atomic_ref<u64>(*reinterpret_cast<u64*>(o + 8)).fetch_sub(1) == 1) {
        VcallVoid(o, 0x10);
    }
}
/// A counted object put into a context slot (the old one released, the new one referenced) and its dirty bit raised; nothing when it is
/// already there. In our dry run the counts are left alone (the context is put back afterwards).
void SetCounted(u64 slot, u64 object, u64 dirty, u8 bit) {
    const u64 old = R<u64>(slot);
    if (old == object) {
        return;
    }
    if (dry_snaps == nullptr && old != 0) {
        JsRelease(old);
    }
    W<u64>(slot, object);
    if (dry_snaps == nullptr && object != 0) {
        std::atomic_ref<u64>(*reinterpret_cast<u64*>(object + 8)).fetch_add(1);
    }
    W<u8>(dirty, R<u8>(dirty) | bit);
}
void VertexShader(u64 ctx, u64 shader) {
    SetCounted(ctx + 0x4698, shader, ctx + 0x46a0, 1);
}
void PixelShader(u64 ctx, u64 shader) {
    SetCounted(ctx + 0x4690, shader, ctx + 0x46a0, 2);
}
/// Render targets: `count` slots from + 0x4488 (the first one `first`, the rest cleared), depth view + 0x44d0.
void Targets(u64 ctx, u32 count, u64 first, u64 depth) {
    W<u32>(ctx + 0x4484, count);
    std::memset(reinterpret_cast<void*>(ctx + 0x4488), 0, 0x40);
    W<u64>(ctx + 0x4488, first);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, depth);
    W<u8>(ctx + 0x44d8, 1);
}
void Viewport(u64 ctx, u32 w, u32 h) {
    W<u32>(ctx + 0x44e8, 1);
    W<u32>(ctx + 0x44ec, 0);
    W<u32>(ctx + 0x44f0, 0);
    W<float>(ctx + 0x44f4, static_cast<float>(static_cast<s64>(w)));
    W<float>(ctx + 0x44f8, static_cast<float>(static_cast<s64>(h)));
    W<u32>(ctx + 0x44fc, 0);
    W<u32>(ctx + 0x4500, 0x3f800000u);
    W<u8>(ctx + 0x466c, 1);
}
void DepthStencil(u64 ctx, u64 state) {
    if (R<u64>(ctx + 0x46c8) != state) {
        W<u64>(ctx + 0x46c8, state);
        W<u8>(ctx + 0x46d8, 1);
    }
}
void Blend(u64 ctx, u64 state, u64 factors_global, u32 mask = 0xffffffffu) {
    W<u64>(ctx + 0x46f0, state);
    std::memcpy(reinterpret_cast<void*>(ctx + 0x46f8), reinterpret_cast<const void*>(Global(factors_global)), 0x10);
    W<u32>(ctx + 0x4708, mask);
    W<u8>(ctx + 0x470c, 1);
}
void Rasterizer(u64 ctx, u64 state, u32 stencil_ref) {
    W<u64>(ctx + 0x46e0, state);
    W<u32>(ctx + 0x46e8, stencil_ref);
    W<u8>(ctx + 0x46ec, 1);
}
void Topology(u64 ctx, u32 topology) {
    if (R<u32>(ctx + 0x4480) != topology) {
        W<u32>(ctx + 0x4480, topology);
        W<u8>(ctx + 0x447c, R<u8>(ctx + 0x447c) | 1);
    }
}
void DrawAuto(u64 ctx, u32 count, u32 start) {
    if (dry_snaps != nullptr) {
        dry_snaps->push_back(TakeSnap(ctx, 1, count, start, 0));
        return;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(DrawAutoFn))(ctx, count, start);
}
void ClearSrvs(u64 ctx) {
    std::memset(reinterpret_cast<void*>(ctx + 0x980), 0, 0x400);
}

// ----- the passes -----
/// 0x01c6eaa0: the sun's cascade shadow mask (when the view has cascades, + 0x334): target = the mask (its + 0x50 view), depth `depth`,
/// depth-stencil + 0x3bf0, blend + 0x3ca8 [8 + the atlas count] with the factors 0x02523a50, rasterizer + 0x3c68 (ref 0x80), the cascade
/// constants (+ 0x4018 as constant buffer 0x10) and the sampler + 0x3d68, strip, vertex shader + 0x7b8, pixel shader 0x33 / 0x34 (view
/// + 0xa24), SRVs = the depth view and the cascade shadow texture + 0x41b0, 4 vertices.
void SunShadowMask(u64 rd, u64 mask, u64 depth, u64 depth_view, u64 view) {
    if (R<u32>(view + 0x334) == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + 0x2d8);
    const u32 atlas = R<u32>(rd + 0x4400);
    Targets(ctx, 1, R<u64>(mask + 0x50), depth);
    DepthStencil(ctx, R<u64>(rd + 0x3bf0));
    Blend(ctx, R<u64>(rd + 0x3ca8 + 8ull * (atlas + 8)), 0x02523a50);
    Rasterizer(ctx, R<u64>(rd + 0x3c68), 0x80);
    W<u64>(ctx + 0x70, R<u64>(rd + 0x4018));
    W<u32>(ctx + 0x170, 0x10);
    W<u32>(ctx + 0x1f0, 0);
    W<u64>(ctx + 0x68, R<u64>(rd + 0x3d68));
    Topology(ctx, 5);
    VertexShader(ctx, R<u64>(rd + 0x7b8));
    PixelShader(ctx, R<u64>(rd + 0x8e8 + ((R<u32>(view + 0xa24) != 0 ? 0x34ull : 0x33ull) << 4)));
    W<u64>(ctx + 0x980, depth_view);
    W<u64>(ctx + 0x988, R<u64>(rd + 0x41b0));
    DrawAuto(ctx, 4, 0);
    ClearSrvs(ctx);
}
/// 0x01c6fd40: a full-screen triangle into `target` (no depth) at w x h: depth-stencil + 0x3bf8, blend + 0x3ca8 (0x02523aa0),
/// rasterizer + 0x3c20, vertex shader + 0x838, pixel shader + 0xe38, SRV `source`, no sampler, strip, 3 vertices.
void DownsampleDepth(u64 rd, u64 target, u64 source, u32 w, u32 h) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u32>(ctx + 0x4484, 1);
    std::memset(reinterpret_cast<void*>(ctx + 0x4488), 0, 0x40);
    W<u8>(ctx + 0x44c8, 1);
    W<u64>(ctx + 0x44d0, target);
    W<u8>(ctx + 0x44d8, 1);
    Viewport(ctx, w, h);
    DepthStencil(ctx, R<u64>(rd + 0x3bf8));
    Blend(ctx, R<u64>(rd + 0x3ca8), 0x02523aa0);
    Rasterizer(ctx, R<u64>(rd + 0x3c20), 0);
    VertexShader(ctx, R<u64>(rd + 0x838));
    PixelShader(ctx, R<u64>(rd + 0xe38));
    W<u64>(ctx + 0x980, source);
    W<u64>(ctx + 0x68, 0);
    Topology(ctx, 5);
    DrawAuto(ctx, 3, 0);
    W<u64>(ctx + 0x980, 0);
}
/// 0x01c71500: a full-screen triangle with pixel shader `shader` (+ 0x8e8 + 0x10 * shader) and up to four SRVs; the state set before.
void FullscreenTri(u64 rd, u32 shader, u64 s0, u64 s1, u64 s2, u64 s3) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    VertexShader(ctx, R<u64>(rd + 0x838));
    PixelShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x8e8 + (u64{shader} << 4)));
    const u64 c = R<u64>(rd + 0x2d8);
    W<u64>(c + 0x980, s0);
    W<u64>(c + 0x988, s1);
    W<u64>(c + 0x990, s2);
    W<u64>(c + 0x998, s3);
    DrawAuto(R<u64>(rd + 0x2d8), 3, 0);
    ClearSrvs(R<u64>(rd + 0x2d8));
}
/// 0x01c6ffa0: a debug quad of texture `srv`: constants (+ 0x4590: the 0x024fdba0 block, (0, `level`, 0, 0), the 4x4 `matrix`, the rect)
/// sent to the constant buffer + 0x4610 (bound to slots + 0x290 / + 0x310 for the draw, then + 0x2db0 again), vertex shader + 0x6f8,
/// pixel shader + 0xaf8, strip, 4 vertices.
void DebugTargetQuad(u64 rd, u64 srv, u64 matrix, u64 rect, u32 level) {
    const u64 ctx = R<u64>(rd + 0x2d8);
    VertexShader(ctx, R<u64>(rd + 0x6f8));
    PixelShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0xaf8));
    Topology(R<u64>(rd + 0x2d8), 5);
    const u64 c = R<u64>(rd + 0x2d8);
    W<u64>(c + 0x980, srv);
    std::memcpy(reinterpret_cast<void*>(rd + 0x4590), reinterpret_cast<const void*>(Global(0x024fdba0)), 0x20);
    W<u32>(rd + 0x45b0, 0);
    W<float>(rd + 0x45b4, static_cast<float>(static_cast<s32>(level)));
    W<u32>(rd + 0x45b8, 0);
    W<u32>(rd + 0x45bc, 0);
    std::memcpy(reinterpret_cast<void*>(rd + 0x45c0), reinterpret_cast<const void*>(matrix), 0x40);
    std::memcpy(reinterpret_cast<void*>(rd + 0x4600), reinterpret_cast<const void*>(rect), 0x10);
    const u64 c2 = R<u64>(rd + 0x2d8);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(c2, 0xd0))(c2, R<u64>(rd + 0x4610), 0, 0, rd + 0x4590, 0, 0);
    const u64 cb = R<u64>(rd + 0x4610);
    W<u64>(R<u64>(rd + 0x2d8) + 0x290, cb);
    W<u64>(R<u64>(rd + 0x2d8) + 0x310, cb);
    DrawAuto(R<u64>(rd + 0x2d8), 4, 0);
    W<u64>(R<u64>(rd + 0x2d8) + 0x980, 0);
    const u64 c3 = R<u64>(rd + 0x2d8);
    W<u64>(c3 + 0x290, R<u64>(rd + 0x2db0));
    W<u64>(c3 + 0x310, R<u64>(rd + 0x2db0));
}
/// 0x01c7f790: the render device's spare target (+ 0x4070 texture, + 0x4078 target view, + 0x4080 shader view, size + 0x4068) made
/// again when the size changes: texture desc {w, h, the 0x024ff660 block, 0x10000}, view descs from the device's defaults / 0x02524070.
void SpareTarget(u64 rd, u32 w, u32 h) {
    if (const u64 tex = R<u64>(rd + 0x4070); tex != 0) {
        if (R<u32>(rd + 0x4068) == w && R<u32>(rd + 0x406c) == h) {
            return;
        }
        JsRelease(tex);
        W<u64>(rd + 0x4070, 0);
        if (const u64 srv = R<u64>(rd + 0x4080); srv != 0) {
            JsRelease(srv);
            W<u64>(rd + 0x4080, 0);
        }
        if (const u64 rtv = R<u64>(rd + 0x4078); rtv != 0) {
            JsRelease(rtv);
            W<u64>(rd + 0x4078, 0);
        }
    }
    W<u32>(rd + 0x4068, w);
    W<u32>(rd + 0x406c, h);
    alignas(16) u8 desc[0x2c] = {};
    W<u32>(reinterpret_cast<u64>(desc), w);
    W<u32>(reinterpret_cast<u64>(desc) + 4, h);
    std::memcpy(desc + 8, reinterpret_cast<const void*>(Global(0x024ff660)), 0x20);
    W<u32>(reinterpret_cast<u64>(desc) + 0x28, 0x10000);
    if (static_cast<s32>(CallA(0x02477370, R<u64>(rd + 0x2c8), reinterpret_cast<u64>(desc), u64{0}, rd + 0x4070)) < 0) {
        LOG_ERROR(Render, "A5b: the spare target texture was not made ({}x{})", w, h);
    }
    if (static_cast<s32>(CallA(0x02491370, R<u64>(rd + 0x4070), u64{0}, rd + 0x4078)) < 0) {
        LOG_ERROR(Render, "A5b: the spare target view was not made");
    }
    alignas(16) u8 srv_desc[0x10];
    std::memcpy(srv_desc, reinterpret_cast<const void*>(Global(0x02524070)), 0x10);
    if (static_cast<s32>(CallA(0x02493620, R<u64>(rd + 0x4070), reinterpret_cast<u64>(srv_desc), rd + 0x4080)) < 0) {
        LOG_ERROR(Render, "A5b: the spare target shader view was not made");
    }
}
/// 0x01c7f9c0: the lighting set's fallback copy: the spare target at `set`'s size (+ 0x2c / + 0x30), full-screen triangle into it
/// (depth-stencil + 0x3bf8, blend + 0x3ca8 (0x02524080), rasterizer + 0x3c18, 4 targets with the spare view first, no depth), vertex
/// shader + 0x838, pixel shader + 0xdf8 (set + 0x3c == 1) or + 0xe88, the set's + 0x48 view as SRV, + 0x46a8 bits 16-21 = 8 for the draw.
void LightingFallback(u64 rd, u64 set) {
    const u32 w = R<u32>(set + 0x2c), h = R<u32>(set + 0x30);
    CallA(0x01c7f790, rd, u64{w}, u64{h});
    const u64 ctx = R<u64>(rd + 0x2d8);
    DepthStencil(ctx, R<u64>(rd + 0x3bf8));
    Blend(ctx, R<u64>(rd + 0x3ca8), 0x02524080);
    Rasterizer(ctx, R<u64>(rd + 0x3c18), 0);
    W<u64>(ctx + 0x68, 0);
    Topology(ctx, 5);
    Targets(ctx, 4, R<u64>(rd + 0x4078), 0);
    Viewport(ctx, w, h);
    VertexShader(ctx, R<u64>(rd + 0x838));
    PixelShader(ctx, R<u64>(R<u32>(set + 0x3c) == 1 ? rd + 0xdf8 : rd + 0xe88));
    W<u32>(ctx + 0x46a8, (R<u32>(ctx + 0x46a8) & 0xffc0ffffu) | 0x80000u);
    W<u8>(ctx + 0x46a4, 1);
    W<u64>(ctx + 0x980, R<u64>(set + 0x48));
    DrawAuto(ctx, 3, 0);
    W<u64>(ctx + 0x980, 0);
    W<u32>(ctx + 0x46a8, R<u32>(ctx + 0x46a8) & 0xffc0ffffu);
    W<u8>(ctx + 0x46a4, 1);
}

// ----- call hooks -----
u64 Ctx(u64 rd) {
    return R<u64>(rd + 0x2d8);
}
u64 PS4_SYSV_ABI SunShadowMaskHook(u64 rd, u64 mask, u64 depth, u64 depth_view, u64 view, u64 a5, u64, u64) {
    return Run("sun_mask", "PassSunShadowMask", Ctx(rd), {rd, mask, depth, depth_view, view, a5, 0, 0},
               [&] { SunShadowMask(rd, mask, depth, depth_view, view); });
}
u64 PS4_SYSV_ABI DownsampleDepthHook(u64 rd, u64 target, u64 source, u64 w, u64 h, u64 a5, u64, u64) {
    return Run("downsample", "PassDownsampleDepth", Ctx(rd), {rd, target, source, w, h, a5, 0, 0},
               [&] { DownsampleDepth(rd, target, source, static_cast<u32>(w), static_cast<u32>(h)); });
}
u64 PS4_SYSV_ABI FullscreenTriHook(u64 rd, u64 shader, u64 s0, u64 s1, u64 s2, u64 s3, u64, u64) {
    return Run("fullscreen", "PassFullscreenTri", Ctx(rd), {rd, shader, s0, s1, s2, s3, 0, 0},
               [&] { FullscreenTri(rd, static_cast<u32>(shader), s0, s1, s2, s3); });
}
u64 PS4_SYSV_ABI DebugTargetQuadHook(u64 rd, u64 srv, u64 matrix, u64 rect, u64 level, u64 a5, u64, u64) {
    return Run("debug_quad", "PassDebugTargetQuad", Ctx(rd), {rd, srv, matrix, rect, level, a5, 0, 0},
               [&] { DebugTargetQuad(rd, srv, matrix, rect, static_cast<u32>(level)); });
}
u64 PS4_SYSV_ABI SpareTargetHook(u64 rd, u64 w, u64 h, u64, u64, u64, u64, u64) {
    if (Off("spare_target")) {
        return 0;
    }
    // device creation only (no context state): ours always, also under a verify of its caller
    SpareTarget(rd, static_cast<u32>(w), static_cast<u32>(h));
    CounterOf("spare_target").runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI LightingFallbackHook(u64 rd, u64 set, u64 a2, u64 a3, u64 a4, u64 a5, u64, u64) {
    return Run("lighting_fallback", "PassLightingFallback", Ctx(rd), {rd, set, a2, a3, a4, a5, 0, 0}, [&] { LightingFallback(rd, set); });
}

} // namespace

void EngineDraw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3) {
    if (engine_snaps != nullptr) {
        engine_snaps->push_back(TakeSnap(ctx, kind, a1, a2, a3));
    }
}

u64 FindHandler(const char* name) {
    const std::string n = name;
    if (n == "pass_sun_mask") {
        return reinterpret_cast<u64>(&SunShadowMaskHook);
    }
    if (n == "pass_downsample") {
        return reinterpret_cast<u64>(&DownsampleDepthHook);
    }
    if (n == "pass_fullscreen") {
        return reinterpret_cast<u64>(&FullscreenTriHook);
    }
    if (n == "pass_debug_quad") {
        return reinterpret_cast<u64>(&DebugTargetQuadHook);
    }
    if (n == "pass_spare_target") {
        return reinterpret_cast<u64>(&SpareTargetHook);
    }
    if (n == "pass_lighting_fallback") {
        return reinterpret_cast<u64>(&LightingFallbackHook);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out;
    std::lock_guard lock{counters_mutex};
    out["legacy"] = LegacyOn();
    for (const auto& [n, c] : counters) {
        out[n] = {{"ours", c->runs.load()}, {"engine", c->engine.load()}, {"verify", {c->verify_runs.load(), c->verify_diffs.load()}}};
    }
    out["first_diff"] = first_diff;
    return out;
}

} // namespace Core::NativePassLoops
