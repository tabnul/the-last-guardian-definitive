// SPDX-License-Identifier: GPL-2.0-or-later
// See native_scene_prep.h. Written from the engine's code as it stands in the game program (no decompiler output copied).

#include <atomic>
#include <cmath>
#include <cstring>
#include <string_view>
#include <utility>
#include <nlohmann/json.hpp>

#include "arico/binding/native_guest.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/material.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/render_device.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/scene.h"
#include "arico/binding/scene_materials.h"
#include "arico/binding/skeleton.h"
#include "arico/diag/switch_reader.h"
#include "arico/device/native_device.h"
#include "arico/binding/game_image.h"
#include "arico/frame/native_scene_prep.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/materials.h"

namespace Core::NativeScenePrep {
using namespace Core::Binding;
namespace {

using NativeGuest::CallA;
using NativeGuest::Global;
using NativeGuest::R;
using NativeGuest::Vcall;
using NativeGuest::W;

std::atomic<u64> material_runs{0};
std::atomic<u64> skin_runs{0}, skin_setups{0}, skin_jobs{0}, skin_counts{0}, skin_palettes{0};

/// Registry pass 1: a live (+ 0x16 bit 1) skin owner whose source (+ 0x28) is active (+ 0x24 bit 0) gives its bone count (+ 0x34) to each of its
/// palettes (+ 0x48, count + 0x50: + 0x19c), or resets the palette list (ResetPalettes) when it has none.
u64 PS4_SYSV_ABI CopySkinCount(u64 owner) {
    if ((R<u8>(owner + offsetof(CountedObject, state_bits)) & 2) == 0) {
        return 1;
    }
    const u64 source = R<u64>(owner + offsetof(SkinOwner, source));
    if (source == 0 || (R<u8>(source + offsetof(SkinSource, flags)) & 1) == 0) {
        return 1;
    }
    if (R<u32>(owner + offsetof(SkinOwner, palettes.count)) == 0) {
        // The engine's own pass passes the source as the second argument; the reset locks it (+ 0x30) and walks its
        // palettes. Without the second argument the callee reads whatever rsi holds: in an
        // instrumented build that was the callee's own address, a write into the code page at the title screen.
        CallA(At::ResetPalettes, owner + offsetof(SkinOwner, palettes), source);
        return 1;
    }
    for (u32 i = 0; i < R<u32>(owner + offsetof(SkinOwner, palettes.count)); ++i) {
        W<u32>(R<u64>(R<u64>(owner + offsetof(SkinOwner, palettes.data)) + 8ull * static_cast<s32>(i)) + offsetof(SkinPalette, bone_count), R<u32>(owner + offsetof(SkinOwner, bone_count)));
    }
    skin_counts.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
/// Registry pass 2: a live palette copies its source's index array (slot + 0x28 gives {items, count + 8}) into its own (+ 0x28, count + 0x30, capacity
/// + 0x34, allocator index + 0x38), regrown to the exact size when the count changed.
u64 PS4_SYSV_ABI RefreshPalette(u64 palette) {
    if ((R<u8>(palette + offsetof(CountedObject, state_bits)) & 2) == 0) {
        return 1;
    }
    const u64 source = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(palette, offsetof(SkinPaletteFunctions, index_source)))(palette);
    if (source == palette + offsetof(SkinPalette, bone_indices)) {
        return 1;
    }
    const u32 count = R<u32>(source + offsetof(GameArray, count));
    W<u32>(palette + offsetof(SkinPalette, bone_indices.count), 0);
    if (R<u32>(palette + offsetof(SkinPalette, bone_indices.capacity)) != count) {
        W<u32>(palette + offsetof(SkinPalette, bone_indices.capacity), count);
        const u64 bytes = static_cast<u32>(count * 4);
        u64 items;
        if (const u64 old = R<u64>(palette + offsetof(SkinPalette, bone_indices.data)); old != 0) {
            const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * NativeGuest::AllocatorIndexOf(old));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, old, bytes, 4, 1);
        } else {
            const u64 allocator = R<u64>(Global(At::Allocators) + 8ull * R<u32>(palette + offsetof(SkinPalette, bone_indices.allocator)));
            items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, bytes, 4, 1);
        }
        W<u64>(palette + offsetof(SkinPalette, bone_indices.data), items);
    }
    if (count != 0) {
        W<u32>(palette + offsetof(SkinPalette, bone_indices.count), count);
        std::memcpy(reinterpret_cast<void*>(R<u64>(palette + offsetof(SkinPalette, bone_indices.data))), reinterpret_cast<const void*>(R<u64>(source)), u64{count} * 4);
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
    return use_app ? R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, real_step)) : *step;
}
std::atomic<u64> material_animated{0}, material_updated{0}, material_buffers{0}, material_buffers_new{0};

