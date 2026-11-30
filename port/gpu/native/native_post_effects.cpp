// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A10: see native_post_effects.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <intrin.h>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <utility>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_ctx_trace.h"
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

std::atomic<u64> vl_calls{0}, vl_rows{0}, vl_dispatches{0}, vl_added{0}, vl_removed{0}, vlv_calls{0}, vlv_words_differ{0};

u64 Virtual(u64 object, u64 offset) {
    return R<u64>(R<u64>(object) + offset);
}
extern "C" uint32_t runtime_thread_tcb_offset(void);
/// The guest thread's TCB (fs:[0] for the engine).
u64 GuestTcb() {
    return __readgsqword(runtime_thread_tcb_offset());
}
/// A 32-bit counted engine object (+ 8, 0xdeadc0de once destroyed): one reference dropped as the engine does.
void ReleaseRef32(u64 object) {
    if (object == 0 || R<u32>(object + 8) == 0xdeadc0deu) {
        return;
    }
    std::atomic_ref<u32> refs(*reinterpret_cast<u32*>(object + 8));
    if (refs.fetch_sub(1) != 1) {
        return;
    }
    if ((R<u8>(GuestTcb() - 0x48) & 1) == 1) {
        refs.store(0xdeadc0deu);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    } else {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(0x01cd54c0))(object); // the engine's deferred delete
    }
}
constexpr u64 Allocators = 0x069ac2c0;
/// Engine arrays {ptr, u32 count, u32 capacity, u32 allocator id}: allocation and growth by the engine's allocators.
u64 Resize(u64 items, u32 allocator_id, u64 bytes) {
    if (items == 0) {
        const u64 allocator = R<u64>(Global(Allocators) + 8ull * allocator_id);
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Virtual(allocator, 0x20))(allocator, bytes, 8, 1);
    }
    const u32 header = R<u32>(items - 0x10);
    const u64 allocator = (header & 0xff) == 10 ? R<u64>(Global(Allocators) + 8ull * (header >> 16)) : 0;
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32)>(Virtual(allocator, 0x28))(allocator, items, bytes, 8, 1);
}

/// The volume objects' intrusive lists: next at + 0x238, + 0x240 the address of the slot that points at the object (the head or the previous object's + 0x238).
void ListUnlink(u64 object) {
    const u64 next = R<u64>(object + 0x238), back = R<u64>(object + 0x240);
    if (next != 0) {
        W<u64>(next + 0x240, back);
    }
    if (back != 0) {
        W<u64>(back, next);
    }
    W<u64>(object + 0x238, 0);
    W<u64>(object + 0x240, 0);
}
void ListPushFront(u64 head, u64 object) {
    const u64 first = R<u64>(head);
    if (first != 0) {
        W<u64>(first + 0x240, object + 0x238);
    }
    W<u64>(object + 0x238, first);
    W<u64>(object + 0x240, head);
    W<u64>(head, object);
}
/// The active array (volume list + 0xb0, count + 0xb8, capacity + 0xbc, allocator + 0xc0) grown as the engine grows it.
void ArrayAppend(u64 list, u64 object) {
    const u32 index = R<u32>(list + 0xb8), wanted = index + 1;
    W<u32>(list + 0xb8, wanted);
    if (wanted > R<u32>(list + 0xbc)) {
        u32 step = (wanted >> 1) + 1;
        step = step >= 0x80000 ? 0x80000 : step;
        const u32 grown = step + wanted;
        const u32 capacity = grown >= 0x1fffffff ? 0x1fffffff : grown;
        W<u32>(list + 0xbc, capacity);
        W<u64>(list + 0xb0, Resize(R<u64>(list + 0xb0), R<u32>(list + 0xc0), static_cast<u64>(capacity) << 3));
    }
    W<u64>(R<u64>(list + 0xb0) + 8ull * index, object);
}

#pragma clang fp contract(off)
/// The constant row of one active volume (the engine keeps one row: the last active object's): its three axes (+ 0x70 / + 0x80 / + 0x90) with, per axis, the
/// negated plane [-(a . (c + e)), -a] and the far distance -(-a . (e - c)), c = (a0 + a1 + a2) * K, e = + 0xa0.
void VolumeRow(u64 object, u64 row) {
    const float half = R<float>(Global(0x024f1dc4));
    const auto f = [object](u32 offset) { return R<float>(object + offset); };
    const float cx = ((f(0x70) + f(0x80)) + f(0x90)) * half, cy = ((f(0x74) + f(0x84)) + f(0x94)) * half, cz = ((f(0x78) + f(0x88)) + f(0x98)) * half;
    const float px = cx + f(0xa0), py = cy + f(0xa4), pz = cz + f(0xa8);
    const float nx = f(0xa0) - cx, ny = f(0xa4) - cy, nz = f(0xa8) - cz;
    for (u32 axis = 0; axis < 3; ++axis) {
        const u32 at = 0x70 + 0x10 * axis;
        const float ax = f(at), ay = f(at + 4), az = f(at + 8);
        const u64 out = row + 0x20 * axis; // + 0x20 / + 0x40 / + 0x60 of the list
        W<float>(out + 0x10, ax);
        W<float>(out + 0x14, ay);
        W<float>(out + 0x18, az);
        const float d = (ax * px + ay * py) + az * pz;
        const float plane[4] = {-d, -ax, -ay, -az};
        std::memcpy(reinterpret_cast<void*>(out + 0x1c), plane, sizeof(plane));
        W<float>(out + 0x2c, -((nx * plane[1] + ny * plane[2]) + nz * plane[3]));
    }
    W<u32>(row + 0x00, R<u32>(object + 0x24c));
    W<u64>(row + 0x04, 0);
    W<float>(row + 0x0c, 1.0f);
}
#pragma clang fp contract(on)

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

namespace {
/// The arguments of the engine call being checked (TLG_VKB_PE_VERIFY trace modes): kept from its call hook to its end hook.
thread_local std::array<u64, 8> traced_args{};

void TileLightCullBody(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64 frame);
} // namespace

u64 PS4_SYSV_ABI TileLightCull(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64, u64 caller_rsp) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 frame = R<u64>(caller_rsp); // the 7th argument: the frame's view constants
    if (VerifyOn("tc")) {
        traced_args = {cull, ctx_object, in0, in1, in2, view, frame, 0};
        NativeCtxTrace::BeginEngine(ctx_object);
        return 0;
    }
    TileLightCullBody(cull, ctx_object, in0, in1, in2, view, frame);
    cull_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI TileLightCullEnd(GuestHooks::MidContext*) {
    if (NativeCtxTrace::Active()) {
        const auto a = traced_args;
        NativeCtxTrace::Finish("tile_cull", [&] { TileLightCullBody(a[0], a[1], a[2], a[3], a[4], a[5], a[6]); });
    }
    return 0;
}

namespace {
void TileLightCullBody(u64 cull, u64 ctx_object, u64 in0, u64 in1, u64 in2, u64 view, u64 frame) {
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
}
} // namespace

