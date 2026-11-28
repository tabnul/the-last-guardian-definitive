// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A4: see native_render_frame.h. Each section is written from the engine.db line notes of RenderDev_vfn28_RenderFrame and the disassembly of its
// boundaries (which registers and stack slots the code after the section reads).
//
// A4a, the light records (RenderFrame's first block after the dynamic resource updates). The engine keeps a table of light sources (pointers at 0x069a2740, count at
// 0x069a2f44, both under the spin lock 0x069a2f40 that the scene's threads take to add lights). Each frame the render thread maps the light buffer (render device + 0x4058,
// write-discard, 64 bytes a light) and writes one record per light:
//   +0x00 the light's +0x28        +0x04 0
//   +0x08 / +0x0c its +0x2c / +0x30 +0x10 0
//   +0x14 / +0x18 / +0x1c the colour: bytes +0x36 / +0x35 / +0x34 times the intensity (+0x38 float) times 1 / 255 (the constant at 0x024f1500)
//   +0x20 / +0x24 / +0x28 its +0x3c / +0x40 / +0x44   +0x2c its +0x4c   +0x30 its +0x48   +0x34 / +0x38 its +0x50 / +0x54   +0x3c 0
// The count is read under the lock, the lock is let go for the Map, and taken again while the records are written. The code after the section reads the render device,
// its graphics context and the light buffer from the stack slots rsp + 0x50 / + 0xc0 / + 0xb8 and expects r12 = 1.

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_render_frame.h"

namespace Core::NativeRenderFrame {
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

bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_RENDER_FRAME"); return e != nullptr && e[0] == '1'; }();
    return on;
}

/// The engine's spin locks: a 32-bit word, 0 free, 1 held (taken with lock cmpxchg on the engine's side too).
struct SpinLock {
    std::atomic_ref<u32> word;
    explicit SpinLock(u64 address) : word(*reinterpret_cast<u32*>(address)) {}
    void Take() {
        for (u32 expected = 0; !word.compare_exchange_weak(expected, 1); expected = 0) {
            std::this_thread::yield();
        }
    }
    void Give() {
        u32 held = 1;
        word.compare_exchange_strong(held, 0);
    }
};

constexpr u64 LightTable = 0x069a2740, LightCount = 0x069a2f44, LightLock = 0x069a2f40, ColourScale = 0x024f1500;
constexpr u64 DeviceContextMap = 0x0247f990; // JsDeviceContext_Map(context, resource, subresource, map type, flags, size, mapped out)
constexpr u64 LightRecordsEnd = 0x01c55a87;

using MapFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64);

std::atomic<u64> light_frames{0}, light_records{0}, light_map_failed{0};

void WriteLight(u64 record, u64 light, float scale) {
    const float intensity = scale * R<float>(light + 0x38);
    W<u32>(record + 0x00, R<u32>(light + 0x28));
    W<u32>(record + 0x04, 0);
    W<u32>(record + 0x08, R<u32>(light + 0x2c));
    W<u32>(record + 0x0c, R<u32>(light + 0x30));
    W<u32>(record + 0x10, 0);
    W<float>(record + 0x14, intensity * static_cast<float>(R<u8>(light + 0x36)));
    W<float>(record + 0x18, intensity * static_cast<float>(R<u8>(light + 0x35)));
    W<float>(record + 0x1c, intensity * static_cast<float>(R<u8>(light + 0x34)));
    W<u32>(record + 0x20, R<u32>(light + 0x3c));
    W<u32>(record + 0x24, R<u32>(light + 0x40));
    W<u32>(record + 0x28, R<u32>(light + 0x44));
    W<u32>(record + 0x2c, R<u32>(light + 0x4c));
    W<u32>(record + 0x30, R<u32>(light + 0x48));
    W<u32>(record + 0x34, R<u32>(light + 0x50));
    W<u32>(record + 0x38, R<u32>(light + 0x54));
    W<u32>(record + 0x3c, 0);
}

} // namespace

u64 PS4_SYSV_ABI LightRecords(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r8, sp = c->rsp;
    const u64 ctx = R<u64>(rd + 0x2d8), buffer = R<u64>(rd + 0x4058);
    W<u64>(sp + 0x50, rd);
    W<u64>(sp + 0xc0, ctx);
    W<u64>(sp + 0xb8, buffer);

    SpinLock lock{Global(LightLock)};
    lock.Take();
    const u32 count = R<u32>(Global(LightCount));
    lock.Give();
    const s32 mapped = reinterpret_cast<MapFn>(Global(DeviceContextMap))(ctx, buffer, 0, 4, 1, count << 6, sp + 0xf0);
    if (mapped >= 0) {
        const u64 data = R<u64>(sp + 0xf0);
        const float scale = R<float>(Global(ColourScale));
        lock.Take();
        u32 i = 0;
        for (; i < R<u32>(Global(LightCount)); ++i) {
            WriteLight(data + 0x40ull * i, R<u64>(Global(LightTable) + 8ull * i), scale);
        }
        lock.Give();
        light_records.fetch_add(i, std::memory_order_relaxed);
    } else {
        light_map_failed.fetch_add(1, std::memory_order_relaxed);
    }
    c->r12 = 1;
    light_frames.fetch_add(1, std::memory_order_relaxed);
    return Global(LightRecordsEnd);
}

nlohmann::json Report() {
    return {{"legacy", LegacyOn()},
            {"a4a_light_records", {{"frames", light_frames.load()}, {"records", light_records.load()}, {"map_failed", light_map_failed.load()}}}};
}

} // namespace Core::NativeRenderFrame