/// A material's light / constant buffer (+ 0x38): when the material has one to keep (+ 0x1e4), under its lock (+ 0x1e0, taken by TakeLock); a
/// changed material (MaterialChanged) drops its old buffer (ReleaseResource with the app's + 0x48), a material without one gets a new 0x500-byte buffer
/// (LightBufferConstruct, vtable LightBufferFunctions, zeroed, LightBufferInit); a new or changed one is marked dirty (+ 0x448, also while the heap mover runs, MoverBusy);
/// then the buffer is filled (LightBufferFill) and the lock dropped.
void UpdateLightBuffer(u64 material) {
    if (R<u32>(material + offsetof(ScrollingMaterial, has_light_buffer)) == 0) {
        return;
    }
    const u32 mover = R<u32>(Global(At::MoverBusy));
    u32 changed = static_cast<u32>(CallA(At::MaterialChanged, material));
    u64 buffer = R<u64>(material + offsetof(ScrollingMaterial, light_buffer));
    CallA(At::TakeLock, material + offsetof(ScrollingMaterial, light_buffer_lock));
    bool make = buffer == 0;
    if (changed != 0 && buffer != 0) {
        if (const u64 old = R<u64>(material + offsetof(ScrollingMaterial, light_buffer)); old != 0) {
            if (const u64 owner = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, graphics)); owner != 0) {
                CallA(At::ReleaseResource, owner, old);
            }
        }
        W<u64>(material + offsetof(ScrollingMaterial, light_buffer), 0);
        make = true;
    }
    if (make) {
        buffer = CallA(At::OperatorNew, u64{sizeof(RenderObject)});
        CallA(At::LightBufferConstruct, buffer);
        W<u64>(buffer, Global(At::LightBufferFunctions));
        for (u32 k = 0; k < 6; ++k) {
            const u64 base = offsetof(RenderObject, first_block) + sizeof(RenderObjectBlock) * k;
            std::memset(reinterpret_cast<void*>(buffer + base), 0, offsetof(RenderObjectBlock, buffer) + sizeof(u64));
        }
        W<u32>(buffer + offsetof(RenderObject, slot_index), 0);
        W<u32>(buffer + offsetof(RenderObject, has_second_slots), 0);
        W<u32>(buffer + offsetof(RenderObject, not_ready), 1);
        W<u64>(buffer + offsetof(RenderObject, more_pixel_views), 0);
        W<u32>(buffer + offsetof(RenderObject, more_pixel_view_count), 0);
        W<u64>(buffer + offsetof(RenderObject, vertex_views), 0);
        W<u32>(buffer + offsetof(RenderObject, vertex_view_count), 0);
        CallA(At::LightBufferInit, buffer, material);
        changed = 1;
        W<u64>(material + offsetof(ScrollingMaterial, light_buffer), buffer);
        material_buffers_new.fetch_add(1, std::memory_order_relaxed);
    }
    if ((changed | mover) != 0) {
        W<u32>(buffer + offsetof(RenderObject, not_ready), 1);
    }
    CallA(At::LightBufferFill, buffer, material);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(material + offsetof(ScrollingMaterial, light_buffer_lock))).exchange(0);
    material_buffers.fetch_add(1, std::memory_order_relaxed);
}

