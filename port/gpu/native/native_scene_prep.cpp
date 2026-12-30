// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A9 / A2 / A3: see native_scene_prep.h. Written from the engine's code read in Ghidra (no decompiler output copied).

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>
#include <nlohmann/json.hpp>

#include "native/native_device.h"
#include "native/native_draw.h"
#include "native/native_scene_prep.h"
#include "native/new_engine/engine.h"
#include "native/new_engine/materials.h"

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
/// TLG_LEGACY_ENGINE_CALL_ARGS=1: the game calls of this file without the arguments the game function reads (the state before 2026-12-10, argument audit).
bool OldCallArgs() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_CALL_ARGS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
bool LegacyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_LEGACY_ENGINE_SCENE_PREP"); return e != nullptr && e[0] == '1'; }();
    return on;
}

constexpr u64 RegistryForEach = 0x01d89d30, SkinCountRegistry = 0x069b1e10, PaletteRegistry = 0x069f5e60, Allocators = 0x069ac2c0;
constexpr u64 SkinSetup = 0x01e28ac0, SkinJob = 0x01e2c040, ResetPalettes = 0x01e28690;
constexpr u64 App = 0x069a1b40, RenderDevice = 0x0689eed8, HeapStats = 0x0246d6e0, MoverBusy = 0x069b1804, ReleasedList = 0x069f2dd8,
              ReleasedRefresh = 0x01c931a0, ReleasedRemove = 0x01e4d480, ReleaseSweepEnd = 0x01e44850;
constexpr u64 AnimatedMaterials = 0x069a3a20, Materials = 0x069a3a28, EngineMaterialAnimate = 0x01e13df0, EngineMaterialUpdate = 0x01e136b0,
              EngineMaterialPaused = 0x01e13b40;
constexpr u64 GridMin = 0x024f1b5c, MaterialChanged = 0x01d5ddf0, MaterialLock = 0x015fed00, ReleaseResource = 0x01c45a70, OperatorNew = 0x024bd918,
              LightBufferConstruct = 0x01c80b60, LightBufferVtable = 0x026f0170, LightBufferInit = 0x01eeb440, LightBufferFill = 0x01eeb610;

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
        // The engine's own pass (0x01e13150) passes the source as the second argument; the reset locks it (+ 0x30) and walks its
        // palettes. LEGACY(TLG_LEGACY_ENGINE_CALL_ARGS): =1 passes only the list (the callee then reads whatever rsi holds: in an
        // instrumented build that was the callee's own address, a write into the code page at the title screen).
        if (OldCallArgs()) {
            CallG(ResetPalettes, owner + 0x48);
        } else {
            CallG(ResetPalettes, owner + 0x48, source);
        }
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

/// The x86 "equal" of ucomiss against 0: true for 0 and for NaN (unordered sets ZF), as the engine's tests read it.
bool ZeroOrNan(float v) {
    return v == 0.0f || v != v;
}
/// The step a material scrolls by: the app's own (+ 0x194) when the material follows real time (`use_app` set), else the pass's.
float ScrollStep(bool use_app, const float* step) {
    return use_app ? R<float>(R<u64>(Global(App)) + 0x194) : *step;
}
std::atomic<u64> material_animated{0}, material_updated{0}, material_buffers{0}, material_buffers_new{0};

/// A material's light / constant buffer (+ 0x38): when the material has one to keep (+ 0x1e4), under its lock (+ 0x1e0, taken by 0x015fed00); a
/// changed material (0x01d5ddf0) drops its old buffer (0x01c45a70 with the app's + 0x48), a material without one gets a new 0x500-byte buffer
/// (0x01c80b60, vtable 026f0170, zeroed, 0x01eeb440); a new or changed one is marked dirty (+ 0x448, also while the heap mover runs, 0x069b1804);
/// then the buffer is filled (0x01eeb610) and the lock dropped.
void UpdateLightBuffer(u64 material) {
    if (R<u32>(material + 0x1e4) == 0) {
        return;
    }
    const u32 mover = R<u32>(Global(MoverBusy));
    u32 changed = static_cast<u32>(CallG(MaterialChanged, material));
    u64 buffer = R<u64>(material + 0x38);
    CallG(MaterialLock, material + 0x1e0);
    bool make = buffer == 0;
    if (changed != 0 && buffer != 0) {
        if (const u64 old = R<u64>(material + 0x38); old != 0) {
            if (const u64 owner = R<u64>(R<u64>(Global(App)) + 0x48); owner != 0) {
                CallG(ReleaseResource, owner, old);
            }
        }
        W<u64>(material + 0x38, 0);
        make = true;
    }
    if (make) {
        buffer = CallG(OperatorNew, u64{0x500});
        CallG(LightBufferConstruct, buffer);
        W<u64>(buffer, Global(LightBufferVtable));
        constexpr std::pair<u32, u32> zeroed[] = {{0x20, 0xc8}, {0xd0, 0x178}, {0x180, 0x228}, {0x230, 0x2d8}, {0x2e0, 0x388}, {0x390, 0x438}};
        for (const auto& [from, to] : zeroed) {
            std::memset(reinterpret_cast<void*>(buffer + from), 0, to - from);
        }
        W<u32>(buffer + 0x440, 0);
        W<u32>(buffer + 0x444, 0);
        W<u32>(buffer + 0x448, 1);
        W<u64>(buffer + 0x4e0, 0);
        W<u32>(buffer + 0x4e8, 0);
        W<u64>(buffer + 0x4f0, 0);
        W<u32>(buffer + 0x4f8, 0);
        CallG(LightBufferInit, buffer, material);
        changed = 1;
        W<u64>(material + 0x38, buffer);
        material_buffers_new.fetch_add(1, std::memory_order_relaxed);
    }
    if ((changed | mover) != 0) {
        W<u32>(buffer + 0x448, 1);
    }
    CallG(LightBufferFill, buffer, material);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(material + 0x1e0)).exchange(0);
    material_buffers.fetch_add(1, std::memory_order_relaxed);
}