u64 PS4_SYSV_ABI ShadowViewPass(u64 pass, u64 ctx_object, u64 frame, u64 view, u64 scene, u64, u64, u64) {
    if (LegacyOn() || VerifyOn("sv")) {
        return 0;
    }
    const Context ctx{ctx_object};
    const u64 device = Device();
    Lock(pass + 0x4004);
    const u32 points = R<u32>(pass + 0x4000);
    if (points != 0) {
        u64 mapped[2] = {}; // the engine's mapped record is 16 bytes (pointer, row pitch, depth pitch)
        using Map = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64*);
        const s32 mapped_ok = reinterpret_cast<Map>(ctx.Slot(0x98))(ctx_object, R<u64>(pass + 0x4180), 0, 4, 0, points << 4, mapped);
        if (mapped_ok >= 0) {
            std::memcpy(reinterpret_cast<void*>(mapped[0]), reinterpret_cast<const void*>(frame + 0x29e20), 0x10ull * points);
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

u64 PS4_SYSV_ABI VolumeListPass(u64 ctx_object, u64 scene, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn() || VerifyOn("vl")) {
        return 0;
    }
    const u64 list = R<u64>(Global(0x069f53e8));
    vl_calls.fetch_add(1, std::memory_order_relaxed);
    if (list == 0 || R<u64>(list + 0x80) == 0) {
        return 1;
    }
    const float parameter = R<float>(R<u64>(R<u64>(scene + 0x448) + 0x2b0) + 0x158);
    Lock(list + 0xc4); // the array's lock (released below)
    // objects queued for removal (+ 0xa0): the last reference dropped, others back to the active list
    for (u64 object = R<u64>(list + 0xa0); object != 0;) {
        const u64 next = R<u64>(object + 0x238);
        ListUnlink(object);
        if (R<u32>(object + 8) == 1) {
            ReleaseRef32(object);
        } else {
            ListPushFront(list + 0xa8, object);
            ArrayAppend(list, object);
        }
        object = next;
    }
    Lock(list + 0xcc);
    // new objects (+ 0x98): ones nobody else holds go to the free list, others are made active
    for (u64 object = R<u64>(list + 0x98); object != 0;) {
        const u64 next = R<u64>(object + 0x238);
        ListUnlink(object);
        if (R<u32>(object + 8) == 1) {
            ListPushFront(list + 0xa0, object);
        } else {
            ListPushFront(list + 0xa8, object);
            ArrayAppend(list, object);
            vl_added.fetch_add(1, std::memory_order_relaxed);
        }
        object = next;
    }
    Unlock(list + 0xcc);
    // active objects nobody else holds any more: to the free list, out of the array (swap with the last)
    u32 end = R<u32>(list + 0xb8);
    for (u32 i = 0; i < end; ++i) {
        const u64 object = R<u64>(R<u64>(list + 0xb0) + 8ull * static_cast<s32>(i));
        if (R<u32>(object + 8) != 1) {
            continue;
        }
        ListUnlink(object);
        ListPushFront(list + 0xa0, object);
        const u32 count = R<u32>(list + 0xb8);
        if (i < count - 1) {
            W<u64>(R<u64>(list + 0xb0) + 8ull * i, R<u64>(R<u64>(list + 0xb0) + 8ull * (count - 1)));
        }
        W<u32>(list + 0xb8, R<u32>(list + 0xb8) - 1);
        --end;
        --i;
        vl_removed.fetch_add(1, std::memory_order_relaxed);
    }
    W<u32>(list + 0xc8, R<u32>(list + 0xb8));
    Unlock(list + 0xc4);
    const float before = R<float>(list + 0xd0);
    const bool changed = parameter < before || parameter > before; // the engine's ucomiss / jne: NaN counts as equal
    if (!changed && R<u64>(list + 0xa8) == 0 && R<u8>(scene + 0xa49) == 0) {
        return 1;
    }
    W<float>(list + 0xd0, parameter);
    for (u64 object = R<u64>(list + 0xa8); object != 0; object = R<u64>(object + 0x238)) {
        if ((R<u8>(object + 0x24) & 1) != 0 && (R<u8>(object + 0x24b) & 0x10) == 0) {
            VolumeRow(object, list + 0x10);
            vl_rows.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const Context ctx{ctx_object};
    const u64 device = Device();
    ctx.UpdateSubresource(R<u64>(list + 0x80), list + 0x10);
    u64 constants = R<u64>(list + 0x80), uav = R<u64>(R<u64>(list + 0x90) + 0x50), input = R<u64>(device + 0x41b0);
    ctx.SetCsConstants(10, 1, &constants);
    ctx.SetCsUavs(0, 1, &uav, nullptr);
    ctx.SetCsResources(0, 1, &input);
    ctx.SetCsShader(R<u64>(device + 0x10a8));
    ctx.Dispatch58(1, R<u32>(list + 4), 1);
    constants = uav = input = 0;
    ctx.SetCsConstants(10, 1, &constants);
    ctx.SetCsUavs(0, 1, &uav, nullptr);
    ctx.SetCsResources(0, 1, &input);
    vl_dispatches.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI VolumeListVerify(GuestHooks::MidContext* c) {
    // the engine's pass before its UpdateSubresource (0x01ee4cfa): r8 = the volume list; our row from the same active list
    if (!VerifyOn("vl")) {
        return 0;
    }
    const u64 list = c->r8;
    u8 row[0x70];
    std::memcpy(row, reinterpret_cast<const void*>(list + 0x10), sizeof(row));
    for (u64 object = R<u64>(list + 0xa8); object != 0; object = R<u64>(object + 0x238)) {
        if ((R<u8>(object + 0x24) & 1) != 0 && (R<u8>(object + 0x24b) & 0x10) == 0) {
            VolumeRow(object, reinterpret_cast<u64>(row));
        }
    }
    for (u32 k = 0; k < sizeof(row); k += 4) {
        if (std::memcmp(row + k, reinterpret_cast<const void*>(list + 0x10 + k), 4) != 0) {
            vlv_words_differ.fetch_add(1, std::memory_order_relaxed);
        }
    }
    vlv_calls.fetch_add(1, std::memory_order_relaxed);
    return 0;
}


namespace {
std::atomic<u64> pf_calls{0}, pf_engine_variant{0}, pf_skipped{0}, pf_mode[4]{}, pf_exposure{0}, pf_bloom{0}, pf_lens{0};

/// A 64-bit counted engine object (+ 8): its two size words (+ 0x180 / + 0x184) read under one held reference, as the engine reads them.
std::pair<u32, u32> HeldSize(u64 object) {
    std::atomic_ref<s64> refs(*reinterpret_cast<s64*>(object + 8));
    refs.fetch_add(1);
    const std::pair<u32, u32> size{R<u32>(object + 0x180), R<u32>(object + 0x184)};
    if (refs.fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(object, 0x10))(object);
    }
    return size;
}
u64 GpuTextureView(u64 device, u64 texture) {
    const u64 holder = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(0x01c59060))(device, texture);
    return holder != 0 ? R<u64>(holder + 0x48) : 0;
}
u32 DivUp8(u32 v) {
    return (v >> 3) + ((v & 7) != 0 ? 1 : 0);
}

/// The post filter's final shader variant: the key from the frame's filter flags and the mode, the device's variant list for the mode (+ 0x18b0 + 0x38 m).
/// Returns the shader, or 0 when the variant is not built yet (the engine's function builds it).
u64 PostVariantShader(u64 device, u32 flags, u32 mode) {
    u32 f = mode == 3 ? flags : (flags | 0x200);
    if (mode == 0) {
        f &= ~0x10u;
    }
    const u32 low = ((f * 2) & 0x40) | ((f * 2) & 0x20) | (f & 0xb);
    const u32 high = (f >> 2) & 0x10;
    u32 key = ((f >> 1) & 0x380) | ((f & 0x80) != 0 ? low + high + 4 : low + high);
    switch (mode) {
    case 0:
        key &= 0x3f0;
        break;
    case 1:
        key &= 0x287;
        break;
    case 2:
        key &= 0x28e;
        break;
    case 3:
        key &= 0x2a0;
        break;
    default:
        break;
    }
    const u64 table = device + 0x18b0 + 0x38ull * mode;
    for (u32 i = 0; i < R<u32>(table + 8); ++i) {
        const u64 entry = R<u64>(R<u64>(table) + 8ull * static_cast<s32>(i));
        if (R<u32>(entry + 0x40) == key) {
            return R<u32>(entry + 0x30) == 0 ? R<u64>(entry + 0x28) : R<u64>(device + 0x1008 + 0x10ull * R<u32>(device + 0x18d0 + 0x38ull * mode));
        }
    }
    return 0;
}

struct PostInputs {
    u64 set, env;
    u32 flags;
    u64 a, b;
};
/// The post filter's inputs: the view's tile cull set, the environment, the filter flags; false when post filtering is off (no first / second target).
bool PostFilterInputs(u64 device, u64 view, u32 second, PostInputs& in) {
    in.set = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(0x01c58e50))(device, R<u64>(view + 0x290));
    in.env = R<u64>(R<u64>(view + (second != 0 ? 0x448 : 0x450)) + 0x2b0);
    in.flags = R<u32>(in.set + 0x5c);
    if (in.flags == 0) {
        in.flags = R<u32>(in.env + 0x2e4);
    }
    if (R<u8>(device + 0x18a51) != 0) {
        in.flags |= 0x400;
    }
    in.a = R<u64>(device + 0x2e0);
    if (in.a == 0) {
        return false;
    }
    in.b = R<u64>(R<u64>(R<u64>(device + (second != 0 ? 0x3a8 : 0x3b0)) + 0x50) + 0x48);
    return in.b != 0;
}

void PostFilterBody(u64 out, u64 device, u64 ctx_object, u64 view, u32 mode, u32 second, u64 shader) {
    const Context ctx{ctx_object};
    std::memset(reinterpret_cast<void*>(out), 0, 0x18);
    PostInputs in{};
    if (!PostFilterInputs(device, view, second, in)) {
        return;
    }
    const auto fence = [&] { return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(ctx.Slot(0xa8))(ctx_object); };
    const auto limits = [&](u32 value) {
        if (reinterpret_cast<u8(PS4_SYSV_ABI*)(u64)>(ctx.Slot(0xc0))(ctx_object) == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, u32)>(ctx.Slot(0xb8))(ctx_object, value, 0, 0);
        }
    };
    const auto samplers = [&](u32 first, u32 count, const u64* items) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32, const u64*)>(ctx.Slot(0x30))(ctx_object, first, count, items);
    };
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c92420))(device + 0x2910, ctx_object, view, second); // environment constants
    const u64 post = R<u64>(in.set + 0x48);
    const u64 target = R<u64>(post + 0x1518);
    // the scene inputs: [exposure, scene colour, environment A, environment B] and [first, second target]
    u64 scene[4] = {0, R<u64>(R<u64>(R<u64>(R<u64>(in.set + 0x50) + 0x28) + 0x28) + 0x48), GpuTextureView(device, R<u64>(in.env + 0x100)),
                    GpuTextureView(device, R<u64>(in.env + 0x108))};
    if ((in.flags & 0x20) != 0 && R<u32>(in.env + 0x2e0) == 1) {
        u32 index = R<u32>(device + 0x8918);
        if ((R<u8>(in.env + 0x2e8) & 2) != 0) {
            index ^= 1;
        }
        scene[0] = R<u64>(R<u64>(device + 0x8920 + 8ull * index) + 0x48);
    }
    u64 targets[2] = {in.a, in.b};
    const u64 none[8] = {};
    const u64 shared_constants[10] = {R<u64>(device + 0x2bc0), R<u64>(device + 0x2d00), R<u64>(device + 0x2db0), 0, R<u64>(device + 0x2e10),
                                      R<u64>(device + 0x3170), R<u64>(device + 0x3240), R<u64>(device + 0x34b0), R<u64>(device + 0x3500),
                                      R<u64>(device + 0x3640)};
    if (mode == 0) {
        // the luminance histogram
        u64 uav = R<u64>(post + 0x10), input = in.a;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.SetCsResources(0, 1, &input);
        ctx.SetCsShader(R<u64>(device + 0x1328));
        ctx.Dispatch(0x10, 0x10, 1);
        uav = input = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        ctx.SetCsResources(0, 1, &input);
        pf_exposure.fetch_add(1, std::memory_order_relaxed);
        if ((in.flags & 0x10) != 0) {
            // the bloom chain: a pass over the scene, then per level down and up
            limits(0x5a);
            u64 colour = R<u64>(device + 0x2e8);
            if (colour == 0) {
                colour = R<u64>(device + 0x2e0);
            }
            const u32 wide = R<u32>(in.env + 0x2f4);
            const u64 constants[2] = {R<u64>(post + 0x2d0), R<u64>(post + 0x2f0)};
            ctx.SetCsConstants(0, 2, constants);
            const u64 sampler = R<u64>(device + 0x3bb0);
            samplers(0, 1, &sampler);
            const u64 size = R<u64>(post + 0x170);
            std::memcpy(reinterpret_cast<void*>(post + 0x2e0), reinterpret_cast<const void*>(device + 0x3270), 0x10);
            ctx.UpdateSubresource(R<u64>(post + 0x2f0), post + 0x2e0);
            W<u8>(Global(0x06af6af4), wide != 0 ? 1 : 0);
            W<u64>(post + 0x2c0, size);
            W<u64>(post + 0x2c8, 0);
            ctx.UpdateSubresource(R<u64>(post + 0x2d0), post + 0x2c0);
            {
                const u64 alternative = R<u64>(device + 0x4080);
                const u64 inputs[5] = {colour, 0, R<u64>(R<u64>(R<u64>(in.set) + 0x38) + 0x48), R<u64>(device + 0x4060), alternative != 0 ? alternative : colour};
                ctx.SetCsResources(0, 5, inputs);
                u64 uavs[5];
                std::memcpy(uavs, reinterpret_cast<const void*>(post + 0x148), sizeof(uavs));
                ctx.SetCsUavs(0, 5, uavs, nullptr);
            }
            const u32 variant = (R<u8>(Global(0x06af6af4)) & 1) != 0 ? 0x31 : (R<u8>(device + 0x18a51) != 0 ? 0x2f : 0x2e);
            ctx.SetCsShader(R<u64>(device + 0x1008 + 0x10ull * variant));
            const u32 w0 = static_cast<u32>(size), h0 = static_cast<u32>(size >> 32);
            ctx.Dispatch((w0 >> 4) + ((w0 & 0xe) != 0 ? 1 : 0), (h0 >> 4) + ((h0 & 0xe) != 0 ? 1 : 0), 1);
            ctx.SetCsResources(0, 5, none);
            ctx.SetCsUavs(0, 5, none, nullptr);
            const u32 levels = (wide != 0 ? 1 : 0) + 4;
            const u64 base = post + 0x280 + 8ull * (levels - 1);
            for (u32 count = levels, step = 0; count != 0; --count, ++step) {
                const u32 level = count - 1;
                const u32 w = w0 >> level, h = h0 >> level;
                W<u32>(post + 0x2c0, w);
                W<u32>(post + 0x2c4, h);
                W<u32>(post + 0x2c8, level);
                W<u32>(post + 0x2cc, count);
                ctx.UpdateSubresource(R<u64>(post + 0x2d0), post + 0x2c0);
                const u64 at = base - 8ull * step;
                const u32 gx = DivUp8(w), gy = DivUp8(h);
                u64 uav = 0;
                if (step != 0) {
                    uav = R<u64>(at);
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs[2] = {R<u64>(post + 0x118), R<u64>(post + 0x180)};
                    ctx.SetCsResources(0, 2, inputs);
                    ctx.SetCsShader(R<u64>(device + 0x1308));
                    ctx.Dispatch(gx, gy, 1);
                    uav = 0;
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    ctx.SetCsResources(0, 2, none);
                    uav = R<u64>(at - 0x68);
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs2[2] = {R<u64>(post + 0x250), 0};
                    ctx.SetCsResources(0, 2, inputs2);
                } else {
                    uav = R<u64>(at - 0x68);
                    ctx.SetCsUavs(0, 1, &uav, nullptr);
                    const u64 inputs[2] = {R<u64>(post + 0x118), 0};
                    ctx.SetCsResources(0, 2, inputs);
                }
                ctx.SetCsShader(R<u64>(device + 0x12c8));
                ctx.Dispatch(gx, gy, 1);
                uav = 0;
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                ctx.SetCsResources(0, 2, none);
                uav = R<u64>(at - 0xd0);
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                const u64 inputs3[2] = {R<u64>(post + 0x1e8), 0};
                ctx.SetCsResources(0, 2, inputs3);
                ctx.SetCsShader(R<u64>(device + 0x12d8));
                ctx.Dispatch(gx, gy, 1);
                uav = 0;
                ctx.SetCsUavs(0, 1, &uav, nullptr);
                ctx.SetCsResources(0, 2, none);
            }
            W<u64>(out, fence());
            pf_bloom.fetch_add(1, std::memory_order_relaxed);
        }
        if ((in.flags & 0x20) != 0) {
            // two passes at the target's size (exposure-dependent)
            const auto [w, h] = HeldSize(R<u64>(target + 0x30));
            ctx.SetCsConstants(0, 10, shared_constants);
            limits(0);
            u64 inputs[8] = {targets[0], targets[1], 0, R<u64>(post + 0x180), 0, scene[1], scene[2], scene[3]};
            u64 uav = R<u64>(post + 0x1540);
            ctx.SetCsUavs(0, 1, &uav, nullptr);
            ctx.SetCsResources(0, 8, inputs);
            ctx.SetCsShader(R<u64>(device + 0x1228));
            ctx.Dispatch((w + 7) >> 3, (h + 7) >> 3, 1);
            inputs[0] = R<u64>(post + 0x1538);
            inputs[1] = in.b;
            uav = R<u64>(post + 0x1568);
            ctx.SetCsUavs(0, 1, &uav, nullptr);
            ctx.SetCsResources(0, 8, inputs);
            ctx.SetCsShader(R<u64>(device + 0x1238));
            ctx.Dispatch((w + 7) >> 3, (h + 7) >> 3, 1);
            targets[0] = R<u64>(post + 0x1560);
            W<u64>(out + 8, fence());
            pf_lens.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // the final filter into the target
    const auto [w, h] = HeldSize(R<u64>(target + 0x30));
    limits(0x5a);
    ctx.SetCsConstants(0, 10, shared_constants);
    limits(0x90);
    {
        u64 uav = target;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
        const u64 inputs[8] = {targets[0], targets[1], 0, R<u64>(post + 0x180), scene[0], scene[1], scene[2], scene[3]};
        ctx.SetCsResources(0, 8, inputs);
    }
    ctx.SetCsShader(shader);
    ctx.Dispatch(mode == 3 ? (w + 0xf) >> 4 : (w + 7) >> 3, (h + 7) >> 3, 1);
    {
        u64 uav = 0;
        ctx.SetCsUavs(0, 1, &uav, nullptr);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(ctx.Slot(0xa0))(ctx_object);
    limits(0);
    W<u64>(out + 0x10, fence());
    if (second == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u32)>(Global(0x01c92420))(device + 0x2910, ctx_object, view, 1);
    }
    if (mode < 4) {
        pf_mode[mode].fetch_add(1, std::memory_order_relaxed);
    }
}

/// The final variant's shader for these arguments, or 0 when the engine must run (not built yet, or post filtering off).
u64 PostFilterShader(u64 device, u64 view, u32 mode, u32 second, bool& off) {
    PostInputs in{};
    off = !PostFilterInputs(device, view, second, in);
    return off ? 0 : PostVariantShader(device, in.flags, mode);
}
} // namespace

