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
constexpr std::pair<u32, u32> SnapRegions[] = {{0x58, 0x80},     {0x170, 0x174},   {0x1f0, 0x1f4},   {0x290, 0x298},   {0x2d0, 0x2d8},
                                               {0x310, 0x318},   {0x350, 0x358},   {0x980, 0xa00},   {0x4480, 0x4484}, {0x4484, 0x44c8},
                                               {0x44d0, 0x44d8}, {0x44e8, 0x4504}, {0x4690, 0x46a0}, {0x46a8, 0x46ac}, {0x46c8, 0x46d0},
                                               {0x46e0, 0x46ec}, {0x46f0, 0x470c}};
/// The context state saved and put back around our dry run (dirty bytes included).
constexpr std::pair<u32, u32> SaveRegions[] = {{0x58, 0x80}, {0x170, 0x178}, {0x1f0, 0x1f8}, {0x290, 0x2a0}, {0x2d0, 0x2e0},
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


// ----- part 2: the primitive list passes and the sky -----
void DrawIndexed(u64 ctx, u32 count, u32 start, u32 base, u32 flag) {
    if (dry_snaps != nullptr) {
        dry_snaps->push_back(TakeSnap(ctx, 0, count, start, base));
        return;
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32, u32)>(Global(DrawIndexedFn))(ctx, count, start, base, flag);
}
/// The vertex count of a part: (primitives, kind) -> triangles x 3, strip + 2, lines x 2, points; other kinds 0.
u32 PartVertices(u32 primitives, u8 kind) {
    switch (kind) {
    case 0:
        return primitives * 3;
    case 1:
        return primitives + 2;
    case 2:
        return primitives * 2;
    case 3:
        return primitives;
    default:
        return 0;
    }
}
/// A primitive item's geometry source (item + 0x20) bound when it differs from the last one: its render holder (+ 0x38, made on first
/// use: 0x28 bytes, vtable 0x026e6e48, 0x01c45ba0, then its streams 0x01c45fb0) -> the vertex buffer (+ 0x48 -> + 0x38) as constant
/// buffer 0x10 (+ 0x70, size + 0x170) and the index buffer (+ 0x50 -> + 0x38 -> + 0x20, or none) at + 0x58 with format 0x39 (+ 0x60).
/// Returns false when the holder has no vertex buffer (the item is skipped, the last source kept).
bool BindSource(u64 rd, u64 src) {
    u64 holder = R<u64>(src + 0x38);
    if (holder == 0) {
        holder = CallA(0x024bd918, u64{0x28});
        CallA(0x01c80b60, holder);
        W<u64>(holder, Global(0x026e6e48));
        W<u64>(holder + 0x20, 0);
        CallA(0x01c45ba0, holder, src);
        W<u64>(src + 0x38, holder);
        CallA(0x01c45fb0, holder, R<u64>(rd + 0x2d8), src, u64{0});
    }
    const u64 streams = R<u64>(holder + 0x20);
    const u64 vb = R<u64>(R<u64>(streams + 0x48) + 0x38);
    if (vb == 0) {
        return false;
    }
    const u64 ib_holder = R<u64>(streams + 0x50);
    const u64 ib = ib_holder != 0 ? R<u64>(ib_holder + 0x38) : 0;
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x70, R<u64>(vb + 0x20));
    W<u32>(ctx + 0x170, R<u32>(vb + 0x40));
    W<u32>(ctx + 0x1f0, 0);
    W<u64>(ctx + 0x58, ib != 0 ? R<u64>(ib + 0x20) : 0);
    W<u64>(ctx + 0x60, 0x39);
    return true;
}
/// A colour constant from bytes b0..b3 at `rgba` and `scale`: (b2 s k, b1 s k, b0 s k, b3 k), k = the 1/255 at `k_global`, into render
/// device + 0x2d10 and sent to the constant buffer + 0x2db0.
void ColourConstant(u64 rd, u64 rgba, float scale, u64 k_global) {
    const float k = R<float>(Global(k_global));
    const float ks = k * scale;
    const float f[4] = {ks * static_cast<float>(R<u8>(rgba + 2)), ks * static_cast<float>(R<u8>(rgba + 1)), ks * static_cast<float>(R<u8>(rgba)),
                        k * static_cast<float>(R<u8>(rgba + 3))};
    std::memcpy(reinterpret_cast<void*>(rd + 0x2d10), f, 16);
    const u64 ctx = R<u64>(rd + 0x2d8);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(ctx, 0xd0))(ctx, R<u64>(rd + 0x2db0), 0, 0, rd + 0x2d10, 0, 0);
}
/// One part drawn: topology from 0x025384d0 [kind], indexed (the source has an index buffer: count, start, base = item + 0x60, 1) or auto.
void DrawPart(u64 rd, u64 part, u64 item, u64 src) {
    const u8 kind = R<u8>(part + 0x20);
    Topology(R<u64>(rd + 0x2d8), R<u32>(Global(0x025384d0) + 4ull * kind));
    const u32 n = PartVertices(R<u32>(part + 0x14), kind);
    if (R<u64>(src + 0x50) != 0) {
        DrawIndexed(R<u64>(rd + 0x2d8), n, R<u32>(part + 0x10), R<u32>(item + 0x60), 1);
    } else {
        DrawAuto(R<u64>(rd + 0x2d8), n, R<u32>(part + 0x10));
    }
}
/// 0x01c701e0: a view's primitive list `kind` (view + 0x478 + 0x18 * kind, count + 8) with the shadow slot shaders (vertex + 0x428, pixel
/// + 0x938, sampler + 0x3d90): items without a draw callback (+ 0x38) by geometry source; per part its material (+ 0x18) picks blend
/// (0x025b04f0 [+ 0x158], factors 0x02523ab0) and pixel shader (kind 5: + 0x958, 4: + 0x948, else + 0x938), its resources
/// (0x01c92b60) and its colour constants (+ 0x98 bytes, + 0x9c scale).
void ShadowSlotPass(u64 rd, u64 view, s32 kind) {
    VertexShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x428));
    PixelShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x938));
    W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d90));
    const u64 list = view + 0x478 + 0x18 * static_cast<s64>(kind);
    u32 blend = 0x18;
    u64 prev = 0;
    for (u32 i = 0; i < R<u32>(list + 8); ++i) {
        const u64 item = R<u64>(R<u64>(list) + 8ull * static_cast<s32>(i));
        if (R<u64>(item + 0x38) != 0) {
            continue;
        }
        const u64 src = R<u64>(item + 0x20);
        if (src != prev) {
            if (src == 0 || !BindSource(rd, src)) {
                continue;
            }
            prev = src;
        }
        if (prev == 0) {
            continue;
        }
        CallA(0x01c932d0, R<u64>(rd + 0x2d8), item);
        for (u32 p = 0; p < R<u16>(item + 0x64); ++p) {
            const u64 part = R<u64>(item + 0x58) + 0x38ull * p;
            const u64 material = R<u64>(part + 0x18);
            const s64 mk = R<s32>(material + 0x158);
            u32 b = 0;
            u64 ps = R<u64>(rd + 0x938);
            if (static_cast<u64>(mk) < 6) {
                b = R<u32>(Global(0x025b04f0) + 4ull * static_cast<u64>(mk));
                ps = mk == 5 ? R<u64>(rd + 0x958) : mk == 4 ? R<u64>(rd + 0x948) : R<u64>(rd + 0x938);
            }
            PixelShader(R<u64>(rd + 0x2d8), ps);
            if (b != blend) {
                blend = b;
                Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3ca8 + 8ull * b), 0x02523ab0);
            }
            CallA(0x01c92b60, R<u64>(rd + 0x2d8), material);
            ColourConstant(rd, material + 0x98, R<float>(material + 0x9c), 0x024f1578);
            DrawPart(rd, part, item, prev);
        }
    }
    W<u64>(R<u64>(rd + 0x2d8) + 0x980, 0);
}
/// 0x01c70820: a view's primitive list `kind` drawn with the state set before; flag bit 0: per part colour constants (part bytes + 0,
/// scale + 4; constant slots + 0x290 / + 0x310 = + 0x2db0), bit 1: per part texture (part + 8 through 0x01c59060, its + 0x48 view as SRV;
/// a part without one is not drawn).
void IndexedAutoPasses(u64 rd, u64 view, s32 kind, u32 flags) {
    const u64 list = view + 0x478 + 0x18 * static_cast<s64>(kind);
    if (R<u32>(list + 8) != 0) {
        u64 prev = 0;
        for (u32 i = 0; i < R<u32>(list + 8); ++i) {
            const u64 item = R<u64>(R<u64>(list) + 8ull * static_cast<s32>(i));
            if (R<u64>(item + 0x38) != 0) {
                continue;
            }
            const u64 src = R<u64>(item + 0x20);
            if (src != prev) {
                if (src == 0 || !BindSource(rd, src)) {
                    continue;
                }
            }
            prev = 0;
            if (src == 0) {
                continue;
            }
            CallA(0x01c932d0, R<u64>(rd + 0x2d8), item);
            prev = src;
            for (u32 p = 0; p < R<u16>(item + 0x64); ++p) {
                const u64 part = R<u64>(item + 0x58) + 0x38ull * p;
                if ((flags & 1) != 0) {
                    const u64 ctx = R<u64>(rd + 0x2d8);
                    W<u64>(ctx + 0x290, R<u64>(rd + 0x2db0));
                    W<u64>(ctx + 0x310, R<u64>(rd + 0x2db0));
                    ColourConstant(rd, part, R<float>(part + 4), 0x024f157c);
                }
                if ((flags & 2) != 0) {
                    const u64 tex = R<u64>(part + 8);
                    if (tex == 0) {
                        continue;
                    }
                    const u64 gpu = CallA(0x01c59060, rd, tex);
                    W<u64>(R<u64>(rd + 0x2d8) + 0x980, gpu != 0 ? R<u64>(gpu + 0x48) : 0);
                }
                DrawPart(rd, part, item, src);
            }
        }
    }
    W<u64>(R<u64>(rd + 0x2d8) + 0x980, 0);
}
/// 0x01c7fc90: the sky / cloud target: the cloud resource (name 0x0258ec5c, requested once through the resource system with the callback
/// 0x01c800c0 into render device + 0x4040; the class default of name 0x0258ec7f kept at + 0x4048), then, once the resource is loaded
/// (+ 0x16 bit 1), the target + 0x4050 made again at w x h with `samples` when it differs (format 0x1a; view kind 6 for more than one
/// sample, else 4) and cleared to 0.
void SkyboxCloud(u64 rd, u32 w, u32 h, u32 samples) {
    if (R<u64>(rd + 0x4048) == 0) {
        const u64 core = R<u64>(R<u64>(Global(App)) + 0x38);
        StaticName(0x0691f140, 0x0691f148, 0x0258ec5c, 0x22);
        W<u32>(core + 0x100, 1);
        CallA(0x01f80b30, R<u64>(core + 0xf8), Global(0x0691f148), Global(0x01c800c0), rd + 0x4040, u64{0}, u64{0});
        const u64 text = Global(0x0258ec7f);
        u32 name = static_cast<u32>(CallA(0x01e45240, text, CallA(0x01e45080, text) & 0xffffffffu, u64{0x27}, u64{1}));
        const u32 held = name;
        const u64 o = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(0x069a3410)), reinterpret_cast<u64>(&name), u64{0});
        SwapRef(rd + 0x4048, o);
        NameUnref(held);
    }
    const u64 res = R<u64>(rd + 0x4040);
    if (res == 0 || (R<u8>(res + 0x16) & 2) == 0) {
        return;
    }
    if (const u64 t = R<u64>(rd + 0x4050); t != 0) {
        if (R<u32>(t + 0x2c) == w && R<u32>(t + 0x30) == h && R<u32>(t + 0x3c) == samples) {
            return;
        }
        const s32 refs = R<s32>(t + 8);
        W<s32>(t + 8, refs - 1);
        if (refs <= 1) {
            VcallVoid(t, 8);
        }
        W<u64>(rd + 0x4050, 0);
    }
    const u64 o = CallA(0x024bd918, u64{0x68});
    CallA(0x01c80b60, o);
    std::memset(reinterpret_cast<void*>(o + 0x20), 0, 0x10);
    W<u64>(o + 0x30, 0);
    std::memset(reinterpret_cast<void*>(o + 0x40), 0, 0x20);
    W<u64>(o, Global(0x026e74c0));
    W<u64>(o + 0x60, 0);
    W<u64>(rd + 0x4050, o);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64, u64)>(Global(0x01c96220))(
        o, w, h, 0, 1, 0x28, 0x1a, 0x1a, 0, samples, 1, 0, 0);
    const u64 tex = R<u64>(o + 0x40);
    const u64 v = CallA(0x024bd918, u64{0x98});
    W<u64>(v, Global(0x026fe4b0));
    W<u64>(v + 8, 1);
    W<u32>(v + 0x18, 0x16);
    W<u64>(v + 0x10, std::atomic_ref<u64>(*reinterpret_cast<u64*>(Global(0x067d6b28))).fetch_add(1));
    W<u64>(v, Global(0x026fe110));
    W<u64>(v + 0x20, 0);
    W<u64>(v + 0x28, 0xffffffff00000000ull);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(R<u64>(Global(0x06b03558)) + 0x10090)).fetch_add(1);
    std::memset(reinterpret_cast<void*>(v + 0x30), 0, 0x10);
    W<u64>(v, Global(0x026fe3b0));
    W<u64>(v + 0x30, tex);
    std::atomic_ref<u64>(*reinterpret_cast<u64*>(tex + 8)).fetch_add(1);
    W<u32>(v + 0x40, 0x1a);
    W<u32>(v + 0x44, samples > 1 ? 6 : 4);
    W<u32>(v + 0x48, 0);
    W<u64>(v + 0x4c, 0); // the engine leaves 8 bytes of its stack here (unused words of the view description)
    CallA(0x02491080, v);
    W<u64>(o + 0x60, v);
    alignas(16) const u8 zero[16] = {};
    CallA(0x02483380, R<u64>(rd + 0x2d8), R<u64>(R<u64>(rd + 0x4050) + 0x60), reinterpret_cast<u64>(zero));
}