/// Registry pass "animated" (engine 0x01e13df0): a live material with a scroll speed (+ 0x40, + 0x44) moves its UV offset (+ 0x38, + 0x3c) by the step
/// (the app's when + 0x60 bit 3), kept in [0, 1).
void AnimateScroll(u64 material, const float* step) {
    if ((R<u8>(material + 0x16) & 2) == 0 || (ZeroOrNan(R<float>(material + 0x40)) && ZeroOrNan(R<float>(material + 0x44)))) {
        return;
    }
    const float s = ScrollStep((R<u32>(material + 0x60) & 8) != 0, step);
    float u = R<float>(material + 0x40) * s;
    u = u + R<float>(material + 0x38);
    float v = s * R<float>(material + 0x44);
    v = v + R<float>(material + 0x3c);
    u = u - std::floor(u);
    v = v - std::floor(v);
    W<float>(material + 0x38, u);
    W<float>(material + 0x3c, v);
}

/// Registry pass "update" (engine 0x01e136b0): a live material scrolls its two UV sets (+ 0xf8 / + 0xfc and + 0x108 / + 0x10c by the speeds + 0x130..
/// 0x13c; the app's step when + 0xd4 bit 12), copies them to the shader set (+ 0x110 .. + 0x12c) snapped to its grid sizes (+ 0x140 .. + 0x14c, those
/// above 0x024f1b5c), then its light buffer.
void UpdateScroll(u64 material, const float* step) {
    if (!(ZeroOrNan(R<float>(material + 0x130)) && ZeroOrNan(R<float>(material + 0x134)) && ZeroOrNan(R<float>(material + 0x138)) &&
          ZeroOrNan(R<float>(material + 0x13c)))) {
        const float s = ScrollStep((R<u32>(material + 0xd4) & 0x1000) != 0, step);
        const u64 kept = R<u64>(material + 0x100);
        float a = R<float>(material + 0x130) * s;
        a = a + R<float>(material + 0xf8);
        float b = s * R<float>(material + 0x134);
        b = b + R<float>(material + 0xfc);
        float c = s * R<float>(material + 0x138);
        c = c + R<float>(material + 0x108);
        float d = s * R<float>(material + 0x13c);
        d = d + R<float>(material + 0x10c);
        W<float>(material + 0xf8, a - std::floor(a));
        W<float>(material + 0xfc, b - std::floor(b));
        W<u64>(material + 0x100, kept);
        W<float>(material + 0x108, c - std::floor(c));
        W<float>(material + 0x10c, d - std::floor(d));
    }
    std::memcpy(reinterpret_cast<void*>(material + 0x110), reinterpret_cast<const void*>(material + 0xf0), 16);
    const float grid_min = R<float>(Global(GridMin));
    const auto snap = [](float size, float value) {
        float t = size * value;
        t = std::floor(t);
        return t / size;
    };
    const float sx = R<float>(material + 0x140), sy = R<float>(material + 0x144);
    if (!(grid_min >= sx)) {
        W<float>(material + 0x118, snap(sx, R<float>(material + 0xf8)));
    }
    if (sy > grid_min) {
        W<float>(material + 0x11c, snap(sy, R<float>(material + 0xfc)));
    }
    std::memcpy(reinterpret_cast<void*>(material + 0x120), reinterpret_cast<const void*>(material + 0x100), 16);
    const float sz = R<float>(material + 0x148), sw = R<float>(material + 0x14c);
    if (!(grid_min >= sz)) {
        W<float>(material + 0x128, snap(sz, R<float>(material + 0x108)));
    }
    if (sw > R<float>(Global(GridMin))) {
        W<float>(material + 0x12c, snap(sw, R<float>(material + 0x10c)));
    }
}

