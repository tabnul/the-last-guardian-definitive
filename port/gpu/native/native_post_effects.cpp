// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A10: see native_post_effects.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <atomic>
#include <bit>
#include <chrono>
#include <string>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_post_effects.h"

namespace Core::NativePostEffects {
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
constexpr u64 RenderDevice = 0x0689eed8; // the render device pointer
u64 Device() {
    return R<u64>(Global(RenderDevice));
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_POST_EFFECTS"); return e != nullptr && e[0] == '1'; }();
    return on;
}

/// The engine's device context interface (Direct3D-11 shaped virtual slots).
struct Context {
    u64 self;
    u64 Slot(u32 offset) const {
        return R<u64>(R<u64>(self) + offset);
    }
    void SetCsConstants(u32 first, u32 count, const u64* buffers) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(Slot(0x28))(self, first, count, buffers);
    }
    void SetCsShader(u64 shader) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Slot(0x38))(self, shader, 0, 0);
    }
    void SetCsResources(u32 first, u32 count, const u64* views) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(Slot(0x40))(self, first, count, views);
    }
    void SetCsUavs(u32 first, u32 count, const u64* views, const u32* initial_counts) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*, const u32*)>(Slot(0x48))(self, first, count, views, initial_counts);
    }
    void Dispatch(u32 x, u32 y, u32 z) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Slot(0x50))(self, x, y, z);
    }
    /// virtual + 0x58: the dispatch whose group counts come from the cull set's list (first argument a 32-bit field of the set).
    void Dispatch58(u32 a, u32 b, u32 c) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(Slot(0x58))(self, a, b, c);
    }
    void UpdateSubresource(u64 buffer, u64 source) const {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64, u64, u32, u32)>(Slot(0xd0))(self, buffer, 0, 0, source, 0, 0);
    }
};

std::atomic<u64> cull_calls{0};
std::atomic<u64> sv_calls{0}, sv_points{0}, sv_views{0}, sv_singular{0}, sv_map_failed{0};
std::atomic<u64> svv_calls{0}, svv_views{0}, svv_words_differ{0};

bool VerifyOn(const char* what) {
    static const std::string modes = [] { const char* e = std::getenv("TLG_VKB_PE_VERIFY"); return e != nullptr ? std::string{e} : std::string{}; }();
    return modes.find(what) != std::string::npos;
}

/// The engine's spin lock of a pass object (32-bit word, 0 free / 1 held).
void Lock(u64 word) {
    auto lock = std::atomic_ref<u32>(*reinterpret_cast<u32*>(word));
    for (u32 expected = 0; !lock.compare_exchange_strong(expected, 1); expected = 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}
void Unlock(u64 word) {
    u32 expected = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(word)).compare_exchange_strong(expected, 0);
}