u64 PS4_SYSV_ABI PostFilterDriver(u64 out, u64 device, u64 ctx_object, u64 view, u64 mode, u64 second, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    bool off = false;
    const u64 shader = PostFilterShader(device, view, static_cast<u32>(mode), static_cast<u32>(second), off);
    if (VerifyOn("pf")) {
        traced_args = {out, device, ctx_object, view, mode, second, shader, 0};
        NativeCtxTrace::BeginEngine(ctx_object);
        return 0;
    }
    if (off) {
        std::memset(reinterpret_cast<void*>(out), 0, 0x18);
        pf_skipped.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    if (shader == 0) {
        pf_engine_variant.fetch_add(1, std::memory_order_relaxed); // the variant is built by the engine's function
        return 0;
    }
    PostFilterBody(out, device, ctx_object, view, static_cast<u32>(mode), static_cast<u32>(second), shader);
    pf_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI PostFilterEnd(GuestHooks::MidContext*) {
    if (NativeCtxTrace::Active()) {
        const auto a = traced_args;
        NativeCtxTrace::Finish("post_filter", [&] {
            if (a[6] != 0) { // variants built on this call are not compared
                u64 scratch[3];
                PostFilterBody(reinterpret_cast<u64>(scratch), a[1], a[2], a[3], static_cast<u32>(a[4]), static_cast<u32>(a[5]), a[6]);
            }
        });
    }
    return 0;
}


namespace {
std::atomic<u64> lv_calls{0}, lv_volumes{0}, lv_skipped{0}, lv_shadowed{0}, lvv_runs{0}, lvv_same{0}, lvv_differ{0};
std::string lvv_first;
std::mutex lvv_mutex;

/// The engine context's state a DrawAuto reads (its value fields; the dirty bytes are left out: the backend clears them at each draw).
struct DrawSnapshot {
    u32 count = 0, start = 0;
    std::vector<u8> state;
    bool operator==(const DrawSnapshot& o) const {
        return count == o.count && start == o.start && state == o.state;
    }
};
DrawSnapshot TakeSnapshot(u64 device, u64 ctx, u32 count, u32 start) {
    static constexpr std::pair<u32, u32> regions[] = {{0x60, 0x78},     {0x170, 0x174},   {0x1f0, 0x1f4},   {0x2d0, 0x2d8},   {0x350, 0x358},
                                                      {0x980, 0x9e0},   {0x4480, 0x4484}, {0x4484, 0x44c8}, {0x44d0, 0x44d8}, {0x44e8, 0x4504},
                                                      {0x4690, 0x46a0}, {0x46c8, 0x46d0}, {0x46e0, 0x46ec}, {0x46f0, 0x470c}};
    DrawSnapshot s;
    s.count = count;
    s.start = start;
    for (const auto& [from, to] : regions) {
        s.state.insert(s.state.end(), reinterpret_cast<const u8*>(ctx + from), reinterpret_cast<const u8*>(ctx + to));
    }
    s.state.insert(s.state.end(), reinterpret_cast<const u8*>(device + 0x3650), reinterpret_cast<const u8*>(device + 0x3780));
    return s;
}
thread_local std::vector<DrawSnapshot>* lv_engine_snaps = nullptr;
thread_local std::vector<DrawSnapshot>* lv_our_snaps = nullptr; // set: our dry run (draws are recorded, not made)

/// A 64-bit counted object put into an engine context slot (the engine's own reference dance), its dirty bit raised.
void SetCounted(u64 slot, u64 object, u64 dirty, u8 bit) {
    const u64 old = R<u64>(slot);
    if (old == object) {
        return;
    }
    if (old != 0) {
        if (std::atomic_ref<s64>(*reinterpret_cast<s64*>(old + 8)).fetch_sub(1) == 1) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(old, 0x10))(old);
        }
    }
    W<u64>(slot, object);
    if (object != 0) {
        std::atomic_ref<s64>(*reinterpret_cast<s64*>(object + 8)).fetch_add(1);
    }
    W<u8>(dirty, R<u8>(dirty) | bit);
}
/// A light texture's GPU view (the engine takes and drops a reference around the lookup).
u64 LightTextureView(u64 device, u64 texture) {
    if (texture != 0 && R<u32>(texture + 8) != 0xdeadc0deu) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(texture + 8)).fetch_add(1);
        if (R<u32>(texture + 8) != 0xdeadc0deu) {
            ReleaseRef32(texture);
        }
    }
    return GpuTextureView(device, texture);
}

