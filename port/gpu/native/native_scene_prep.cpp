// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A9 / A2 / A3: see native_scene_prep.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_device.h"
#include "native/native_draw.h"
#include "native/native_scene_prep.h"

namespace Core::NativeScenePrep {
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
template <class... A>
u64 CallG(u64 ghidra, A... a) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(Global(ghidra))(a...);
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_SCENE_PREP"); return e != nullptr && e[0] == '1'; }();
    return on;
}

constexpr u64 RegistryForEach = 0x01d89d30, SkinCountRegistry = 0x069b1e10, PaletteRegistry = 0x069f5e60, Allocators = 0x069ac2c0;
constexpr u64 SkinSetup = 0x01e28ac0, SkinJob = 0x01e2c040, ResetPalettes = 0x01e28690;
constexpr u64 App = 0x069a1b40, RenderDevice = 0x0689eed8, HeapStats = 0x0246d6e0, MoverBusy = 0x069b1804, ReleasedList = 0x069f2dd8,
              ReleasedRefresh = 0x01c931a0, ReleasedRemove = 0x01e4d480, ReleaseSweepEnd = 0x01e44850;
constexpr u64 AnimatedMaterials = 0x069a3a20, Materials = 0x069a3a28, MaterialAnimate = 0x01e13df0, MaterialUpdate = 0x01e136b0,
              MaterialPaused = 0x01e13b40;

std::atomic<u64> material_runs{0};
std::atomic<u64> skin_runs{0}, skin_setups{0}, skin_jobs{0}, skin_counts{0}, skin_palettes{0};

/// Registry pass 1: a live (+ 0x16 bit 1) skin owner whose source (+ 0x28) is active (+ 0x24 bit 0) gives its bone count (+ 0x34) to each of its
/// palettes (+ 0x48, count + 0x50: + 0x19c), or resets the palette list (0x01e28690) when it has none.
u64 PS4_SYSV_ABI CopySkinCount(u64 owner) {
    if ((R<u8>(owner + 0x16) & 2) == 0) {
        return 1;
    }
    const u64 source = R<u64>(owner + 0x28);
    if (source == 0 || (R<u8>(source + 0x24) & 1) == 0) {
        return 1;
    }
    if (R<u32>(owner + 0x50) == 0) {
        CallG(ResetPalettes, owner + 0x48);
        return 1;
    }
    for (u32 i = 0; i < R<u32>(owner + 0x50); ++i) {
        W<u32>(R<u64>(R<u64>(owner + 0x48) + 8ull * static_cast<s32>(i)) + 0x19c, R<u32>(owner + 0x34));
    }
    skin_counts.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
/// Registry pass 2: a live palette copies its source's index array (slot + 0x28 gives {items, count + 8}) into its own (+ 0x28, count + 0x30, capacity
/// + 0x34, allocator index + 0x38), regrown to the exact size when the count changed.
u64 PS4_SYSV_ABI RefreshPalette(u64 palette) {
    if ((R<u8>(palette + 0x16) & 2) == 0) {
        return 1;
    }
    const u64 source = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Virtual(palette, 0x28))(palette);
    if (source == palette + 0x28) {
        return 1;
    }
    const u32 count = R<u32>(source + 8);
    W<u32>(palette + 0x30, 0);
    if (R<u32>(palette + 0x34) != count) {
        W<u32>(palette + 0x34, count);
        const u64 bytes = static_cast<u32>(count * 4);
        u64 items;
        if (const u64 old = R<u64>(palette + 0x28); old != 0) {
            const u64 allocator = R<u64>(Global(Allocators) + 8ull * R<u16>(old - 0xe));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Virtual(allocator, 0x28))(allocator, old, bytes, 4, 1);
        } else {
            const u64 allocator = R<u64>(Global(Allocators) + 8ull * R<u32>(palette + 0x38));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Virtual(allocator, 0x20))(allocator, bytes, 4, 1);
        }
        W<u64>(palette + 0x28, items);
    }
    if (count != 0) {
        W<u32>(palette + 0x30, count);
        std::memcpy(reinterpret_cast<void*>(R<u64>(palette + 0x28)), reinterpret_cast<const void*>(R<u64>(source)), u64{count} * 4);
    }
    skin_palettes.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
} // namespace

