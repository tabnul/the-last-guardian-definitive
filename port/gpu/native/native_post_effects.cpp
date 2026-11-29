// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A10: see native_post_effects.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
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

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "post_tile_cull") {
        return reinterpret_cast<u64>(&TileLightCull);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()}, {"tile_cull", {{"calls", cull_calls.load()}}}};
}

} // namespace Core::NativePostEffects