#pragma clang fp contract(off)
/// One shadow view's 4x4 (the light's matrix holder + 0x110, rows of 4) inverted by cofactors, in the engine's operation order (plain multiply / add, no FMA).
/// out: 16 floats (+ 0x4010 / + 0x4030 of the pass object); false when |det| <= the engine's epsilon (the caller writes the engine's default rows).
bool InvertShadowMatrix(u64 m, float* out, float epsilon) {
    const auto e = [m](u32 r, u32 c) { return R<float>(m + 0x110 + 0x10 * r + 4 * c); };
    const float m00 = e(0, 0), m01 = e(0, 1), m02 = e(0, 2), m03 = e(0, 3);
    const float m10 = e(1, 0), m11 = e(1, 1), m12 = e(1, 2), m13 = e(1, 3);
    const float m20 = e(2, 0), m21 = e(2, 1), m22 = e(2, 2), m23 = e(2, 3);
    const float m30 = e(3, 0), m31 = e(3, 1), m32 = e(3, 2), m33 = e(3, 3);
    // 2x2 minors of the right columns (2, 3) ...
    const float r01 = m13 * m02 - m12 * m03, r02 = m23 * m02 - m22 * m03, r03 = m33 * m02 - m32 * m03;
    const float r12 = m23 * m12 - m22 * m13, r13 = m33 * m12 - m32 * m13, r23 = m33 * m22 - m32 * m23;
    // ... and of the left columns (0, 1)
    const float l01 = m11 * m00 - m01 * m10, l02 = m21 * m00 - m20 * m01, l03 = m31 * m00 - m30 * m01;
    const float l12 = m10 * m21 - m20 * m11, l13 = m10 * m31 - m30 * m11, l23 = m20 * m31 - m30 * m21;
    // column 0 / 1 cofactors (unsigned)
    const float p0 = (m11 * r23 - m21 * r13) + m31 * r12, p1 = (m31 * r02 - m21 * r03) + m01 * r23;
    const float p2 = (m31 * r01 - m11 * r03) + m01 * r13, p3 = (m21 * r01 - m11 * r02) + m01 * r12;
    const float even = p2 * m20 + p0 * m00, odd = p3 * m30 + p1 * m10;
    const float det = even - odd;
    const float abs_det = 0.0f < det ? det : odd - even;
    if (!(abs_det > epsilon)) {
        return false;
    }
    const float q0 = (m10 * r23 - m20 * r13) + m30 * r12, q1 = (m00 * r23 - m20 * r03) + m30 * r02;
    const float q2 = (m00 * r13 - m10 * r03) + m30 * r01, q3 = (m00 * r12 - m10 * r02) + m20 * r01;
    // columns 2 / 3 from the left minors
    const float c0 = (l23 * m13 + l12 * m33) - l13 * m23, c1 = (l23 * m03 + l02 * m33) - l03 * m23;
    const float c2 = (l13 * m03 + l01 * m33) - l03 * m13, c3 = (l12 * m03 + l01 * m23) - l02 * m13;
    const float d0 = (l23 * m12 + l12 * m32) - l13 * m22, d1 = (l23 * m02 + l02 * m32) - l03 * m22;
    const float d2 = (l13 * m02 + l01 * m32) - l03 * m12, d3 = (l12 * m02 + l01 * m22) - l02 * m12;
    const float inv = 1.0f / det, neg = -inv;
    const float values[16] = {inv * p0, neg * p1, inv * p2, neg * p3, neg * q0, inv * q1, neg * q2, inv * q3,
                              inv * c0, c1 * neg, inv * c2, c3 * neg, d0 * neg, inv * d1, d2 * neg, inv * d3};
    std::memcpy(out, values, sizeof(values));
    return true;
}
#pragma clang fp contract(on)

/// The shadow views' rows of the pass object (+ 0x4010 + 0x40 k matrices, + 0x4110 + 0x10 k size words), from the device's shadow view table.
template <class Sink>
void ShadowViewRows(Sink&& sink) {
    const u64 device = Device();
    const float epsilon = R<float>(Global(0x024f14e0));
    for (u32 i = 0; i < R<u32>(device + 0x4400); ++i) {
        const u32 id = R<u32>(device + 0x43f0 + 4ull * i);
        const u64 light = R<u64>(device + 0x41f0 + 0x10ull * id);
        const u32 slot = R<u32>(device + 0x41f8 + 0x10ull * id);
        const u64 holder = R<u64>(light + 0x2c8);
        float matrix[16];
        const bool regular = InvertShadowMatrix(holder, matrix, epsilon);
        if (!regular) {
            std::memcpy(matrix, reinterpret_cast<const void*>(Global(0x024fd840)), 0x20);
            std::memcpy(matrix + 8, reinterpret_cast<const void*>(Global(0x024fd820)), 0x20);
        }
        const float size = static_cast<float>(R<u32>(device + 0x4118));
        const u32 words[4] = {std::bit_cast<u32>(size), std::bit_cast<u32>(R<float>(Global(0x024f14dc)) / size), R<u32>(holder + 8), R<u32>(holder + 4)};
        sink(slot, matrix, words, regular);
    }
}

} // namespace