void DrawLightVolumesBody(u64 device, u64 gbuffer, u64 targets, u64 depth, u64 view, u64 depth_view, u32 eye) {
    const u64 list = view + 0x2e0 + 0x18ull * eye;
    if (R<u32>(list + 8) == 0) {
        return;
    }
    const auto ctx = [device] { return R<u64>(device + 0x2d8); };
    const auto draw = [&](u32 count, u32 start) {
        if (lv_our_snaps != nullptr) {
            lv_our_snaps->push_back(TakeSnapshot(device, ctx(), count, start));
        } else {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u32)>(Global(0x02488220))(ctx(), count, start);
        }
    };
    const auto output_state = [&](u64 depth_target) {
        const u64 c = ctx();
        std::memset(reinterpret_cast<void*>(c + 0x4484), 0, 0x40);
        W<u32>(c + 0x44c4, 0);
        W<u8>(c + 0x44c8, 1);
        W<u64>(c + 0x44d0, depth_target);
        W<u8>(c + 0x44d8, 1);
    };
    const auto pipeline_state = [&](u64 blend, u64 stencil, u32 stencil_ref, u64 vertex_shader, u32 topology) {
        u64 c = ctx();
        if (R<u64>(c + 0x46c8) != R<u64>(device + 0x3bf8)) {
            W<u64>(c + 0x46c8, R<u64>(device + 0x3bf8));
            W<u8>(c + 0x46d8, 1);
        }
        c = ctx();
        W<u64>(c + 0x46f0, blend);
        std::memcpy(reinterpret_cast<void*>(c + 0x46f8), reinterpret_cast<const void*>(Global(0x02523b30)), 0x10);
        W<u32>(c + 0x4708, 0xffffffffu);
        W<u8>(c + 0x470c, 1);
        c = ctx();
        W<u64>(c + 0x46e0, stencil);
        W<u32>(c + 0x46e8, stencil_ref);
        W<u8>(c + 0x46ec, 1);
        c = ctx();
        W<u64>(c + 0x70, vertex_shader);
        W<u32>(c + 0x170, 0x10);
        W<u32>(c + 0x1f0, 0);
        W<u64>(ctx() + 0x68, R<u64>(device + 0x3d68));
        c = ctx();
        if (R<u32>(c + 0x4480) != topology) {
            W<u32>(c + 0x4480, topology);
            W<u8>(c + 0x447c, R<u8>(c + 0x447c) | 1);
        }
    };
    std::memset(reinterpret_cast<void*>(ctx() + 0x980), 0, 0x400);
    output_state(0);
    // the stack block the engine keeps per volume (its sp + 0x130 .. + 0x20f): the shadow weights, the pixel inputs 7..9, the light object's two outputs
    alignas(16) u8 frame[0xe0] = {};
    const auto at = [&frame](u32 sp) { return reinterpret_cast<u64>(frame) + (sp - 0x130); };
    const u64 g0 = R<u64>(gbuffer);
    const u64 inputs[5] = {R<u64>(R<u64>(g0 + 0x20) + 0x48), R<u64>(R<u64>(g0 + 0x28) + 0x48), R<u64>(R<u64>(g0 + 0x30) + 0x48), R<u64>(R<u64>(g0 + 0x38) + 0x48),
                           R<u64>(R<u64>(R<u64>(gbuffer + 0x20) + 0x20) + 0x48)};
    {
        const u64 c = ctx(), constants = R<u64>(device + 0x3780);
        W<u64>(c + 0x2d0, constants);
        W<u64>(c + 0x350, constants);
    }
    const u32 first_vertex = R<u32>(device + 0x4408 + 4ull * eye);
    const u64 global = Device();
    for (u32 v = 0; v < R<u32>(list + 8); ++v) {
        const u64 element = R<u64>(list) + 0x1f0ull * static_cast<s32>(v);
        const u64 light = R<u64>(element + 0x1d8);
        std::memset(reinterpret_cast<void*>(at(0x160)), 0, 0xb0);
        if (R<u64>(element + 0x1e0) != 0) {
            const u64 object = R<u64>(element + 0x1e0);
            W<u64>(at(0x130), at(0x1a0));
            W<u64>(at(0x138), at(0x160));
            if (reinterpret_cast<s32(PS4_SYSV_ABI*)(u64, u64, u32, u32)>(Virtual(object, 0x58))(object, at(0x130), 0, 1) < 0) {
                lv_skipped.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }
        // the volume's constants (render device + 0x3650 .. + 0x377f)
        const u64 projector = R<u64>(light + 0x398);
        if (projector != 0) {
            std::memcpy(reinterpret_cast<void*>(device + 0x3650), reinterpret_cast<const void*>(projector + 0x300), 0x40);
        } else {
            const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            std::memcpy(reinterpret_cast<void*>(device + 0x3650), identity, sizeof(identity));
        }
        std::memcpy(reinterpret_cast<void*>(device + 0x3690), reinterpret_cast<const void*>(element + 0xc0), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x36a0), reinterpret_cast<const void*>(element + 0x60), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x36b0), reinterpret_cast<const void*>(element + 0x40), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x36c0), reinterpret_cast<const void*>(element + 0x50), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x36d0), reinterpret_cast<const void*>(element + 0x30), 0x10);
        std::memset(reinterpret_cast<void*>(at(0x130)), 0, 0x10);
        u32 shadowed = 0, slot = 0;
        if ((R<u8>(element) & 2) != 0) {
            for (u32 i = 0; i < R<u32>(global + 0x4400); ++i) {
                const u64 shadow_light = R<u64>(global + 0x41f0 + 0x10ull * R<u32>(global + 0x43f0 + 4ull * i));
                if (light == R<u64>(R<u64>(shadow_light + 0x2c8) + 0x1d8)) {
                    if (i <= 0x1f) {
                        W<float>(at(0x130) + 4ull * i, 1.0f); // past the 4 weights the engine writes on into its next stack slots
                        shadowed = 1;
                        slot = i;
                    }
                    break;
                }
            }
        }
        std::memcpy(reinterpret_cast<void*>(device + 0x36e0), reinterpret_cast<const void*>(at(0x130)), 0x10);
        W<u32>(device + 0x36f0, shadowed);
        W<u32>(device + 0x36f4, 0);
        W<u32>(device + 0x36f8, slot);
        W<u32>(device + 0x36fc, 0);
        std::memcpy(reinterpret_cast<void*>(device + 0x3700), reinterpret_cast<const void*>(light + 0x310), 0x30);
        W<u32>(device + 0x3730, R<u32>(light + 0x364));
        W<u32>(device + 0x3734, R<u32>(light + 0x368));
        W<u32>(device + 0x3738, R<u32>(light + 0x36c));
        W<u32>(device + 0x373c, 0);
        std::memcpy(reinterpret_cast<void*>(device + 0x3750), reinterpret_cast<const void*>(light + 0x340), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x3740), reinterpret_cast<const void*>(light + 0x350), 0x10);
        std::memcpy(reinterpret_cast<void*>(device + 0x3760), reinterpret_cast<const void*>(at(0x1a0)), 0x20);
        Context{ctx()}.UpdateSubresource(R<u64>(device + 0x3780), device + 0x3650);
        // pass 1: the volume into the stencil (no colour), 36 vertices of the device's volume vertex range
        {
            const u64 c = ctx();
            W<u32>(c + 0x44e8, 1);
            W<u32>(c + 0x44ec, 0);
            W<u32>(c + 0x44f0, 0);
            W<float>(c + 0x44f4, static_cast<float>(R<u32>(targets + 0x84)));
            W<float>(c + 0x44f8, static_cast<float>(R<u32>(targets + 0x88)));
            W<u32>(c + 0x44fc, 0);
            W<float>(c + 0x4500, 1.0f);
            W<u8>(c + 0x466c, 1);
        }
        output_state(depth);
        pipeline_state(R<u64>(device + 0x3ce0), R<u64>(device + 0x3c70), 0, R<u64>(device + 0x3ff8), 4);
        SetCounted(ctx() + 0x4698, R<u64>(device + 0x7a8), ctx() + 0x46a0, 1);
        {
            const u64 c = ctx(), pixel = R<u64>(c + 0x4690);
            if (pixel != 0) {
                if (std::atomic_ref<s64>(*reinterpret_cast<s64*>(pixel + 8)).fetch_sub(1) == 1) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Virtual(pixel, 0x10))(pixel);
                }
                W<u64>(c + 0x4690, 0);
                W<u8>(c + 0x46a0, R<u8>(c + 0x46a0) | 2);
            }
        }
        draw(0x24, first_vertex + 0x24 * v);
        // pass 2: the lit pixels (a fullscreen quad against the stencil)
        {
            const u64 c = ctx();
            W<u32>(c + 0x4484, 1);
            W<u64>(c + 0x4488, R<u64>(targets + 0x50));
            std::memset(reinterpret_cast<void*>(c + 0x4490), 0, 0x38);
            W<u8>(c + 0x44c8, 1);
            W<u64>(c + 0x44d0, depth);
            W<u8>(c + 0x44d8, 1);
        }
        {
            const u64 c = ctx();
            W<u64>(c + 0x980, depth_view);
            std::memcpy(reinterpret_cast<void*>(c + 0x988), inputs, sizeof(inputs));
            W<u64>(c + 0x9c0, R<u64>(at(0x150)));
            std::memcpy(reinterpret_cast<void*>(c + 0x9b0), reinterpret_cast<const void*>(at(0x140)), 0x10);
        }
        pipeline_state(R<u64>(device + 0x3cd0), R<u64>(device + 0x3c78), 1, R<u64>(device + 0x4018), 5);
        const u32 flags = R<u32>(element);
        u32 variant = 0x3a;
        if ((flags & 0x1000) == 0) {
            const u32 shadow_bit = (flags >> 7) & 2;
            if (eye == 1) {
                variant = (flags & 0x80) != 0 ? (shadow_bit | 0x3d) : ((flags & 0x40) != 0 ? (shadow_bit | 0x3c) : 0x3b);
            } else {
                variant = (flags & 0x80) != 0 ? (shadow_bit + 0x37) : ((flags & 0x40) != 0 ? (shadow_bit + 0x36) : 0x35);
            }
        }
        SetCounted(ctx() + 0x4698, R<u64>(device + 0x7d8), ctx() + 0x46a0, 1);
        SetCounted(ctx() + 0x4690, R<u64>(device + 0x8e8 + 0x10ull * variant), ctx() + 0x46a0, 2);
        // the light's textures (+ 0x378, then + 0x380 [1..3])
        const u32 count = R<u32>(light + 0x388);
        u64 textures[4] = {};
        for (u32 k = 0; k < 4 && k < count; ++k) {
            u64 texture = 0;
            if (k == 0) {
                texture = R<u64>(light + 0x378);
            } else if (R<s32>(light + 0x388) > static_cast<s32>(k)) {
                texture = R<u64>(R<u64>(light + 0x380) + 8ull * k);
            }
            textures[k] = LightTextureView(device, texture);
        }
        {
            const u64 c = ctx();
            std::memcpy(reinterpret_cast<void*>(c + 0x9b0), textures, sizeof(textures));
            std::memcpy(reinterpret_cast<void*>(c + 0x9d0), reinterpret_cast<const void*>(at(0x168)), 0x10);
        }
        draw(4, 0);
        std::memset(reinterpret_cast<void*>(ctx() + 0x980), 0, 0x400);
        lv_volumes.fetch_add(1, std::memory_order_relaxed);
        if (shadowed != 0) {
            lv_shadowed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    {
        const u64 c = ctx();
        std::memset(reinterpret_cast<void*>(c + 0x980), 0, 0x48);
    }
}
} // namespace