// ----- part 3: the shadowed light mask -----
/// The light mask constants (render device + 0x2dc0 .. + 0x2e0c): the light's projection (light + 0x90) inverted (identity when its
/// determinant is within 1e-5 of 0) times the view's two matrices (view + 0x210, + 0x250) and the light's rows + 0xd0 .. + 0x10c, the atlas
/// size and its inverse, the light's + 8 / + 4 words. Generated from our trace of the engine's code (float order kept, no FMA).
void LightMaskConstants(u64 rd, u64 light, u64 view) {
    const float t3 = (R<float>(light + 0xac) * R<float>(light + 0x98)) - (R<float>(light + 0xa8) * R<float>(light + 0x9c));
    const float t6 = (R<float>(light + 0xbc) * R<float>(light + 0x98)) - (R<float>(light + 0xb8) * R<float>(light + 0x9c));
    const float t10 = (R<float>(light + 0xcc) * R<float>(light + 0x98)) - (R<float>(light + 0xc8) * R<float>(light + 0x9c));
    const float t12 = (R<float>(light + 0xbc) * R<float>(light + 0xa8)) - (R<float>(light + 0xb8) * R<float>(light + 0xac));
    const float t15 = (R<float>(light + 0xcc) * R<float>(light + 0xa8)) - (R<float>(light + 0xc8) * R<float>(light + 0xac));
    const float t18 = (R<float>(light + 0xcc) * R<float>(light + 0xb8)) - (R<float>(light + 0xc8) * R<float>(light + 0xbc));
    const float t35 = (R<float>(light + 0x94) * t12) + ((R<float>(light + 0xb4) * t3) - (R<float>(light + 0xa4) * t6));
    const float t36 = (R<float>(light + 0x94) * t15) + ((R<float>(light + 0xc4) * t3) - (R<float>(light + 0xa4) * t10));
    const float t37 = (R<float>(light + 0x94) * t18) + ((R<float>(light + 0xc4) * t6) - (R<float>(light + 0xb4) * t10));
    const float t38 = (R<float>(light + 0xc4) * t12) + ((R<float>(light + 0xa4) * t18) - (R<float>(light + 0xb4) * t15));
    const float t47 = (t36 * R<float>(light + 0xb0)) + (t38 * R<float>(light + 0x90));
    const float t48 = (t37 * R<float>(light + 0xa0)) + (t35 * R<float>(light + 0xc0));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t56 = (R<float>(light + 0xa4) * R<float>(light + 0x90)) - (R<float>(light + 0x94) * R<float>(light + 0xa0));
    const float t59 = (R<float>(light + 0xb4) * R<float>(light + 0x90)) - (R<float>(light + 0xb0) * R<float>(light + 0x94));
    const float t61 = (R<float>(light + 0xc4) * R<float>(light + 0x90)) - (R<float>(light + 0xc0) * R<float>(light + 0x94));
    const float t65 = (R<float>(light + 0xa0) * R<float>(light + 0xb4)) - (R<float>(light + 0xb0) * R<float>(light + 0xa4));
    const float t67 = (R<float>(light + 0xa0) * R<float>(light + 0xc4)) - (R<float>(light + 0xc0) * R<float>(light + 0xa4));
    const float t70 = (R<float>(light + 0xb0) * R<float>(light + 0xc4)) - (R<float>(light + 0xc0) * R<float>(light + 0xb4));
    const float t71 = 1.0f / t51;
    const float t72 = -t71;
    const float t76 = t35 * t72;
    const float t77 = t36 * t71;
    const float t78 = t37 * t72;
    const float t79 = t38 * t71;
    const float t101 = t71 * (((R<float>(light + 0x90) * t12) - (R<float>(light + 0xa0) * t6)) + (R<float>(light + 0xb0) * t3));
    const float t102 = t72 * (((R<float>(light + 0x90) * t15) - (R<float>(light + 0xa0) * t10)) + (R<float>(light + 0xc0) * t3));
    const float t103 = t71 * (((R<float>(light + 0x90) * t18) - (R<float>(light + 0xb0) * t10)) + (R<float>(light + 0xc0) * t6));
    const float t104 = t72 * (((R<float>(light + 0xa0) * t18) - (R<float>(light + 0xb0) * t15)) + (R<float>(light + 0xc0) * t12));
    const float t109 = ((t70 * R<float>(light + 0xac)) + (t65 * R<float>(light + 0xcc))) - (t67 * R<float>(light + 0xbc));
    const float t114 = (t61 * R<float>(light + 0xbc)) - ((t70 * R<float>(light + 0x9c)) + (t59 * R<float>(light + 0xcc)));
    const float t119 = ((t67 * R<float>(light + 0x9c)) + (t56 * R<float>(light + 0xcc))) - (t61 * R<float>(light + 0xac));
    const float t129 = (t67 * R<float>(light + 0xb8)) - ((t70 * R<float>(light + 0xa8)) + (t65 * R<float>(light + 0xc8)));
    const float t134 = ((t70 * R<float>(light + 0x98)) + (t59 * R<float>(light + 0xc8))) - (t61 * R<float>(light + 0xb8));
    const float t148 = ((t65 * R<float>(light + 0x98)) + (t56 * R<float>(light + 0xb8))) - (t59 * R<float>(light + 0xa8));
    const float t156 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t76 : 0.0f);
    const float t157 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t77 : 0.0f);
    const float t158 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t78 : 0.0f);
    const float t159 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t79 : 1.0f);
    const float t161 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t148) : 1.0f);
    const float t162 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (((t59 * R<float>(light + 0xac)) - ((t65 * R<float>(light + 0x9c)) + (t56 * R<float>(light + 0xbc)))) * t71) : 0.f);
    const float t163 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t119) : 1.0f);
    const float t164 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t114) : 0.f);
    const float t165 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t109) : 0.f);
    const float t167 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t101 : 0.0f);
    const float t168 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t102 : 0.0f);
    const float t169 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t103 : 1.0f);
    const float t170 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t104 : 0.0f);
    const float t172 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t134) : 0.f);
    const float t173 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (((t61 * R<float>(light + 0xa8)) - ((t67 * R<float>(light + 0x98)) + (t56 * R<float>(light + 0xc8)))) * t71) : 0.f);
    const float t176 = (((0.0f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t129 * t71) : 0.f);
    const float t238 = ((R<float>(view + 0x214) * t170) + (R<float>(view + 0x210) * t159)) + ((R<float>(view + 0x218) * t165) + (R<float>(view + 0x21c) * t176));
    const float t239 = ((R<float>(view + 0x214) * t169) + (R<float>(view + 0x210) * t158)) + ((R<float>(view + 0x218) * t164) + (R<float>(view + 0x21c) * t172));
    const float t240 = ((R<float>(view + 0x214) * t168) + (R<float>(view + 0x210) * t157)) + ((R<float>(view + 0x218) * t163) + (R<float>(view + 0x21c) * t173));
    const float t241 = ((R<float>(view + 0x214) * t167) + (R<float>(view + 0x210) * t156)) + ((R<float>(view + 0x218) * t162) + (R<float>(view + 0x21c) * t161));
    const float t242 = ((R<float>(view + 0x224) * t170) + (R<float>(view + 0x220) * t159)) + ((R<float>(view + 0x228) * t165) + (R<float>(view + 0x22c) * t176));
    const float t243 = ((R<float>(view + 0x224) * t169) + (R<float>(view + 0x220) * t158)) + ((R<float>(view + 0x228) * t164) + (R<float>(view + 0x22c) * t172));
    const float t244 = ((R<float>(view + 0x224) * t168) + (R<float>(view + 0x220) * t157)) + ((R<float>(view + 0x228) * t163) + (R<float>(view + 0x22c) * t173));
    const float t245 = ((R<float>(view + 0x224) * t167) + (R<float>(view + 0x220) * t156)) + ((R<float>(view + 0x228) * t162) + (R<float>(view + 0x22c) * t161));
    const float t294 = ((R<float>(view + 0x234) * t170) + (R<float>(view + 0x230) * t159)) + ((R<float>(view + 0x238) * t165) + (R<float>(view + 0x23c) * t176));
    const float t295 = ((R<float>(view + 0x234) * t169) + (R<float>(view + 0x230) * t158)) + ((R<float>(view + 0x238) * t164) + (R<float>(view + 0x23c) * t172));
    const float t296 = ((R<float>(view + 0x234) * t168) + (R<float>(view + 0x230) * t157)) + ((R<float>(view + 0x238) * t163) + (R<float>(view + 0x23c) * t173));
    const float t297 = ((R<float>(view + 0x234) * t167) + (R<float>(view + 0x230) * t156)) + ((R<float>(view + 0x238) * t162) + (R<float>(view + 0x23c) * t161));
    const float t298 = ((R<float>(view + 0x244) * t170) + (R<float>(view + 0x240) * t159)) + ((R<float>(view + 0x248) * t165) + (R<float>(view + 0x24c) * t176));
    const float t299 = ((R<float>(view + 0x244) * t169) + (R<float>(view + 0x240) * t158)) + ((R<float>(view + 0x248) * t164) + (R<float>(view + 0x24c) * t172));
    const float t300 = ((R<float>(view + 0x244) * t168) + (R<float>(view + 0x240) * t157)) + ((R<float>(view + 0x248) * t163) + (R<float>(view + 0x24c) * t173));
    const float t301 = ((R<float>(view + 0x244) * t167) + (R<float>(view + 0x240) * t156)) + ((R<float>(view + 0x248) * t162) + (R<float>(view + 0x24c) * t161));
    const float t350 = ((t242 * R<float>(view + 0x254)) + (t238 * R<float>(view + 0x250))) + ((t294 * R<float>(view + 0x258)) + (t298 * R<float>(view + 0x25c)));
    const float t351 = ((t243 * R<float>(view + 0x254)) + (t239 * R<float>(view + 0x250))) + ((t295 * R<float>(view + 0x258)) + (t299 * R<float>(view + 0x25c)));
    const float t352 = ((t244 * R<float>(view + 0x254)) + (t240 * R<float>(view + 0x250))) + ((t296 * R<float>(view + 0x258)) + (t300 * R<float>(view + 0x25c)));
    const float t353 = ((t241 * R<float>(view + 0x250)) + (t301 * R<float>(view + 0x25c))) + ((t245 * R<float>(view + 0x254)) + (t297 * R<float>(view + 0x258)));
    const float t354 = ((t242 * R<float>(view + 0x264)) + (t238 * R<float>(view + 0x260))) + ((t294 * R<float>(view + 0x268)) + (t298 * R<float>(view + 0x26c)));
    const float t355 = ((t243 * R<float>(view + 0x264)) + (t239 * R<float>(view + 0x260))) + ((t295 * R<float>(view + 0x268)) + (t299 * R<float>(view + 0x26c)));
    const float t356 = ((t244 * R<float>(view + 0x264)) + (t240 * R<float>(view + 0x260))) + ((t296 * R<float>(view + 0x268)) + (t300 * R<float>(view + 0x26c)));
    const float t357 = ((t245 * R<float>(view + 0x264)) + (t241 * R<float>(view + 0x260))) + ((t297 * R<float>(view + 0x268)) + (t301 * R<float>(view + 0x26c)));
    const float t406 = ((R<float>(view + 0x270) * t238) + (R<float>(view + 0x278) * t294)) + ((R<float>(view + 0x274) * t242) + (R<float>(view + 0x27c) * t298));
    const float t407 = ((R<float>(view + 0x270) * t239) + (R<float>(view + 0x278) * t295)) + ((R<float>(view + 0x274) * t243) + (R<float>(view + 0x27c) * t299));
    const float t408 = ((R<float>(view + 0x270) * t240) + (R<float>(view + 0x278) * t296)) + ((R<float>(view + 0x274) * t244) + (R<float>(view + 0x27c) * t300));
    const float t409 = ((R<float>(view + 0x270) * t241) + (R<float>(view + 0x278) * t297)) + ((R<float>(view + 0x274) * t245) + (R<float>(view + 0x27c) * t301));
    const float t410 = ((R<float>(view + 0x280) * t238) + (R<float>(view + 0x288) * t294)) + ((R<float>(view + 0x284) * t242) + (R<float>(view + 0x28c) * t298));
    const float t411 = ((R<float>(view + 0x280) * t239) + (R<float>(view + 0x288) * t295)) + ((R<float>(view + 0x284) * t243) + (R<float>(view + 0x28c) * t299));
    const float t412 = ((R<float>(view + 0x280) * t240) + (R<float>(view + 0x288) * t296)) + ((R<float>(view + 0x284) * t244) + (R<float>(view + 0x28c) * t300));
    const float t413 = ((R<float>(view + 0x280) * t241) + (R<float>(view + 0x288) * t297)) + ((R<float>(view + 0x284) * t245) + (R<float>(view + 0x28c) * t301));
    const float t430 = (R<float>(light + 0xe0) * t351) + (R<float>(light + 0xd0) * t350);
    const float t431 = (R<float>(light + 0xe4) * t351) + (R<float>(light + 0xd4) * t350);
    const float t432 = (R<float>(light + 0xe8) * t351) + (R<float>(light + 0xd8) * t350);
    const float t433 = (R<float>(light + 0xec) * t351) + (R<float>(light + 0xdc) * t350);
    const float t434 = (R<float>(light + 0xe0) * t355) + (R<float>(light + 0xd0) * t354);
    const float t435 = (R<float>(light + 0xe4) * t355) + (R<float>(light + 0xd4) * t354);
    const float t436 = (R<float>(light + 0xe8) * t355) + (R<float>(light + 0xd8) * t354);
    const float t437 = (R<float>(light + 0xec) * t355) + (R<float>(light + 0xdc) * t354);
    const float t438 = R<float>(light + 0xf0) * t352;
    const float t439 = R<float>(light + 0xf4) * t352;
    const float t440 = R<float>(light + 0xf8) * t352;
    const float t441 = R<float>(light + 0xfc) * t352;
    const float t442 = R<float>(light + 0xf0) * t356;
    const float t443 = R<float>(light + 0xf4) * t356;
    const float t444 = R<float>(light + 0xf8) * t356;
    const float t445 = R<float>(light + 0xfc) * t356;
    const float t462 = ((R<float>(light + 0x100) * t353) + t438) + t430;
    const float t463 = ((R<float>(light + 0x104) * t353) + t439) + t431;
    const float t464 = ((R<float>(light + 0x108) * t353) + t440) + t432;
    const float t465 = ((R<float>(light + 0x10c) * t353) + t441) + t433;
    const float t466 = ((R<float>(light + 0x100) * t357) + t442) + t434;
    const float t467 = ((R<float>(light + 0x104) * t357) + t443) + t435;
    const float t468 = ((R<float>(light + 0x108) * t357) + t444) + t436;
    const float t469 = ((R<float>(light + 0x10c) * t357) + t445) + t437;
    const float t518 = ((t407 * R<float>(light + 0xe0)) + (t406 * R<float>(light + 0xd0))) + ((t408 * R<float>(light + 0xf0)) + (t409 * R<float>(light + 0x100)));
    const float t519 = ((t407 * R<float>(light + 0xe4)) + (t406 * R<float>(light + 0xd4))) + ((t408 * R<float>(light + 0xf4)) + (t409 * R<float>(light + 0x104)));
    const float t520 = ((t407 * R<float>(light + 0xe8)) + (t406 * R<float>(light + 0xd8))) + ((t408 * R<float>(light + 0xf8)) + (t409 * R<float>(light + 0x108)));
    const float t521 = ((t407 * R<float>(light + 0xec)) + (t406 * R<float>(light + 0xdc))) + ((t408 * R<float>(light + 0xfc)) + (t409 * R<float>(light + 0x10c)));
    const float t522 = ((t410 * R<float>(light + 0xd0)) + (t413 * R<float>(light + 0x100))) + ((t411 * R<float>(light + 0xe0)) + (t412 * R<float>(light + 0xf0)));
    const float t523 = ((t410 * R<float>(light + 0xd4)) + (t413 * R<float>(light + 0x104))) + ((t411 * R<float>(light + 0xe4)) + (t412 * R<float>(light + 0xf4)));
    const float t524 = ((t410 * R<float>(light + 0xd8)) + (t413 * R<float>(light + 0x108))) + ((t411 * R<float>(light + 0xe8)) + (t412 * R<float>(light + 0xf8)));
    const float t525 = ((t410 * R<float>(light + 0xdc)) + (t413 * R<float>(light + 0x10c))) + ((t411 * R<float>(light + 0xec)) + (t412 * R<float>(light + 0xfc)));
    const float t526 = 1.0f / static_cast<float>(static_cast<s64>(R<u32>(rd + 0x4118)));
    W<float>(rd + 0x2dc0, t462);
    W<float>(rd + 0x2dc4, t463);
    W<float>(rd + 0x2dc8, t464);
    W<float>(rd + 0x2dcc, t465);
    W<float>(rd + 0x2dd0, t466);
    W<float>(rd + 0x2dd4, t467);
    W<float>(rd + 0x2dd8, t468);
    W<float>(rd + 0x2ddc, t469);
    W<float>(rd + 0x2de0, t518);
    W<float>(rd + 0x2de4, t519);
    W<float>(rd + 0x2de8, t520);
    W<float>(rd + 0x2dec, t521);
    W<float>(rd + 0x2df0, t522);
    W<float>(rd + 0x2df4, t523);
    W<float>(rd + 0x2df8, t524);
    W<float>(rd + 0x2dfc, t525);
    W<float>(rd + 0x2e00, static_cast<float>(static_cast<s64>(R<u32>(rd + 0x4118))));
    W<float>(rd + 0x2e04, t526);
    W<u32>(rd + 0x2e08, R<u32>(light + 0x8));
    W<u32>(rd + 0x2e0c, R<u32>(light + 0x4));
}
/// 0x01c6ed40: a shadowed spot light's mask into `mask` (its + 0x50 view, viewport + 0x84 x + 0x88) over `depth` for atlas slot `slot`
/// (render device + 0x41f0 + 0x10 * slot: the light view (+ 0x2c8 = the light), its first vertex + 0xc, its atlas index + 8). Unless
/// `from_volume`, the light's volume is first drawn into the depth's stencil (no colour target, depth-stencil + 0x3bf8, blend + 0x3ce0,
/// rasterizer + 0x3c70, the volume constants + 0x3ff8, triangles, vertex shader + 0x7a8, no pixel shader, 0x24 vertices). Then the
/// constants, and the mask: blend + 0x3ca8 [8 + slot] (0x02523a60), rasterizer + 0x3c48 (stencil 8) with `from_volume` else + 0x3c78
/// (stencil 1), cascade constants + 0x4018, sampler + 0x3d68, strip, vertex shader + 0x7b8, pixel shader + 0xbf8, SRVs = the depth view
/// and the atlas texture + 0x4188 [index], 4 vertices.
void ShadowedLightMask(u64 rd, u64 view, u64 mask, u64 depth, u64 depth_view, u32 slot, u32 from_volume) {
    const u64 entry = rd + 0x41f0 + (u64{slot} << 4);
    const u64 light = R<u64>(R<u64>(entry) + 0x2c8);
    Viewport(R<u64>(rd + 0x2d8), R<u32>(mask + 0x84), R<u32>(mask + 0x88));
    if (from_volume == 0) {
        const u64 ctx = R<u64>(rd + 0x2d8);
        std::memset(reinterpret_cast<void*>(ctx + 0x4484), 0, 0x44);
        W<u8>(ctx + 0x44c8, 1);
        W<u64>(ctx + 0x44d0, depth);
        W<u8>(ctx + 0x44d8, 1);
        DepthStencil(ctx, R<u64>(rd + 0x3bf8));
        Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3ce0), 0x02523a60);
        Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c70), 0);
        const u64 c = R<u64>(rd + 0x2d8);
        W<u64>(c + 0x70, R<u64>(rd + 0x3ff8));
        W<u32>(c + 0x170, 0x10);
        W<u32>(c + 0x1f0, 0);
        W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d68));
        Topology(R<u64>(rd + 0x2d8), 4);
        VertexShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x7a8));
        PixelShader(R<u64>(rd + 0x2d8), 0);
        DrawAuto(R<u64>(rd + 0x2d8), 0x24, R<u32>(entry + 0xc));
    }
    LightMaskConstants(rd, light, view);
    {
        const u64 c = R<u64>(rd + 0x2d8);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Vcall(c, 0xd0))(c, R<u64>(rd + 0x2e10), 0, 0, rd + 0x2dc0, 0, 0);
    }
    Targets(R<u64>(rd + 0x2d8), 1, R<u64>(mask + 0x50), depth);
    DepthStencil(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3bf8));
    Blend(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3ca8 + 8ull * (slot + 8)), 0x02523a60);
    if (from_volume != 0) {
        Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c48), 8);
    } else {
        Rasterizer(R<u64>(rd + 0x2d8), R<u64>(rd + 0x3c78), 1);
    }
    {
        const u64 c = R<u64>(rd + 0x2d8);
        W<u64>(c + 0x70, R<u64>(rd + 0x4018));
        W<u32>(c + 0x170, 0x10);
        W<u32>(c + 0x1f0, 0);
    }
    W<u64>(R<u64>(rd + 0x2d8) + 0x68, R<u64>(rd + 0x3d68));
    Topology(R<u64>(rd + 0x2d8), 5);
    VertexShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0x7b8));
    PixelShader(R<u64>(rd + 0x2d8), R<u64>(rd + 0xbf8));
    const u64 ctx = R<u64>(rd + 0x2d8);
    W<u64>(ctx + 0x980, depth_view);
    W<u64>(ctx + 0x988, R<u64>(rd + 0x4188 + 8ull * R<u32>(entry + 8)));
    DrawAuto(R<u64>(rd + 0x2d8), 4, 0);
    ClearSrvs(R<u64>(rd + 0x2d8));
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