u64 PS4_SYSV_ABI TileLightCull(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64, u64 caller_rsp) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 frame = R<u64>(caller_rsp); // the 7th argument: the frame's view constants
    const u64 device = Device();
    const Context ctx{ctx_object};
    const u64 tiles = R<u64>(cull); // tile counts x / y (two 32-bit words)
    // the cull constants at + 0xa0: the 4 rows at frame + 0x00 (projection), the first three columns of the 4x4 at frame + 0x80 (as rows), the depth range of the
    // object at frame + 0x298, tile counts, the device's screen size words, the view's two words
    std::memcpy(reinterpret_cast<void*>(cull + 0xa0), reinterpret_cast<const void*>(frame), 0x40);
    for (u32 column = 0; column < 3; ++column) {
        for (u32 row = 0; row < 4; ++row) {
            W<u32>(cull + 0xe0 + 0x10 * column + 4 * row, R<u32>(frame + 0x80 + 0x10 * row + 4 * column));
        }
    }
    const u64 range = R<u64>(frame + 0x298);
    W<u64>(cull + 0x110, R<u64>(range + 0x1f8));
    W<u32>(cull + 0x118, R<u32>(range + 0x1f0));
    W<u32>(cull + 0x11c, R<u32>(range + 0x1f4));
    W<u64>(cull + 0x120, tiles);
    W<u64>(cull + 0x128, R<u64>(cull + 8));
    W<u64>(cull + 0x130, R<u64>(device + 0x31d0));
    W<u64>(cull + 0x138, R<u64>(device + 0x31d8));
    W<u32>(cull + 0x140, R<u32>(view + 0x18));
    W<u32>(cull + 0x144, R<u32>(view + 0x40));
    W<u32>(cull + 0x148, 0);
    W<u32>(cull + 0x14c, 0);
    const u64 constants = R<u64>(cull + 0x150);
    ctx.UpdateSubresource(constants, cull + 0xa0);
    ctx.SetCsConstants(0, 1, &constants);
    const u64 shared[4] = {R<u64>(device + 0x4458), R<u64>(device + 0x4448), R<u64>(device + 0x4460), R<u64>(device + 0x4468)};
    {
        const u64 uavs[3] = {R<u64>(cull + 0x70), R<u64>(cull + 0x98), R<u64>(cull + 0x80)};
        ctx.SetCsUavs(0, 3, uavs, nullptr);
        const u64 inputs[7] = {in0, in1, in2, shared[0], shared[1], shared[2], shared[3]};
        ctx.SetCsResources(0, 7, inputs);
        ctx.SetCsShader(R<u64>(device + 0x1298)); // clear
        ctx.Dispatch(1, 1, 1);
        ctx.SetCsShader(R<u64>(device + 0x12a8)); // per tile
        ctx.Dispatch(static_cast<u32>(tiles), static_cast<u32>(tiles >> 32), 1);
    }
    {
        const u64 uavs[3] = {R<u64>(cull + 0x20), R<u64>(cull + 0x48), R<u64>(cull + 0x50)};
        ctx.SetCsUavs(0, 3, uavs, nullptr);
        const u64 inputs[8] = {in0, in1, in2, shared[0], shared[1], shared[2], shared[3], R<u64>(cull + 0x68)};
        ctx.SetCsResources(0, 8, inputs);
        ctx.SetCsShader(R<u64>(device + 0x12b8)); // list pass
        ctx.Dispatch58(R<u32>(cull + 0x58), static_cast<u32>(tiles >> 32), 1);
    }
    const u64 none[8] = {};
    ctx.SetCsUavs(0, 6, none, nullptr);
    ctx.SetCsResources(0, 8, none);
    ctx.SetCsShader(0);
    cull_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI ShadowViewPass(u64 pass, u64 ctx_object, u64 frame, u64 view, u64 scene, u64, u64, u64) {
    if (LegacyOn() || VerifyOn("sv")) {
        return 0;
    }
    const Context ctx{ctx_object};
    const u64 device = Device();
    Lock(pass + 0x4004);
    const u32 points = R<u32>(pass + 0x4000);
    if (points != 0) {
        u64 mapped = 0;
        using Map = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64*);
        const s32 mapped_ok = reinterpret_cast<Map>(ctx.Slot(0x98))(ctx_object, R<u64>(pass + 0x4180), 0, 4, 0, points << 4, &mapped);
        if (mapped_ok >= 0) {
            std::memcpy(reinterpret_cast<void*>(mapped), reinterpret_cast<const void*>(frame + 0x29e20), 0x10ull * points);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32)>(ctx.Slot(0xc8))(ctx_object, R<u64>(pass + 0x4180), 0);
        } else {
            sv_map_failed.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 k = 0; k < 4; ++k) {
            W<u32>(pass + 0x4160 + 4 * k, points);
        }
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u32, u64)>(Global(0x01c70cc0))(device, ctx_object, 1, scene); // the environment textures, compute stage
        {
            const u64 target_set = R<u64>(view + 0x38);
            const u64 inputs[7] = {R<u64>(R<u64>(R<u64>(view + 0x20) + 0x20) + 0x48), R<u64>(device + 0x4448), R<u64>(device + 0x4458), R<u64>(target_set + 0x18),
                                   R<u64>(device + 0x87e8), R<u64>(device + 0x4460), R<u64>(target_set + 0x38)};
            ctx.SetCsResources(0x20, 7, inputs);
        }
        ShadowViewRows([&](u32 slot, const float* matrix, const u32* words, bool regular) {
            std::memcpy(reinterpret_cast<void*>(pass + 0x4010 + 0x40ull * slot), matrix, 0x40);
            std::memcpy(reinterpret_cast<void*>(pass + 0x4110 + 0x10ull * slot), words, 0x10);
            sv_views.fetch_add(1, std::memory_order_relaxed);
            if (!regular) {
                sv_singular.fetch_add(1, std::memory_order_relaxed);
            }
        });
        W<u64>(pass + 0x4150, R<u64>(R<u64>(R<u64>(scene + 0x448) + 0x2c8) + 0x28)); // the scene target size
        W<u64>(pass + 0x4158, 0);
        const u64 constants = R<u64>(pass + 0x4170);
        ctx.UpdateSubresource(constants, pass + 0x4010);
        ctx.SetCsConstants(0xb, 1, &constants);
        const u64 inputs[6] = {R<u64>(device + 0x41b0), R<u64>(device + 0x4188), R<u64>(device + 0x4190), R<u64>(device + 0x4198), R<u64>(device + 0x41a0),
                               R<u64>(pass + 0x4188)};
        ctx.SetCsResources(100, 6, inputs);
        ctx.SetCsShader(R<u64>(device + 0x10b8));
        u64 uav = R<u64>(pass + 0x4198);
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.Dispatch((points + 0x3f) >> 6, 1, 1);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(ctx.Slot(0xa0))(ctx_object);
        uav = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        sv_points.fetch_add(points, std::memory_order_relaxed);
    }
    Unlock(pass + 0x4004);
    sv_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI ShadowViewVerify(GuestHooks::MidContext* c) {
    // the engine's pass after its shadow view loop (0x01c44e03): r13 = the pass object
    if (!VerifyOn("sv")) {
        return 0;
    }
    const u64 pass = c->r13;
    ShadowViewRows([&](u32 slot, const float* matrix, const u32* words, bool) {
        for (u32 k = 0; k < 16; ++k) {
            if (std::bit_cast<u32>(matrix[k]) != R<u32>(pass + 0x4010 + 0x40ull * slot + 4 * k)) {
                svv_words_differ.fetch_add(1, std::memory_order_relaxed);
            }
        }
        for (u32 k = 0; k < 4; ++k) {
            if (words[k] != R<u32>(pass + 0x4110 + 0x10ull * slot + 4 * k)) {
                svv_words_differ.fetch_add(1, std::memory_order_relaxed);
            }
        }
        svv_views.fetch_add(1, std::memory_order_relaxed);
    });
    svv_calls.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "post_tile_cull") {
        return reinterpret_cast<u64>(&TileLightCull);
    }
    if (n == "post_shadow_views") {
        return reinterpret_cast<u64>(&ShadowViewPass);
    }
    if (n == "post_shadow_views_verify") {
        return reinterpret_cast<u64>(&ShadowViewVerify);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"tile_cull", {{"calls", cull_calls.load()}}},
            {"shadow_views", {{"calls", sv_calls.load()}, {"points", sv_points.load()}, {"views", sv_views.load()}, {"singular", sv_singular.load()},
                              {"map_failed", sv_map_failed.load()}}},
            {"shadow_views_verify", {{"calls", svv_calls.load()}, {"views", svv_views.load()}, {"words_differ", svv_words_differ.load()}}}};
}

} // namespace Core::NativePostEffects