u64 PS4_SYSV_ABI DrawLightVolumes(u64 device, u64 gbuffer, u64 targets, u64 depth, u64 view, u64 depth_view, u64, u64 caller_rsp) {
    if (LegacyOn()) {
        return 0;
    }
    const u32 eye = R<u32>(caller_rsp);
    if (VerifyOn("lv")) {
        traced_args = {device, gbuffer, targets, depth, view, depth_view, eye, 0};
        lv_engine_snaps = new std::vector<DrawSnapshot>;
        NativeCtxTrace::BeginEngine(R<u64>(device + 0x2d8));
        return 0;
    }
    DrawLightVolumesBody(device, gbuffer, targets, depth, view, depth_view, eye);
    lv_calls.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI DrawLightVolumesSnap1(GuestHooks::MidContext* c) {
    // the engine's first DrawAuto of a volume (0x01c78c7e): r13 = the context, r15d = the volume, [sp + 0x80] = the first vertex
    if (lv_engine_snaps != nullptr) {
        lv_engine_snaps->push_back(TakeSnapshot(c->r12, c->r13, 0x24, R<u32>(c->rsp + 0x80) + 0x24 * static_cast<u32>(c->r15)));
    }
    return 0;
}
u64 PS4_SYSV_ABI DrawLightVolumesSnap2(GuestHooks::MidContext* c) {
    // the engine's second DrawAuto (0x01c7935a): r12 = the render device
    if (lv_engine_snaps != nullptr) {
        lv_engine_snaps->push_back(TakeSnapshot(c->r12, R<u64>(c->r12 + 0x2d8), 4, 0));
    }
    return 0;
}
u64 PS4_SYSV_ABI DrawLightVolumesEnd(GuestHooks::MidContext*) {
    if (lv_engine_snaps == nullptr) {
        return 0;
    }
    std::vector<DrawSnapshot> ours;
    lv_our_snaps = &ours;
    const auto a = traced_args;
    NativeCtxTrace::Finish("light_volumes", [&] { DrawLightVolumesBody(a[0], a[1], a[2], a[3], a[4], a[5], static_cast<u32>(a[6])); });
    lv_our_snaps = nullptr;
    const bool same = ours == *lv_engine_snaps;
    {
        std::lock_guard lock{lvv_mutex};
        if (!same && lvv_first.empty()) {
            std::string s = "draws engine " + std::to_string(lv_engine_snaps->size()) + " / ours " + std::to_string(ours.size());
            for (size_t k = 0; k < std::min(ours.size(), lv_engine_snaps->size()); ++k) {
                const auto& e = (*lv_engine_snaps)[k];
                const auto& o = ours[k];
                if (!(e == o)) {
                    s += "; draw " + std::to_string(k) + " count " + std::to_string(e.count) + "/" + std::to_string(o.count) + " start " + std::to_string(e.start) + "/" +
                         std::to_string(o.start);
                    for (size_t b = 0; b < std::min(e.state.size(), o.state.size()); ++b) {
                        if (e.state[b] != o.state[b]) {
                            s += " state byte " + std::to_string(b);
                            break;
                        }
                    }
                    break;
                }
            }
            lvv_first = s;
        }
    }
    lvv_runs.fetch_add(1, std::memory_order_relaxed);
    (same ? lvv_same : lvv_differ).fetch_add(1, std::memory_order_relaxed);
    delete lv_engine_snaps;
    lv_engine_snaps = nullptr;
    return 0;
}

namespace {

// Engine render API descriptors. Texture creation and view publication stay on the
// existing API so the Vulkan backend sees the same resource and lifetime events.
struct SetupTextureDesc {
    u32 width;
    u32 height;
    u32 mip_levels;
    u32 array_size;
    u32 format;
    u32 sample_count;
    u32 sample_quality;
    u32 usage;
    u32 bind_flags;
    u32 cpu_access;
    u32 misc_flags;
};
static_assert(sizeof(SetupTextureDesc) == 0x2c);
constexpr u32 Texture2DView = 4;
constexpr u32 PostProcessBindings = 0xa8;
constexpr u32 BloomBindings = 0x88;
constexpr u32 BloomMipLevels = 5;
constexpr u64 SetupCreateTexture2D = 0x02477370;
constexpr u64 SetupCreateSrv = 0x02493620;
constexpr u64 SetupCreateUav = 0x024999e0;
constexpr u64 SetupCreateRtv = 0x02491370;
constexpr u64 SetupHandled = 1ull << 63;

struct SetupCounters {
    std::atomic<u64> calls{0};
    std::atomic<u64> fallback_calls{0};
    std::atomic<u64> textures{0};
    std::atomic<u64> srvs{0};
    std::atomic<u64> uavs{0};
    std::atomic<u64> rtvs{0};
    std::atomic<u64> failures{0};
};
SetupCounters post_setup, bloom_setup;

struct SetupInput {
    std::mutex mutex;
    u64 calls = 0;
    u32 width = 0;
    u32 height = 0;
    u32 option = 0;

    void Observe(u32 new_width, u32 new_height, u32 new_option) {
        std::lock_guard lock{mutex};
        width = new_width;
        height = new_height;
        option = new_option;
        ++calls;
    }

    nlohmann::json Report(std::string_view option_name = {}) {
        std::lock_guard lock{mutex};
        nlohmann::json report = {{"calls", calls}, {"width", width}, {"height", height}};
        if (!option_name.empty()) {
            report[std::string{option_name}] = option;
        }
        return report;
    }
};
SetupInput post_input, bloom_input, smaa_input, tile_setup_input;

bool LegacySetup(std::string_view part) {
    static const char* off = std::getenv("TLG_LEGACY_ENGINE_POST_SETUP");
    if (LegacyOn() || (off != nullptr && std::string_view{off} == "1")) {
        return true;
    }
    std::string_view list = off != nullptr ? off : "";
    while (!list.empty()) {
        const auto end = list.find(',');
        if (list.substr(0, end) == part) {
            return true;
        }
        if (end == std::string_view::npos) {
            break;
        }
        list.remove_prefix(end + 1);
    }
    return false;
}

bool RecordSetupResult(s32 result, u64 slot, std::atomic<u64>& count, SetupCounters& stats, std::string_view part,
                       std::string_view resource) {
    if (result >= 0 && R<u64>(slot) != 0) {
        count.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    stats.failures.fetch_add(1, std::memory_order_relaxed);
    LOG_ERROR(Core, "A10 {}: failed to create {} (result {:#x})", part, resource, static_cast<u32>(result));
    return false;
}

bool CreateSetupTexture(u64 slot, const SetupTextureDesc& desc, SetupCounters& stats, std::string_view part) {
    const u64 js_device = R<u64>(Device() + 0x2c8);
    using Create = s32(PS4_SYSV_ABI*)(u64, const SetupTextureDesc*, u64, u64);
    const s32 result = reinterpret_cast<Create>(Global(SetupCreateTexture2D))(js_device, &desc, 0, slot);
    return RecordSetupResult(result, slot, stats.textures, stats, part, "texture");
}

void CreateSetupView(u64 entry, u64 texture, const u32* desc, u64 slot, std::atomic<u64>& count, SetupCounters& stats,
                     std::string_view part, std::string_view resource) {
    using Create = s32(PS4_SYSV_ABI*)(u64, const u32*, u64);
    const s32 result = reinterpret_cast<Create>(Global(entry))(texture, desc, slot);
    RecordSetupResult(result, slot, count, stats, part, resource);
}

void CreateSetupSrv(u64 texture, u32 format, u32 mip_levels, u64 slot, SetupCounters& stats, std::string_view part) {
    const std::array<u32, 6> desc{format, Texture2DView, 0, mip_levels, 0, 0};
    CreateSetupView(SetupCreateSrv, texture, desc.data(), slot, stats.srvs, stats, part, "SRV");
}

void CreateSetupUav(u64 texture, u32 format, u32 mip, u64 slot, SetupCounters& stats, std::string_view part) {
    const std::array<u32, 5> desc{format, Texture2DView, mip, 0, 0};
    CreateSetupView(SetupCreateUav, texture, desc.data(), slot, stats.uavs, stats, part, "UAV");
}

u64 PS4_SYSV_ABI PostProcessSetup(u64 bundle, u64 width, u64 height, u64 format, u64, u64, u64, u64) {
    constexpr std::string_view part = "postprocess";
    post_input.Observe(static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(format));
    if (LegacySetup(part)) {
        post_setup.fallback_calls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    post_setup.calls.fetch_add(1, std::memory_order_relaxed);
    const u32 dxgi_format = static_cast<u32>(format);
    W<u32>(bundle, dxgi_format);
    const SetupTextureDesc desc{static_cast<u32>(width), static_cast<u32>(height), 1, 1, dxgi_format, 1, 0, 0,
                                PostProcessBindings, 0, 0};
    if (CreateSetupTexture(bundle + 0x08, desc, post_setup, part)) {
        const u64 texture = R<u64>(bundle + 0x08);
        CreateSetupSrv(texture, dxgi_format, 1, bundle + 0x10, post_setup, part);
        CreateSetupUav(texture, dxgi_format, 0, bundle + 0x18, post_setup, part);
        CreateSetupView(SetupCreateRtv, texture, nullptr, bundle + 0x20, post_setup.rtvs, post_setup, part, "RTV");
    }
    return SetupHandled;
}

u64 PS4_SYSV_ABI BloomSetup(u64 bundle, u64 width, u64 height, u64 format, u64, u64, u64, u64) {
    constexpr std::string_view part = "bloom";
    bloom_input.Observe(static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(format));
    if (LegacySetup(part)) {
        bloom_setup.fallback_calls.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    bloom_setup.calls.fetch_add(1, std::memory_order_relaxed);
    const u32 dxgi_format = static_cast<u32>(format);
    const SetupTextureDesc desc{static_cast<u32>(width), static_cast<u32>(height), BloomMipLevels, 1, dxgi_format, 1, 0, 0,
                                BloomBindings, 0, 0};
    W<u32>(bundle + 0x60, desc.width);
    W<u32>(bundle + 0x64, desc.height);
    if (CreateSetupTexture(bundle, desc, bloom_setup, part)) {
        const u64 texture = R<u64>(bundle);
        CreateSetupSrv(texture, dxgi_format, BloomMipLevels, bundle + 0x08, bloom_setup, part);
        for (u32 mip = 0; mip < BloomMipLevels; ++mip) {
            CreateSetupUav(texture, dxgi_format, mip, bundle + 0x38 + sizeof(u64) * mip, bloom_setup, part);
        }
    }
    return SetupHandled;
}

// Observe the original callers so the next replacement can target configurations
// the game actually uses at startup and on resize.
u64 PS4_SYSV_ABI SmaaSetupProbe(u64, u64 width, u64 height, u64, u64, u64, u64, u64) {
    smaa_input.Observe(static_cast<u32>(width), static_cast<u32>(height), 0);
    return 0;
}

u64 PS4_SYSV_ABI TileSetupProbe(u64, u64 width, u64 height, u64 flags, u64, u64, u64, u64) {
    tile_setup_input.Observe(static_cast<u32>(width), static_cast<u32>(height), static_cast<u32>(flags));
    return 0;
}

nlohmann::json SetupReport(const SetupCounters& stats) {
    return {{"calls", stats.calls.load()}, {"fallback_calls", stats.fallback_calls.load()},
            {"textures", stats.textures.load()}, {"srvs", stats.srvs.load()}, {"uavs", stats.uavs.load()},
            {"rtvs", stats.rtvs.load()}, {"failures", stats.failures.load()}};
}

} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "postprocess_setup") {
        return reinterpret_cast<u64>(&PostProcessSetup);
    }
    if (n == "bloom_setup") {
        return reinterpret_cast<u64>(&BloomSetup);
    }
    if (n == "smaa_setup_probe") {
        return reinterpret_cast<u64>(&SmaaSetupProbe);
    }
    if (n == "tile_setup_probe") {
        return reinterpret_cast<u64>(&TileSetupProbe);
    }
    if (n == "post_tile_cull") {
        return reinterpret_cast<u64>(&TileLightCull);
    }
    if (n == "post_tile_cull_end") {
        return reinterpret_cast<u64>(&TileLightCullEnd);
    }
    if (n == "post_volume_list") {
        return reinterpret_cast<u64>(&VolumeListPass);
    }
    if (n == "post_volume_list_verify") {
        return reinterpret_cast<u64>(&VolumeListVerify);
    }
    if (n == "post_filter") {
        return reinterpret_cast<u64>(&PostFilterDriver);
    }
    if (n == "post_filter_end") {
        return reinterpret_cast<u64>(&PostFilterEnd);
    }
    if (n == "post_light_volumes") {
        return reinterpret_cast<u64>(&DrawLightVolumes);
    }
    if (n == "post_light_volumes_snap1") {
        return reinterpret_cast<u64>(&DrawLightVolumesSnap1);
    }
    if (n == "post_light_volumes_snap2") {
        return reinterpret_cast<u64>(&DrawLightVolumesSnap2);
    }
    if (n == "post_light_volumes_end") {
        return reinterpret_cast<u64>(&DrawLightVolumesEnd);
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
            {"setup", {{"postprocess", SetupReport(post_setup)}, {"bloom", SetupReport(bloom_setup)},
                       {"inputs", {{"postprocess", post_input.Report("format")}, {"bloom", bloom_input.Report("format")},
                                   {"smaa", smaa_input.Report()}, {"tile_cull", tile_setup_input.Report("flags")}}}}},
            {"trace", NativeCtxTrace::Report()},
            {"tile_cull", {{"calls", cull_calls.load()}}},
            {"shadow_views", {{"calls", sv_calls.load()}, {"points", sv_points.load()}, {"views", sv_views.load()}, {"singular", sv_singular.load()},
                              {"map_failed", sv_map_failed.load()}}},
            {"volume_list", {{"calls", vl_calls.load()}, {"rows", vl_rows.load()}, {"dispatches", vl_dispatches.load()}, {"added", vl_added.load()},
                             {"removed", vl_removed.load()}}},
            {"volume_list_verify", {{"calls", vlv_calls.load()}, {"words_differ", vlv_words_differ.load()}}},
            {"post_filter", {{"calls", pf_calls.load()}, {"engine_variant", pf_engine_variant.load()}, {"off", pf_skipped.load()},
                             {"modes", {pf_mode[0].load(), pf_mode[1].load(), pf_mode[2].load(), pf_mode[3].load()}}, {"exposure", pf_exposure.load()},
                             {"bloom", pf_bloom.load()}, {"lens", pf_lens.load()}}},
            {"light_volumes", {{"calls", lv_calls.load()}, {"volumes", lv_volumes.load()}, {"skipped", lv_skipped.load()}, {"shadowed", lv_shadowed.load()}}},
            {"light_volumes_verify", {{"runs", lvv_runs.load()}, {"same", lvv_same.load()}, {"differ", lvv_differ.load()}, {"first", [] {
                                          std::lock_guard lock{lvv_mutex};
                                          return lvv_first;
                                      }()}}},
            {"shadow_views_verify", {{"calls", svv_calls.load()}, {"views", svv_views.load()}, {"words_differ", svv_words_differ.load()}}}};
}

} // namespace Core::NativePostEffects
