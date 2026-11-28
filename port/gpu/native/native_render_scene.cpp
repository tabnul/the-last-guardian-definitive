// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A6b: see native_render_scene.h. Each section is written from the engine.db line notes of RenderDev_RenderScene, the saved decompile of the engine
// read (tools/ghidra_work/decomp, for understanding) and the disassembly of the section's boundaries.
//
// A6b-a, the object id buffers (line notes L2011-2451). When the view has any of its six instance features on (view + 0x510 / 0x528 / 0x540 / 0x558 / 0x570 / 0x588)
// and the engine core's object system exists (0x069a1b40 + 0xf0 -> [0]), its item list (system + 0x20, 0x50 bytes an item, count + 0x40; the number of items the GPU
// lists are sized for at + 0x28; lock + 0x50) fills three write-discard buffers of the render device for the GPU:
//   + 0x8880: per item a uint4 of the ids of its up to 4 objects at item + 0x08 / 0x10 / 0x18 / 0x20,
//   + 0x8888: the same for the objects at item + 0x28 / 0x30 / 0x38 / 0x40,
//   + 0x8890: per item one uint, the id of the object at item + 0x48.
// An object counts in the first two when it is active (+ 0x24 bit 0), not hidden (+ 0x240 bit 0 clear), placed (+ 0x21c != 0), larger than the engine's epsilon
// (+ 0x258 float > the constant at 0x024f1528) and has a slot (+ 0x3a8 >= 0); its id is slot + 1 (16 bits), written in order, the rest of the uint4 0. The third takes
// active objects with + 0x2d4 >= 0 (id + 0x2d4 + 1). Each buffer: the item count is read under the lock, the lock let go for the Map (context virtual + 0x98, size
// count * 16 or * 4), taken again while the ids are written, then the buffer is closed (virtual + 0xc8). At the hook r13 = the render device, rbx = the view;
// after: r13 = the render device, rcx = rbx = the view.

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <nlohmann/json.hpp>

#include "native/native_draw.h"
#include "native/native_hooks.h"
#include "native/native_render_scene.h"

namespace Core::NativeRenderScene {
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
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_RENDER_SCENE"); return e != nullptr && e[0] == '1'; }();
    return on;
}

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

using MapFn = s32(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, u32, u64);
using UnmapFn = void(PS4_SYSV_ABI*)(u64, u64, u32);

constexpr u64 EngineCore = 0x069a1b40, Epsilon = 0x024f1528, ObjectIdBuffersEnd = 0x01c5d2a4;

std::atomic<u64> ids_frames{0}, ids_items{0}, ids_map_failed{0};

bool CountsInGroup(u64 object, float epsilon) {
    return object != 0 && (R<u8>(object + 0x24) & 1) != 0 && (R<u8>(object + 0x240) & 1) == 0 && R<u32>(object + 0x21c) != 0 &&
           epsilon < R<float>(object + 0x258) && R<s32>(object + 0x3a8) >= 0;
}

/// One of the three id buffers: `kind` 0 / 1 the uint4 groups (objects at item + 8 + 0x20 * kind ...), 2 the single ids.
void FillIdBuffer(u64 rd, u64 sp, u64 system, SpinLock& lock, u32 kind, float epsilon) {
    lock.Take();
    const u32 sized = R<u32>(system + 0x28);
    lock.Give();
    const u32 bytes = kind == 2 ? sized << 2 : sized << 4;
    if (bytes == 0) {
        return;
    }
    const u64 ctx = R<u64>(rd + 0x2d8), vtable = R<u64>(ctx);
    const u64 buffer = R<u64>(rd + 0x8880 + 8ull * kind);
    if (reinterpret_cast<MapFn>(R<u64>(vtable + 0x98))(ctx, buffer, 0, 4, 0, bytes, sp + 0x820) < 0) {
        ids_map_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const u64 out = R<u64>(sp + 0x820);
    lock.Take();
    const u64 items = R<u64>(system + 0x20);
    u32 count = 0;
    for (; count < R<u32>(system + 0x40); ++count) {
        const u64 item = items + 0x50ull * count;
        if (kind == 2) {
            const u64 object = R<u64>(item + 0x48);
            W<u32>(out + 4ull * count, 0);
            if (object != 0 && (R<u8>(object + 0x24) & 1) != 0 && R<s32>(object + 0x2d4) >= 0) {
                W<u32>(out + 4ull * count, (R<u32>(object + 0x2d4) + 1) & 0xffff);
            }
            continue;
        }
        const u64 group = out + 0x10ull * count;
        std::memset(reinterpret_cast<void*>(group), 0, 0x10);
        u32 n = 0;
        for (u32 slot = 0; slot < 4; ++slot) {
            const u64 object = R<u64>(item + 8 + 0x20ull * kind + 8ull * slot);
            if (CountsInGroup(object, epsilon)) {
                W<u32>(group + 4ull * n, (R<u32>(object + 0x3a8) + 1) & 0xffff);
                ++n;
            }
        }
    }
    lock.Give();
    reinterpret_cast<UnmapFn>(R<u64>(vtable + 0xc8))(ctx, buffer, 0);
    ids_items.fetch_add(count, std::memory_order_relaxed);
}

} // namespace

u64 PS4_SYSV_ABI ObjectIdBuffers(GuestHooks::MidContext* c) {
    if (LegacyOn()) {
        return 0;
    }
    const u64 rd = c->r13, view = c->rbx, sp = c->rsp;
    bool features = false;
    for (const u32 offset : {0x510u, 0x528u, 0x540u, 0x558u, 0x570u, 0x588u}) {
        features |= R<u32>(view + offset) != 0;
    }
    const u64 system = features ? R<u64>(R<u64>(R<u64>(Global(EngineCore)) + 0xf0)) : 0;
    if (system != 0) {
        W<u64>(sp + 0x3c8, rd);
        W<u64>(sp + 0x380, system);
        SpinLock lock{system + 0x50};
        const float epsilon = R<float>(Global(Epsilon));
        for (u32 kind = 0; kind < 3; ++kind) {
            FillIdBuffer(rd, sp, system, lock, kind, epsilon);
        }
        ids_frames.fetch_add(1, std::memory_order_relaxed);
    }
    c->r13 = rd;
    c->rcx = c->rbx = view;
    return Global(ObjectIdBuffersEnd);
}

nlohmann::json Report() {
    return {{"legacy", LegacyOn()},
            {"a6b_a_object_ids", {{"frames", ids_frames.load()}, {"items", ids_items.load()}, {"map_failed", ids_map_failed.load()}}}};
}

} // namespace Core::NativeRenderScene