u64 PS4_SYSV_ABI PrepareSkin(u64 scene, u64, u64, u64, u64, u64, u64, u64) {
    if (LegacyOn()) {
        return 0;
    }
    CallG(RegistryForEach, R<u64>(Global(SkinCountRegistry)), reinterpret_cast<u64>(&CopySkinCount), u64{0});
    CallG(RegistryForEach, R<u64>(Global(PaletteRegistry)), reinterpret_cast<u64>(&RefreshPalette), u64{0});
    bool set_up = false; // one skin setup a frame: the first object (list + 0x238, then + 0x220) without skin state
    const auto setup_first = [&set_up](u64 object) {
        if (!set_up && R<u32>(object + 0x18c) == 0) {
            CallG(SkinSetup, object);
            set_up = true;
            skin_setups.fetch_add(1, std::memory_order_relaxed);
        }
    };
    for (u32 i = 0, n = R<u32>(scene + 0x240); i < n; ++i) {
        setup_first(R<u64>(R<u64>(scene + 0x238) + 8ull * i));
    }
    for (u32 i = 0, n = R<u32>(scene + 0x228); i < n; ++i) {
        const u64 object = R<u64>(R<u64>(scene + 0x220) + 8ull * i);
        setup_first(object);
        const u32 flags = R<u32>(object + 0x38);
        const u64 model = R<u64>(object + 0x28);
        if ((flags & 0x40000) != 0 || ((flags & 0x101) == 0 && model != 0 && R<u32>(model + 0x21c) != 0)) {
            CallG(SkinJob, object, u64{0});
            skin_jobs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    skin_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI PrepareMaterial(u64 scene, u64, u64, u64, u64, u64, u64, u64) {
    // A2 (0x01e13270 Scene_PrepareMaterial), with the PS4 heap mover deleted (owner 2026-11-29): the guest heap is the game's own copy, the textures
    // live in Vulkan memory, and the heaviest save keeps ~780 MB free in one block, so nothing is moved, no texture detail is dropped and no PS4 label
    // packet is built or waited on. Kept: the two heap snapshots, the state word steps, the released-resource sweep, the three material passes.
    if (LegacyOn()) {
        return 0;
    }
    const u64 device = R<u64>(R<u64>(Global(RenderDevice)) + 0x2c8);
    u64 snapshot[2] = {};
    CallG(HeapStats, R<u64>(device + 0x100b8), reinterpret_cast<u64>(snapshot));
    W<u64>(device + 0x100d0, snapshot[0]);
    W<u64>(device + 0x100d8, snapshot[1]);
    const u64 device2 = R<u64>(R<u64>(Global(RenderDevice)) + 0x2c8);
    CallG(HeapStats, R<u64>(device2 + 0x100e8), reinterpret_cast<u64>(snapshot));
    W<u64>(device2 + 0x10100, snapshot[0]);
    W<u64>(device2 + 0x10108, snapshot[1]);
    W<u32>(Global(MoverBusy), 0);
    const u64 app = R<u64>(Global(App));
    const u64 app_state = R<u64>(app + 0x38);
    std::atomic_ref<u32> state(*reinterpret_cast<u32*>(app_state + 0x10c));
    const u64 device3 = R<u64>(R<u64>(Global(RenderDevice)) + 0x2c8);
    if (R<u8>(device3 + 0x10234) == 0) {
        if ((state.load() & 2) != 0) {
            state.fetch_or(4); // the pressure pass found nothing to drop (it is deleted)
            CallG(ReleaseSweepEnd);
        } else if (R<u32>(R<u64>(app_state + 0xf8) + 0x30) != 0) {
            // released resources: the list 0x069f2dd8 (count 0x069f2de0) refreshed (0x01c931a0), entries only it holds (+ 8 = 1) and live (+ 0x16 bit
            // 1) removed (0x01e4d480), its lock 0x069f2dec freed
            CallG(ReleasedRefresh, Global(ReleasedList));
            for (s32 i = 0; i < R<s32>(Global(ReleasedList) + 8); ++i) {
                const u64 entry = R<u64>(R<u64>(Global(ReleasedList)) + 8ull * i);
                if (R<u32>(entry + 8) == 1 && (R<u8>(entry + 0x16) & 2) != 0) {
                    CallG(ReleasedRemove, Global(ReleasedList), u64{static_cast<u32>(i)});
                    --i;
                }
            }
            u32 held = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(ReleasedList) + 0x14)).compare_exchange_strong(held, 0);
            CallG(ReleaseSweepEnd);
        }
    }
    state.fetch_and(~1u);
    W<u32>(Global(MoverBusy), 0);
    if (static std::atomic<u64> frames{0}; frames.fetch_add(1, std::memory_order_relaxed) % 64 == 0) {
        NativeDevice::SampleGuestHeap();
    }
    // the material passes with the frame step: animated (0x069a3a20, 0x01e13df0) and full (0x069a3a28, 0x01e136b0) while the game runs, the paused
    // pass (0x069a3a28, 0x01e13b40) when its time scale (app + 0x194) is not positive
    u32 step = R<u32>(app + 0x19c);
    if (R<float>(app + 0x194) > 0.0f) {
        CallG(RegistryForEach, R<u64>(Global(AnimatedMaterials)), Global(MaterialAnimate), reinterpret_cast<u64>(&step));
        CallG(RegistryForEach, R<u64>(Global(Materials)), Global(MaterialUpdate), reinterpret_cast<u64>(&step));
    } else {
        CallG(RegistryForEach, R<u64>(Global(Materials)), Global(MaterialPaused), reinterpret_cast<u64>(&step));
    }
    material_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "scene_prepare_material") {
        return reinterpret_cast<u64>(&PrepareMaterial);
    }
    if (n == "scene_prepare_skin") {
        return reinterpret_cast<u64>(&PrepareSkin);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"enabled", !LegacyOn()},
            {"material", {{"runs", material_runs.load()}}},
            {"skin", {{"runs", skin_runs.load()}, {"setups", skin_setups.load()}, {"jobs", skin_jobs.load()}, {"counts", skin_counts.load()},
                      {"palettes", skin_palettes.load()}}}};
}

} // namespace Core::NativeScenePrep