u64 PS4_SYSV_ABI ShadowSlotPassHook(u64 rd, u64 view, u64 kind, u64 a3, u64 a4, u64 a5, u64, u64) {
    return Run("shadow_slot", "PassShadowSlot", Ctx(rd), {rd, view, kind, a3, a4, a5, 0, 0}, [&] { ShadowSlotPass(rd, view, static_cast<s32>(kind)); });
}
u64 PS4_SYSV_ABI IndexedAutoHook(u64 rd, u64 view, u64 kind, u64 flags, u64 a4, u64 a5, u64, u64) {
    return Run("indexed_auto", "PassIndexedAuto", Ctx(rd), {rd, view, kind, flags, a4, a5, 0, 0},
               [&] { IndexedAutoPasses(rd, view, static_cast<s32>(kind), static_cast<u32>(flags)); });
}
u64 PS4_SYSV_ABI SkyboxCloudHook(u64 rd, u64 w, u64 h, u64 samples, u64, u64, u64, u64) {
    if (Off("skybox")) {
        CounterOf("skybox").engine.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    // resources and one clear only: ours always (the clear is a context call, the same in either run)
    SkyboxCloud(rd, static_cast<u32>(w), static_cast<u32>(h), static_cast<u32>(samples));
    CounterOf("skybox").runs.fetch_add(1, std::memory_order_relaxed);
    return Handled;
}
u64 PS4_SYSV_ABI ShadowedLightMaskHook(u64 rd, u64 view, u64 mask, u64 depth, u64 depth_view, u64 slot, u64, u64 caller_rsp) {
    const u64 from_volume = R<u32>(caller_rsp);
    return Run("light_mask", "PassShadowedLightMask", Ctx(rd), {rd, view, mask, depth, depth_view, slot, from_volume, 0},
               [&] { ShadowedLightMask(rd, view, mask, depth, depth_view, static_cast<u32>(slot), static_cast<u32>(from_volume)); });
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
    if (n == "pass_shadow_slot") {
        return reinterpret_cast<u64>(&ShadowSlotPassHook);
    }
    if (n == "pass_indexed_auto") {
        return reinterpret_cast<u64>(&IndexedAutoHook);
    }
    if (n == "pass_skybox") {
        return reinterpret_cast<u64>(&SkyboxCloudHook);
    }
    if (n == "pass_light_mask") {
        return reinterpret_cast<u64>(&ShadowedLightMaskHook);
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