bool MaterialVerifyOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_MATERIAL_VERIFY"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> verify_same{0}, verify_differ{0};
/// TLG_VKB_MATERIAL_VERIFY=1: our scroll math on a copy of the material, the engine's pass for real, the fields compared.
void VerifyPass(u64 material, const float* step, void (*ours)(u64, const float*), u64 engine, u32 from, u32 to) {
    alignas(16) u8 copy[0x160];
    std::memcpy(copy, reinterpret_cast<const void*>(material), sizeof(copy));
    ours(reinterpret_cast<u64>(copy), step);
    CallG(engine, material, reinterpret_cast<u64>(step));
    (std::memcmp(copy + from, reinterpret_cast<const void*>(material + from), to - from) == 0 ? verify_same : verify_differ).fetch_add(1);
}

/// Registry pass "animated" (engine 0x01e13df0).
u64 PS4_SYSV_ABI MaterialAnimate(u64 material, const float* step) {
    if (MaterialVerifyOn()) {
        VerifyPass(material, step, &AnimateScroll, EngineMaterialAnimate, 0x38, 0x40);
        return 1;
    }
    if ((R<u8>(material + 0x16) & 2) == 0 || (ZeroOrNan(R<float>(material + 0x40)) && ZeroOrNan(R<float>(material + 0x44)))) {
        return 1;
    }
    AnimateScroll(material, step);
    material_animated.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// Registry pass "update" (engine 0x01e136b0): the scroll, then the light buffer.
u64 PS4_SYSV_ABI MaterialUpdate(u64 material, const float* step) {
    if (MaterialVerifyOn()) {
        if ((R<u8>(material + 0x16) & 2) != 0) {
            VerifyPass(material, step, &UpdateScroll, EngineMaterialUpdate, 0xf0, 0x130);
        }
        return 1;
    }
    if ((R<u8>(material + 0x16) & 2) == 0) {
        return 1;
    }
    UpdateScroll(material, step);
    UpdateLightBuffer(material);
    material_updated.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// Registry pass "paused" (engine 0x01e13b40): only the light buffer of a live material.
u64 PS4_SYSV_ABI MaterialPaused(u64 material, const float*) {
    if ((R<u8>(material + 0x16) & 2) != 0) {
        UpdateLightBuffer(material);
    }
    return 1;
}
/// The new engine's part "materials": the same two passes, but constants that did not change are not written again
void MaterialShort(u64 material, const float* step) {
    if ((R<u8>(material + 0x16) & 2) == 0) {
        return;
    }
    if (step != nullptr) { // (null: the paused pass)
        UpdateScroll(material, step);
    }
    if (R<u32>(material + 0x1e4) != 0 && !NewEngine::Materials::Unchanged(material)) {
        UpdateLightBuffer(material);
        NewEngine::Materials::Written(material);
    }
    material_updated.fetch_add(1, std::memory_order_relaxed);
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
    W<u64>(device + 0x100d0, snapshot[0]); // (A18 step 5: the garlic heap's answer already counts its removed block, NativeMemory::FreeSpace)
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
    if (NewEngine::Has(NewEngine::Part::Materials) && !MaterialVerifyOn()) {
        const float* const by = reinterpret_cast<const float*>(&step);
        const bool runs = R<float>(app + 0x194) > 0.0f;
        NewEngine::Materials::Begin();
        if (runs) {
            NewEngine::Materials::Each(R<u64>(Global(AnimatedMaterials)), &AnimateScroll, by);
        }
        NewEngine::Materials::Each(R<u64>(Global(Materials)), &MaterialShort, runs ? by : nullptr);
    } else if (R<float>(app + 0x194) > 0.0f) {
        CallG(RegistryForEach, R<u64>(Global(AnimatedMaterials)), reinterpret_cast<u64>(&MaterialAnimate), reinterpret_cast<u64>(&step));
        CallG(RegistryForEach, R<u64>(Global(Materials)), reinterpret_cast<u64>(&MaterialUpdate), reinterpret_cast<u64>(&step));
    } else {
        CallG(RegistryForEach, R<u64>(Global(Materials)), reinterpret_cast<u64>(&MaterialPaused), reinterpret_cast<u64>(&step));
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
            {"material", {{"runs", material_runs.load()}, {"animated", material_animated.load()}, {"updated", material_updated.load()},
                          {"light_buffers", material_buffers.load()}, {"light_buffers_new", material_buffers_new.load()},
                          {"verify_same", verify_same.load()}, {"verify_differ", verify_differ.load()}}},
            {"skin", {{"runs", skin_runs.load()}, {"setups", skin_setups.load()}, {"jobs", skin_jobs.load()}, {"counts", skin_counts.load()},
                      {"palettes", skin_palettes.load()}}}};
}

} // namespace Core::NativeScenePrep