/// Registry pass "animated" (engine EngineMaterialAnimate): a live material with a scroll speed (+ 0x40, + 0x44) moves its UV offset (+ 0x38, + 0x3c) by the step
/// (the app's when + 0x60 bit 3), kept in [0, 1).
void AnimateScroll(u64 material, const float* step) {
    if ((R<u8>(material + offsetof(CountedObject, state_bits)) & 2) == 0 || (ZeroOrNan(R<float>(material + offsetof(AnimatedMaterial, scroll_speeds[0]))) && ZeroOrNan(R<float>(material + offsetof(AnimatedMaterial, scroll_speeds[1]))))) {
        return;
    }
    const float s = ScrollStep((R<u32>(material + offsetof(AnimatedMaterial, flags)) & 8) != 0, step);
    float u = R<float>(material + offsetof(AnimatedMaterial, scroll_speeds[0])) * s;
    u = u + R<float>(material + offsetof(AnimatedMaterial, uv_offset[0]));
    float v = s * R<float>(material + offsetof(AnimatedMaterial, scroll_speeds[1]));
    v = v + R<float>(material + offsetof(AnimatedMaterial, uv_offset[1]));
    u = u - std::floor(u);
    v = v - std::floor(v);
    W<float>(material + offsetof(AnimatedMaterial, uv_offset[0]), u);
    W<float>(material + offsetof(AnimatedMaterial, uv_offset[1]), v);
}

/// Registry pass "update" (engine EngineMaterialUpdate): a live material scrolls its two UV sets (+ 0xf8 / + 0xfc and + 0x108 / + 0x10c by the speeds + 0x130..
/// 0x13c; the app's step when + 0xd4 bit 12), copies them to the shader set (+ 0x110 .. + 0x12c) snapped to its grid sizes (+ 0x140 .. + 0x14c, those
/// above GridMin), then its light buffer.
void UpdateScroll(u64 material, const float* step) {
    if (!(ZeroOrNan(R<float>(material + offsetof(ScrollingMaterial, scroll_speeds[0]))) && ZeroOrNan(R<float>(material + offsetof(ScrollingMaterial, scroll_speeds[1]))) && ZeroOrNan(R<float>(material + offsetof(ScrollingMaterial, scroll_speeds[2]))) &&
          ZeroOrNan(R<float>(material + offsetof(ScrollingMaterial, scroll_speeds[3]))))) {
        const float s = ScrollStep((R<u32>(material + offsetof(ScrollingMaterial, flags)) & 0x1000) != 0, step);
        const u64 kept = R<u64>(material + offsetof(ScrollingMaterial, second_uv[0]));
        float a = R<float>(material + offsetof(ScrollingMaterial, scroll_speeds[0])) * s;
        a = a + R<float>(material + offsetof(ScrollingMaterial, first_uv[2]));
        float b = s * R<float>(material + offsetof(ScrollingMaterial, scroll_speeds[1]));
        b = b + R<float>(material + offsetof(ScrollingMaterial, first_uv[3]));
        float c = s * R<float>(material + offsetof(ScrollingMaterial, scroll_speeds[2]));
        c = c + R<float>(material + offsetof(ScrollingMaterial, second_uv[2]));
        float d = s * R<float>(material + offsetof(ScrollingMaterial, scroll_speeds[3]));
        d = d + R<float>(material + offsetof(ScrollingMaterial, second_uv[3]));
        W<float>(material + offsetof(ScrollingMaterial, first_uv[2]), a - std::floor(a));
        W<float>(material + offsetof(ScrollingMaterial, first_uv[3]), b - std::floor(b));
        W<u64>(material + offsetof(ScrollingMaterial, second_uv[0]), kept);
        W<float>(material + offsetof(ScrollingMaterial, second_uv[2]), c - std::floor(c));
        W<float>(material + offsetof(ScrollingMaterial, second_uv[3]), d - std::floor(d));
    }
    std::memcpy(reinterpret_cast<void*>(material + offsetof(ScrollingMaterial, shader_first_uv)), reinterpret_cast<const void*>(material + offsetof(ScrollingMaterial, first_uv)), 16);
    const float grid_min = R<float>(Global(At::GridMin));
    const auto snap = [](float size, float value) {
        float t = size * value;
        t = std::floor(t);
        return t / size;
    };
    const float sx = R<float>(material + offsetof(ScrollingMaterial, grid_sizes[0])), sy = R<float>(material + offsetof(ScrollingMaterial, grid_sizes[1]));
    if (!(grid_min >= sx)) {
        W<float>(material + offsetof(ScrollingMaterial, shader_first_uv[2]), snap(sx, R<float>(material + offsetof(ScrollingMaterial, first_uv[2]))));
    }
    if (sy > grid_min) {
        W<float>(material + offsetof(ScrollingMaterial, shader_first_uv[3]), snap(sy, R<float>(material + offsetof(ScrollingMaterial, first_uv[3]))));
    }
    std::memcpy(reinterpret_cast<void*>(material + offsetof(ScrollingMaterial, shader_second_uv)), reinterpret_cast<const void*>(material + offsetof(ScrollingMaterial, second_uv)), 16);
    const float sz = R<float>(material + offsetof(ScrollingMaterial, grid_sizes[2])), sw = R<float>(material + offsetof(ScrollingMaterial, grid_sizes[3]));
    if (!(grid_min >= sz)) {
        W<float>(material + offsetof(ScrollingMaterial, shader_second_uv[2]), snap(sz, R<float>(material + offsetof(ScrollingMaterial, second_uv[2]))));
    }
    if (sw > R<float>(Global(At::GridMin))) {
        W<float>(material + offsetof(ScrollingMaterial, shader_second_uv[3]), snap(sw, R<float>(material + offsetof(ScrollingMaterial, second_uv[3]))));
    }
}

bool MaterialVerifyOn() {
    static const bool on = Core::Diag::On("TLG_VKB_MATERIAL_VERIFY", false, Core::Diag::Off::NotOne);
    return on;
}
std::atomic<u64> verify_same{0}, verify_differ{0};
/// TLG_VKB_MATERIAL_VERIFY=1: our scroll math on a copy of the material, the engine's pass for real, the fields compared.
void VerifyPass(u64 material, const float* step, void (*ours)(u64, const float*), u64 engine, u32 from, u32 to) {
    alignas(16) u8 copy[offsetof(Material, sort_key)];
    std::memcpy(copy, reinterpret_cast<const void*>(material), sizeof(copy));
    ours(reinterpret_cast<u64>(copy), step);
    CallA(engine, material, reinterpret_cast<u64>(step));
    (std::memcmp(copy + from, reinterpret_cast<const void*>(material + from), to - from) == 0 ? verify_same : verify_differ).fetch_add(1);
}

/// Registry pass "animated" (engine EngineMaterialAnimate).
u64 PS4_SYSV_ABI MaterialAnimate(u64 material, const float* step) {
    if (MaterialVerifyOn()) {
        VerifyPass(material, step, &AnimateScroll, At::EngineMaterialAnimate, offsetof(AnimatedMaterial, uv_offset), offsetof(AnimatedMaterial, scroll_speeds));
        return 1;
    }
    if ((R<u8>(material + offsetof(CountedObject, state_bits)) & 2) == 0 || (ZeroOrNan(R<float>(material + offsetof(AnimatedMaterial, scroll_speeds[0]))) && ZeroOrNan(R<float>(material + offsetof(AnimatedMaterial, scroll_speeds[1]))))) {
        return 1;
    }
    AnimateScroll(material, step);
    material_animated.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// Registry pass "update" (engine EngineMaterialUpdate): the scroll, then the light buffer.
u64 PS4_SYSV_ABI MaterialUpdate(u64 material, const float* step) {
    if (MaterialVerifyOn()) {
        if ((R<u8>(material + offsetof(CountedObject, state_bits)) & 2) != 0) {
            VerifyPass(material, step, &UpdateScroll, At::EngineMaterialUpdate, offsetof(ScrollingMaterial, first_uv), offsetof(ScrollingMaterial, scroll_speeds));
        }
        return 1;
    }
    if ((R<u8>(material + offsetof(CountedObject, state_bits)) & 2) == 0) {
        return 1;
    }
    UpdateScroll(material, step);
    UpdateLightBuffer(material);
    material_updated.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

/// Registry pass "paused" : only the light buffer of a live material.
u64 PS4_SYSV_ABI MaterialPaused(u64 material, const float*) {
    if ((R<u8>(material + offsetof(CountedObject, state_bits)) & 2) != 0) {
        UpdateLightBuffer(material);
    }
    return 1;
}
/// The new engine's part "materials": the same two passes, but constants that did not change are not written again
void MaterialShort(u64 material, const float* step) {
    if ((R<u8>(material + offsetof(CountedObject, state_bits)) & 2) == 0) {
        return;
    }
    if (step != nullptr) { // (null: the paused pass)
        UpdateScroll(material, step);
    }
    if (R<u32>(material + offsetof(ScrollingMaterial, has_light_buffer)) != 0 && !NewEngine::Materials::Unchanged(material)) {
        UpdateLightBuffer(material);
        NewEngine::Materials::Written(material);
    }
    material_updated.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

u64 PS4_SYSV_ABI PrepareSkin(u64 scene, u64, u64, u64, u64, u64, u64, u64) {
    CallA(At::VisitAll, R<u64>(Global(At::SkinCountRegistry)), reinterpret_cast<u64>(&CopySkinCount), u64{0});
    CallA(At::VisitAll, R<u64>(Global(At::PaletteRegistry)), reinterpret_cast<u64>(&RefreshPalette), u64{0});
    bool set_up = false; // one skin setup a frame: the first object (list + 0x238, then + 0x220) without skin state
    const auto setup_first = [&set_up](u64 object) {
        if (!set_up && R<u32>(object + offsetof(SkinnedObject, skin_ready)) == 0) {
            CallA(At::SkinSetup, object);
            set_up = true;
            skin_setups.fetch_add(1, std::memory_order_relaxed);
        }
    };
    for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.skin_setup_objects.count)); i < n; ++i) {
        setup_first(R<u64>(R<u64>(scene + offsetof(Scene, lists.skin_setup_objects.data)) + 8ull * i));
    }
    for (u32 i = 0, n = R<u32>(scene + offsetof(Scene, lists.skin_job_objects.count)); i < n; ++i) {
        const u64 object = R<u64>(R<u64>(scene + offsetof(Scene, lists.skin_job_objects.data)) + 8ull * i);
        setup_first(object);
        const u32 flags = R<u32>(object + offsetof(SkinnedObject, flags));
        const u64 model = R<u64>(object + offsetof(SkinnedObject, model));
        if ((flags & 0x40000) != 0 || ((flags & 0x101) == 0 && model != 0 && R<u32>(model + offsetof(SkinnedModel, morph_count)) != 0)) {
            CallA(At::MarkSkin, object, u64{0});
            skin_jobs.fetch_add(1, std::memory_order_relaxed);
        }
    }
    skin_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI PrepareMaterial(u64 scene, u64, u64, u64, u64, u64, u64, u64) {
    // A2 (PrepareMaterial), with the PS4 heap mover deleted (owner 2026-11-29): the guest heap is the game's own copy, the textures
    // live in Vulkan memory, and the heaviest save keeps ~780 MB free in one block, so nothing is moved, no texture detail is dropped and no PS4 label
    // packet is built or waited on. Kept: the two heap snapshots, the state word steps, the released-resource sweep, the three material passes.
    const u64 device = R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(Binding::RenderDevice, graphics_device));
    u64 snapshot[2] = {};
    CallA(At::HeapStats, R<u64>(device + offsetof(GraphicsDevice, garlic_heap)), reinterpret_cast<u64>(snapshot));
    W<u64>(device + offsetof(GraphicsDevice, garlic_free[0]), snapshot[0]); // (A18 step 5: the garlic heap's answer already counts its removed block, NativeMemory::FreeSpace)
    W<u64>(device + offsetof(GraphicsDevice, garlic_free[1]), snapshot[1]);
    const u64 device2 = R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(Binding::RenderDevice, graphics_device));
    CallA(At::HeapStats, R<u64>(device2 + offsetof(GraphicsDevice, onion_heap)), reinterpret_cast<u64>(snapshot));
    W<u64>(device2 + offsetof(GraphicsDevice, onion_free[0]), snapshot[0]);
    W<u64>(device2 + offsetof(GraphicsDevice, onion_free[1]), snapshot[1]);
    W<u32>(Global(At::MoverBusy), 0);
    const u64 app = R<u64>(Global(At::App));
    const u64 app_state = R<u64>(app + offsetof(GameApp, resource_manager));
    std::atomic_ref<u32> state(*reinterpret_cast<u32*>(app_state + offsetof(ResourceManager, state_bits)));
    const u64 device3 = R<u64>(R<u64>(Global(At::RenderDevice)) + offsetof(Binding::RenderDevice, graphics_device));
    if (R<u8>(device3 + offsetof(GraphicsDevice, mover_off)) == 0) {
        if ((state.load() & 2) != 0) {
            state.fetch_or(4); // the pressure pass found nothing to drop (it is deleted)
            CallA(At::ReleaseSweepEnd);
        } else if (R<u32>(R<u64>(app_state + offsetof(ResourceManager, loader)) + offsetof(ResourceLoader, busy_threads)) != 0) {
            // released resources: the list ReleasedList (and its count) refreshed (ReleasedRefresh), entries only it holds (+ 8 = 1) and live (+ 0x16 bit
            // 1) removed (ReleasedRemove), its lock freed
            CallA(At::ReleasedRefresh, Global(At::ReleasedList));
            for (s32 i = 0; i < R<s32>(Global(At::ReleasedList) + offsetof(GameArray, count)); ++i) {
                const u64 entry = R<u64>(R<u64>(Global(At::ReleasedList)) + 8ull * i);
                if (R<u32>(entry + offsetof(CountedObject, references)) == 1 && (R<u8>(entry + offsetof(CountedObject, state_bits)) & 2) != 0) {
                    CallA(At::ReleasedRemove, Global(At::ReleasedList), u64{static_cast<u32>(i)});
                    --i;
                }
            }
            u32 held = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(At::ReleasedList) + offsetof(GameArray, lock))).compare_exchange_strong(held, 0);
            CallA(At::ReleaseSweepEnd);
        }
    }
    state.fetch_and(~1u);
    W<u32>(Global(At::MoverBusy), 0);
    if (static std::atomic<u64> frames{0}; frames.fetch_add(1, std::memory_order_relaxed) % 64 == 0) {
        NativeDevice::SampleGuestHeap();
    }
    // the material passes with the frame step: animated (AnimatedMaterials, EngineMaterialAnimate) and full (Materials, EngineMaterialUpdate) while the game runs, the paused
    // pass (Materials) when its time scale (app + 0x194) is not positive
    u32 step = R<u32>(app + offsetof(GameApp, scaled_step));
    if (NewEngine::Has(NewEngine::Part::Materials) && !MaterialVerifyOn()) {
        const float* const by = reinterpret_cast<const float*>(&step);
        const bool runs = R<float>(app + offsetof(GameApp, real_step)) > 0.0f;
        NewEngine::Materials::Begin();
        if (runs) {
            NewEngine::Materials::Each(R<u64>(Global(At::AnimatedMaterials)), &AnimateScroll, by);
        }
        NewEngine::Materials::Each(R<u64>(Global(At::Materials)), &MaterialShort, runs ? by : nullptr);
    } else if (R<float>(app + offsetof(GameApp, real_step)) > 0.0f) {
        CallA(At::VisitAll, R<u64>(Global(At::AnimatedMaterials)), reinterpret_cast<u64>(&MaterialAnimate), reinterpret_cast<u64>(&step));
        CallA(At::VisitAll, R<u64>(Global(At::Materials)), reinterpret_cast<u64>(&MaterialUpdate), reinterpret_cast<u64>(&step));
    } else {
        CallA(At::VisitAll, R<u64>(Global(At::Materials)), reinterpret_cast<u64>(&MaterialPaused), reinterpret_cast<u64>(&step));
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
    return {{"enabled", true},
            {"material", {{"runs", material_runs.load()}, {"animated", material_animated.load()}, {"updated", material_updated.load()},
                          {"light_buffers", material_buffers.load()}, {"light_buffers_new", material_buffers_new.load()},
                          {"verify_same", verify_same.load()}, {"verify_differ", verify_differ.load()}}},
            {"skin", {{"runs", skin_runs.load()}, {"setups", skin_setups.load()}, {"jobs", skin_jobs.load()}, {"counts", skin_counts.load()},
                      {"palettes", skin_palettes.load()}}}};
}

} // namespace Core::NativeScenePrep
