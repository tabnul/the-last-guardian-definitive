// SPDX-License-Identifier: GPL-2.0-or-later
// N6.3i: the cascade generator, see native_zpass_gen.h.
//
// N6.4 adds the instance group batches (views 0, 1, 2): BindInstanceGroup (the binding of the group and the upload of its data) is the engine's own function, called by the generator and
// announced to the update list by its hook; the draws are DrawIndexedIndirect through the draw hook; the clear after the batch is plain stores.
// What the engine's loop does for a pass without special batch entries (DrawZPass), as native code:
//   prologue   ctx + 0x4480 = 4 (dirty bit ctx + 0x447c |= 1 when it changed), ctx + 0x68 = 0
//   per batch  ctx + 0x580, the index buffer view (ctx + 0x58, + 0x60 = 0x39), BindDrawItem (ctx + 0x288 / 0x308 and the table at ctx + 0x6c0)
//   per prim   the material render object into the context (DecalTextures, and its early copy of the resource slot), the resource set (BindMaterialResources, the engine's own function, for the
//              materials that have one), the variant's shader pair with the engine's reference counting, the raster state object, the draw through the draw hook, the counters
//   epilogue   ctx + 0x980 = 0, ctx + 0x46c8 = the default raster state object
// The variant of a primitive (the engine searches its cache with a key built from the material, the mesh and the pass flags and stores the result behind the primitive record) is a
// function of fields of the snapshot (audit N6.3b, f). The generator learns key -> variant object from the passes the engine's loop runs (the first use of every key, the verify passes) and
// declines a pass that has a key it has not learned or that two variants answered for. Nothing the loop does is guessed: a pass the generator does not model is run by the loop.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "arico/binding/game_addresses.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/volume_material.h"
#include "arico/binding/camera.h"
#include "arico/binding/batch.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/constant_buffer.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/forward_block.h"
#include "arico/binding/frame_data.h"
#include "arico/binding/frame_functions.h"
#include "arico/binding/fur.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/instancing.h"
#include "arico/binding/material.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/pass_description.h"
#include "arico/binding/render_device.h"
#include "arico/binding/render_targets.h"
#include "arico/binding/render_texture.h"
#include "arico/binding/render_view.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/shader_tables.h"
#include "arico/binding/skinning.h"
#include "arico/binding/texture.h"
#include "arico/binding/tile_targets.h"
#include "arico/binding/view_environment.h"
#include "arico/binding/wet_system.h"
#include "arico/binding/world.h"
#include "arico/device/frame_blocks.h"
#include "arico/diag/native_test_delay.h"
#include "arico/diag/switch_reader.h"
#include "platform/native_linux.h" // Linux side of the Windows calls (empty on Windows)
#include "arico/diag/picks.h"
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "base/log.h"
#include "arico/binding/game_image.h"
#include "arico/binding/object_functions.h"
#include "arico/device/draw_entries.h"
#include "arico/diag/native_log.h"
#include "arico/frame/native_zpass_gen.h"
#include "arico/frame/native_job_gen.h"
#include "arico/frame/native_render_frame.h"
#include "arico/frame/native_pass_loops.h"
#include "arico/frame/native_scene_prepare.h"
#include "arico/systems/native_physics.h"
#include "arico/systems/native_physics_delay.h"
#include "arico/systems/native_physics_trico.h"
#include "arico/frame/native_render_scene.h"
#include "arico/frame/native_frame_start.h"
#include "arico/frame/native_begin_recording.h"
#include "arico/frame/native_post_effects.h"
#include "arico/device/native_readbacks.h"
#include "arico/systems/native_animation.h"
#include "arico/systems/native_frame_rates.h"
#include "arico/systems/native_scripts.h"
#include "arico/systems/native_ai.h"
#include "arico/frame/native_frame.h"
#include "arico/frame/native_scene_prep.h"
#include "arico/device/long_lived_constants.h"
#include "arico/device/native_memory.h"
#include "arico/systems/native_loading.h"
#include "arico/systems/native_sound.h"
#include "arico/systems/native_world.h"
#include "arico/frame/native_site_gen.h"
#include "arico/diag/native_debug_server.h"
#include "arico/device/frame_features.h"
#include "arico/device/frame_stream.h"
#include "base/guest_memory.h"
#include "arico/diag/trims.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>

namespace Core::NativeZPassGen {
using namespace Core::Binding;

namespace {

constexpr u32 DecalStageBytes = VolumeConstantsBytes; // A7: the decal loop's constant block
constexpr size_t ArenaHead = 2 * sizeof(u32); // before the bytes of an arena entry: its offset and its size
constexpr u32 OrMask = 0x80000000u; // arena entry size flag: the entry is an OR of bits (dirty bytes), compared as "these bits are set"

using NativeGuest::Global;
using NativeGuest::R;
using NativeGuest::W;

struct Config {
    bool on{false};
    std::array<bool, 16> views{};
};
/// The scene passes are walked and drawn by our own loops in place of the engine's (each TLG_*_GEN=0 gives one loop back). The shadow cascades (views 1 and 2) and the
/// G-buffer passes are walked and drawn on worker threads: TLG_VKB_PAR_ZPASS=0 / TLG_VKB_PAR_GBUFFER=0 keep them on the engine's thread.
bool ParZpassSwitch() {
    static const bool on = Core::Diag::IsSet("TLG_VKB_PAR_ZPASS") ? Core::Diag::On("TLG_VKB_PAR_ZPASS", false, Core::Diag::Off::NotOne) : !Core::Diag::IsSet("TLG_TRACE_FRAME");
    return on;
}
/// The G-buffer passes on the workers: default again since 2026-11-27 (off 2026-11-23..27 for tabnul issue 130, black floors and rooms: pieces the
/// engine's loop creates at first use were left out (PR 14: such a pass stays on the engine's thread, the learn request kept per pass list), and the heap mover's
/// copies landed behind the worker pass (98552398: into the oldest open placeholder)). TLG_VKB_PAR_GBUFFER=0 turns it off.
bool ParGbufferSwitch() {
    static const bool on = Core::Diag::IsSet("TLG_VKB_PAR_GBUFFER") ? Core::Diag::On("TLG_VKB_PAR_GBUFFER", false, Core::Diag::Off::NotOne) : !Core::Diag::IsSet("TLG_TRACE_FRAME");
    return on;
}
const Config& Cfg() {
    static const Config config = [] {
        Config c;
        // on for the cascade workers (views 1 and 2); TLG_ZPASS_GEN=0 turns it off
        c.on = Core::Diag::On("TLG_ZPASS_GEN", true);
        const char* v = Core::Diag::Raw("TLG_ZPASS_GEN_VIEWS");
        std::string list = v != nullptr && *v != 0 ? v : "0,1,2,5,6,7"; // A5: all Z views ours
        std::replace(list.begin(), list.end(), '+', ','); // ('+' also separates, for env lists that split at commas)
        size_t at = 0;
        while (at < list.size()) {
            const size_t comma = list.find(',', at);
            const std::string item = list.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
            const int view = std::atoi(item.c_str());
            if (view >= 0 && view < 16) {
                c.views[view] = true;
            }
            if (comma == std::string::npos) {
                break;
            }
            at = comma + 1;
        }
        return c;
    }();
    return config;
}

/// Everything about one batch that does not change inside a pass.
struct BatchLevel {
    u64 batch{};
    u64 value_580{}, view_58{}, pass_object_288{};
    bool bvar54{false};
    u32 table_count{0};
    std::array<u64, 16> table_entry{}; // the table entry object each value comes from
    std::array<std::pair<u32, u64>, 16> table{}; // (index j, value for ctx + 0x6c0 + 8 j), ascending j; the engine's loop fills them downwards, the values do not depend on each other
    u32 first_step{0}, step_count{0};
    // instance group batches (N6.4)
    u64 special{0};         // batch + 0x48, the special entry (class VertexModifierFunctions: the vertex modifier entry)
    bool special_modifier{false}; // special + 0x40 != 0
    bool visibility{false}; // pass kind 3 with desc + 0x1d clear and batch flag 0x8: the primitive is skipped when the visibility cache says culled
    bool group{false};
    bool only_580{false};   // the loop writes ctx + 0x580 and nothing else for this batch (its group has no instances or no object)
    u64 inner{0};           // the mesh render data's inner object (first argument of BindInstanceGroup)
    u64 group_object{0};
    u64 indirect_buffer{0}; // the argument buffer object of the group (group object + 0x110)
    // what BindInstanceGroup writes into the context (the verify run applies these; the generator calls the function)
    u64 g70{0}, g78{0}, g340{0};
    u32 g170{0}, g174{0};
    bool g340_set{false};
    u32 table_dwords{0};
    std::array<u64, 64> gtable{};
    bool main_any{false}; // P1: the batch has steps the engine's thread makes
};

struct Step {
    u32 index{};    // the primitive's index in its batch (the indirect arguments are addressed with it)
    u64 record{};   // the primitive record (0x38 bytes)
    u64 material{};
    u64 key{};
    u64 variant{};  // the variant object learned for the key
    u32 flag{};     // material + 0xd4 & 1
    u8 lane{0};     // P1: 0 the engine's thread draws it, 1 the worker, 2 the worker draws it and the engine's thread sets its state (the pass's last primitive: the context's end state)
};

/// A pass's plan (Plan and its sisters), one for each thread, used again from pass to pass: the vectors keep their memory (they grew from empty at every pass), every other field
/// starts new. A pass inside a pass gets a plan of its own.
template <class P>
class KeptPlan {
    struct Slot {
        P plan;
        bool taken{};
    };
    static Slot& Mine() {
        static thread_local Slot slot;
        return slot;
    }
    std::unique_ptr<P> own;
    P* plan{};
    bool* taken{};

public:
    KeptPlan() {
        Slot& slot = Mine();
        if (slot.taken) {
            own = std::make_unique<P>();
            plan = own.get();
            return;
        }
        slot.taken = true;
        taken = &slot.taken;
        plan = &slot.plan;
        P fresh{};
        const auto keep = [](auto& kept, auto& into) {
            kept.clear();
            into.swap(kept);
        };
        if constexpr (requires { fresh.reasons; }) { keep(slot.plan.reasons, fresh.reasons); }
        if constexpr (requires { fresh.batches; }) { keep(slot.plan.batches, fresh.batches); }
        if constexpr (requires { fresh.steps; }) { keep(slot.plan.steps, fresh.steps); }
        if constexpr (requires { fresh.nodes; }) { keep(slot.plan.nodes, fresh.nodes); }
        if constexpr (requires { fresh.culled; }) { keep(slot.plan.culled, fresh.culled); }
        slot.plan = std::move(fresh);
    }
    ~KeptPlan() {
        if (taken != nullptr) {
            *taken = false;
        }
    }
    KeptPlan(const KeptPlan&) = delete;
    KeptPlan& operator=(const KeptPlan&) = delete;
    P& Get() {
        return *plan;
    }
};

struct Plan {
    bool scanned{false};
    std::vector<const char*> reasons;
    u32 view_type{0}, kind{0};
    u64 render_device{0}, ctx{0};
    u32 flag14{0}, flag1c{0};
    s32 indirect_mode{0};
    u64 visibility_owner{0}; // desc + 0x28: the object whose +0x790 is the id the cache is keyed with
    std::vector<BatchLevel> batches;
    std::vector<Step> steps;
    u32 group_batches{0}, group_batches_skipped{0};
    std::vector<u8> culled; // P1: per step, the visibility cache's answer read on the engine's thread when the pass was handed over
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* reason) {
        for (const char* r : reasons) {
            if (r == reason) {
                return;
            }
        }
        reasons.push_back(reason);
    }
};

struct TableEntry {
    u64 variant{0};
    bool ambiguous{false};
};

struct ViewStats {
    u64 passes{}, generated{}, generated_draws{}, generated_batches{}, eligible{};
    u64 loop_passes{};
    u64 not_scanned{};
    bool disabled{false};
    std::map<std::string, u64> declines;
    std::map<u32, u64> kinds; // passes by desc + 0x10
    u64 group_batches{}, group_batches_skipped{};
};

struct State {
    std::mutex mutex;
    std::map<u32, ViewStats> views;
    std::shared_mutex table_mutex; // table and cache_seen: every scan reads them side by side, only a grown cache and the learning take it alone. Always after `mutex`
    std::unordered_map<u64, TableEntry> table;
    std::vector<u64> cache_seen;
    std::mutex classes_mutex; // special_classes: a scan on a pass worker may count one
    u64 table_resets{0}, learned{0}, conflicts{0}, learn_not_in_cache{0}, learn_faults{0}, scan_faults{0};
    std::map<std::string, u64> mismatch_kinds;
    std::map<std::string, u64> special_classes;
    std::map<std::string, u64> raced_words; // verify: words where the live value differed from the shadow read but equals what the object holds when compared
    std::vector<std::string> samples;
};
State& S() {
    static State state;
    return state;
}

// ------------------------------------------------------------------------------------------------------------------------------- the target of the generator

/// B4: the instancing scene block (the holder's `+ 0x10`, 0x5b0 bytes copied from the scene) of the pass being verified, and its source: the verify run re-reads the scene when a word differs

struct Mark {
    size_t arena_end;
    u32 kind;
    u64 count, first, a3;
    u64 vertex_shader, pixel_shader;
    // A3 (BindMaterialResources natively): what the resource set before this draw left in the device (the matrices block and the constant buffer it fills), for the verify run
    bool rs_valid{false};
    u32 rs_n{0}, rs_size{0};
    std::array<u8, 112> rs_bytes{};
    // A3 (BindInstanceGroup natively): the uploader buffer the group bind filled: the node's buffer and the staged data it was filled from
    u64 gb_buffer{0}, gb_src{0};
    u32 gb_n{0};
    // A7: the decal loop's constant block (renderDev + 0x3990) at this draw, index into Target::stages
    s32 stage{-1};
    // B3: the constant blocks (live address, bytes) the skinning loop updated buffers from before this dispatch
    std::vector<std::pair<u64, std::vector<u8>>> blocks;
    // B3: dword 3 of the block at flag_block is a flag computed from the float at flag_source, which the engine's main thread changes: the verify run re-reads it
    u64 flag_source{0}, flag_block{0};
    // B5: the block of a wet force dispatch (system + 0x130): its colour lanes (bytes 0x40 .. 0x4f) come from system + 0x254 .. 0x258, which the game's thread writes
    u64 color_block{0};
    // B5: the block of a wet time step (system + 0x80): its second dword is the frame time (context global + 0x19c), which the main thread updates
    // B5: which wet block this dispatch consumed and what it is made from (the verify run builds it again when it compares): 1 step (system + 0x1c8, the frame time), 2 intersect, 3 force
    u32 wet_kind{0};
    u64 wet_system{0}, wet_object{0}, wet_water{0}, wet_block{0}, wet_context_global{0};
    // the call site (return address in the game program) the generator gives the dispatch; the verify run compares it with the loop's own (0: not set)
    u64 site{0};
};

/// Where the generator writes: the live device context, or a private copy of it that logs every write (the verify run).
struct Target {
    bool live{true};
    bool worker{false}; // P1: the worker's run (a private copy of the context; lanes 1 and 2; no engine-visible side effects but its draws)
    bool split{false};  // P1: the engine's thread's run of a handed-over pass (lanes 0 and 2's state)
    u32 refused{0};     // P1: worker draws not drawn (a binding it cannot make)
    u32 special_left{0}; // batches with a vertex modifier entry the worker left out
    bool step_failed{false}; // P1b: the worker could not make this primitive's binding (the draw is left out)
    u8* ring{nullptr};       // P1b: the worker's block of the frame ring (taken by the engine's thread at the hand-over), for the matrices and instance data
    u64 arena_size{0}, arena_used{0}; ///< of the block at `ring`
    u64 arena_need{0};                ///< what the pass took so far, over all its blocks
    u32 arena_more{0};                ///< blocks it had to fetch beside the first
    u8* rs_clone{nullptr};    // P1b: the worker's own copy of the resource set's constant buffer object (renamed per primitive, as the engine renames its own)
    u8* group_clone{nullptr}; // P1b: the same for the instance group's buffer
    u8* rs_stage{nullptr};    // P1b: the worker's copy of the block at renderDev + 0x3790 (the matrices go in, the whole block goes to the ring)
    u32 rs_fail{0}, group_fail{0}, unlearned{0};
    const std::unordered_map<u64, std::pair<u64, u64>>* moved_check{nullptr}; // P2 census: per batch, the constants' address and the vertex view's memory at the hand-over
    u32 moved_cb{0}, moved_vb{0}, moved_checked{0};
    u8* base{nullptr};
    std::vector<u8> arena; // shadow: entries [u32 offset][u32 size][bytes]
    std::vector<Mark> marks;
    u64 batch_owner{0};                          // shadow: the batch whose level words (ctx + 0x580, 0x58, 0x288, 0x308) are being written
    std::unordered_map<size_t, u64> batch_owner_map;
    u64 indexed_site{At::AfterDepthIndexedDraw}, indirect_site{At::AfterDepthIndirectDraw}, indexed_a4{1}; // the loop's call sites (return addresses in the game program) and the fifth argument of its indexed draw
    u64 table_entry{0};                          // shadow: the table entry object whose value is being written (ctx + 0x6c0 + 8 j)
    std::unordered_map<size_t, u64> table_owner; // shadow: arena position of an entry -> that table entry object
    u64 direct_object{0};                        // shadow: the engine object whose word (at direct_offset) the value being written was read from
    u32 direct_offset{0};
    std::unordered_map<size_t, std::pair<u64, u32>> direct_owner; // shadow: arena position of an entry -> (object, offset) it was read from
    u64 slot_material{0};                       // shadow: the material whose resource slot words are being written
    std::unordered_map<size_t, u64> slot_owner; // shadow: arena position of an entry -> that material
    s32 draws{0};
    s64 triangles{0};
    std::vector<std::array<u8, DecalStageBytes>> stages; // shadow (A7): the decal loop's constant block as the generator built it, one per updated primitive
    s32 stage_pending{-1};
    std::vector<std::pair<u64, std::vector<u8>>> blocks; // shadow (B3): blocks staged since the last dispatch
    bool rs_pending{false}; // shadow: the native resource set ran since the last draw
    u32 rs_n{0}, rs_size{0};
    std::array<u8, 112> rs_bytes{};
    u64 gb_buffer{0}, gb_src{0}; // shadow: the native group bind ran since the last draw
    u32 gb_n{0};

    template <class T>
    T Get(u32 offset) const {
        T value;
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }
    void Log(u32 offset, u32 size, const void* bytes) {
        const size_t at = arena.size();
        if (slot_material != 0) {
            slot_owner[at] = slot_material;
        }
        if (table_entry != 0) {
            table_owner[at] = table_entry;
        }
        if (direct_object != 0) {
            direct_owner[at] = {direct_object, direct_offset};
        }
        if (batch_owner != 0) {
            batch_owner_map[at] = batch_owner;
        }
        arena.resize(at + ArenaHead + (size & ~OrMask));
        std::memcpy(arena.data() + at, &offset, 4);
        std::memcpy(arena.data() + at + 4, &size, 4);
        std::memcpy(arena.data() + at + ArenaHead, bytes, size & ~OrMask);
    }
    void Put(u32 offset, const void* bytes, u32 size) {
        std::memcpy(base + offset, bytes, size);
        if (!live) {
            Log(offset, size, bytes);
        }
    }
    template <class T>
    void Set(u32 offset, T value) {
        Put(offset, &value, sizeof(T));
    }
    void Or8(u32 offset, u8 bits) {
        base[offset] |= bits;
        if (!live) {
            Log(offset, 1 | OrMask, &bits);
        }
    }
};

void ReaderLock(u64 address) {
    // ReaderLock: increment the low half of the dword when the high half (the writer flag) is clear
    auto* word = reinterpret_cast<std::atomic<u32>*>(address);
    for (;;) {
        u32 expected = word->load(std::memory_order_relaxed) & 0xffff;
        if (word->compare_exchange_strong(expected, expected + 1, std::memory_order_acquire)) {
            return;
        }
        std::this_thread::yield();
    }
}
void ReaderUnlock(u64 address) {
    reinterpret_cast<std::atomic<u32>*>(address)->fetch_sub(1, std::memory_order_release);
}

using GuestBind = void(PS4_SYSV_ABI*)(u64, u64, u64, u64);
using GuestRelease = void(PS4_SYSV_ABI*)(u64);
using GuestGroupBind = void(PS4_SYSV_ABI*)(u64, u64, u64);

/// The engine's reference counted shader slot (ctx + 0x4698 vertex, ctx + 0x4690 pixel): release the old object, store the new one, count it, set the dirty bit.
void SetShader(Target& t, u32 offset, u64 object, u8 dirty_bit) {
    const u64 current = t.Get<u64>(offset);
    if (current == object) {
        return;
    }
    if (t.live && !t.worker) { // (the worker's private context holds no references)
        if (current != 0) {
            auto* count = reinterpret_cast<std::atomic<s64>*>(current + offsetof(GraphicsObject, references));
            if (count->fetch_sub(1) == 1) {
                reinterpret_cast<GuestRelease>(NativeGuest::Vcall(current, offsetof(ObjectFunctions, destroy)))(current);
            }
        }
        t.Set<u64>(offset, object);
        if (object != 0) {
            reinterpret_cast<std::atomic<s64>*>(object + offsetof(GraphicsObject, references))->fetch_add(1);
        }
    } else {
        t.Set<u64>(offset, object);
    }
    t.Or8(offsetof(GraphicsContext, changed_shaders), dirty_bit);
}

/// DecalTextures with the early copy of the resource slot the loop makes before the resource set: the material's render object into the context.
/// Under the material's reader lock, as the engine's loop: UpdateLightBuffer clears the render object and builds a new one under the writer side.
void CopyEarlyBlock(Target& t, u64 material) {
    if (t.live) {
        ReaderLock(material + offsetof(Material, reader_lock));
    }
    const u64 object = R<u64>(material + offsetof(Material, render_object));
    const u64 index_word = R<u64>(object + offsetof(RenderObject, slot_index));
    const u64 index = (index_word & 0xffffffffull) * sizeof(ConstantSlot);
    const u64 slot = R<u64>(object + offsetof(RenderObject, slots) + index);
    t.Put(offsetof(GraphicsContext, pixel_shader_views[0]), reinterpret_cast<const void*>(object + offsetof(RenderObject, pixel_views)), 8);
    if ((index_word >> 32) == 0) {
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[2]), slot);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[2]), slot);
    } else {
        const u64 second = R<u64>(object + offsetof(RenderObject, second_slots) + index);
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[2]), slot);
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[3]), second);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[2]), slot);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[3]), second);
    }
    if (t.live) {
        ReaderUnlock(material + offsetof(Material, reader_lock));
    }
}

void BindMaterialImpl(Target& t, u64 material);
void BindMaterial(Target& t, u64 material) {
    if (!t.live) {
        BindMaterialImpl(t, material);
        return;
    }
    BindMaterialImpl(t, material);
}
void BindMaterialImpl(Target& t, u64 material) {
    if (t.live) {
        ReaderLock(material + offsetof(Material, reader_lock));
    }
    const u64 object = R<u64>(material + offsetof(Material, render_object));
    t.Put(offsetof(GraphicsContext, pixel_shader_views[0]), reinterpret_cast<const void*>(object + offsetof(RenderObject, pixel_views)), sizeof(RenderObject::pixel_views));
    if (R<u32>(object + offsetof(RenderObject, has_second_slots)) != 0) {
        t.Put(offsetof(GraphicsContext, pixel_shader_views[10]), reinterpret_cast<const void*>(object + offsetof(RenderObject, second_pixel_views)), sizeof(RenderObject::second_pixel_views));
    }
    if (const u64 views = R<u64>(object + offsetof(RenderObject, vertex_views)); views != 0) {
        t.Put(offsetof(GraphicsContext, vertex_shader_views[66]), reinterpret_cast<const void*>(views), R<u32>(object + offsetof(RenderObject, vertex_view_count)) * 8);
    }
    if (const u64 views = R<u64>(object + offsetof(RenderObject, more_pixel_views)); views != 0) {
        t.Put(offsetof(GraphicsContext, pixel_shader_views[55]), reinterpret_cast<const void*>(views), R<u32>(object + offsetof(RenderObject, more_pixel_view_count)) * 8);
    }
    const u64 index_word = R<u64>(object + offsetof(RenderObject, slot_index));
    const u64 index = (index_word & 0xffffffffull) * sizeof(ConstantSlot);
    const u64 slot = R<u64>(object + offsetof(RenderObject, slots) + index);
    if ((index_word >> 32) == 0) {
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[2]), slot);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[2]), slot);
    } else {
        const u64 second = R<u64>(object + offsetof(RenderObject, second_slots) + index);
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[2]), slot);
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[3]), second);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[2]), slot);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[3]), second);
    }
    if (t.live) {
        ReaderUnlock(material + offsetof(Material, reader_lock));
    }
}

/// The key the engine's variant search is a function of, as far as the snapshot says (audit N6.3b and f), plus what the audit did not need to look at (bVar54).
u64 Mix(u64 h, u64 value) {
    return (h ^ value) * 0x100000001b3ull + 0x9E3779B97F4A7C15ull;
}

struct MatInfo {
    bool ok{false};
    const char* reason{nullptr};
    u32 flag{0};
    u64 hash{0};
};

MatInfo ReadMaterial(u64 material, u64 default_kind) {
    MatInfo info;
    if (R<u64>(material + offsetof(Material, kind)) == default_kind) {
        info.reason = "material of the engine's default kind (the loop keeps the previous shaders)";
        return info;
    }
    const u64 object = R<u64>(material + offsetof(Material, render_object));
    if (object == 0) {
        info.reason = "material without a render object";
        return info;
    }
    const u32 count_a = R<u32>(object + offsetof(RenderObject, vertex_view_count)), count_b = R<u32>(object + offsetof(RenderObject, more_pixel_view_count));
    if ((R<u64>(object + offsetof(RenderObject, vertex_views)) != 0 && (count_a == 0 || count_a > 62)) || (R<u64>(object + offsetof(RenderObject, more_pixel_views)) != 0 && (count_b == 0 || count_b > 72))) {
        info.reason = "material with a shader resource count the engine asserts on";
        return info;
    }
    if ((R<u64>(object + offsetof(RenderObject, slot_index)) & 0xffffffffull) >= 64) {
        info.reason = "material with a constant buffer slot index out of range";
        return info;
    }
    (void)R<u64>(object + offsetof(RenderObject, slots) + (R<u64>(object + offsetof(RenderObject, slot_index)) & 0xffffffffull) * sizeof(ConstantSlot));
    info.flag = R<u32>(material + offsetof(Material, material_flags[0])) & 1;
    u64 h = 0xcbf29ce484222325ull;
    for (const u32 offset : {u32{offsetof(Material, key_words[0])}, u32{offsetof(Material, key_words[1])}, u32{offsetof(Material, key_word_0d0)}, u32{offsetof(Material, material_flags)},
                             u32{offsetof(Material, blend_kind)}, u32{offsetof(Material, material_kind)}, u32{offsetof(Material, key_word_164)}, u32{offsetof(Material, shader_handle)}}) {
        h = Mix(h, R<u32>(material + offset));
    }
    // the variant search also reads two fields of the cached object behind the material (+0x48)
    if (const u64 cached = R<u64>(material + offsetof(Material, variant_key_object)); cached != 0) {
        h = Mix(h, R<u32>(cached + offsetof(VariantKeyObject, first_key)));
        h = Mix(h, R<u32>(cached + offsetof(VariantKeyObject, second_key)));
    } else {
        h = Mix(h, 0xdeadbeefull);
    }
    info.hash = h;
    info.ok = true;
    return info;
}

void FillBatchLevel(BatchLevel& level, u64 batch, u64 default_object) {
    const u64 mesh = R<u64>(batch + offsetof(BatchHead, mesh_buffer));
    const u64 render_data = R<u64>(mesh + offsetof(MeshBuffer, holder));
    const u64 inner = R<u64>(render_data + offsetof(MeshBufferHolder, buffers));
    level.batch = batch;
    level.inner = inner;
    level.value_580 = R<u64>(R<u64>(R<u64>(inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view));
    level.pass_object_288 = R<u64>(R<u64>(batch + offsetof(BatchHead, scene_slot)) + offsetof(SceneSlot, buffer));
    level.view_58 = 0;
    if (const u64 holder = R<u64>(inner + offsetof(GpuBuffers, index_object)); holder != 0) {
        level.view_58 = R<u64>(R<u64>(holder + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, buffer));
    }
    const u32 array_count = R<u32>(inner + offsetof(GpuBuffers, extra_object_count));
    const u64 array = R<u64>(inner + offsetof(GpuBuffers, streams));
    level.bvar54 = false;
    if (array_count != 0) {
        const u64 first = R<u64>(array);
        if (first != default_object && first != 0) {
            level.bvar54 = R<u64>(first + offsetof(GpuBufferObject, buffer)) != 0;
        }
    }
    const u32 entries = std::min<u32>(R<u32>(mesh + offsetof(MeshBuffer, entry_count)), 16);
    level.table_count = 0;
    for (u32 j = 0; j < entries; ++j) {
        if (j >= array_count) {
            continue;
        }
        const u64 entry = R<u64>(array + u64{j} * 8);
        if (entry == default_object || entry == 0) {
            continue;
        }
        const u64 holder = R<u64>(entry + offsetof(GpuBufferObject, buffer));
        if (holder == 0) {
            continue;
        }
        level.table_entry[level.table_count] = entry;
        level.table[level.table_count++] = {j, R<u64>(holder + offsetof(GpuBuffer, input_view))};
    }
}

u64 StepKey(u64 material_hash, const Plan& plan, u16 batch_flags, bool bvar54, u16 mesh_word, u64 group_bits) {
    u64 h = material_hash;
    h = Mix(h, plan.view_type);
    h = Mix(h, plan.flag14);
    h = Mix(h, plan.flag1c);
    h = Mix(h, batch_flags & 0x10);
    h = Mix(h, bvar54 ? 1 : 0);
    h = Mix(h, mesh_word);
    h = Mix(h, group_bits);
    return h;
}

/// The visibility cache of pass kind 3 (the loop, after the raster state of a primitive of a batch with flag 0x8): the primitive's data object holds 8 hash chains at +0x68 keyed with the id
/// at owner + 0x790 (the node's first qword is the id in both halves). Returns 0 when there is no node, else the node.
u64 VisibilityNode(u64 owner, u64 record) {
    const u32 id = R<u32>(owner + offsetof(VisibilityOwner, visibility_id));
    const u64 data = R<u64>(record + offsetof(InstanceRecord, part_data));
    for (u64 node = R<u64>(data + offsetof(PartDrawData, visibility_nodes) + u64(id & 7) * 8); node != 0; node = R<u64>(node + offsetof(VisibilityEntry, next))) {
        const u64 key = R<u64>(node);
        if (static_cast<u32>(key) == id && static_cast<u32>(key >> 32) == id) {
            return node;
        }
    }
    return 0;
}

/// True when the loop would not create a cache entry for the primitive: a node exists, or the list of the current slot is full (then it draws without one).
bool VisibilityKnown(const Plan& plan, u64 rd, u64 record) {
    if (VisibilityNode(plan.visibility_owner, record) != 0) {
        return true;
    }
    const u32 list = R<u32>(rd + offsetof(RenderDevice, query_frame));
    return R<u32>(rd + offsetof(RenderDevice, pending_queries[0].count) + u64{list} * sizeof(GameArray)) > 0x7f;
}

// ------------------------------------------------------------------------------------------------------------------------------- scan (read only, guarded)

struct ScanArgs {
    Plan* plan;
    u64 render_device, desc;
    const std::unordered_map<u64, TableEntry>* table;
    bool worker{false}; // P1b: the worker's scan (the live context is the engine thread's: its shader references are not ours to release)
};

void ScanImpl(ScanArgs& args) {
    Plan& plan = *args.plan;
    const u64 rd = args.render_device, desc = args.desc;
    plan.render_device = rd;
    const u64 list = R<u64>(desc);
    const u64 view_word = R<u64>(desc + offsetof(PassDescription, view_type));
    plan.view_type = static_cast<u32>(view_word);
    plan.kind = R<u32>(desc + offsetof(PassDescription, pass_kind));
    const u32 mask = R<u32>(desc + offsetof(PassDescription, item_mask));
    plan.flag14 = R<u8>(desc + offsetof(PassDescription, plain_materials));
    plan.flag1c = R<u8>(desc + offsetof(PassDescription, early_wanted));
    const u8 flag_hi = static_cast<u8>(view_word >> 32);
    const u8 flag_cvar = static_cast<u8>(view_word >> 40);
    plan.ctx = R<u64>(rd + offsetof(RenderDevice, context));
    plan.indirect_mode = R<s32>(rd + (plan.view_type == 0 ? offsetof(RenderDevice, indirect_draws_wanted[0]) : offsetof(RenderDevice, indirect_draws_wanted[1])));
    if (list == 0 || plan.ctx == 0) {
        plan.Decline("no list or no device context");
        return;
    }
    const u8 flag_1d = R<u8>(desc + offsetof(PassDescription, late_wanted));
    if (plan.kind == 1 || plan.kind == 2 || plan.kind == 5) {
        plan.Decline("pass kind with queries or a target switch (kinds 1, 2, 5)");
    }
    if (R<u64>(rd + offsetof(RenderDevice, checkerboard_targets[0])) != 0) {
        plan.Decline("the engine's per draw register packet is on (renderDev + 0x8930)");
    }
    for (const u32 offset : {u32{offsetof(GraphicsContext, vertex_shader)}, u32{offsetof(GraphicsContext, pixel_shader)}}) {
        if (args.worker) {
            break;
        }
        if (const u64 shader = R<u64>(plan.ctx + offset); shader != 0 && R<s64>(shader + offsetof(GraphicsObject, references)) <= 1) {
            plan.Decline("the context holds a shader with a single reference (releasing it destroys it)");
        }
    }
    const u64 default_kind = R<u64>(Global(At::DefaultMaterialKind));
    const u64 context_global = R<u64>(Global(At::App));
    const u64 default_object = R<u64>(R<u64>(context_global + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object));
    const u64 batch_array = R<u64>(list);
    const u32 batch_count = R<u32>(list + offsetof(GameArray, count));
    if (batch_array == 0 || batch_count > 100000) {
        plan.Decline("batch list unreadable");
        return;
    }
    // (one for each thread, its nodes used again: a pass asked the heap for one per material)
    static thread_local std::unordered_map<u64, MatInfo> materials;
    static thread_local std::vector<std::unordered_map<u64, MatInfo>::node_type> spare_materials;
    while (!materials.empty()) {
        spare_materials.push_back(materials.extract(materials.begin()));
    }
    for (u32 b = 0; b < batch_count; ++b) {
        const u64 batch = R<u64>(batch_array + u64{b} * 8);
        if (batch == 0) {
            plan.Decline("null batch");
            continue;
        }
        const u16 batch_flags = R<u16>(batch + offsetof(BatchHead, batch_flags));
        if (flag_hi != 0 && (batch_flags & 2) != 0) {
            continue; // the loop skips the batch before it touches anything
        }
        const u64 mesh = R<u64>(batch + offsetof(BatchHead, mesh_buffer));
        if (mesh == 0) {
            continue;
        }
        const u64 group = R<u64>(batch + offsetof(BatchHead, shared_node));
        const u64 render_data = R<u64>(mesh + offsetof(MeshBuffer, holder));
        if (render_data == 0 || R<u64>(render_data + offsetof(MeshBufferHolder, buffers)) == 0) {
            plan.Decline("mesh render data not created yet (the loop creates it at first use)");
            continue;
        }
        BatchLevel level;
        FillBatchLevel(level, batch, default_object);
        level.first_step = static_cast<u32>(plan.steps.size());
        if (group == 0 && flag_cvar != 0) {
            // pass flag byte 5: the loop draws only instance group batches; it has written ctx + 0x580 and leaves
            level.only_580 = true;
            plan.batches.push_back(level);
            continue;
        }
        u64 special_bits = 0;
        if (const u64 special = R<u64>(batch + offsetof(BatchHead, instance_source)); special != 0) {
            // the only class in use (live data): its virtuals are +0x48 (the token the variant key uses: the material's, or the VERTEX_MODIFIER token when special + 0x40 is set; a
            // reference counted handle, net zero over the loop's sequence), +0x50 (special + 0x40 != 0) and +0x58 (the resource table fill inside BindMaterialResources, the engine's own)
            const u64 vtable = R<u64>(special);
            if (Binding::GameAddressOf(vtable) != At::VertexModifierFunctions) {
                {
                    std::scoped_lock classes{S().classes_mutex};
                    S().special_classes[fmt::format("vtable {:#x}", Binding::GameAddressOf(vtable))]++;
                }
                plan.Decline("batch with a special entry of an unknown class");
                continue;
            }
            level.special = special;
            level.special_modifier = R<u64>(special + offsetof(VertexModifier, variants)) != 0;
            special_bits = (1ull << 48) | (u64(level.special_modifier) << 49);
        }
        if (plan.kind == 3 && flag_1d == 0 && (batch_flags & 8) != 0) {
            level.visibility = true;
            plan.visibility_owner = R<u64>(desc + offsetof(PassDescription, visibility_owner));
            if (plan.visibility_owner == 0) {
                plan.Decline("pass kind 3 without the visibility owner");
                continue;
            }
        }
        u64 group_bits = special_bits;
        if (group != 0) {
            if (plan.indirect_mode == 0) {
                plan.Decline("instance group batch without the indirect mode (DrawIndexedInstanced is not hooked)");
                continue;
            }
            const u64 group_inner = R<u64>(group + offsetof(SharedObjectNode, shared_object));
            if (group_inner == 0) {
                if (flag_cvar != 0) {
                    level.only_580 = true;
                    plan.batches.push_back(level);
                } else {
                    plan.Decline("instance group without its inner object");
                }
                continue;
            }
            level.group = true;
            level.bvar54 = false; // the loop's flag for the batch of a group
            ++plan.group_batches;
            const u64 group_object = R<u64>(group_inner + offsetof(InstanceSystem, group));
            u32 instances = 0;
            if (group_object != 0) {
                instances = R<u32>(R<u64>(group_object + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count));
            }
            if (group_object == 0 || instances == 0) {
                level.only_580 = true; // the loop leaves such a batch after writing ctx + 0x580
                ++plan.group_batches_skipped;
                level.step_count = 0;
                plan.batches.push_back(level);
                continue;
            }
            level.group_object = group_object;
            level.indirect_buffer = R<u64>(group_object + offsetof(InstanceGroup, indirect_buffer));
            const u32 views_count = R<u32>(group_object + offsetof(InstanceGroup, draw_view_count));
            if (views_count > 45) {
                plan.Decline("instance group with more shader resource views than the engine accepts");
                continue;
            }
            // what BindInstanceGroup writes (read now for the verify run, and to find stale pointers under the guard)
            const s32 ring_index = R<s32>(group_object + offsetof(InstanceGroup, ring_index));
            if (ring_index != 0 && ring_index != 1) {
                plan.Decline("instance group with a ring index outside 0 and 1");
                continue;
            }
            const u64 ring_entry = R<u64>(R<u64>(group_object + offsetof(InstanceGroup, ring_buffers)) + u64(ring_index) * 8);
            const u64 view_object = R<u64>(R<u64>(level.inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
            level.g70 = R<u64>(view_object + offsetof(GpuBuffer, buffer));
            level.g78 = R<u64>(ring_entry + offsetof(GpuBuffer, buffer));
            level.g170 = R<u32>(view_object + offsetof(GpuBuffer, stride));
            level.g174 = R<u32>(ring_entry + offsetof(GpuBuffer, stride));
            if (const u64 uploader = R<u64>(group_object + offsetof(InstanceGroup, draw_uploader)); uploader != 0) {
                level.g340 = R<u64>(R<u64>(uploader) + offsetof(InstanceBlock, constant_buffer));
                level.g340_set = true;
            }
            level.gtable[0] = R<u64>(group_object + offsetof(InstanceGroup, view_tables) + u64(plan.view_type) * 8);
            level.gtable[1] = R<u64>(group_object + offsetof(InstanceGroup, ring_tables) + u64(ring_index) * 8);
            level.gtable[2] = R<u64>(group_object + offsetof(InstanceGroup, ring_tables) + u64(1 - ring_index) * 8);
            const u64 views_array = R<u64>(group_object + offsetof(InstanceGroup, draw_views));
            for (u32 i = 0; i < views_count; ++i) {
                const u64 holder = R<u64>(views_array + u64{i} * 8);
                level.gtable[3 + i] = holder != 0 ? R<u64>(holder + offsetof(GpuBuffer, input_view)) : 0;
            }
            if (NativePhysicsTrico::DbgViewCheckOn()) {
                NativePhysicsTrico::DbgNoteGroup(group_inner, group_object);
            }
            level.table_dwords = 3 + views_count;
            group_bits = (1ull << 40) | (u64(plan.indirect_mode != 0) << 32) | R<u32>(group_inner + offsetof(InstanceSystem, system_flags[0]));
        }
        const u16 mesh_word = R<u16>(mesh + offsetof(MeshBuffer, layout_word));
        const u16 prim_count = R<u16>(batch + offsetof(BatchHead, part_count));
        const u64 prim_array = R<u64>(batch + offsetof(BatchHead, parts));
        for (u32 p = 0; p < prim_count; ++p) {
            const u64 record = prim_array + u64{p} * sizeof(InstanceRecord);
            const u64 material = R<u64>(record + offsetof(InstanceRecord, material));
            auto found = materials.find(material);
            if (found == materials.end()) {
                const MatInfo read = ReadMaterial(material, default_kind);
                if (spare_materials.empty()) {
                    found = materials.emplace(material, read).first;
                } else {
                    auto node = std::move(spare_materials.back());
                    spare_materials.pop_back();
                    node.key() = material;
                    node.mapped() = read;
                    found = materials.insert(std::move(node)).position;
                }
            }
            const MatInfo& info = found->second;
            if (!info.ok) {
                // the flag of the material decides whether the loop looks at the primitive at all: read it for the mask test even for materials the generator cannot take
                if ((mask & (2 - (R<u32>(material + offsetof(Material, material_flags[0])) & 1))) != 0) {
                    plan.Decline(info.reason);
                }
                continue;
            }
            if ((mask & (2 - info.flag)) == 0) {
                continue;
            }
            if (R<u64>(record + offsetof(InstanceRecord, part_data)) == 0) {
                plan.Decline("primitive record without its per primitive data");
                continue;
            }
            Step step;
            step.record = record;
            step.material = material;
            step.flag = info.flag;
            step.key = StepKey(info.hash, plan, batch_flags, level.bvar54, mesh_word, group_bits);
            step.index = p;
            if (level.visibility && !VisibilityKnown(plan, rd, record)) {
                plan.Decline("visibility cache entry missing (the loop creates it, with a query around the draw)");
            }
            const auto entry = args.table->find(step.key);
            if (entry == args.table->end()) {
                plan.Decline("variant key not learned yet (the loop picks the variant at first use)");
            } else if (entry->second.ambiguous) {
                plan.Decline("variant key with two different variants");
            } else {
                step.variant = entry->second.variant;
                if (R<u64>(step.variant + offsetof(ShaderVariant, vertex_shader)) == 0 || R<u64>(step.variant + offsetof(ShaderVariant, pixel_shader)) == 0) {
                    plan.Decline("variant without a shader pair");
                }
            }
            plan.steps.push_back(step);
        }
        level.step_count = static_cast<u32>(plan.steps.size()) - level.first_step;
        plan.batches.push_back(level);
    }
    plan.scanned = true;
}

// ------------------------------------------------------------------------------------------------------------------------------- the generator

void IssueDraw(Target& t, u32 kind, u64 count, u64 first, u64 a3 = 0) {
    if (t.worker) {
        NativeDraw::IssueWorkerDraw(reinterpret_cast<u64>(t.base), kind == 0 ? 0u : 2u, count, first, a3);
        return;
    }
    if (t.live) {
        if (kind == 0) {
            NativeDraw::IssueIndexedDraw(reinterpret_cast<u64>(t.base), count, first, t.indexed_site, t.indexed_a4, a3);
        } else {
            NativeDraw::IssueIndirectDraw(reinterpret_cast<u64>(t.base), count, first, t.indirect_site);
        }
    } else {
        t.marks.push_back({t.arena.size(), kind, count, first, a3, t.Get<u64>(offsetof(GraphicsContext, vertex_shader)), t.Get<u64>(offsetof(GraphicsContext, pixel_shader))});
        if (t.rs_pending) {
            Mark& m = t.marks.back();
            m.rs_valid = true;
            m.rs_n = t.rs_n;
            m.rs_size = t.rs_size;
            m.rs_bytes = t.rs_bytes;
            t.rs_pending = false;
        }
        if (t.gb_buffer != 0) {
            Mark& m = t.marks.back();
            m.gb_buffer = t.gb_buffer;
            m.gb_src = t.gb_src;
            m.gb_n = t.gb_n;
            t.gb_buffer = 0;
        }
    }
}

u64 HandleLookup(u64 render_device, u64 object);
extern thread_local bool t_par_worker, t_par_lookup_failed;
void ResourceSetStep(Target& t, u64 rd, u64 material, u64 special, bool shadow_ok);
bool ParRealBuffers();
bool GroupBindNative(Target& t, const BatchLevel& level);
bool GroupBindWorker(Target& t, const BatchLevel& level);

void Generate(Target& t, const Plan& plan) {
    const u64 rd = plan.render_device;
    const bool pure_pass = std::none_of(plan.batches.begin(), plan.batches.end(), [](const BatchLevel& b) { return b.special != 0; });
    // prologue
    if (t.Get<u32>(offsetof(GraphicsContext, topology)) != 4) {
        t.Set<u32>(offsetof(GraphicsContext, topology), 4);
        t.Or8(offsetof(GraphicsContext, changed_bits), 1);
    }
    t.Set<u64>(offsetof(GraphicsContext, vertex_layout), 0);
    bool raster_flag = false; // bVar15: which of the two raster state objects the last primitive asked for
    for (const BatchLevel& level : plan.batches) {
        if (t.worker && level.special != 0) {
            ++t.special_left; // this list goes to the engine's thread from the next pass on (ParListHasSpecial)
            ++t.refused; // P1b: the vertex modifier entry binds through the engine's own function (it reads the global device): not on the worker (none in the cascades)
            continue;
        }
        if (t.split && !level.main_any) {
            continue; // P1: the worker makes all of it
        }
        t.batch_owner = level.batch;
        t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[0]), level.value_580);
        t.batch_owner = 0;
        if (level.only_580) {
            continue;
        }
        if (level.group && t.worker) {
            if (!GroupBindWorker(t, level)) {
                ++t.group_fail;
                t.refused += level.step_count;
                continue;
            }
        } else if (level.group) {
            if (GroupBindNative(t, level)) {
                // done natively (the context words below the engine's function would have written, and the uploader)
            } else if (t.live) {
                reinterpret_cast<GuestGroupBind>(Global(At::BindInstanceGroup))(level.inner, level.group_object, plan.view_type);
            } else {
                t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[0]), level.g70);
                t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[1]), level.g78);
                t.Set<u32>(offsetof(GraphicsContext, vertex_strides[0]), level.g170);
                t.Set<u32>(offsetof(GraphicsContext, vertex_strides[1]), level.g174);
                t.Set<u64>(offsetof(GraphicsContext, vertex_offsets[0]), 0);
                if (level.g340_set) {
                    t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[8]), level.g340);
                }
                t.Put(offsetof(GraphicsContext, vertex_shader_views[80]), level.gtable.data(), level.table_dwords * 8);
            }
        }
        t.batch_owner = level.batch;
        t.Set<u64>(offsetof(GraphicsContext, index_buffer), level.view_58);
        t.Set<u64>(offsetof(GraphicsContext, index_format), 0x39);
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[1]), level.pass_object_288);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[1]), level.pass_object_288);
        t.batch_owner = 0;
        for (u32 i = level.table_count; i-- > 0;) {
            t.table_entry = level.table_entry[i];
            t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[40]) + level.table[i].first * 8, level.table[i].second);
            t.table_entry = 0;
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            const Step& step = plan.steps[s];
            if (t.split && step.lane == 1) {
                continue; // P1: the other thread's primitive
            }
            if (t.worker && (step.variant == 0 || R<u64>(step.variant + offsetof(ShaderVariant, vertex_shader)) == 0 || R<u64>(step.variant + offsetof(ShaderVariant, pixel_shader)) == 0)) {
                ++t.unlearned; // P1b: the scan has no variant for it (first use: the engine's loop runs the next frame of this view and learns it)
                continue;
            }
            t.step_failed = false;
            t.slot_material = step.material;
            if (step.flag != 0) {
                CopyEarlyBlock(t, step.material);
                if (!level.bvar54) {
                    ResourceSetStep(t, rd, step.material, level.special, pure_pass);
                }
            }
            if (level.special != 0) {
                // the loop copies the material block first when its own conditions say so, then binds the resource set through the special entry (always), then the block again below
                const u64 cached = R<u64>(step.material + offsetof(Material, variant_key_object));
                const bool early = cached == 0 ? (R<u32>(step.material + offsetof(Material, blend_kind)) != 0 || (R<u8>(step.material + offsetof(Material, material_flags[1])) & 1) != 0)
                                               : ((R<u32>(cached + offsetof(VariantKeyObject, first_key)) != 0 && R<u32>(cached + offsetof(VariantKeyObject, second_key)) != 0) || (R<u8>(step.material + offsetof(Material, material_flags[1])) & 1) != 0);
                if (early) {
                    BindMaterial(t, step.material);
                }
                ResourceSetStep(t, rd, step.material, level.special, pure_pass);
            }
            BindMaterial(t, step.material);
            t.slot_material = 0;
            if (t.live) {
                W<u64>(R<u64>(step.record + offsetof(InstanceRecord, part_data)) + offsetof(PartDrawData, depth_variant), step.variant); // the loop stores the variant it chose behind the primitive record
            }
            SetShader(t, offsetof(GraphicsContext, vertex_shader), R<u64>(step.variant + offsetof(ShaderVariant, vertex_shader)), 1);
            SetShader(t, offsetof(GraphicsContext, pixel_shader), R<u64>(step.variant + offsetof(ShaderVariant, pixel_shader)), 2);
            const u32 raster_bits = R<u32>(step.material + offsetof(Material, material_flags[0])) & 0x2e;
            const bool raster = raster_bits != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                const u64 object = R<u64>(rd + (raster ? offsetof(RenderDevice, rasterizer_states[1]) : offsetof(RenderDevice, rasterizer_states[0])));
                if (t.Get<u64>(offsetof(GraphicsContext, rasterizer_state)) != object) {
                    t.Set<u64>(offsetof(GraphicsContext, rasterizer_state), object);
                    t.Set<u8>(offsetof(GraphicsContext, rasterizer_changed), 1);
                }
            }
            if (level.visibility) {
                if (t.split) {
                    if (plan.culled[s] != 0) {
                        continue; // P1: the answer read when the pass was handed over
                    }
                } else if (const u64 node = VisibilityNode(plan.visibility_owner, step.record); node != 0 && R<s32>(node + offsetof(VisibilityEntry, state)) == 2) {
                    continue; // culled by the cache: the loop leaves the primitive after its state is set, before the draw and the counters
                }
            }
            if (t.split && step.lane == 2) {
                continue; // P1: the state only; the worker draws it (and the counters were added when the pass was handed over)
            }
            if (t.worker && t.step_failed) {
                ++t.refused;
                continue;
            }
            const s32 triangles = R<s32>(step.record + offsetof(InstanceRecord, primitive_count));
            if (level.group) {
                IssueDraw(t, 1, level.indirect_buffer, (u64{step.index} * InstanceViewCount + plan.view_type) * sizeof(IndirectDrawRecord));
            } else {
                IssueDraw(t, 0, static_cast<u32>(triangles * 3), R<u32>(step.record + offsetof(InstanceRecord, first_index)));
            }
            if (t.worker) {
                ++t.draws; // P1b: added to the device's counters by the engine's thread at its next hand-over
                t.triangles += triangles;
            } else if (t.live) {
                W<s32>(rd + offsetof(RenderDevice, draw_count), R<s32>(rd + offsetof(RenderDevice, draw_count)) + 1);
                W<s32>(rd + offsetof(RenderDevice, triangle_count), R<s32>(rd + offsetof(RenderDevice, triangle_count)) + triangles);
            } else {
                ++t.draws;
                t.triangles += triangles;
            }
        }
        if (level.group) {
            // the end of an instanced batch clears the instance state
            const std::array<u8, 0x30> zeros{};
            t.Put(offsetof(GraphicsContext, vertex_buffers[0]), zeros.data(), 16);
            t.Set<u64>(offsetof(GraphicsContext, vertex_strides[0]), 0);
            t.Set<u64>(offsetof(GraphicsContext, vertex_offsets[0]), 0);
            t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[8]), 0);
            t.Put(offsetof(GraphicsContext, vertex_shader_views[80]), zeros.data(), sizeof(u64) * 6);
        }
    }
    // epilogue
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[0]), 0);
    const u64 object = R<u64>(rd + offsetof(RenderDevice, rasterizer_states[0]));
    if (t.Get<u64>(offsetof(GraphicsContext, rasterizer_state)) != object) {
        t.Set<u64>(offsetof(GraphicsContext, rasterizer_state), object);
        t.Set<u8>(offsetof(GraphicsContext, rasterizer_changed), 1);
    }
}

// ------------------------------------------------------------------------------------------------------------------------------- learning

struct LearnArgs {
    const Plan* plan;
    State* state;
};

void LearnImpl(LearnArgs& args) {
    State& s = *args.state;
    std::unordered_set<u64> cache(s.cache_seen.begin(), s.cache_seen.end());
    for (const Step& step : args.plan->steps) {
        const u64 data = R<u64>(step.record + offsetof(InstanceRecord, part_data));
        const u64 variant = data != 0 ? R<u64>(data + offsetof(PartDrawData, depth_variant)) : 0;
        if (variant == 0) {
            continue;
        }
        if (cache.find(variant) == cache.end()) {
            ++s.learn_not_in_cache;
            continue;
        }
        const auto [it, fresh] = s.table.try_emplace(step.key, TableEntry{variant, false});
        if (fresh) {
            ++s.learned;
        } else if (it->second.variant != variant && !it->second.ambiguous) {
            it->second.ambiguous = true;
            ++s.conflicts;
        }
    }
}

struct CacheArgs {
    State* state;
    u64 render_device;
};
/// The engine's variant cache (renderDev + 0x1c60, count + 0x1c68) only grows: a learned object stays valid as long as the entries we saw are still there.
void CheckCacheImpl(CacheArgs& args) {
    State& s = *args.state;
    const u64 array = R<u64>(args.render_device + offsetof(RenderDevice, stored_shader_variants.data));
    const u32 count = R<u32>(args.render_device + offsetof(RenderDevice, stored_shader_variants.count));
    bool same = array != 0 && count >= s.cache_seen.size() && count < 100000;
    for (size_t i = 0; same && i < s.cache_seen.size(); ++i) {
        same = R<u64>(array + i * 8) == s.cache_seen[i];
    }
    if (!same) {
        if (!s.table.empty()) {
            ++s.table_resets;
        }
        s.table.clear();
        s.cache_seen.clear();
    }
    if (array != 0 && count < 100000) {
        s.cache_seen.resize(count);
        for (u32 i = 0; i < count; ++i) {
            s.cache_seen[i] = R<u64>(array + u64{i} * 8);
        }
    }
}

/// The table held for a scan: shared, so the render thread and the pass workers scan at the same time. The cache is compared first and brought up to date alone when it moved.
std::shared_lock<std::shared_mutex> HoldTable(State& s, u64 render_device, bool* faulted = nullptr) {
    std::shared_lock lock{s.table_mutex};
    struct Same {
        const State* state;
        u64 render_device;
        bool same;
    } q{&s, render_device, false};
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<Same*>(p);
            const u64 array = R<u64>(a->render_device + offsetof(RenderDevice, stored_shader_variants.data));
            const std::vector<u64>& seen = a->state->cache_seen;
            bool same = array != 0 && R<u32>(a->render_device + offsetof(RenderDevice, stored_shader_variants.count)) == seen.size();
            for (size_t i = 0; same && i < seen.size(); ++i) {
                same = R<u64>(array + i * 8) == seen[i];
            }
            a->same = same;
        },
        &q);
    if (!q.same) {
        lock.unlock();
        {
            std::unique_lock alone{s.table_mutex};
            CacheArgs cache_args{&s, render_device};
            if (!NativeDraw::GuardedCall([](void* p) { CheckCacheImpl(*static_cast<CacheArgs*>(p)); }, &cache_args) && faulted != nullptr) {
                *faulted = true;
            }
        }
        lock.lock();
    }
    return lock;
}

// ------------------------------------------------------------------------------------------------------------------------------- the G-buffer loop (N6.6)
// DrawGBufferPrimitives(renderDev, mode, list, args, flags, query mode, p7). What the live scenes ask of it (audit /gbuffer): mode 0, query mode 0, the
// flags 0x20; batches with and without an instance group, with and without a second render data (batch + 0x28); no special entries; every primitive has its variant cached behind its
// data (+0x40) and a negative +0x24. Everything else is declined. The variant is the cached one, so there is no key table here.

// RenderDataOf is the engine's own lookup of an object's render data (creates it at first use). Calling it also sets up what two site generators need (with a native answer they
// declined every pass, 2026-10-30), so it always runs. The native answer for the case "the object already has its render data" (three reads) was removed 2026-11-06: it was off by default.
struct LeafStats {
    std::atomic<u64> prologue_native{}, block_compared{}, block_differing{};
};
LeafStats& Leaf() {
    static LeafStats stats;
    return stats;
}
/// P2: on a pass worker the lookup takes only a texture the engine has made (GetGpuTexture makes a missing one: engine state of the engine's thread); else it
/// answers 0 and notes it (the caller leaves the primitive out; the engine's thread makes the texture at its own next use)
thread_local bool t_par_worker = false, t_par_lookup_failed = false;
u64 HandleLookup(u64 render_device, u64 object) {
    if (t_par_worker) {
        if (object == 0) {
            return 0;
        }
        const u64 texture = R<u64>(object + offsetof(LookupObject, texture));
        if (R<s32>(object + offsetof(LookupObject, not_ready)) != 0 || texture == 0) {
            t_par_lookup_failed = true;
            return 0;
        }
        return texture;
    }
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Global(At::RenderDataOf))(render_device, object);
}

struct GBatch {
    BatchLevel level;     // value_580, view_58, pass_object_288, the table; group fields (inner, group_object, g70.., gtable)
    u64 batch{};
    u32 flags_value{0};   // ((batch flags & 4) << 4) | the pass flags
    bool has_second{false};
    u64 v840{0};
    bool has_mesh{false};
    bool pair{false};     // no group: the first table entry is a valid object: ctx + 0x588 / 0x590
    u64 v588{0}, v590{0};
    u64 e588{0}, e590{0}; // the table entry objects the two values come from
    u64 v68_group{0};     // group: ctx + 0x68
};

struct GStep {
    u32 index{};
    u64 record{}, material{}, variant{};
};

struct GPlan {
    bool scanned{false};
    std::vector<const char*> reasons;
    u64 render_device{0}, ctx{0};
    u32 mode{0}, flags{0}, query_mode{0};
    s32 indirect_mode{0};
    u64 v_b60{0}, v_3c28{0}, v_68{0};
    std::vector<GBatch> batches;
    std::vector<GStep> steps;
    u32 group_batches{0};
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct GScanArgs {
    GPlan* plan;
    u64 render_device, list, args;
    bool worker{false}; // P2: the live context's shaders are the engine thread's
};

void ScanGBuffer(GScanArgs& a) {
    GPlan& plan = *a.plan;
    const u64 rd = a.render_device;
    plan.render_device = rd;
    plan.ctx = R<u64>(rd + offsetof(RenderDevice, context));
    plan.indirect_mode = R<s32>(rd + offsetof(RenderDevice, indirect_draws_wanted[0]));
    if (plan.ctx == 0 || a.list == 0) {
        plan.Decline("no list or no device context");
        return;
    }
    if (plan.mode == 1) {
        plan.Decline("mode 1 (the other binding order, never seen)");
    }
    if (plan.query_mode == 1 || plan.query_mode == 2 || plan.query_mode == 5) {
        plan.Decline("query mode 1, 2, 5 (queries or a target switch)");
    }
    for (const u32 offset : {u32{offsetof(GraphicsContext, vertex_shader)}, u32{offsetof(GraphicsContext, pixel_shader)}}) {
        if (a.worker) {
            break;
        }
        if (const u64 shader = R<u64>(plan.ctx + offset); shader != 0 && R<s64>(shader + offsetof(GraphicsObject, references)) <= 1) {
            plan.Decline("the context holds a shader with a single reference (releasing it destroys it)");
        }
    }
    plan.v_3c28 = R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[3]));
    plan.v_68 = R<u64>(rd + offsetof(RenderDevice, vertex_layouts[5]) + u64(plan.mode == 1) * 8);
    {
        const u64 table = R<u64>(Global(At::RenderDevice));
        const u64 handle = R<u64>(R<u64>(a.args + offsetof(GBufferArguments, lookup_source)) + offsetof(LookupSource, handle));
        const u64 object = HandleLookup(table, handle);
        plan.v_b60 = object != 0 ? R<u64>(object + offsetof(GpuTexture, shader_view)) : 0;
    }
    const u64 context_global = R<u64>(Global(At::App));
    const u64 default_object = R<u64>(R<u64>(context_global + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object));
    const u64 batch_array = R<u64>(a.list);
    const u32 batch_count = R<u32>(a.list + offsetof(GameArray, count));
    if (batch_count != 0 && (batch_array == 0 || batch_count > 100000)) {
        plan.Decline("batch list unreadable");
        return;
    }
    for (u32 b = 0; b < batch_count; ++b) {
        const u64 batch = R<u64>(batch_array + u64{b} * 8);
        if (batch == 0) {
            plan.Decline("null batch");
            continue;
        }
        GBatch gb;
        gb.batch = batch;
        const u16 batch_flags = R<u16>(batch + offsetof(BatchHead, batch_flags));
        gb.flags_value = (u32{static_cast<u32>(batch_flags & 4)} << 4) | plan.flags;
        if (R<u64>(batch + offsetof(BatchHead, instance_source)) != 0) {
            plan.Decline("batch with a special entry");
            continue;
        }
        if (const u64 second = R<u64>(batch + offsetof(BatchHead, skinned_source)); second != 0) {
            const u64 second_data = R<u64>(second + offsetof(MeshBuffer, holder));
            if (second_data == 0 || R<u64>(second_data + offsetof(MeshBufferHolder, buffers)) == 0) {
                plan.Decline("second render data not created yet");
                continue;
            }
            gb.has_second = true;
            gb.v840 = R<u64>(R<u64>(R<u64>(R<u64>(second_data + offsetof(MeshBufferHolder, buffers)) + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view));
        }
        const u64 mesh = R<u64>(batch + offsetof(BatchHead, mesh_buffer));
        gb.has_mesh = mesh != 0;
        gb.level.first_step = static_cast<u32>(plan.steps.size());
        if (!gb.has_mesh) {
            plan.batches.push_back(gb);
            continue;
        }
        const u64 render_data = R<u64>(mesh + offsetof(MeshBuffer, holder));
        if (render_data == 0 || R<u64>(render_data + offsetof(MeshBufferHolder, buffers)) == 0) {
            plan.Decline("mesh render data not created yet (the loop creates it at first use)");
            continue;
        }
        FillBatchLevel(gb.level, batch, default_object);
        gb.level.first_step = static_cast<u32>(plan.steps.size());
        const u64 inner = gb.level.inner;
        const u64 group = R<u64>(batch + offsetof(BatchHead, shared_node));
        if (group == 0) {
            const u32 count = R<u32>(inner + offsetof(GpuBuffers, extra_object_count));
            if (count != 0) {
                const u64 array = R<u64>(inner + offsetof(GpuBuffers, streams));
                const u64 first = R<u64>(array);
                if (first != default_object && first != 0 && R<u64>(first + offsetof(GpuBufferObject, buffer)) != 0) {
                    gb.pair = true;
                    gb.v588 = R<u64>(R<u64>(first + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view));
                    gb.e588 = first;
                    u64 second_entry = R<u64>(Binding::ItemAt<u64>(array, 1));
                    if (second_entry == default_object) {
                        second_entry = 0;
                    }
                    if (second_entry == 0) {
                        plan.Decline("table with a valid first entry and no second one (the loop reads through a null pointer)");
                        continue;
                    }
                    gb.v590 = R<u64>(R<u64>(second_entry + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view));
                    gb.e590 = second_entry;
                }
            }
        } else {
            const u64 group_inner = R<u64>(group + offsetof(SharedObjectNode, shared_object));
            if (group_inner == 0) {
                plan.Decline("instance group without its inner object");
                continue;
            }
            if (plan.indirect_mode == 0) {
                plan.Decline("instance group batch without the indirect mode (DrawIndexedInstanced is not hooked)");
                continue;
            }
            const u64 group_object = R<u64>(group_inner + offsetof(InstanceSystem, group));
            u32 instances = 0;
            if (group_object != 0) {
                instances = R<u32>(R<u64>(group_object + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count));
            }
            gb.level.group = true;
            ++plan.group_batches;
            if (group_object == 0 || instances == 0) {
                gb.level.only_580 = true; // the loop leaves the batch after ctx + 0x580
                plan.batches.push_back(gb);
                continue;
            }
            gb.level.group_object = group_object;
            gb.level.indirect_buffer = R<u64>(group_object + offsetof(InstanceGroup, indirect_buffer));
            const u32 views_count = R<u32>(group_object + offsetof(InstanceGroup, draw_view_count));
            const s32 ring_index = R<s32>(group_object + offsetof(InstanceGroup, ring_index));
            if (views_count > 45 || (ring_index != 0 && ring_index != 1)) {
                plan.Decline("instance group with an unusual view count or ring index");
                continue;
            }
            const u64 ring_entry = R<u64>(R<u64>(group_object + offsetof(InstanceGroup, ring_buffers)) + u64(ring_index) * 8);
            const u64 view_object = R<u64>(R<u64>(inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
            gb.level.g70 = R<u64>(view_object + offsetof(GpuBuffer, buffer));
            gb.level.g78 = R<u64>(ring_entry + offsetof(GpuBuffer, buffer));
            gb.level.g170 = R<u32>(view_object + offsetof(GpuBuffer, stride));
            gb.level.g174 = R<u32>(ring_entry + offsetof(GpuBuffer, stride));
            if (const u64 uploader = R<u64>(group_object + offsetof(InstanceGroup, draw_uploader)); uploader != 0) {
                gb.level.g340 = R<u64>(R<u64>(uploader) + offsetof(InstanceBlock, constant_buffer));
                gb.level.g340_set = true;
            }
            gb.level.gtable[0] = R<u64>(group_object + offsetof(InstanceGroup, view_tables[0])); // view type 0
            gb.level.gtable[1] = R<u64>(group_object + offsetof(InstanceGroup, ring_tables) + u64(ring_index) * 8);
            gb.level.gtable[2] = R<u64>(group_object + offsetof(InstanceGroup, ring_tables) + u64(1 - ring_index) * 8);
            const u64 views_array = R<u64>(group_object + offsetof(InstanceGroup, draw_views));
            for (u32 i = 0; i < views_count; ++i) {
                const u64 holder = R<u64>(views_array + u64{i} * 8);
                gb.level.gtable[3 + i] = holder != 0 ? R<u64>(holder + offsetof(GpuBuffer, input_view)) : 0;
            }
            if (NativePhysicsTrico::DbgViewCheckOn()) {
                NativePhysicsTrico::DbgNoteGroup(R<u64>(group + offsetof(SharedObjectNode, shared_object)), group_object);
            }
            gb.level.table_dwords = 3 + views_count;
            gb.v68_group = plan.indirect_mode == 0 ? R<u64>(rd + offsetof(RenderDevice, vertex_layouts[8])) : R<u64>(rd + offsetof(RenderDevice, vertex_layouts[5]));
        }
        const u16 prim_count = R<u16>(batch + offsetof(BatchHead, part_count));
        const u64 prim_array = R<u64>(batch + offsetof(BatchHead, parts));
        for (u32 p = 0; p < prim_count; ++p) {
            const u64 record = prim_array + u64{p} * sizeof(InstanceRecord);
            GStep step;
            step.index = p;
            step.record = record;
            step.material = R<u64>(record + offsetof(InstanceRecord, material));
            const u64 data = R<u64>(record + offsetof(InstanceRecord, part_data));
            if (data == 0 || R<s32>(record + offsetof(InstanceRecord, stored_variant)) >= 0) {
                plan.Decline(data == 0 ? "primitive record without its per primitive data" : "primitive with a non-negative +0x24 (another draw path)");
                continue;
            }
            step.variant = R<u64>(data + offsetof(PartDrawData, colour_variant));
            if (step.variant == 0 || R<u32>(record + offsetof(InstanceRecord, not_ready)) != 0) {
                plan.Decline("primitive without a cached variant (the loop creates it)");
                continue;
            }
            if (R<u64>(step.variant + offsetof(ShaderVariant, vertex_shader)) == 0 || R<u64>(step.variant + offsetof(ShaderVariant, pixel_shader)) == 0) {
                plan.Decline("variant without a shader pair");
                continue;
            }
            const u64 object = R<u64>(step.material + offsetof(Material, render_object));
            if (object == 0) {
                plan.Decline("material without a render object");
                continue;
            }
            const u32 count_a = R<u32>(object + offsetof(RenderObject, vertex_view_count)), count_b = R<u32>(object + offsetof(RenderObject, more_pixel_view_count));
            if ((R<u64>(object + offsetof(RenderObject, vertex_views)) != 0 && (count_a == 0 || count_a > 62)) || (R<u64>(object + offsetof(RenderObject, more_pixel_views)) != 0 && (count_b == 0 || count_b > 72)) || (R<u64>(object + offsetof(RenderObject, slot_index)) & 0xffffffffull) >= 64) {
                plan.Decline("material with a resource count or slot index the engine asserts on");
                continue;
            }
            plan.steps.push_back(step);
        }
        gb.level.step_count = static_cast<u32>(plan.steps.size()) - gb.level.first_step;
        plan.batches.push_back(gb);
    }
    plan.scanned = true;
}

void GenerateGBuffer(Target& t, const GPlan& plan, u32 pass_flags) {
    const u64 rd = plan.render_device;
    if (t.Get<u32>(offsetof(GraphicsContext, topology)) != 4) {
        t.Set<u32>(offsetof(GraphicsContext, topology), 4);
        t.Or8(offsetof(GraphicsContext, changed_bits), 1);
    }
    t.Set<u64>(offsetof(GraphicsContext, vertex_layout), plan.v_68);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[60]), plan.v_b60);
    bool raster_flag = false;
    u32 local_158 = 0, local_150 = pass_flags;
    for (const GBatch& gb : plan.batches) {
        const BatchLevel& level = gb.level;
        if (pass_flags != 0) {
            local_150 = local_158;
            if (local_158 != gb.flags_value) {
                t.Set<u64>(offsetof(GraphicsContext, depth_stencil_state), plan.v_3c28);
                t.Set<u32>(offsetof(GraphicsContext, stencil_reference), gb.flags_value);
                t.Set<u8>(offsetof(GraphicsContext, depth_stencil_changed), 1);
                local_158 = gb.flags_value;
                local_150 = gb.flags_value;
            }
        }
        if (gb.has_second) {
            t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[88]), gb.v840);
        }
        if (!gb.has_mesh) {
            continue;
        }
        t.batch_owner = level.batch;
        t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[0]), level.value_580);
        t.batch_owner = 0;
        if (!level.group) {
            t.Set<u64>(offsetof(GraphicsContext, vertex_layout), 0);
            t.batch_owner = level.batch;
            t.Set<u64>(offsetof(GraphicsContext, index_buffer), level.view_58);
            t.batch_owner = 0;
            t.Set<u64>(offsetof(GraphicsContext, index_format), 0x39);
            if (gb.pair) {
                t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[0]), level.value_580);
                t.table_entry = gb.e588;
                t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[1]), gb.v588);
                t.table_entry = gb.e590;
                t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[2]), gb.v590);
                t.table_entry = 0;
            }
        } else {
            if (level.only_580) {
                continue;
            }
            if (t.worker && !ParRealBuffers()) {
                if (!GroupBindWorker(t, level)) {
                    ++t.group_fail;
                    t.refused += level.step_count;
                    continue;
                }
            } else if (GroupBindNative(t, level)) {
                // done natively
            } else if (t.live) {
                reinterpret_cast<GuestGroupBind>(Global(At::BindInstanceGroup))(level.inner, level.group_object, 0);
            } else {
                t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[0]), level.g70);
                t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[1]), level.g78);
                t.Set<u32>(offsetof(GraphicsContext, vertex_strides[0]), level.g170);
                t.Set<u32>(offsetof(GraphicsContext, vertex_strides[1]), level.g174);
                t.Set<u64>(offsetof(GraphicsContext, vertex_offsets[0]), 0);
                if (level.g340_set) {
                    t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[8]), level.g340);
                }
                t.Put(offsetof(GraphicsContext, vertex_shader_views[80]), level.gtable.data(), level.table_dwords * 8);
            }
            t.Set<u64>(offsetof(GraphicsContext, vertex_layout), gb.v68_group);
            t.batch_owner = level.batch;
            t.Set<u64>(offsetof(GraphicsContext, index_buffer), level.view_58);
            t.batch_owner = 0;
            t.Set<u64>(offsetof(GraphicsContext, index_format), 0x39);
        }
        if (t.moved_check != nullptr) { // P2 census: did the engine's thread move this batch's data after the hand-over?
            if (const auto it = t.moved_check->find(level.batch); it != t.moved_check->end()) {
                ++t.moved_checked;
                const u64 obj = level.pass_object_288;
                const u64 cb = obj != 0 ? (u64{R<u32>(obj + offsetof(ConstantBuffer, address_low))} | u64{R<u32>(obj + offsetof(ConstantBuffer, address_high)) & 0xffu} << 32) : 0;
                const u64 view = level.value_580;
                const u64 vb = view != 0 && R<u64>(view + offsetof(GraphicsView, texture)) != 0 ? R<u64>(R<u64>(view + offsetof(GraphicsView, texture)) + offsetof(GraphicsTexture, memory)) : 0;
                t.moved_cb += cb != it->second.first;
                t.moved_vb += vb != it->second.second;
            }
        }
        // BindDrawItem
        t.batch_owner = level.batch;
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[1]), level.pass_object_288);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[1]), level.pass_object_288);
        t.batch_owner = 0;
        for (u32 i = level.table_count; i-- > 0;) {
            t.table_entry = level.table_entry[i];
            t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[40]) + level.table[i].first * 8, level.table[i].second);
            t.table_entry = 0;
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            const GStep& step = plan.steps[s];
            t.step_failed = false;
            ResourceSetStep(t, rd, step.material, 0, true);
            const bool raster = (R<u32>(step.material + offsetof(Material, material_flags[0])) & 0x26) != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                const u64 object = R<u64>(rd + (raster ? offsetof(RenderDevice, rasterizer_states[1]) : offsetof(RenderDevice, rasterizer_states[0])));
                if (t.Get<u64>(offsetof(GraphicsContext, rasterizer_state)) != object) {
                    t.Set<u64>(offsetof(GraphicsContext, rasterizer_state), object);
                    t.Set<u8>(offsetof(GraphicsContext, rasterizer_changed), 1);
                }
            }
            SetShader(t, offsetof(GraphicsContext, vertex_shader), R<u64>(step.variant + offsetof(ShaderVariant, vertex_shader)), 1);
            SetShader(t, offsetof(GraphicsContext, pixel_shader), R<u64>(step.variant + offsetof(ShaderVariant, pixel_shader)), 2);
            t.slot_material = step.material;
            BindMaterial(t, step.material);
            t.slot_material = 0;
            const s32 triangles = R<s32>(step.record + offsetof(InstanceRecord, primitive_count));
            if (t.worker && t.step_failed) {
                ++t.refused;
                continue;
            }
            if (level.group) {
                IssueDraw(t, 1, level.indirect_buffer, u64{step.index} * (InstanceViewCount * sizeof(IndirectDrawRecord)));
            } else {
                IssueDraw(t, 0, static_cast<u32>(triangles * 3), R<u32>(step.record + offsetof(InstanceRecord, first_index)));
            }
            if (t.worker) {
                ++t.draws;
                t.triangles += triangles;
            } else if (t.live) {
                W<s32>(rd + offsetof(RenderDevice, draw_count), R<s32>(rd + offsetof(RenderDevice, draw_count)) + 1);
                W<s32>(rd + offsetof(RenderDevice, triangle_count), R<s32>(rd + offsetof(RenderDevice, triangle_count)) + triangles);
            } else {
                ++t.draws;
                t.triangles += triangles;
            }
        }
        if (level.group) {
            const std::array<u8, 0x30> zeros{};
            t.Put(offsetof(GraphicsContext, vertex_buffers[0]), zeros.data(), 16);
            t.Set<u64>(offsetof(GraphicsContext, vertex_strides[0]), 0);
            t.Set<u64>(offsetof(GraphicsContext, vertex_offsets[0]), 0);
            t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[8]), 0);
            t.Put(offsetof(GraphicsContext, vertex_shader_views[80]), zeros.data(), sizeof(u64) * 6);
        }
    }
    // epilogue: memset(ctx + 0x580, 0, 0x400), memset(ctx + 0x980, 0, 0x400)
    {
        const std::array<u8, 0x400> zeros{};
        t.Put(offsetof(GraphicsContext, vertex_shader_views[0]), zeros.data(), sizeof(GraphicsContext::vertex_shader_views));
        t.Put(offsetof(GraphicsContext, pixel_shader_views[0]), zeros.data(), sizeof(GraphicsContext::pixel_shader_views));
    }
    const u64 object = R<u64>(rd + offsetof(RenderDevice, rasterizer_states[0]));
    if (t.Get<u64>(offsetof(GraphicsContext, rasterizer_state)) != object) {
        t.Set<u64>(offsetof(GraphicsContext, rasterizer_state), object);
        t.Set<u8>(offsetof(GraphicsContext, rasterizer_changed), 1);
    }
    t.Set<u64>(offsetof(GraphicsContext, depth_stencil_state), plan.v_3c28);
    t.Set<u32>(offsetof(GraphicsContext, stencil_reference), local_150);
    t.Set<u8>(offsetof(GraphicsContext, depth_stencil_changed), 1);
}

struct GConfig {
    bool on{false};
};
const GConfig& GCfg() {
    static const GConfig config = [] {
        GConfig c;
        // on for the G-buffer workers; TLG_GBUFFER_GEN=0 turns it off
        c.on = Core::Diag::IsSet("TLG_GBUFFER_GEN") ? Core::Diag::On("TLG_GBUFFER_GEN", true) : ParGbufferSwitch();
        return c;
    }();
    return config;
}

struct GStats {
    ViewStats v;
    std::map<u32, u64> arguments; // mode * 1000 + query mode -> passes
    u64 eligible{0};
};
GStats& GS() {
    static GStats stats;
    return stats;
}

// ------------------------------------------------------------------------------------------------------------------------------- the forward loop (N6.7)
// ForwardList(renderDev, a1, a2, list, mode). Batches with an instance group are skipped by the loop; the others are drawn plain. The variant of every
// primitive is found or created by the engine's own FindShaderVariant (called here, in both the live run and the verify run's shadow, so there is no key table). Live census: mode 0, no
// special entries, material + 0x158 == 0, the first table entry never a valid object.

std::atomic<u64> last_forward_ctx{0}; // study: the device context seen by the forward generator (the report lists its vtable)
// FindShaderVariant: the engine's variant search (cache lists under its lock, creation). A native answer from `material + 0x1d0` was removed 2026-11-06 (off by default).
u64 FindVariant(u64 cache, u64 material, u32 flags, u32 flags2, u32 mesh_word, u32* token) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, void*, u64)>(Global(At::FindShaderVariant))(cache, material, flags, flags2, mesh_word, token, 0);
}

void HandleRefInc(u64 handle) {
    reinterpret_cast<std::atomic<s32>*>(Global(At::NameReferences) + handle * sizeof(NameEntry))->fetch_add(1);
}
void HandleRefDec(u64 handle) {
    if (reinterpret_cast<std::atomic<s32>*>(Global(At::NameReferences) + handle * sizeof(NameEntry))->fetch_sub(1) == 1) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Global(At::NameFree))(handle);
    }
}

// A3: BindMaterialResources(renderDev + 0x2910, ctx, material, special), the per primitive resource set. `TLG_GEN_NATIVE_LEAF=4`
// makes it natively for a primitive without a special entry, with the constant buffer of the matrices updated the way the context's UpdateSubresource (vtable + 0xd0,
// of the context) does it for the dynamic buffer kind; any other shape runs the engine's function. In the verify run's shadow the effects on the device (the matrices block, the
// buffer's descriptor and ring block) cannot be applied: the shadow computes the expected bytes, the first draw after the call compares them with what the engine's loop left
// (`NoteLoopDraw`), and a pass with a special entry is not modelled in the shadow at all (as before).
u64 RenderDataOf(u64 render_device, u64 object);
struct RsStatsT {
    std::atomic<u64> native{}, engine_special{}, engine_shape{}, compared{}, differing{};
};
RsStatsT& RsStats() {
    static RsStatsT stats;
    return stats;
}
bool NativeResourceSetOn() {
    static const bool on = Core::Diag::Int("TLG_GEN_NATIVE_LEAF", 0) >= 4;
    return on;
}
/// debug (TLG_VKB_PAR_REAL_BUFFERS=1, only with TLG_VKB_PAR_INLINE=1): the worker's matrices / instance data go into the engine's real buffer objects, as the serial path
bool ParRealBuffers() {
    static const bool on = Core::Diag::On("TLG_VKB_PAR_REAL_BUFFERS", false, Core::Diag::Off::NotOne);
    return on;
}
/// P1b: the worker's pieces of its ring block (256 byte aligned). The block's size comes from the view's last picture, so a picture that suddenly needs more fetches another block
/// here; null only when the frame memory has none: the caller leaves the draw out
constexpr u32 ParStageBytes = 4096;
constexpr u64 ParArenaMin = 64 << 10, ParArenaMax = 2 << 20;
constexpr u32 ParCloneBytes = 0x200;
u8* WorkerAlloc(Target& t, u64 size) {
    size = (size + 255) & ~u64{255};
    t.arena_need += size;
    if (t.ring == nullptr || t.arena_used + size > t.arena_size) {
        const u64 bytes = std::max({size, t.arena_size, ParArenaMin});
        const NativeDraw::FrameBlocks blocks = NativeDraw::OpenFrameBlocks();
        u8* const more = blocks.memory != 0 ? reinterpret_cast<u8*>(NativeDraw::LockedFrameAlloc(blocks.allocate, blocks.memory, bytes, 0x100)) : nullptr;
        if (more == nullptr) {
            return nullptr;
        }
        t.ring = more;
        t.arena_size = bytes;
        t.arena_used = 0;
        ++t.arena_more;
    }
    u8* const piece = t.ring + t.arena_used;
    t.arena_used += size;
    return piece;
}
/// What the context's UpdateSubresource of a dynamic buffer writes into the buffer object (the descriptor's address and size, the stamp, a new version)
void WriteRename(u64 object, u64 address, u32 size, u32 stamp) {
    const u64 holder = R<u64>(Global(At::GraphicsLibraryDevice));
    W<u32>(object + offsetof(ConstantBuffer, updated_frame), stamp);
    W<u32>(object + offsetof(ConstantBuffer, address_low), static_cast<u32>(address));
    W<u32>(object + offsetof(ConstantBuffer, address_high), static_cast<u32>(address >> 32) & 0xfffu | 0x100000u);
    W<u32>(object + offsetof(ConstantBuffer, format_word), 0x20077facu);
    W<u32>(object + offsetof(ConstantBuffer, entry_count), (size + 0xfu) >> 4);
    W<s64>(object + offsetof(ConstantBuffer, version), reinterpret_cast<std::atomic<s64>*>(holder + offsetof(GraphicsDevice, constant_buffer_version))->fetch_add(1));
}
void ResourceSetStep(Target& t, u64 rd, u64 material, u64 special, bool shadow_ok) {
    const u64 rd2910 = rd + offsetof(RenderDevice, frame_constants);
    const auto engine = [&] { reinterpret_cast<GuestBind>(Global(At::BindMaterialResources))(rd2910, reinterpret_cast<u64>(t.base), material, special); };
    const bool native = (NativeResourceSetOn() || t.worker) && special == 0;
    if (!native) {
        if (special != 0 && NativeResourceSetOn()) {
            RsStats().engine_special.fetch_add(1, std::memory_order_relaxed);
        }
        if (t.worker) {
            t.step_failed = true;
            ++t.rs_fail;
            return;
        }
        if (t.live) {
            engine();
        }
        return;
    }
    if (!t.live && !shadow_ok) {
        return;
    }
    if (!(R<s32>(material + offsetof(Material, shader_handle)) != 0 || R<u64>(material + offsetof(Material, variant_key_object)) != 0)) {
        RsStats().native.fetch_add(1, std::memory_order_relaxed); // the engine's function does nothing for this material
        return;
    }
    const u64 buffer = R<u64>(rd2910 + offsetof(ResourceBindings, buffer));
    if (buffer == 0 || R<s32>(buffer + offsetof(ConstantBuffer, usage)) != 1 || (R<u8>(buffer + offsetof(ConstantBuffer, access_flags)) & 4) == 0 || R<u32>(buffer + offsetof(ConstantBuffer, byte_count)) < 112) {
        RsStats().engine_shape.fetch_add(1, std::memory_order_relaxed);
        if (t.worker) {
            t.step_failed = true;
            ++t.rs_fail;
            return;
        }
        if (t.live) {
            engine();
        }
        return;
    }
    const u64 table = R<u64>(Global(At::RenderDevice));
    const u64 list = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager));
    std::array<u64, 8> slot;
    slot.fill(RenderDataOf(table, R<u64>(list + offsetof(ResourceManager, fallback_texture))));
    // the matrices: up to seven 16 byte entries from the material into the block at renderDev + 0x3790 (the shadow keeps its own copy)
    const u32 n = std::min<u32>(7, R<u32>(material + offsetof(Material, matrix_row_count)));
    std::array<u8, 112> matrices{};
    if (n != 0) {
        std::memcpy(matrices.data(), reinterpret_cast<const void*>(R<u64>(material + offsetof(Material, matrix_rows))), n * sizeof(Float4));
    }
    // the textures: the material's list is read under its spin lock
    auto* lock = reinterpret_cast<std::atomic<s32>*>(material + offsetof(Material, stage_texture_lock));
    for (;;) {
        s32 expected = 0;
        if (lock->compare_exchange_strong(expected, 1)) {
            break;
        }
        std::this_thread::yield();
    }
    const u32 count = std::min<u32>(8, R<u32>(material + offsetof(Material, stage_texture_count)));
    const u64 entries = R<u64>(material + offsetof(Material, stage_textures));
    for (u32 i = 0; i < count; ++i) {
        u64 data = RenderDataOf(table, R<u64>(entries + u64{i} * 8));
        if (data == 0) {
            data = RenderDataOf(table, R<u64>(list + offsetof(ResourceManager, empty_texture)));
        }
        slot[i] = data;
    }
    {
        s32 expected = 1;
        lock->compare_exchange_strong(expected, 0);
    }
    if (t.worker && t_par_lookup_failed) {
        t_par_lookup_failed = false;
        t.step_failed = true;
        ++t.rs_fail;
        return;
    }
    const u32 mask = R<u32>(material + offsetof(Material, texture_stages));
    if ((mask & 1) != 0) {
        for (u32 i = 0; i < 8; ++i) {
            t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[24]) + i * 8, slot[i]);
        }
    }
    if ((mask & 2) != 0) {
        for (u32 i = 0; i < 8; ++i) {
            t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[56]) + i * 8, slot[i]);
        }
    }
    const u32 size = R<u32>(buffer + offsetof(ConstantBuffer, byte_count));
    static const bool real_rs = Core::Diag::On("TLG_VKB_PAR_REAL_RS", false, Core::Diag::Off::NotOne); // debug, inline only
    if (t.worker && !ParRealBuffers() && !real_rs) {
        // P1b: the same into the worker's own copies: its staging block, a piece of its ring block, its copy of the buffer object (the engine's thread keeps renaming the real one)
        u8* block = size <= ParStageBytes && t.rs_clone != nullptr ? WorkerAlloc(t, size) : nullptr;
        if (block == nullptr) {
            t.step_failed = true;
            ++t.rs_fail;
            return;
        }
        if (n != 0) {
            std::memcpy(t.rs_stage, matrices.data(), n * sizeof(Float4));
        }
        std::memcpy(block, t.rs_stage, size);
        const u64 clone = reinterpret_cast<u64>(t.rs_clone);
        WriteRename(clone, reinterpret_cast<u64>(block), size, t.Get<u32>(offsetof(GraphicsContext, frame_stamp)));
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[12]), clone);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[12]), clone);
        RsStats().native.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (t.live) {
        // UpdateSubresource on the dynamic buffer: the whole block at renderDev + 0x3790 goes to a block of the frame ring, the buffer's descriptor points at it
        if (n != 0) {
            std::memcpy(reinterpret_cast<void*>(rd2910 + offsetof(ResourceBindings, rows[0])), matrices.data(), n * sizeof(Float4));
        }
        W<u32>(buffer + offsetof(ConstantBuffer, updated_frame), t.Get<u32>(offsetof(GraphicsContext, frame_stamp)));
        const u64 holder = R<u64>(Global(At::GraphicsLibraryDevice));
        void* block = reinterpret_cast<void*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(holder + offsetof(GraphicsDevice, frame_memory)), size, 0x10));
        std::memcpy(block, reinterpret_cast<const void*>(rd2910 + offsetof(ResourceBindings, rows[0])), size);
        const u64 address = reinterpret_cast<u64>(block);
        W<u32>(buffer + offsetof(ConstantBuffer, address_low), static_cast<u32>(address));
        W<u32>(buffer + offsetof(ConstantBuffer, address_high), static_cast<u32>(address >> 32) & 0xfffu | 0x100000u);
        W<u32>(buffer + offsetof(ConstantBuffer, format_word), 0x20077facu);
        W<u32>(buffer + offsetof(ConstantBuffer, entry_count), (size + 0xfu) >> 4);
        const s64 version = reinterpret_cast<std::atomic<s64>*>(holder + offsetof(GraphicsDevice, constant_buffer_version))->fetch_add(1);
        W<s64>(buffer + offsetof(ConstantBuffer, version), version);
    } else {
        t.rs_pending = true;
        t.rs_n = n;
        t.rs_size = size;
        t.rs_bytes = matrices;
    }
    t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[12]), buffer);
    t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[12]), buffer);
    RsStats().native.fetch_add(1, std::memory_order_relaxed);
}

// A3: BindInstanceGroup(inner, group, view type), the instance group bind. The context words and the table are the values the scan already read (the shadow writes the same); what is
// left is the uploader: the staged instance data goes into the uploader's ring block, the node's buffer is updated like the context's UpdateSubresource does it for a dynamic
// buffer, and the double buffer index toggles. `TLG_GEN_NATIVE_LEAF=5`. A buffer of another shape runs the engine's function (returns false).
int LeafLevel() {
    static const int level = Core::Diag::Int("TLG_GEN_NATIVE_LEAF", 0);
    return level;
}
struct GbStatsT {
    std::atomic<u64> native{}, engine_shape{}, compared{}, differing{};
};
GbStatsT& GbStats() {
    static GbStatsT stats;
    return stats;
}
bool GroupBindNative(Target& t, const BatchLevel& level) {
    if (LeafLevel() < 5) {
        return false;
    }
    const u64 uploader = R<u64>(level.group_object + offsetof(InstanceGroup, draw_uploader));
    u64 node = 0, buffer = 0, value = 0, staged = 0;
    s32 staged_bytes = 0;
    if (uploader != 0) {
        node = R<u64>(uploader);
        buffer = R<u64>(node + offsetof(InstanceBlock, constant_buffer));
        const s32 index = R<s32>(uploader + offsetof(InstanceUploader, staged_index));
        value = R<u64>(uploader + offsetof(InstanceUploader, staged_destinations) + static_cast<u64>(index & 1) * 8);
        staged = R<u64>(uploader + offsetof(InstanceUploader, staged_source));
        staged_bytes = R<s32>(uploader + offsetof(InstanceUploader, staged_byte_count));
        if ((index != 0 && index != 1) || buffer == 0 || R<s32>(buffer + offsetof(ConstantBuffer, usage)) != 1 || (R<u8>(buffer + offsetof(ConstantBuffer, access_flags)) & 4) == 0 || R<u32>(buffer + offsetof(ConstantBuffer, byte_count)) == 0 || staged_bytes < 0 ||
            level.g340 != buffer) {
            GbStats().engine_shape.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[0]), level.g70);
    t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[1]), level.g78);
    t.Set<u32>(offsetof(GraphicsContext, vertex_strides[0]), level.g170);
    t.Set<u32>(offsetof(GraphicsContext, vertex_strides[1]), level.g174);
    t.Set<u64>(offsetof(GraphicsContext, vertex_offsets[0]), 0);
    if (uploader != 0) {
        if (t.live) {
            std::memcpy(reinterpret_cast<void*>(value), reinterpret_cast<const void*>(staged), static_cast<size_t>(staged_bytes));
            W<u64>(node, value);
            const u32 size = R<u32>(buffer + offsetof(ConstantBuffer, byte_count));
            W<u32>(buffer + offsetof(ConstantBuffer, updated_frame), t.Get<u32>(offsetof(GraphicsContext, frame_stamp)));
            const u64 holder = R<u64>(Global(At::GraphicsLibraryDevice));
            void* block = reinterpret_cast<void*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(holder + offsetof(GraphicsDevice, frame_memory)), size, 0x10));
            Core::NativeDraw::NoteLongLived(buffer, reinterpret_cast<u64>(block), size);
            std::memcpy(block, reinterpret_cast<const void*>(value), size);
            const u64 address = reinterpret_cast<u64>(block);
            W<u32>(buffer + offsetof(ConstantBuffer, address_low), static_cast<u32>(address));
            W<u32>(buffer + offsetof(ConstantBuffer, address_high), static_cast<u32>(address >> 32) & 0xfffu | 0x100000u);
            W<u32>(buffer + offsetof(ConstantBuffer, format_word), 0x20077facu);
            W<u32>(buffer + offsetof(ConstantBuffer, entry_count), (size + 0xfu) >> 4);
            W<s64>(buffer + offsetof(ConstantBuffer, version), reinterpret_cast<std::atomic<s64>*>(holder + offsetof(GraphicsDevice, constant_buffer_version))->fetch_add(1));
            W<u8>(uploader + offsetof(InstanceUploader, staged_index), R<u8>(uploader + offsetof(InstanceUploader, staged_index)) ^ 1);
        } else {
            t.gb_buffer = buffer;
            t.gb_src = staged;
            t.gb_n = std::min<u32>(static_cast<u32>(staged_bytes), R<u32>(buffer + offsetof(ConstantBuffer, byte_count)));
        }
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[8]), level.g340);
    }
    t.Put(offsetof(GraphicsContext, vertex_shader_views[80]), level.gtable.data(), level.table_dwords * 8);
    GbStats().native.fetch_add(1, std::memory_order_relaxed);
    return true;
}

/// P1b: BindInstanceGroup on the worker: the context words and the table as GroupBindNative writes them; the staged instance data goes straight into a piece of the worker's ring
/// block and the worker's copy of the node's buffer object points at it. The uploader's double buffer and node are the engine thread's (left as they are: they only stage CPU data).
bool GroupBindWorker(Target& t, const BatchLevel& level) {
    const u64 uploader = R<u64>(level.group_object + offsetof(InstanceGroup, draw_uploader));
    u64 buffer = 0, staged = 0, value = 0;
    s32 staged_bytes = 0;
    if (uploader != 0) {
        const u64 node = R<u64>(uploader);
        buffer = R<u64>(node + offsetof(InstanceBlock, constant_buffer));
        const s32 index = R<s32>(uploader + offsetof(InstanceUploader, staged_index));
        value = R<u64>(uploader + offsetof(InstanceUploader, staged_destinations) + static_cast<u64>(index & 1) * 8);
        staged = R<u64>(uploader + offsetof(InstanceUploader, staged_source));
        staged_bytes = R<s32>(uploader + offsetof(InstanceUploader, staged_byte_count));
        if ((index != 0 && index != 1) || buffer == 0 || R<s32>(buffer + offsetof(ConstantBuffer, usage)) != 1 || (R<u8>(buffer + offsetof(ConstantBuffer, access_flags)) & 4) == 0 || R<u32>(buffer + offsetof(ConstantBuffer, byte_count)) == 0 || staged_bytes < 0 ||
            level.g340 != buffer || t.group_clone == nullptr) {
            return false;
        }
    }
    t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[0]), level.g70);
    t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[1]), level.g78);
    t.Set<u32>(offsetof(GraphicsContext, vertex_strides[0]), level.g170);
    t.Set<u32>(offsetof(GraphicsContext, vertex_strides[1]), level.g174);
    t.Set<u64>(offsetof(GraphicsContext, vertex_offsets[0]), 0);
    if (uploader != 0) {
        const u32 size = R<u32>(buffer + offsetof(ConstantBuffer, byte_count));
        u8* block = WorkerAlloc(t, size);
        if (block == nullptr) {
            return false;
        }
        const u32 from_staged = std::min<u32>(static_cast<u32>(staged_bytes), size);
        std::memcpy(block, reinterpret_cast<const void*>(staged), from_staged);
        if (from_staged < size && value != 0) {
            std::memcpy(block + from_staged, reinterpret_cast<const void*>(value + from_staged), size - from_staged); // (the rest of the engine's half, as its copy takes it)
        }
        std::memcpy(t.group_clone, reinterpret_cast<const void*>(buffer), ParCloneBytes);
        const u64 clone = reinterpret_cast<u64>(t.group_clone);
        WriteRename(clone, reinterpret_cast<u64>(block), size, t.Get<u32>(offsetof(GraphicsContext, frame_stamp)));
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[8]), clone);
    }
    t.Put(offsetof(GraphicsContext, vertex_shader_views[80]), level.gtable.data(), level.table_dwords * 8);
    return true;
}

// A3: the special entry's virtual +0x48 (forward pass): the handle token and its reference count. The case with the static VERTEX_MODIFIER handle already created
// is answered natively (`TLG_GEN_NATIVE_LEAF=5`); the first use (the function-static guard still clear) is the engine's.
bool SpecialTokenNative(u32* out, u64 special, u64 material);

// A3: ForwardPassStart and BindEnvironmentTextures (the forward prologue). `TLG_GEN_NATIVE_LEAF=2`
// (the lookup too): the prologue is made natively, in the live run and in the verify run's shadow. The shadow cannot take a block from the frame ring: it builds the block in
// `Verify::forward_block` and the first draw of the engine's loop compares it with the block the engine's prologue put in the ring (`NoteLoopDraw`).
bool NativePrologueOn() {
    static const bool on = Core::Diag::Int("TLG_GEN_NATIVE_LEAF", 0) >= 2;
    return on;
}
u64 RenderDataOf(u64 render_device, u64 object) {
    const u64 data = object != 0 ? HandleLookup(render_device, object) : 0;
    return data != 0 ? R<u64>(data + offsetof(GpuTexture, shader_view)) : 0;
}
/// BindEnvironmentTextures(renderDev, ctx, 0, desc): ten render targets -> ctx + 0xac0 .. 0xb08.
void TargetSlotsNative(Target& t, u64 rd, u64 desc) {
    const u64 list = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)); // App holds the pointer
    const u32 count = R<u32>(list + offsetof(ResourceManager, shared_textures.count));
    const u64 array = R<u64>(list + offsetof(ResourceManager, shared_textures.data));
    std::array<u64, 10> slot{};
    for (u32 i = 0; i < 10; ++i) {
        slot[i] = RenderDataOf(rd, i < count ? R<u64>(array + u64{i} * 8) : 0);
    }
    if (const u64 d = R<u64>(desc + offsetof(RenderView, extra_lighting)); d != 0 && R<s32>(d + offsetof(ExtraLighting, second_textures.count)) == 3 && R<s32>(d + offsetof(ExtraLighting, first_textures.count)) == 7) {
        const u64 colour = R<u64>(d + offsetof(ExtraLighting, first_textures.data)), depth = R<u64>(d + offsetof(ExtraLighting, second_textures.data));
        for (u32 i = 0; i < 7; ++i) {
            slot[i] = RenderDataOf(rd, R<u64>(colour + u64{i} * 8));
        }
        for (u32 i = 0; i < 3; ++i) {
            slot[7 + i] = RenderDataOf(rd, R<u64>(depth + u64{i} * 8));
        }
    }
    for (u32 i = 0; i < 10; ++i) {
        t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[40]) + i * 8, slot[i]);
    }
}
/// ForwardPassStart(renderDev, a1, a2, mode).
void ForwardPrologueNative(Target& t, u64 rd, u64 a1, u64 a2, u32 mode) {
    Leaf().prologue_native.fetch_add(1, std::memory_order_relaxed);
    TargetSlotsNative(t, rd, a2);
    const u64 second = mode == 2 ? 1 : 0;
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[32]), R<u64>(R<u64>(R<u64>(a1 + offsetof(TileTargets, target_sets[4])) + offsetof(TargetSet, textures[0])) + offsetof(RenderTexture, shader_view)));
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[33]), R<u64>(rd + offsetof(RenderDevice, light_buffer_view)));
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[34]), R<u64>(rd + offsetof(RenderDevice, other_light_buffer_view)));
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[35]), R<u64>(R<u64>(a1 + offsetof(TileTargets, tile_buffers)) + offsetof(TileBuffers, light_index_view)));
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[36]), R<u64>(rd + offsetof(RenderDevice, caster_lists[0].view) + second * sizeof(ShadowCasters)));
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[37]), R<u64>(rd + offsetof(RenderDevice, item_buffer_views) + second * 8));
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[38]), R<u64>(R<u64>(a1 + offsetof(TileTargets, tile_buffers)) + offsetof(TileBuffers, list_views) + second * 8));
    const u64 target_desc = R<u64>(a2 + offsetof(RenderView, environment));
    const u64 object5 = R<u64>(target_desc + offsetof(ViewEnvironment, textures[0])), object6 = R<u64>(target_desc + offsetof(ViewEnvironment, textures[1]));
    const u64 data5 = RenderDataOf(rd, object5), data6 = RenderDataOf(rd, object6);
    std::array<u8, sizeof(ForwardBlock)> local{};
    u8* block = local.data();
    if (t.live) {
        const u64 holder = R<u64>(Global(At::GraphicsLibraryDevice));
        block = reinterpret_cast<u8*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(holder + offsetof(GraphicsDevice, frame_memory)), sizeof(ForwardBlock), 4));
    }
    std::memcpy(block + offsetof(ForwardBlock, frame_constants), reinterpret_cast<const void*>(rd + offsetof(RenderDevice, frame_constants)), sizeof(ForwardBlock::frame_constants));
    std::memcpy(block + offsetof(ForwardBlock, light_mask), reinterpret_cast<const void*>(rd + offsetof(RenderDevice, light_mask_matrix)), sizeof(ForwardBlock::light_mask));
    if (data5 != 0) {
        std::memcpy(block + offsetof(ForwardBlock, texture_descriptors), reinterpret_cast<const void*>(data5 + offsetof(ShaderView, descriptor)), sizeof(ForwardBlock::texture_descriptors));
    } else {
        std::memset(block + offsetof(ForwardBlock, texture_descriptors), 0, sizeof(ForwardBlock::texture_descriptors));
    }
    if (data6 != 0) {
        std::memcpy(block + offsetof(ForwardBlock, other_texture_descriptors), reinterpret_cast<const void*>(data6 + offsetof(ShaderView, descriptor)), sizeof(ForwardBlock::other_texture_descriptors));
    } else {
        std::memset(block + offsetof(ForwardBlock, other_texture_descriptors), 0, sizeof(ForwardBlock::other_texture_descriptors));
    }
    if (t.Get<u32>(offsetof(GraphicsContext, inline_constants[1].count)) < 2) {
        t.Set<u32>(offsetof(GraphicsContext, inline_constants[1].count), 2);
    }
    if (t.Get<u32>(offsetof(GraphicsContext, inline_constants[0].count)) < 2) {
        t.Set<u32>(offsetof(GraphicsContext, inline_constants[0].count), 2);
    }
    if (t.live) {
        t.Set<u64>(offsetof(GraphicsContext, inline_constants[1].block), reinterpret_cast<u64>(block));
        t.Set<u64>(offsetof(GraphicsContext, inline_constants[0].block), reinterpret_cast<u64>(block));
    }
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[21]), data5);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[22]), data6);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[70]), 0);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[71]), R<u64>(rd + offsetof(RenderDevice, forward_view)));
}

bool SpecialTokenNative(u32* out, u64 special, u64 material) {
    if (LeafLevel() < 5) {
        return false;
    }
    if (R<u64>(special + offsetof(VertexModifier, variants)) == 0) {
        out[0] = R<u32>(material + offsetof(Material, shader_handle));
    } else if (R<u8>(Global(At::ModifierNameGuard)) != 0) {
        out[0] = R<u32>(Global(At::ModifierName));
    } else {
        return false;
    }
    HandleRefInc(out[0]);
    return true;
}

struct FBatch {
    BatchLevel level;
    u64 batch{};
    bool has_second{false};
    u64 v840{0};
    bool valid_first{false}; // the mesh's first table entry is a valid object (the other branch of the loop)
    u64 view_g70{0};
    u32 view_g170{0};
    u32 mesh_word{0}, base_vertex{0};
    u32 variant_flags{0};
    u64 special{0}; // batch + 0x48 (class VertexModifierFunctions)
};

struct FStep {
    u64 record{}, material{};
};

struct FPlan {
    bool scanned{false};
    std::vector<const char*> reasons;
    u64 render_device{0}, ctx{0}, a1{0}, a2{0};
    u32 mode{0};
    u64 v_3ca8{0}, v_3d90{0};
    std::vector<FBatch> batches;
    std::vector<FStep> steps;
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct FScanArgs {
    FPlan* plan;
    u64 list;
};

void ScanForwardPass(FScanArgs& a) {
    FPlan& plan = *a.plan;
    const u64 rd = plan.render_device;
    plan.ctx = R<u64>(rd + offsetof(RenderDevice, context));
    if (plan.ctx == 0 || a.list == 0) {
        plan.Decline("no list or no device context");
        return;
    }
    for (const u32 offset : {u32{offsetof(GraphicsContext, vertex_shader)}, u32{offsetof(GraphicsContext, pixel_shader)}}) {
        if (const u64 shader = R<u64>(plan.ctx + offset); shader != 0 && R<s64>(shader + offsetof(GraphicsObject, references)) <= 1) {
            plan.Decline("the context holds a shader with a single reference (releasing it destroys it)");
        }
    }
    plan.v_3ca8 = R<u64>(rd + offsetof(RenderDevice, blend_states[0]));
    plan.v_3d90 = R<u64>(rd + offsetof(RenderDevice, vertex_layouts[5]));
    const u32 base_flags = plan.mode == 2 ? 0x10000010u : 0x10000000u;
    const u64 context_global = R<u64>(Global(At::App));
    const u64 default_object = R<u64>(R<u64>(context_global + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object));
    const u64 batch_array = R<u64>(a.list);
    const u32 batch_count = R<u32>(a.list + offsetof(GameArray, count));
    if (batch_count != 0 && (batch_array == 0 || batch_count > 100000)) {
        plan.Decline("batch list unreadable");
        return;
    }
    for (u32 b = 0; b < batch_count; ++b) {
        const u64 batch = R<u64>(batch_array + u64{b} * 8);
        if (batch == 0) {
            plan.Decline("null batch");
            continue;
        }
        if (R<u64>(batch + offsetof(BatchHead, shared_node)) != 0) {
            continue; // the forward loop leaves batches with an instance group alone
        }
        const u64 mesh = R<u64>(batch + offsetof(BatchHead, mesh_buffer));
        if (mesh == 0) {
            continue;
        }
        FBatch fb;
        fb.batch = batch;
        fb.variant_flags = base_flags;
        if (const u64 special = R<u64>(batch + offsetof(BatchHead, instance_source)); special != 0) {
            if (Binding::GameAddressOf(R<u64>(special)) != At::VertexModifierFunctions) {
                plan.Decline("batch with a special entry of an unknown class");
                continue;
            }
            fb.special = special;
            fb.variant_flags |= 0x40;
        }
        const u64 render_data = R<u64>(mesh + offsetof(MeshBuffer, holder));
        if (render_data == 0 || R<u64>(render_data + offsetof(MeshBufferHolder, buffers)) == 0) {
            plan.Decline("mesh render data not created yet (the loop creates it at first use)");
            continue;
        }
        if (const u64 second = R<u64>(batch + offsetof(BatchHead, skinned_source)); second != 0) {
            const u64 second_data = R<u64>(second + offsetof(MeshBuffer, holder));
            if (second_data == 0 || R<u64>(second_data + offsetof(MeshBufferHolder, buffers)) == 0) {
                plan.Decline("second render data not created yet");
                continue;
            }
            fb.has_second = true;
            fb.variant_flags |= 0x80000000u;
            fb.v840 = R<u64>(R<u64>(R<u64>(R<u64>(second_data + offsetof(MeshBufferHolder, buffers)) + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view));
        }
        FillBatchLevel(fb.level, batch, default_object);
        const u64 inner = fb.level.inner;
        {
            const u32 count = R<u32>(inner + offsetof(GpuBuffers, extra_object_count));
            const u64 first = count != 0 ? R<u64>(R<u64>(inner + offsetof(GpuBuffers, streams))) : 0;
            fb.valid_first = count != 0 && first != default_object && first != 0 && R<u64>(first + offsetof(GpuBufferObject, buffer)) != 0;
            if (fb.valid_first) {
                fb.variant_flags |= 0x100;
            } else {
                const u64 view_object = R<u64>(R<u64>(inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
                fb.view_g70 = R<u64>(view_object + offsetof(GpuBuffer, buffer));
                fb.view_g170 = R<u32>(view_object + offsetof(GpuBuffer, stride));
            }
        }
        fb.mesh_word = R<u32>(mesh + offsetof(MeshBuffer, layout_word));
        fb.base_vertex = R<u32>(batch + offsetof(BatchHead, base_vertex));
        fb.level.first_step = static_cast<u32>(plan.steps.size());
        const u16 prim_count = R<u16>(batch + offsetof(BatchHead, part_count));
        const u64 prim_array = R<u64>(batch + offsetof(BatchHead, parts));
        for (u32 p = 0; p < prim_count; ++p) {
            const u64 record = prim_array + u64{p} * sizeof(InstanceRecord);
            FStep step;
            step.record = record;
            step.material = R<u64>(record + offsetof(InstanceRecord, material));
            const u32 selector = R<u32>(step.material + offsetof(Material, blend_kind));
            if (selector > 3) {
                plan.Decline("material + 0x158 above 3");
                continue;
            }
            const u64 object = R<u64>(step.material + offsetof(Material, render_object));
            if (object == 0) {
                plan.Decline("material without a render object");
                continue;
            }
            const u32 count_a = R<u32>(object + offsetof(RenderObject, vertex_view_count)), count_b = R<u32>(object + offsetof(RenderObject, more_pixel_view_count));
            if ((R<u64>(object + offsetof(RenderObject, vertex_views)) != 0 && (count_a == 0 || count_a > 62)) || (R<u64>(object + offsetof(RenderObject, more_pixel_views)) != 0 && (count_b == 0 || count_b > 72)) || (R<u64>(object + offsetof(RenderObject, slot_index)) & 0xffffffffull) >= 64) {
                plan.Decline("material with a resource count or slot index the engine asserts on");
                continue;
            }
            plan.steps.push_back(step);
        }
        fb.level.step_count = static_cast<u32>(plan.steps.size()) - fb.level.first_step;
        plan.batches.push_back(fb);
    }
    plan.scanned = true;
}

void GenerateForward(Target& t, const FPlan& plan) {
    const u64 rd = plan.render_device;
    const bool pure_pass = std::none_of(plan.batches.begin(), plan.batches.end(), [](const FBatch& b) { return b.special != 0; });
    if (t.Get<u32>(offsetof(GraphicsContext, topology)) != 4) {
        t.Set<u32>(offsetof(GraphicsContext, topology), 4);
        t.Or8(offsetof(GraphicsContext, changed_bits), 1);
    }
    if (NativePrologueOn() && R<u64>(rd + offsetof(RenderDevice, context)) == plan.ctx) {
        ForwardPrologueNative(t, rd, plan.a1, plan.a2, plan.mode);
    } else if (t.live) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(At::ForwardPassStart))(rd, plan.a1, plan.a2, plan.mode);
    }
    const auto state_words = [&](u64 entry) {
        t.Set<u64>(offsetof(GraphicsContext, blend_state), entry);
        t.Set<u64>(offsetof(GraphicsContext, blend_factors[0]), 0x3f8000003f800000ull);
        t.Set<u64>(offsetof(GraphicsContext, blend_factors[2]), 0x3f8000003f800000ull);
        t.Set<u32>(offsetof(GraphicsContext, sample_mask), 0xffffffffu);
        t.Set<u8>(offsetof(GraphicsContext, blend_changed), 1);
    };
    state_words(plan.v_3ca8);
    t.Set<u64>(offsetof(GraphicsContext, vertex_layout), 0);
    bool raster_flag = false;
    u32 last_state = 0;
    for (const FBatch& fb : plan.batches) {
        const BatchLevel& level = fb.level;
        if (fb.has_second) {
            t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[88]), fb.v840);
        }
        t.batch_owner = level.batch;
        t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[0]), level.value_580);
        if (!fb.valid_first) {
            t.Set<u64>(offsetof(GraphicsContext, vertex_buffers[0]), fb.view_g70);
            t.Set<u32>(offsetof(GraphicsContext, vertex_strides[0]), fb.view_g170);
            t.Set<u32>(offsetof(GraphicsContext, vertex_offsets[0]), 0);
            t.Set<u64>(offsetof(GraphicsContext, index_buffer), level.view_58);
            t.Set<u64>(offsetof(GraphicsContext, index_format), 0x39);
            t.batch_owner = 0;
            t.Set<u64>(offsetof(GraphicsContext, vertex_layout), plan.v_3d90);
        } else {
            t.Set<u64>(offsetof(GraphicsContext, vertex_layout), 0);
            t.Set<u64>(offsetof(GraphicsContext, index_buffer), level.view_58);
            t.batch_owner = 0;
            t.Set<u64>(offsetof(GraphicsContext, index_format), 0x39);
        }
        t.batch_owner = level.batch;
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[1]), level.pass_object_288);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[1]), level.pass_object_288);
        t.batch_owner = 0;
        for (u32 i = level.table_count; i-- > 0;) {
            t.table_entry = level.table_entry[i];
            t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[40]) + level.table[i].first * 8, level.table[i].second);
            t.table_entry = 0;
        }
        for (u32 s = level.first_step; s < level.first_step + level.step_count; ++s) {
            const FStep& step = plan.steps[s];
            const u32 selector = R<u32>(step.material + offsetof(Material, blend_kind));
            const bool cached_object = R<u64>(step.material + offsetof(Material, variant_key_object)) != 0;
            u32 state = 0;
            if (selector == 3) {
                state = cached_object ? 0xf : 4;
            } else if (selector == 2) {
                state = cached_object ? 0xe : 3;
            } else if (selector == 1) {
                state = cached_object ? 0xd : 2;
            }
            if (state != last_state) {
                state_words(R<u64>(rd + offsetof(RenderDevice, blend_states) + u64{state} * 8));
                last_state = state;
            }
            ResourceSetStep(t, rd, step.material, fb.special, pure_pass);
            // the handle sequence of the loop: the material's handle is counted, a special entry replaces it by the handle its virtual +0x48 returns (counted by the virtual), the variant search
            // gets the resulting handle
            u64 token = R<u32>(step.material + offsetof(Material, shader_handle));
            HandleRefInc(token);
            if (fb.special != 0) {
                std::array<u32, 2> out{0, 0};
                {
                    if (!SpecialTokenNative(out.data(), fb.special, step.material)) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(void*, u64, u64)>(NativeGuest::Vcall(fb.special, offsetof(SpecialMaterialFunctions, choose_shader)))(out.data(), fb.special, step.material);
                    }
                }
                u64 released = token;
                if (token != out[0]) {
                    HandleRefInc(out[0]);
                    if (token != 0) {
                        HandleRefDec(token);
                    }
                    released = out[0];
                    token = out[0];
                }
                if (released != 0) {
                    HandleRefDec(released);
                }
            }
            const bool raster = (R<u32>(step.material + offsetof(Material, material_flags[0])) & 0x26) != 0;
            if (raster != raster_flag) {
                raster_flag = raster;
                const u64 object = R<u64>(rd + (raster ? offsetof(RenderDevice, rasterizer_states[1]) : offsetof(RenderDevice, rasterizer_states[0])));
                if (t.Get<u64>(offsetof(GraphicsContext, rasterizer_state)) != object) {
                    t.Set<u64>(offsetof(GraphicsContext, rasterizer_state), object);
                    t.Set<u8>(offsetof(GraphicsContext, rasterizer_changed), 1);
                }
            }
            HandleRefInc(token);
            std::array<s32, 2> token_slot{static_cast<s32>(token), 0};
            const u64 variant = FindVariant(rd + offsetof(RenderDevice, shader_variants), step.material, fb.variant_flags, 0, fb.mesh_word, reinterpret_cast<u32*>(token_slot.data()));
            if (token != 0) {
                HandleRefDec(token);
            }
            if (variant != 0) {
                SetShader(t, offsetof(GraphicsContext, vertex_shader), R<u64>(variant + offsetof(ShaderVariant, vertex_shader)), 1);
                SetShader(t, offsetof(GraphicsContext, pixel_shader), R<u64>(variant + offsetof(ShaderVariant, pixel_shader)), 2);
                t.slot_material = step.material;
                BindMaterial(t, step.material);
                t.slot_material = 0;
                const s32 triangles = R<s32>(step.record + offsetof(InstanceRecord, primitive_count));
                IssueDraw(t, 0, static_cast<u32>(triangles * 3), R<u32>(step.record + offsetof(InstanceRecord, first_index)), (fb.variant_flags & 0x100) == 0 ? fb.base_vertex : 0);
                if (t.live) {
                    W<s32>(rd + offsetof(RenderDevice, draw_count), R<s32>(rd + offsetof(RenderDevice, draw_count)) + 1);
                    W<s32>(rd + offsetof(RenderDevice, triangle_count), R<s32>(rd + offsetof(RenderDevice, triangle_count)) + triangles);
                } else {
                    ++t.draws;
                    t.triangles += triangles;
                }
            }
            if (token != 0) {
                HandleRefDec(token);
            }
        }
    }
    {
        const std::array<u8, 0x400> zeros{};
        t.Put(offsetof(GraphicsContext, pixel_shader_views[0]), zeros.data(), sizeof(GraphicsContext::pixel_shader_views));
        t.Put(offsetof(GraphicsContext, vertex_shader_views[0]), zeros.data(), sizeof(GraphicsContext::vertex_shader_views));
    }
    const u64 object = R<u64>(rd + offsetof(RenderDevice, rasterizer_states[0]));
    if (t.Get<u64>(offsetof(GraphicsContext, rasterizer_state)) != object) {
        t.Set<u64>(offsetof(GraphicsContext, rasterizer_state), object);
        t.Set<u8>(offsetof(GraphicsContext, rasterizer_changed), 1);
    }
}

struct FConfig {
    bool on{false};
};
const FConfig& FCfg() {
    static const FConfig config = [] {
        FConfig c;
        c.on = Core::Diag::On("TLG_FORWARD_GEN", true); // TLG_FORWARD_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct FStats {
    ViewStats v;
    u64 eligible{0};
};
FStats& FS() {
    static FStats stats;
    return stats;
}

constexpr u32 DecalStageBase = VolumeConstantsStart; // the constant block RenderDevice.volume_constant_buffer is updated from

struct DStep {
    u64 record{}, decal{};
    u32 index{};
};
struct DBatch {
    u64 batch{};
    bool set_580{false};
    u64 value_580{};
    u32 first_step{0}, step_count{0};
};
struct DPlan {
    bool scanned{false};
    bool no_work{false}; // desc + 0x480 + type * 0x18 is zero: the function does nothing at all
    bool any_mesh{false};
    std::vector<const char*> reasons;
    u64 render_device{0}, ctx{0}, view{0}, a3{0}, a4{0}, desc{0};
    u32 flags{0}, width{0}, height{0};
    s32 type{0};
    std::vector<DBatch> batches;
    std::vector<DStep> steps;
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct DScanArgs {
    DPlan* plan;
};

void ScanDecalPass(DScanArgs& a) {
    DPlan& plan = *a.plan;
    const u64 rd = plan.render_device;
    const u64 desc = plan.desc;
    if (plan.type < 0 || plan.type > 64) {
        plan.Decline("view type out of range");
        return;
    }
    const u64 list_count_at = desc + offsetof(RenderView, draw_lists[DrawList::main].count) + u64{static_cast<u32>(plan.type)} * sizeof(GameArray), list_array_at = desc + offsetof(RenderView, draw_lists[DrawList::main]) + u64{static_cast<u32>(plan.type)} * sizeof(GameArray);
    const u32 count = R<u32>(list_count_at);
    if (count == 0) {
        plan.no_work = true;
        plan.scanned = true;
        return;
    }
    plan.ctx = R<u64>(rd + offsetof(RenderDevice, context));
    if (plan.ctx == 0) {
        plan.Decline("no device context");
        return;
    }
    for (const u32 offset : {u32{offsetof(GraphicsContext, vertex_shader)}, u32{offsetof(GraphicsContext, pixel_shader)}}) {
        if (const u64 shader = R<u64>(plan.ctx + offset); shader != 0 && R<s64>(shader + offsetof(GraphicsObject, references)) <= 1) {
            plan.Decline("the context holds a shader with a single reference (releasing it destroys it)");
        }
    }
    if (!NativeDraw::InlineAutoDrawTagged(1)) {
        plan.Decline("native draw execution is off (the draw hook does not take the inlined auto draw)");
    }
    if (R<u64>(desc + offsetof(RenderView, camera)) == 0 || R<u64>(desc + offsetof(RenderView, environment)) == 0 || R<u64>(R<u64>(desc + offsetof(RenderView, environment)) + offsetof(ViewEnvironment, settings)) == 0) {
        plan.Decline("pass description without its constants object or target description");
        return;
    }
    const u64 array = R<u64>(list_array_at);
    if (array == 0 || count > 100000) {
        plan.Decline("batch list unreadable");
        return;
    }
    u64 last_mesh = 0;
    for (u32 b = 0; b < count; ++b) {
        const u64 batch = R<u64>(array + u64{b} * 8);
        if (batch == 0) {
            plan.Decline("null batch");
            continue;
        }
        const u64 mesh = R<u64>(batch + offsetof(BatchHead, mesh_buffer));
        DBatch db;
        db.batch = batch;
        bool enter = false;
        if (mesh == last_mesh) {
            if (mesh == 0) {
                plan.Decline("first batch without a mesh");
                continue;
            }
            enter = true;
        } else if (mesh != 0) {
            const u64 render_data = R<u64>(mesh + offsetof(MeshBuffer, holder));
            if (render_data == 0) {
                plan.Decline("mesh render data not created yet (the loop creates it at first use)");
                continue;
            }
            const u64 inner = R<u64>(render_data + offsetof(MeshBufferHolder, buffers));
            if (inner == 0 || R<u64>(inner + offsetof(GpuBuffers, vertex_object)) == 0 || R<u64>(R<u64>(inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) == 0) {
                plan.Decline("mesh render data without its inner object");
                continue;
            }
            if (R<u64>(inner + offsetof(GpuBuffers, index_object)) == 0) {
                db.set_580 = true;
                db.value_580 = R<u64>(R<u64>(R<u64>(inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view));
                last_mesh = mesh;
                enter = true;
            }
        }
        if (!enter) {
            continue; // the loop leaves the batch alone
        }
        db.first_step = static_cast<u32>(plan.steps.size());
        const u16 prim_count = R<u16>(batch + offsetof(BatchHead, part_count));
        const u64 prim_array = R<u64>(batch + offsetof(BatchHead, parts));
        for (u32 p = 0; p < prim_count; ++p) {
            const u64 record = prim_array + u64{p} * sizeof(InstanceRecord);
            if (R<s32>(record + offsetof(InstanceRecord, primitive_count)) == 0) {
                continue;
            }
            const u64 decal = R<u64>(record + offsetof(InstanceRecord, material));
            if (decal == 0) {
                continue;
            }
            if (R<u64>(decal + offsetof(VolumeMaterial, textures)) == 0 || R<u64>(decal + offsetof(VolumeMaterial, first_views)) == 0 || R<u64>(decal + offsetof(VolumeMaterial, second_views)) == 0 || R<u64>(decal + offsetof(FurMaterial, other_textures)) == 0 || (R<u32>(decal + offsetof(VolumeMaterial, layer_count)) >= 2 && R<u64>(decal + offsetof(VolumeMaterial, third_textures)) == 0)) {
                plan.Decline("decal object without one of its resource lists");
                continue;
            }
            plan.steps.push_back({record, decal, p});
        }
        db.step_count = static_cast<u32>(plan.steps.size()) - db.first_step;
        plan.batches.push_back(db);
    }
    plan.any_mesh = last_mesh != 0;
    plan.scanned = true;
}

void GenerateDecal(Target& t, const DPlan& plan) {
    const u64 rd = plan.render_device, desc = plan.desc;
    const bool wide_state = plan.type == 10 || plan.type == 7; // the loop's two state object families
    std::array<u8, DecalStageBytes> shadow_stage{};
    u8* stage = shadow_stage.data();
    if (t.live) {
        stage = reinterpret_cast<u8*>(rd + DecalStageBase);
    } else {
        std::memcpy(stage, reinterpret_cast<const void*>(rd + DecalStageBase), DecalStageBytes);
    }
    const auto put32 = [&](u32 offset, u32 value) { std::memcpy(stage + (offset - DecalStageBase), &value, 4); };
    const auto putf = [&](u32 offset, float value) { std::memcpy(stage + (offset - DecalStageBase), &value, 4); };
    const auto put_from = [&](u32 offset, u64 source, u32 bytes) { std::memcpy(stage + (offset - DecalStageBase), reinterpret_cast<const void*>(source), bytes); };
    const auto raster_object = [&](u64 object) {
        if (t.Get<u64>(offsetof(GraphicsContext, rasterizer_state)) != object) {
            t.Set<u64>(offsetof(GraphicsContext, rasterizer_state), object);
            t.Set<u8>(offsetof(GraphicsContext, rasterizer_changed), 1);
        }
    };
    const auto state_words = [&](u64 entry) {
        t.Set<u64>(offsetof(GraphicsContext, blend_state), entry);
        t.Set<u64>(offsetof(GraphicsContext, blend_factors[0]), 0x3f8000003f800000ull);
        t.Set<u64>(offsetof(GraphicsContext, blend_factors[2]), 0x3f8000003f800000ull);
        t.Set<u32>(offsetof(GraphicsContext, sample_mask), 0xffffffffu);
        t.Set<u8>(offsetof(GraphicsContext, blend_changed), 1);
    };
    // ----- prologue
    raster_object(R<u64>(rd + offsetof(RenderDevice, rasterizer_states[1])));
    state_words(R<u64>(rd + (wide_state ? offsetof(RenderDevice, blend_states[1]) : offsetof(RenderDevice, blend_states[17]))));
    t.Set<u64>(offsetof(GraphicsContext, depth_stencil_state), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[6])));
    t.Set<u32>(offsetof(GraphicsContext, stencil_reference), 0);
    t.Set<u8>(offsetof(GraphicsContext, depth_stencil_changed), 1);
    t.Set<u64>(offsetof(GraphicsContext, vertex_layout), 0);
    const u64 object_list = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager));
    HandleLookup(rd, R<u64>(object_list + offsetof(ResourceManager, default_fur_texture))); // the loop calls it for its side effect (the render data of the default object)
    u64 last_view_data = 0; // the render data the last view_of call read its view from (a word the engine's other threads can replace: tagged for the verify compare)
    const auto view_of = [&](u64 object) -> u64 {
        const u64 data = HandleLookup(rd, object);
        last_view_data = data;
        return data != 0 ? R<u64>(data + offsetof(GpuTexture, shader_view)) : 0;
    };
    const u64 desc_targets = R<u64>(desc + offsetof(RenderView, environment));
    const u64 target_set = R<u64>(desc_targets + offsetof(ViewEnvironment, settings));
    const u64 w_988 = R<u64>(rd + offsetof(RenderDevice, cascade_shadow_view));
    const u64 w_990 = R<u64>(R<u64>(R<u64>(plan.view + offsetof(TileTargets, volume_list)) + offsetof(VolumeListTarget, texture)) + offsetof(GpuTexture, shader_view));
    const u64 w_998 = view_of(R<u64>(target_set + offsetof(EnvironmentSettings, other_textures[0])));
    const u64 w_9a0 = view_of(R<u64>(target_set + offsetof(EnvironmentSettings, other_textures[1])));
    u64 w_9c8 = 0;
    if (const u64 list = R<u64>(plan.view + offsetof(TileTargets, occlusion_history)); list != 0) {
        w_9c8 = R<u64>(R<u64>(list + offsetof(OcclusionHistory, history) + u64{R<u32>(list + offsetof(OcclusionHistory, history_index))} * 8) + offsetof(GpuTexture, shader_view));
    }
    const std::array<u64, 5> w_9d0 = {R<u64>(rd + offsetof(RenderDevice, light_buffer_view)), R<u64>(rd + offsetof(RenderDevice, other_light_buffer_view)), R<u64>(rd + offsetof(RenderDevice, volume_views[0])), R<u64>(rd + offsetof(RenderDevice, volume_views[1])), R<u64>(rd + offsetof(RenderDevice, shared_input_view))};
    const std::array<u64, 5> w_a10 = {R<u64>(rd + offsetof(RenderDevice, caster_lists[0].view)), R<u64>(rd + offsetof(RenderDevice, item_buffer_views[0])), R<u64>(rd + offsetof(RenderDevice, volume_views[2])), R<u64>(rd + offsetof(RenderDevice, scene_copy_view)), R<u64>(R<u64>(R<u64>(rd + offsetof(RenderDevice, scene_depth)) + offsetof(DepthTarget, texture)) + offsetof(GpuTexture, shader_view))};
    const std::array<u64, 4> w_9a8 = {R<u64>(rd + offsetof(RenderDevice, shadow_views[0])), R<u64>(rd + offsetof(RenderDevice, shadow_views[1])), R<u64>(rd + offsetof(RenderDevice, shadow_views[2])), R<u64>(rd + offsetof(RenderDevice, shadow_views[3]))};
    // the pass constants
    const u64 constants = R<u64>(desc + offsetof(RenderView, camera));
    const float depth_a = R<float>(constants + offsetof(ViewCamera, near_plane)), depth_b = R<float>(constants + offsetof(ViewCamera, far_plane));
    const std::array<u64, 6> q = {R<u64>(constants + offsetof(ViewCamera, world_matrix[0])), R<u64>(constants + offsetof(ViewCamera, world_matrix[2])), R<u64>(constants + offsetof(ViewCamera, world_matrix[4])), R<u64>(constants + offsetof(ViewCamera, world_matrix[6])), R<u64>(constants + offsetof(ViewCamera, world_matrix[8])), R<u64>(constants + offsetof(ViewCamera, world_matrix[0xa]))};
    const u32 one = 0x3f800000u;
    put32(offsetof(RenderDevice, volume_camera_rows[0]), static_cast<u32>(q[0]));
    put32(offsetof(RenderDevice, volume_camera_rows[0].y), static_cast<u32>(q[0] >> 32));
    put32(offsetof(RenderDevice, volume_camera_rows[0].z), static_cast<u32>(q[1]));
    put32(offsetof(RenderDevice, volume_camera_rows[0].w), one);
    put32(offsetof(RenderDevice, volume_camera_rows[1]), static_cast<u32>(q[2]));
    put32(offsetof(RenderDevice, volume_camera_rows[1].y), static_cast<u32>(q[2] >> 32));
    put32(offsetof(RenderDevice, volume_camera_rows[1].z), static_cast<u32>(q[3]));
    put32(offsetof(RenderDevice, volume_camera_rows[1].w), one);
    put32(offsetof(RenderDevice, volume_camera_rows[2]), static_cast<u32>(q[4]));
    put32(offsetof(RenderDevice, volume_camera_rows[2].y), static_cast<u32>(q[4] >> 32));
    put32(offsetof(RenderDevice, volume_camera_rows[2].z), static_cast<u32>(q[5]));
    put32(offsetof(RenderDevice, volume_camera_rows[2].w), one);
    putf(offsetof(RenderDevice, volume_near_plane), depth_a);
    putf(offsetof(RenderDevice, volume_far_plane), depth_b);
    putf(offsetof(RenderDevice, volume_inverse_near), 1.0f / depth_a);
    putf(offsetof(RenderDevice, volume_depth_scale), (depth_a - depth_b) / (depth_b * depth_a));
    put_from(offsetof(RenderDevice, volume_view_matrix), desc + offsetof(RenderView, camera_matrix), 0x40);
    putf(offsetof(RenderDevice, fur_half_target_size[0]), static_cast<float>(plan.width));
    putf(offsetof(RenderDevice, fur_half_target_size[1]), static_cast<float>(plan.height));
    putf(offsetof(RenderDevice, fur_inverse_target_size[0]), 1.0f / static_cast<float>(plan.width));
    putf(offsetof(RenderDevice, fur_inverse_target_size[1]), 1.0f / static_cast<float>(plan.height));
    {
        const u64 buffer_a = R<u64>(rd + offsetof(RenderDevice, fur_layer_buffer)), buffer_b = R<u64>(rd + offsetof(RenderDevice, volume_constant_buffer));
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[12]), buffer_a);
        t.Set<u64>(offsetof(GraphicsContext, vertex_constant_buffers[13]), buffer_b);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[12]), buffer_a);
        t.Set<u64>(offsetof(GraphicsContext, pixel_constant_buffers[13]), buffer_b);
    }
    const float scale = (plan.flags & 2) != 0 ? 1.0f : 0.0f;
    if (NativePrologueOn() && R<u64>(rd + offsetof(RenderDevice, context)) == plan.ctx) {
        ForwardPrologueNative(t, rd, plan.view, desc, 0);
    } else if (t.live) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(At::ForwardPassStart))(rd, plan.view, desc, 0);
    }
    const u64 desc_targets_after = R<u64>(desc + offsetof(RenderView, environment));
    const u64 w_9f8 = R<u64>(desc_targets_after + offsetof(ViewEnvironment, textures[0])) != 0 ? view_of(R<u64>(desc_targets_after + offsetof(ViewEnvironment, textures[0]))) : 0;
    const u64 w_a00 = R<u64>(desc_targets_after + offsetof(ViewEnvironment, textures[1])) != 0 ? view_of(R<u64>(desc_targets_after + offsetof(ViewEnvironment, textures[1]))) : 0;
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[0]), plan.a3);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[1]), w_988);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[2]), w_990);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[3]), w_998);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[4]), w_9a0);
    for (u32 i = 0; i < 4; ++i) {
        t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[5]) + i * 8, w_9a8[i]);
    }
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[9]), w_9c8);
    for (u32 i = 0; i < 5; ++i) {
        t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[10]) + i * 8, w_9d0[i]);
    }
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[15]), w_9f8);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[16]), w_a00);
    t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[17]), plan.a4);
    for (u32 i = 0; i < 5; ++i) {
        t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[18]) + i * 8, w_a10[i]);
    }
    // ----- the batches
    u32 last_state = 1;
    for (const DBatch& db : plan.batches) {
        if (db.set_580) {
            t.batch_owner = db.batch;
            t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[0]), db.value_580);
            t.batch_owner = 0;
        }
        for (u32 s = db.first_step; s < db.first_step + db.step_count; ++s) {
            const DStep& step = plan.steps[s];
            const u64 d = step.decal, record = step.record;
            const u64 p = step.index;
            const u64 image_object = R<u64>(R<u64>(d + offsetof(VolumeMaterial, textures)) + p * 8);
            const u64 view_0 = view_of(image_object);
            const u64 data_0 = last_view_data;
            const u64 view_1 = view_of(R<u64>(R<u64>(d + offsetof(VolumeMaterial, first_views)) + p * 8));
            const u64 data_1 = last_view_data;
            const u64 view_2 = view_of(R<u64>(R<u64>(d + offsetof(VolumeMaterial, second_views)) + p * 8));
            const u64 data_2 = last_view_data;
            if (view_0 == 0) {
                continue;
            }
            u64 view_d = view_0, data_d = data_0;
            if (R<u32>(d + offsetof(VolumeMaterial, layer_count)) >= 2) {
                const u64 object = R<u64>(R<u64>(d + offsetof(VolumeMaterial, third_textures)) + p * 8);
                if (object == 0) {
                    continue;
                }
                view_d = view_of(object);
                data_d = last_view_data;
            }
            const u64 data_e = HandleLookup(rd, R<u64>(R<u64>(d + offsetof(VolumeMaterial, other_textures)) + p * 8));
            if (data_e == 0) {
                continue;
            }
            const u64 view_e = R<u64>(data_e + offsetof(GpuTexture, shader_view));
            if (view_e == 0) {
                continue;
            }
            // the state object the primitive's flag byte selects
            const u32 flag_byte = R<u8>(record + offsetof(InstanceRecord, blend_bits));
            if (flag_byte != last_state) {
                u64 object;
                if (wide_state) {
                    object = (flag_byte & 1) != 0 ? R<u64>(rd + offsetof(RenderDevice, blend_states[1])) : (flag_byte & 2) != 0 ? R<u64>(rd + offsetof(RenderDevice, fur_blend_state)) : (flag_byte & 4) != 0 ? R<u64>(rd + offsetof(RenderDevice, other_fur_blend_state)) : R<u64>(rd + offsetof(RenderDevice, blend_states[0]));
                } else {
                    object = (flag_byte & 1) != 0 ? R<u64>(rd + offsetof(RenderDevice, blend_states[17])) : (flag_byte & 2) != 0 ? R<u64>(rd + offsetof(RenderDevice, blend_states[18])) : (flag_byte & 4) != 0 ? R<u64>(rd + offsetof(RenderDevice, blend_states[19])) : R<u64>(rd + offsetof(RenderDevice, blend_states[20]));
                }
                state_words(object);
                last_state = flag_byte;
            }
            // the constant block
            put_from(offsetof(RenderDevice, volume_colour[0]), d + offsetof(VolumeMaterial, colour[0]), 16);
            const u64 target_view = R<u64>(image_object + offsetof(Texture, loaded_level));
            const u32 size_a = target_view != 0 ? R<u32>(target_view + offsetof(TextureLevel, width)) : R<u32>(image_object + offsetof(Texture, width));
            const u32 size_b = target_view != 0 ? R<u32>(target_view + offsetof(TextureLevel, height)) : R<u32>(image_object + offsetof(Texture, height));
            putf(offsetof(RenderDevice, volume_slice_count), static_cast<float>(R<s32>(d + offsetof(VolumeMaterial, slice_count))));
            putf(offsetof(RenderDevice, volume_texture_width), static_cast<float>(size_a));
            putf(offsetof(RenderDevice, volume_texture_height), static_cast<float>(size_b));
            put32(offsetof(RenderDevice, volume_zero), 0);
            const u32 vertices = R<u32>(d + (R<s32>(d + offsetof(VolumeMaterial, other_count_used)) != 0 ? offsetof(VolumeMaterial, other_vertex_count) : offsetof(VolumeMaterial, vertex_count)));
            const float radius = R<float>(d + offsetof(VolumeMaterial, radius));
            put32(offsetof(RenderDevice, particle_step_number), R<u32>(d + offsetof(VolumeMaterial, shape_word)));
            putf(offsetof(RenderDevice, particle_alive_count), static_cast<float>(vertices));
            putf(offsetof(RenderDevice, particle_radius_squared), radius * radius);
            put32(offsetof(RenderDevice, particle_seed), R<u32>(d + offsetof(VolumeMaterial, shadow_word)));
            put_from(offsetof(RenderDevice, particle_values[0]), d + offsetof(VolumeMaterial, light_row[0]), 16);
            put32(offsetof(RenderDevice, particle_words[0]), R<u32>(d + offsetof(VolumeMaterial, shadow_words[0])));
            put32(offsetof(RenderDevice, particle_words[1]), R<u32>(d + offsetof(VolumeMaterial, shadow_words[1])));
            put32(offsetof(RenderDevice, particle_zero), 0);
            put32(offsetof(RenderDevice, particle_zero) + sizeof(u32), 0);
            put_from(offsetof(RenderDevice, particle_matrix[0]), d + offsetof(VolumeMaterial, matrix[0]), 0x40);
            const u32 first = R<u32>(record + offsetof(InstanceRecord, first_index));
            put32(offsetof(RenderDevice, volume_colour_words[0]), R<u32>(d + offsetof(VolumeMaterial, more_colour_words[2])));
            put32(offsetof(RenderDevice, volume_colour_words[1]), R<u32>(d + offsetof(VolumeMaterial, colour_words)));
            put32(offsetof(RenderDevice, volume_colour_words[2]), R<u32>(d + offsetof(VolumeMaterial, more_colour_words[0])));
            put32(offsetof(RenderDevice, volume_colour_words[3]), R<u32>(d + offsetof(VolumeMaterial, more_colour_words[1])));
            const u64 holder = R<u64>(d + offsetof(VolumeMaterial, noise_holder));
            const s32 holder_value = holder != 0 ? R<s32>(holder + offsetof(VolumeNoiseHolder, value)) : 0;
            const u64 word_288 = R<u64>(d + offsetof(VolumeMaterial, noise_words));
            put32(offsetof(RenderDevice, volume_noise_pair[0]), static_cast<u32>(word_288));
            put32(offsetof(RenderDevice, volume_noise_pair[1]), static_cast<u32>(word_288 >> 32));
            putf(offsetof(RenderDevice, volume_noise_value), static_cast<float>(holder_value));
            put32(offsetof(RenderDevice, volume_density_word), R<u32>(d + offsetof(VolumeMaterial, density_word)));
            put32(offsetof(RenderDevice, volume_noise_words[0]), R<u32>(target_set + offsetof(EnvironmentSettings, volume_noise_words[0])));
            put32(offsetof(RenderDevice, volume_noise_words[1]), R<u32>(target_set + offsetof(EnvironmentSettings, volume_noise_words[1])));
            put32(offsetof(RenderDevice, volume_noise_words[2]), R<u32>(target_set + offsetof(EnvironmentSettings, volume_noise_words[2])));
            put32(offsetof(RenderDevice, volume_step_word), R<u32>(d + offsetof(VolumeMaterial, step_word)));
            put32(offsetof(RenderDevice, volume_fade_words[0]), R<u32>(d + offsetof(VolumeMaterial, fade_words[0])));
            put32(offsetof(RenderDevice, volume_fade_words[1]), R<u32>(d + offsetof(VolumeMaterial, fade_words[1])));
            put32(offsetof(RenderDevice, volume_fade_words[2]), R<u32>(d + offsetof(VolumeMaterial, fade_words[2])));
            putf(offsetof(RenderDevice, volume_part_start_number), static_cast<float>(first));
            put32(offsetof(RenderDevice, particle_scroll_words[0]), R<u32>(d + offsetof(VolumeMaterial, scroll_words[0])));
            put32(offsetof(RenderDevice, particle_scroll_words[1]), R<u32>(d + offsetof(VolumeMaterial, scroll_words[1])));
            put32(offsetof(RenderDevice, particle_other_scroll_words[0]), R<u32>(d + offsetof(VolumeMaterial, other_scroll_words[0])));
            put32(offsetof(RenderDevice, particle_other_scroll_words[1]), R<u32>(d + offsetof(VolumeMaterial, other_scroll_words[1])));
            putf(offsetof(RenderDevice, particle_scaled_values[0]), scale * R<float>(d + offsetof(VolumeMaterial, scaled_values[0])));
            putf(offsetof(RenderDevice, particle_scaled_values[1]), scale * R<float>(d + offsetof(VolumeMaterial, scaled_values[1])));
            put32(offsetof(RenderDevice, particle_end_words[0]), R<u32>(d + offsetof(VolumeMaterial, end_words[1])));
            put32(offsetof(RenderDevice, particle_end_words[1]), R<u32>(d + offsetof(VolumeMaterial, end_words[0])));
            put32(offsetof(RenderDevice, particle_light_words[0]), R<u32>(d + offsetof(VolumeMaterial, light_words[0])));
            put32(offsetof(RenderDevice, particle_light_words[1]), R<u32>(d + offsetof(VolumeMaterial, light_words[1])));
            put32(offsetof(RenderDevice, particle_light_words[2]), R<u32>(d + offsetof(VolumeMaterial, light_words[2])));
            put32(offsetof(RenderDevice, particle_light_words[3]), 0);
            put32(offsetof(RenderDevice, particle_second_light_words[0]), R<u32>(d + offsetof(VolumeMaterial, second_light_words[0])));
            put32(offsetof(RenderDevice, particle_second_light_words[1]), R<u32>(d + offsetof(VolumeMaterial, second_light_words[1])));
            put32(offsetof(RenderDevice, particle_second_light_words[2]), R<u32>(d + offsetof(VolumeMaterial, second_light_words[2])));
            put32(offsetof(RenderDevice, particle_second_light_words[3]), 0);
            put_from(offsetof(RenderDevice, particle_second_matrix[0]), d + offsetof(VolumeMaterial, second_matrix[0]), 0x40);
            put32(offsetof(RenderDevice, volume_count), first);
            put32(offsetof(RenderDevice, particle_live_count), 0);
            put32(offsetof(RenderDevice, particle_group_word), 0);
            put32(offsetof(RenderDevice, particle_zero_at_end), 0);
            if (t.live) {
                {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(NativeGuest::Vcall(plan.ctx, offsetof(ContextFunctions, update_buffer)))(plan.ctx, R<u64>(rd + offsetof(RenderDevice, volume_constant_buffer)), 0, 0, rd + DecalStageBase, 0, 0);
                }
            } else {
                t.stages.push_back(shadow_stage);
                t.stage_pending = static_cast<s32>(t.stages.size()) - 1;
            }
            t.direct_offset = offsetof(GpuTexture, shader_view);
            t.direct_object = data_0;
            t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[23]), view_0);
            t.direct_object = data_d;
            t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[24]), view_d);
            t.direct_object = data_e;
            t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[25]), view_e);
            t.direct_object = data_1;
            t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[26]), view_1);
            t.direct_object = data_2;
            t.Set<u64>(offsetof(GraphicsContext, pixel_shader_views[27]), view_2);
            t.direct_object = 0;
            t.Set<u64>(offsetof(GraphicsContext, index_buffer), 0);
            t.Set<u64>(offsetof(GraphicsContext, index_format), 0x39);
            if (t.Get<u32>(offsetof(GraphicsContext, topology)) != 5) {
                t.Set<u32>(offsetof(GraphicsContext, topology), 5);
                t.Or8(offsetof(GraphicsContext, changed_bits), 1);
            }
            std::array<s32, 2> token{0, 0};
            const u64 variant = [&] {
                return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u32, u32, u32, void*, u64)>(Global(At::FindShaderVariant))(rd + offsetof(RenderDevice, shader_variants), d, 0, 0, 0, token.data(), 0);
            }();
            if (variant == 0) {
                continue;
            }
            SetShader(t, offsetof(GraphicsContext, vertex_shader), R<u64>(variant + offsetof(ShaderVariant, vertex_shader)), 1);
            SetShader(t, offsetof(GraphicsContext, pixel_shader), R<u64>(variant + offsetof(ShaderVariant, pixel_shader)), 2);
            const s32 instances = R<s32>(record + offsetof(InstanceRecord, primitive_count));
            if (t.Get<s32>(offsetof(GraphicsContext, instance_count)) != instances) {
                t.Set<s32>(offsetof(GraphicsContext, instance_count), instances);
            }
            if (t.live) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Global(At::SetIndexBuffer))(plan.ctx, 0);
            } else if (t.Get<u32>(offsetof(GraphicsContext, mode_bits)) != 0x200) {
                // SetIndexBuffer(ctx, 0): the index buffer base and type the loop last set go back to zero (the packets it emits are not modelled)
                if (t.Get<u64>(offsetof(GraphicsContext, index_base)) != 0) {
                    t.Set<u64>(offsetof(GraphicsContext, index_base), 0);
                }
                if (t.Get<s32>(offsetof(GraphicsContext, index_base_type)) != 0) {
                    t.Set<s32>(offsetof(GraphicsContext, index_base_type), 0);
                }
            }
            t.Set<u64>(offsetof(GraphicsContext, first_vertex), 0);
            if (t.live) {
                NativeDraw::IssueInlineAutoDraw(plan.ctx, vertices, At::AfterDecalLoopAutoDraw);
            } else if (NativeDraw::InlineAutoDrawTagged(vertices)) {
                t.marks.push_back({t.arena.size(), 2, vertices, 0, static_cast<u64>(instances), t.Get<u64>(offsetof(GraphicsContext, vertex_shader)), t.Get<u64>(offsetof(GraphicsContext, pixel_shader))});
                if (t.stage_pending >= 0) {
                    t.marks.back().stage = t.stage_pending;
                }
            }
            t.stage_pending = -1;
            if (t.live) {
                W<s32>(rd + offsetof(RenderDevice, draw_count), R<s32>(rd + offsetof(RenderDevice, draw_count)) + 1);
                W<s32>(rd + offsetof(RenderDevice, triangle_count), R<s32>(rd + offsetof(RenderDevice, triangle_count)) + instances * 2);
            } else {
                ++t.draws;
                t.triangles += instances * 2;
            }
        }
    }
    // ----- epilogue
    {
        const std::array<u8, 0x400> zeros{};
        t.Put(offsetof(GraphicsContext, vertex_shader_views[0]), zeros.data(), sizeof(GraphicsContext::vertex_shader_views));
        t.Put(offsetof(GraphicsContext, pixel_shader_views[0]), zeros.data(), sizeof(GraphicsContext::pixel_shader_views));
        if (plan.any_mesh) {
            t.Set<u64>(offsetof(GraphicsContext, vertex_shader_views[0]), 0);
            t.Put(offsetof(GraphicsContext, pixel_shader_views[0]), zeros.data(), sizeof(u64) * 28);
            raster_object(R<u64>(rd + offsetof(RenderDevice, rasterizer_states[0])));
        }
    }
}

struct DConfig {
    bool on{false};
};
const DConfig& DCfg() {
    static const DConfig config = [] {
        DConfig c;
        c.on = Core::Diag::On("TLG_DECAL_GEN", true); // TLG_DECAL_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct DStats {
    ViewStats v;
    u64 eligible{0};
    u64 loops_without_work{0};
};
DStats& DS() {
    static DStats stats;
    return stats;
}

constexpr u32 SkinBlockBytes = SkinConstantsSent; // the constant block UpdateSubresource sends from S + 0x50 (the buffer's byte width is checked at the scan)

struct SkinNode {
    u64 node{};
    bool active{false}; // objects 1, 2 and 8 exist: the loop makes bone matrices and a dispatch for it
    u64 rd1{}, rd2{}, rd3{}, rd8{}, rd5{}, rd35{};
    u64 inner1{};
    u64 v20{}, v21{}, v59{}, v60{}, v63{}, v64{}, v65{}, v66{}, v69{}, v180{}, v50{};
    bool has_object4{false}, b70{false}, b74{false}, b75{false};
    u64 v_a0{0}; // SRV 8 (only with the object at +0x108)
    s32 count46{0};
    u32 variant{0};
    bool normals{false};
    u64 normals_rd{0}; // render data of the object at node + 0x20 (pass 3)
};

struct SkinPlan {
    bool scanned{false};
    bool no_work{false};
    std::vector<const char*> reasons;
    u64 device{0}, ctx{0}, system{0}, scene{0}, def{0}, context_global{0};
    u64 camera{0}, camera_object{0}, view{0};
    bool async{false};
    bool run_normals{false};
    std::vector<SkinNode> nodes;
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct SkinScanArgs {
    SkinPlan* plan;
};

void ScanSkin(SkinScanArgs& a) {
    SkinPlan& p = *a.plan;
    p.device = R<u64>(Global(At::RenderDevice));
    p.context_global = R<u64>(Global(At::App));
    p.def = R<u64>(R<u64>(p.context_global + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object));
    // the graphics device context, or the async compute context (its tables differ: shader + 0x1d10, constant buffers + 0x21f8, shader resources + 0x1d18, unordered access + 0x2118)
    p.ctx = p.async ? R<u64>(R<u64>(p.device + offsetof(RenderDevice, graphics_device)) + offsetof(GraphicsDevice, async_context)) : R<u64>(p.device + offsetof(RenderDevice, context));
    const u64 first = R<u64>(p.scene + offsetof(FrameData, first_skinned_object));
    if (first == 0) {
        p.no_work = true;
        p.scanned = true;
        return;
    }
    if (p.ctx == 0) {
        p.Decline("no device context");
        return;
    }
    const u64 S = p.system;
    for (const u32 offset : {u32{offsetof(SkinSystem, constant_buffer)}, u32{offsetof(SkinSystem, matrix_constant_buffer)}, u32{offsetof(SkinSystem, extra_constant_buffer)}, u32{offsetof(SkinSystem, normal_constant_buffer)}, u32{offsetof(SkinSystem, normal_write_view)}}) {
        if (R<u64>(S + offset) == 0) {
            p.Decline("the system's constant buffers are not created");
            return;
        }
    }
    if (R<u32>(R<u64>(S + offsetof(SkinSystem, constant_buffer)) + offsetof(ConstantBuffer, byte_count)) < SkinBlockBytes) {
        p.Decline("the constant buffer is smaller than the block");
        return;
    }
    p.camera_object = R<u64>(R<u64>(p.context_global + offsetof(GameApp, world)) + offsetof(World, active_camera));
    p.camera = R<u64>(R<u64>(R<u64>(p.context_global + offsetof(GameApp, world)) + offsetof(World, settings_resource)) + offsetof(ViewEnvironment, camera));
    if (p.camera == 0 || p.camera_object == 0) {
        p.Decline("no camera");
        return;
    }
    const u64 slot_count = R<u32>(p.scene + offsetof(FrameData, view_count));
    p.view = 0;
    if (slot_count != 0) {
        u64 slot = p.scene + offsetof(FrameData, views);
        for (u64 k = 1;; ++k) {
            const bool taken = R<s32>(R<u64>(slot + offsetof(RenderView, output)) + offsetof(OutputState, taken)) != 0;
            if (!taken) {
                p.view = slot;
                break;
            }
            if (slot_count <= k) {
                break;
            }
            slot += sizeof(RenderView);
        }
    }
    const auto render_data = [&](u64 object) { return object != 0 ? R<u64>(object + offsetof(GpuBufferObject, buffer)) : 0ull; };
    const auto zero_or_default = [&](u64 object) { return object == p.def ? 0ull : object != 0 ? R<u64>(object + offsetof(GpuBufferObject, buffer)) : 0ull; };
    u32 guard = 0;
    for (u64 node = first; node != 0 && guard < 100000; node = R<u64>(node), ++guard) {
        SkinNode n;
        n.node = node;
        const u64 o1 = R<u64>(node + offsetof(SkinnedItem, source_mesh)), o2 = R<u64>(node + offsetof(SkinnedItem, target_mesh)), o3 = R<u64>(node + offsetof(SkinnedItem, other_source_mesh)), o4 = R<u64>(node + offsetof(SkinnedItem, other_target_mesh)), o5 = R<u64>(node + offsetof(SkinnedItem, other_target_buffer)), o8 = R<u64>(node + offsetof(SkinnedItem, source_buffer)),
                  o35 = R<u64>(node + offsetof(SkinnedItem, other_source_buffer));
        if (o1 != 0) {
            n.rd1 = render_data(o1);
            if (n.rd1 == 0) {
                p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
            }
        }
        if (o1 != 0 && o2 != 0) {
            n.rd2 = render_data(o2);
            if (n.rd2 == 0) {
                p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
            }
            if (o3 != 0) {
                n.rd3 = render_data(o3);
                if (n.rd3 == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
            if (o8 != 0) {
                n.rd8 = render_data(o8);
                if (n.rd8 == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
        }
        n.active = o1 != 0 && o2 != 0 && o8 != 0;
        if (n.active && !p.reasons.empty()) {
            p.nodes.push_back(n);
            continue;
        }
        if (n.active) {
            if (o5 != 0) {
                n.rd5 = render_data(o5);
                if (n.rd5 == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
            if (o35 != 0) {
                n.rd35 = render_data(o35);
                if (n.rd35 == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
            u64 object4_data = 0;
            if (o4 != 0) {
                object4_data = render_data(o4);
                if (object4_data == 0) {
                    p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                }
            }
            if (!p.reasons.empty()) {
                p.nodes.push_back(n);
                continue;
            }
            n.inner1 = R<u64>(n.rd1 + offsetof(MeshBufferHolder, buffers));
            n.has_object4 = o4 != 0;
            u64 inner4 = 0;
            if (n.has_object4) {
                inner4 = R<u64>(object4_data + offsetof(MeshBufferHolder, buffers));
                const u32 count = R<u32>(inner4 + offsetof(GpuBuffers, extra_object_count));
                if (count >= 9) {
                    const u64 array = R<u64>(inner4 + offsetof(GpuBuffers, streams));
                    n.v69 = zero_or_default(R<u64>(ItemAt<u64>(array, StreamNumber::SkinnedFirst)));
                    if (count >= 0x24) {
                        n.v180 = zero_or_default(R<u64>(ItemAt<u64>(array, StreamNumber::SkinningSecondInput)));
                    }
                    if (count >= 0xb) {
                        const u64 x = R<u64>(ItemAt<u64>(array, StreamNumber::SkinnedSecond));
                        n.v50 = (x == p.def || x == 0) ? 0 : R<u64>(x + offsetof(GpuBufferObject, buffer));
                    }
                }
            }
            if (n.inner1 == 0 || R<u64>(n.rd2 + offsetof(MeshBufferHolder, buffers)) == 0) {
                p.Decline("render data without its inner object");
                p.nodes.push_back(n);
                continue;
            }
            if (R<u32>(n.inner1 + offsetof(GpuBuffers, extra_object_count)) > 0xb) {
                const u64 x = R<u64>(ItemAt<u64>(R<u64>(n.inner1 + offsetof(GpuBuffers, streams)), StreamNumber::SkinningExtraInput));
                n.v63 = zero_or_default(x);
            }
            n.v20 = R<u64>(R<u64>(n.inner1 + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
            n.v21 = R<u64>(R<u64>(R<u64>(n.rd2 + offsetof(MeshBufferHolder, buffers)) + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
            n.v59 = n.rd3 != 0 ? R<u64>(R<u64>(R<u64>(n.rd3 + offsetof(MeshBufferHolder, buffers)) + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) : 0;
            if (n.has_object4) {
                n.v66 = R<u64>(R<u64>(inner4 + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer));
                const u32 count = R<u32>(inner4 + offsetof(GpuBuffers, extra_object_count));
                if (count >= 0x25) {
                    n.v60 = zero_or_default(R<u64>(ItemAt<u64>(R<u64>(inner4 + offsetof(GpuBuffers, streams)), StreamNumber::SkinningThirdInput)));
                    if (count >= 0x26) {
                        const u64 x = R<u64>(ItemAt<u64>(R<u64>(inner4 + offsetof(GpuBuffers, streams)), StreamNumber::SkinnedThird));
                        n.v65 = (x == p.def || x == 0) ? 0 : R<u64>(x + offsetof(GpuBufferObject, buffer));
                    }
                }
            }
            n.v64 = R<u64>(n.inner1 + offsetof(GpuBuffers, other_object)) != 0 ? R<u64>(R<u64>(n.inner1 + offsetof(GpuBuffers, other_object)) + offsetof(GpuBufferObject, buffer)) : 0;
            n.count46 = R<s32>(n.rd8 + offsetof(GpuBuffer, stride));
            n.b74 = !p.async && R<u64>(node + offsetof(SkinnedItem, texture_settings)) != 0;
            n.b75 = n.v69 != 0 && R<u64>(n.v69 + offsetof(GpuBuffer, write_view)) != 0;
            n.b70 = R<u64>(node + offsetof(SkinnedItem, extra_constants)) != 0 && !n.b74;
            if (n.b70) {
                if (!n.has_object4) {
                    p.Decline("constants object without the object at +0x20");
                } else {
                    const u64 candidate = R<u64>(ItemAt<u64>(R<u64>(inner4 + offsetof(GpuBuffers, streams)), StreamNumber::SkinningConstants));
                    if (candidate == p.def || candidate == 0 || R<u64>(candidate + offsetof(GpuBufferObject, buffer)) == 0) {
                        p.Decline("constants object without render data");
                    } else {
                        n.v_a0 = R<u64>(R<u64>(candidate + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view));
                    }
                }
            }
            const bool flag54 = (R<u32>(node + offsetof(SkinnedItem, object_flags)) >> 1 & 1) != 0;
            const bool o5set = n.rd5 != 0, o35set = n.rd35 != 0, o4set = n.has_object4;
            (void)o4set;
            u32 v;
            const bool all_three = n.rd5 != 0 && n.v64 != 0 && n.rd3 != 0;
            if (all_three) {
                v = (n.count46 == 0x40 ? 1u : 0u) | 0x5a;
            } else if (R<u64>(node + offsetof(SkinnedItem, extra_constants)) == 0 || n.b74) {
                if (n.b74) {
                    if (n.b75) {
                        if (n.v180 == 0) {
                            v = (o35set ? 2u : 0u) + 0x4d;
                            if (n.count46 == 0x40) {
                                v = (o35set ? 2u : 0u) + 0x4e;
                            }
                        } else {
                            v = (o35set ? 2u : 0u) + 0x51;
                            if (n.count46 == 0x40) {
                                v = (o35set ? 2u : 0u) + 0x52;
                            }
                        }
                    } else {
                        v = 0x4c;
                        if (n.count46 != 0x40) {
                            v = (flag54 ? 1u : 0u) | 0x4a;
                        }
                    }
                } else if (n.count46 == 0x40) {
                    v = 0x49;
                    if (!flag54) {
                        u32 high = (n.v60 != 0 ? 1u : 0u) + 0x58;
                        v = (n.v60 != 0 ? 1u : 0u) | 0x56;
                        if (n.v180 != 0) {
                            v = high;
                        }
                    }
                } else {
                    v = 0x48;
                    if (!flag54) {
                        v = n.v60 != 0 ? 0x55u : 0x47u;
                    }
                }
                (void)o5set;
            } else {
                const u32 high = (n.v60 != 0 ? 1u : 0u) + 0x5e;
                v = (n.v60 != 0 ? 1u : 0u) | 0x5c;
                if (n.v180 != 0) {
                    v = high;
                }
            }
            n.variant = v;
            if (R<u64>(p.device + offsetof(RenderDevice, compute_shaders) + u64{v} * sizeof(ShaderSlot)) == 0) {
                p.Decline("shader variant not loaded");
            }
        }
        p.nodes.push_back(n);
    }
    if (guard >= 100000) {
        p.Decline("node list unreadable");
    }
    // pass 3: the normals
    p.run_normals = !p.async && R<u32>(p.camera + offsetof(SkinCamera, normals_wanted)) != 0;
    if (p.run_normals) {
        for (SkinNode& n : p.nodes) {
            const u64 node = n.node;
            if (R<u64>(node + offsetof(SkinnedItem, texture_settings)) != 0 && (R<u8>(node + offsetof(SkinnedItem, object_flags)) & 8) != 0) {
                const u64 object = R<u64>(node + offsetof(SkinnedItem, other_target_mesh));
                if (object != 0) {
                    n.normals = true;
                    n.normals_rd = R<u64>(object + offsetof(GpuBufferObject, buffer));
                    if (n.normals_rd == 0) {
                        p.Decline("mesh render data not created yet (the skinning loop creates it at first use)");
                    } else if (R<u64>(n.normals_rd + offsetof(MeshBufferHolder, buffers)) == 0) {
                        p.Decline("render data without its inner object");
                    }
                }
            }
        }
        for (const u32 offset : {u32{offsetof(RenderDevice, compute_shaders[68].shader)}, u32{offsetof(RenderDevice, compute_shaders[69].shader)}, u32{offsetof(RenderDevice, compute_shaders[70].shader)}}) {
            if (R<u64>(p.device + offset) == 0) {
                p.Decline("normal shader not loaded");
            }
        }
    }
    p.scanned = true;
}

/// The 4x4 inverse the loop makes of a node's matrix (node + 0xb0, row major) with the engine's own order of operations (read off the disassembly: cofactors as `(a*b - c*d) + e*f` per lane,
/// scaled by 1 / determinant with alternating signs); a determinant under 1e-5 gives the engine's constant block. `out` is 16 floats (S + 0xe0 .. 0x11f).
void SkinInverse(u64 node, float* out) {
    const float m00 = R<float>(node + offsetof(SkinnedItem, matrix[0])), m01 = R<float>(node + offsetof(SkinnedItem, matrix[1])), m02 = R<float>(node + offsetof(SkinnedItem, matrix[2])), m03 = R<float>(node + offsetof(SkinnedItem, matrix[3]));
    const float m10 = R<float>(node + offsetof(SkinnedItem, matrix[4])), m11 = R<float>(node + offsetof(SkinnedItem, matrix[5])), m12 = R<float>(node + offsetof(SkinnedItem, matrix[6])), m13 = R<float>(node + offsetof(SkinnedItem, matrix[7]));
    const float m20 = R<float>(node + offsetof(SkinnedItem, matrix[8])), m21 = R<float>(node + offsetof(SkinnedItem, matrix[9])), m22 = R<float>(node + offsetof(SkinnedItem, matrix[10])), m23 = R<float>(node + offsetof(SkinnedItem, matrix[11]));
    const float m30 = R<float>(node + offsetof(SkinnedItem, matrix[12])), m31 = R<float>(node + offsetof(SkinnedItem, matrix[13])), m32 = R<float>(node + offsetof(SkinnedItem, matrix[14])), m33 = R<float>(node + offsetof(SkinnedItem, matrix[15]));
    const float a1 = m13 * m02 - m12 * m03;
    const float a2 = m23 * m02 - m22 * m03;
    const float x = m33 * m02 - m32 * m03;
    const float a3 = m23 * m12 - m22 * m13;
    const float b3 = m33 * m12 - m32 * m13;
    const float a5 = m33 * m22 - m32 * m23;
    const float c0 = (m11 * a5 - m21 * b3) + m31 * a3;
    const float c1 = (m31 * a2 - m21 * x) + m01 * a5;
    const float c2 = (m31 * a1 - m11 * x) + m01 * b3;
    const float c3 = (m21 * a1 - m11 * a2) + m01 * a3;
    const float sum_a = c2 * m20 + c0 * m00;
    const float sum_b = c1 * m10 + c3 * m30;
    const float det = sum_a - sum_b;
    const float abs_det = 0.0f < det ? det : sum_b - sum_a;
    const float threshold = R<float>(Global(At::Number1EMinus05_19));
    if (!(threshold < abs_det)) {
        std::memcpy(out, reinterpret_cast<const void*>(Global(At::SkinIdentityHead)), sizeof(Float4) * 2);      // S + 0xe0
        std::memcpy(out + 8, reinterpret_cast<const void*>(Global(At::SkinIdentityTail)), sizeof(Float4) * 2); // S + 0x100
        return;
    }
    const float e1 = m11 * m00 - m01 * m10;
    const float e2 = m21 * m00 - m20 * m01;
    const float e3 = m31 * m00 - m30 * m01;
    const float e4 = m10 * m21 - m20 * m11;
    const float e5 = m10 * m31 - m30 * m11;
    const float e6 = m20 * m31 - m30 * m21;
    const float c4 = (m10 * a5 - m20 * b3) + m30 * a3;
    const float c5 = (m00 * a5 - m20 * x) + m30 * a2;
    const float c6 = (m00 * b3 - m10 * x) + m30 * a1;
    const float c7 = (m00 * a3 - m10 * a2) + m20 * a1;
    const float d0 = (e6 * m13 + e4 * m33) - e5 * m23;
    const float d1 = (e6 * m03 + e2 * m33) - e3 * m23;
    const float d2 = (e5 * m03 + e1 * m33) - e3 * m13;
    const float d3 = (e4 * m03 + e1 * m23) - e2 * m13;
    const float d4 = (e6 * m12 + e4 * m32) - e5 * m22;
    const float d5 = (e6 * m02 + e2 * m32) - e3 * m22;
    const float d6 = (e5 * m02 + e1 * m32) - e3 * m12;
    const float d7 = (e4 * m02 + e1 * m22) - e2 * m12;
    const float r = R<float>(Global(At::Number1_24)) / det;
    const float n = -r;
    out[0] = r * c0;
    out[1] = n * c1;
    out[2] = r * c2;
    out[3] = n * c3;
    out[4] = n * c4;
    out[5] = r * c5;
    out[6] = n * c6;
    out[7] = r * c7;
    out[8] = r * d0;
    out[9] = d1 * n;
    out[10] = r * d2;
    out[11] = d3 * n;
    out[12] = d4 * n;
    out[13] = r * d5;
    out[14] = d6 * n;
    out[15] = r * d7;
}

void GenerateSkin(Target& t, const SkinPlan& p) {
    const u64 device = p.device, S_live = p.system;
    const u64 ctx = p.ctx;
    // the system object: live, the loop's own; verify, a private copy of the first 0x400 bytes (its staging area is written by the loop)
    std::array<u8, 0x400> shadow_system{};
    u8* sb = reinterpret_cast<u8*>(S_live);
    if (!t.live) {
        std::memcpy(shadow_system.data(), reinterpret_cast<const void*>(S_live), shadow_system.size());
        sb = shadow_system.data();
    }
    const auto sget = [&]<class T>(u32 offset) { T v; std::memcpy(&v, sb + offset, sizeof(T)); return v; };
    const auto sput = [&]<class T>(u32 offset, T value) { std::memcpy(sb + offset, &value, sizeof(T)); };
    const auto sput_from = [&](u32 offset, u64 source, u32 bytes) { std::memcpy(sb + offset, reinterpret_cast<const void*>(source), bytes); };
    // the ring index and the bone matrices
    const s32 old_index = sget.template operator()<s32>(offsetof(SkinSystem, ring_index));
    const s32 index = (old_index + 1) % 4;
    if (t.live) {
        W<s32>(S_live + offsetof(SkinSystem, ring_index), index);
    }
    const u64 ring_memory = R<u64>(R<u64>(S_live + u64{static_cast<u32>(index)} * 8) + offsetof(MappedBuffer, data));
    if (t.live) {
        u32 offset = 0;
        for (const SkinNode& n : p.nodes) {
            if (n.active) {
                std::memcpy(reinterpret_cast<void*>(ring_memory + u64{offset} * sizeof(Matrix)), reinterpret_cast<const void*>(R<u64>(n.node + offsetof(SkinnedItem, matrices))), u64{R<u32>(n.node + offsetof(SkinnedItem, matrix_count))} * sizeof(Matrix));
                offset += R<u32>(n.node + offsetof(SkinnedItem, matrix_count));
            }
        }
    }
    const std::array<u64, 3> cb_array{R<u64>(S_live + offsetof(SkinSystem, constant_buffer)), R<u64>(S_live + offsetof(SkinSystem, matrix_constant_buffer)), R<u64>(S_live + offsetof(SkinSystem, extra_constant_buffer))};
    const u32 set_shader_offset = p.async ? u32{offsetof(AsyncContext, compute_shader)} : u32{offsetof(GraphicsContext, compute_shader)}, cb_table = p.async ? u32{offsetof(AsyncContext, constant_buffers[0])} : u32{offsetof(GraphicsContext, compute_constant_buffers[0])}, srv_table = p.async ? u32{offsetof(AsyncContext, compute_inputs[0])} : u32{offsetof(GraphicsContext, compute_shader_views[0])}, uav_table = p.async ? u32{offsetof(AsyncContext, compute_outputs[0])} : u32{offsetof(GraphicsContext, compute_write_views[0])};
    const auto update_subresource = [&](u64 buffer, u32 source_offset, u32 bytes) {
        if (t.live) {
            {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64)>(NativeGuest::Vcall(ctx, offsetof(ContextFunctions, update_buffer)))(ctx, buffer, 0, 0, S_live + source_offset, 0, 0);
            }
        } else {
            std::vector<u8> block(bytes);
            std::memcpy(block.data(), sb + source_offset, bytes);
            t.blocks.push_back({S_live + source_offset, std::move(block)});
        }
    };
    const auto dispatch = [&](u32 x, bool fenced, u64 site) {
        if (t.live) {
            NativeDraw::IssueDispatch(ctx, x, 1, 1, fenced, site, p.async);
        } else {
            t.marks.push_back({t.arena.size(), p.async ? 4u : 3u, x, 1, 1, t.Get<u64>(set_shader_offset), 0});
            t.marks.back().blocks = std::move(t.blocks);
            t.blocks.clear();
            t.marks.back().flag_source = p.context_global + offsetof(GameApp, scaled_step);
            t.marks.back().flag_block = S_live + offsetof(SkinSystem, constants);
        }
        ++t.draws;
    };
    const auto flush_wait = [&] {
        if (t.live) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(NativeGuest::Vcall(ctx, offsetof(ContextFunctions, wait_for_dispatches)))(ctx);
        }
    };
    const auto set_cb = [&](u32 start, u32 count, const u64* values) { t.Put(cb_table + start * 8, values, count * 8); };
    const auto set_srv = [&](u32 start, u32 count, const u64* values) { t.Put(srv_table + start * 8, values, count * 8); };
    const auto set_uav = [&](u32 start, u32 count, const u64* values) {
        t.Put(uav_table + start * 8, values, count * 8);
        if (p.async && t.live) {
            for (u32 i = 0; i < count; ++i) {
                if (values[i] != 0) {
                    W<u32>(values[i] + offsetof(GpuOutputView, count), 0xffffffffu); // the async context resets the counter index of every view it is given (no counter array)
                }
            }
        }
    };
    const auto set_shader = [&](u64 shader) { t.Set<u64>(set_shader_offset, shader); };
    // pass 2: one dispatch per object
    u32 matrix_offset = 0;
    const float one_e5 = R<float>(Global(At::Number1EMinus05_19));
    for (const SkinNode& n : p.nodes) {
        if (!n.active) {
            continue;
        }
        const u64 node = n.node;
        set_shader(R<u64>(device + offsetof(RenderDevice, compute_shaders) + u64{n.variant} * sizeof(ShaderSlot)));
        if (n.b70) {
            u32 dwords = R<u32>(node + offsetof(SkinnedItem, extra_constant_count));
            if (dwords > 0x3f) {
                dwords = 0x40;
            }
            sput_from(offsetof(SkinSystem, extra_constants[0]), R<u64>(node + offsetof(SkinnedItem, extra_constants)), dwords << 2);
            update_subresource(cb_array[2], offsetof(SkinSystem, extra_constants[0]), std::min<u32>(R<u32>(cb_array[2] + offsetof(ConstantBuffer, byte_count)), 0x100));
        }
        if (p.view == 0) {
            const u64 cam = p.camera_object;
            const float f2 = R<float>(cam + offsetof(SceneCamera, position[0])), f3 = R<float>(cam + offsetof(SceneCamera, position[2])), f77 = -R<float>(cam + offsetof(SceneCamera, position[1]));
            sput.template operator()<float>(offsetof(SkinSystem, constants.camera_position[0]), (f77 * R<float>(node + offsetof(SkinnedItem, matrix[1])) - f2 * R<float>(node + offsetof(SkinnedItem, matrix[0]))) - f3 * R<float>(node + offsetof(SkinnedItem, matrix[2])));
            sput.template operator()<float>(offsetof(SkinSystem, constants.camera_position[1]), (f77 * R<float>(node + offsetof(SkinnedItem, matrix[5])) - f2 * R<float>(node + offsetof(SkinnedItem, matrix[4]))) - f3 * R<float>(node + offsetof(SkinnedItem, matrix[6])));
            sput.template operator()<float>(offsetof(SkinSystem, constants.camera_position[2]), (f77 * R<float>(node + offsetof(SkinnedItem, matrix[9])) - f2 * R<float>(node + offsetof(SkinnedItem, matrix[8]))) - f3 * R<float>(node + offsetof(SkinnedItem, matrix[10])));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.camera_position[3]), 0x3f800000u);
            sput_from(offsetof(SkinSystem, constants.view_row[0]), cam + offsetof(SceneCamera, shader_row[0]), 16);
        } else {
            const u64 view = p.view;
            sput_from(offsetof(SkinSystem, constants.projection[0]), view + offsetof(RenderView, projection), 64);
            sput.template operator()<u32>(offsetof(SkinSystem, constants.camera_position[0]), R<u32>(view + offsetof(RenderView, forward[0])) ^ 0x80000000u);
            sput.template operator()<u32>(offsetof(SkinSystem, constants.camera_position[1]), R<u32>(view + offsetof(RenderView, forward[1])) ^ 0x80000000u);
            sput.template operator()<u32>(offsetof(SkinSystem, constants.camera_position[2]), R<u32>(view + offsetof(RenderView, forward[2])) ^ 0x80000000u);
            sput.template operator()<u32>(offsetof(SkinSystem, constants.camera_position[3]), R<u32>(view + offsetof(RenderView, forward[3])));
            sput_from(offsetof(SkinSystem, constants.view_row[0]), view + offsetof(RenderView, camera_position), 16);
        }
        sput_from(offsetof(SkinSystem, constants.camera_row[0]), p.camera + offsetof(SkinCamera, shader_row[0]), 16);
        sput.template operator()<u32>(offsetof(SkinSystem, constants.first_vertex), R<u32>(node + offsetof(SkinnedItem, first_vertex)));
        sput.template operator()<u32>(offsetof(SkinSystem, constants.matrix_count), R<u32>(node + offsetof(SkinnedItem, matrix_count)));
        sput.template operator()<u32>(offsetof(SkinSystem, constants.first_matrix), matrix_offset);
        sput.template operator()<u32>(offsetof(SkinSystem, constants.time_moves), !(R<float>(p.context_global + offsetof(GameApp, scaled_step)) < one_e5) ? 1u : 0u);
        const u64 camera_flags = R<u64>(p.camera + offsetof(SkinCamera, camera_flags));
        sput.template operator()<u32>(offsetof(SkinSystem, constants.camera_flags[0]), static_cast<u32>(camera_flags));
        sput.template operator()<u32>(offsetof(SkinSystem, constants.camera_flags[1]), static_cast<u32>(camera_flags >> 32));
        sput.template operator()<u64>(offsetof(SkinSystem, constants.zero[0]), 0);
        sput_from(offsetof(SkinSystem, constants.last_row[0]), node + offsetof(SkinnedItem, last_row[0]), 16);
        sput_from(offsetof(SkinSystem, constants.matrix[0]), node + offsetof(SkinnedItem, matrix), 64);
        {
            std::array<float, 16> inverse{};
            SkinInverse(node, inverse.data());
            std::memcpy(sb + offsetof(SkinSystem, constants.inverse_matrix[0]), inverse.data(), 64);
        }
        if (const u64 holder = R<u64>(node + offsetof(SkinnedItem, texture_settings)); holder != 0) {
            sput.template operator()<float>(offsetof(SkinSystem, constants.inverse_texture_scale), 1.0f / R<float>(holder + offsetof(SkinTextureSettings, scale)));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_word), R<u32>(holder + offsetof(SkinTextureSettings, words[0])));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_zero), 0);
            sput.template operator()<u32>(offsetof(SkinSystem, constants.other_texture_word), R<u32>(holder + offsetof(SkinTextureSettings, words[1])));
            sput_from(offsetof(SkinSystem, constants.texture_row[0]), node + offsetof(SkinnedItem, texture_row[0]), 16);
            const u64 w80 = R<u64>(node + offsetof(SkinnedItem, texture_words[0])), w88 = R<u64>(node + offsetof(SkinnedItem, texture_words[1]));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_words[0]), static_cast<u32>(w80));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_words[1]), static_cast<u32>(w80 >> 32));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_words[2]), static_cast<u32>(w88));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_words[3]), R<u32>(holder + offsetof(SkinTextureSettings, last_word)));
            sput_from(offsetof(SkinSystem, constants.other_texture_row[0]), node + offsetof(SkinnedItem, other_texture_row[0]), 16);
            const u64 h40 = R<u64>(holder + offsetof(SkinTextureSettings, paired_words)), h58 = R<u64>(holder + offsetof(SkinTextureSettings, other_paired_words));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_pairs[0]), static_cast<u32>(h40));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_pairs[1]), static_cast<u32>(h58));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_pairs[2]), static_cast<u32>(h40 >> 32));
            sput.template operator()<u32>(offsetof(SkinSystem, constants.texture_pairs[3]), static_cast<u32>(h58 >> 32));
        }
        sput.template operator()<u32>(offsetof(SkinSystem, constants.extra_word), R<u32>(node + offsetof(SkinnedItem, extra_word)));
        sput.template operator()<u64>(offsetof(SkinSystem, constants.zero_at_end[0]), 0);
        sput.template operator()<u32>(offsetof(SkinSystem, constants.zero_at_end[2]), 0);
        update_subresource(cb_array[0], offsetof(SkinSystem, constants.first_vertex), std::min<u32>(R<u32>(cb_array[0] + offsetof(ConstantBuffer, byte_count)), SkinBlockBytes));
        matrix_offset += R<u32>(node + offsetof(SkinnedItem, matrix_count));
        set_cb(0, 3, cb_array.data());
        // the views and the targets
        std::array<u64, 11> srv{};
        srv[0] = R<u64>(n.v20 + offsetof(GpuBuffer, input_view));
        srv[1] = R<u64>(n.rd8 + offsetof(GpuBuffer, input_view));
        srv[2] = R<u64>(S_live + offsetof(SkinSystem, ring_views) + u64{static_cast<u32>(index)} * 8);
        srv[3] = n.v64 != 0 ? R<u64>(n.v64 + offsetof(GpuBuffer, input_view)) : 0;
        srv[4] = n.v59 != 0 ? R<u64>(n.v59 + offsetof(GpuBuffer, input_view)) : 0;
        if (const u64 holder = R<u64>(node + offsetof(SkinnedItem, texture_settings)); holder != 0) {
            const u64 data = HandleLookup(device, R<u64>(holder + offsetof(SkinTextureSettings, texture)));
            srv[5] = R<u64>(data + offsetof(GpuTexture, shader_view));
        }
        srv[6] = n.v63 != 0 ? R<u64>(n.v63 + offsetof(GpuBuffer, input_view)) : 0;
        srv[7] = n.rd35 != 0 ? R<u64>(n.rd35 + offsetof(GpuBuffer, input_view)) : 0;
        srv[8] = n.b70 ? n.v_a0 : 0;
        srv[9] = n.v180 != 0 ? R<u64>(n.v180 + offsetof(GpuBuffer, input_view)) : 0;
        srv[10] = n.v60 != 0 ? R<u64>(n.v60 + offsetof(GpuBuffer, input_view)) : 0;
        set_srv(4, 11, srv.data());
        std::array<u64, 8> uav{};
        uav[0] = R<u64>(n.v21 + offsetof(GpuBuffer, write_view));
        uav[2] = n.has_object4 ? R<u64>(n.v66 + offsetof(GpuBuffer, write_view)) : 0;
        uav[3] = n.rd5 != 0 ? R<u64>(n.rd5 + offsetof(GpuBuffer, write_view)) : 0;
        uav[5] = n.v69 != 0 ? R<u64>(n.v69 + offsetof(GpuBuffer, write_view)) : 0;
        uav[6] = n.b70 ? R<u64>(n.v50 + offsetof(GpuBuffer, write_view)) : 0;
        uav[7] = n.v65 != 0 ? R<u64>(n.v65 + offsetof(GpuBuffer, write_view)) : 0;
        set_uav(0, 8, uav.data());
        dispatch((R<u32>(node + offsetof(SkinnedItem, vertex_count)) + 0x3f) >> 6, false, At::AfterSkinDispatch);
    }
    flush_wait();
    {
        const std::array<u64, 11> zeros{};
        set_srv(0, 4, zeros.data());
        set_srv(4, 11, zeros.data());
        set_uav(0, 8, zeros.data());
        set_cb(0, 3, zeros.data());
        set_shader(0);
    }
    // pass 3
    if (p.run_normals) {
        for (const SkinNode& n : p.nodes) {
            if (!n.normals) {
                continue;
            }
            const u64 node = n.node;
            const u64 object = R<u64>(node + offsetof(SkinnedItem, other_target_mesh));
            const u64 rd = n.normals_rd;
            const u64 w38 = R<u64>(node + offsetof(SkinnedItem, first_index));
            const u32 triangles = static_cast<u32>(w38 >> 32), vertices = R<u32>(node + offsetof(SkinnedItem, vertex_count));
            sput.template operator()<u32>(offsetof(SkinSystem, index_start), static_cast<u32>(w38));
            sput.template operator()<u32>(offsetof(SkinSystem, index_start_high), 0);
            const u64 cb360 = R<u64>(S_live + offsetof(SkinSystem, normal_constant_buffer));
            update_subresource(cb360, offsetof(SkinSystem, index_start), std::min<u32>(R<u32>(cb360 + offsetof(ConstantBuffer, byte_count)), 0x10));
            set_cb(0, 1, &cb360);
            const u64 uav380 = R<u64>(S_live + offsetof(SkinSystem, normal_write_view));
            set_uav(0, 1, &uav380);
            set_shader(R<u64>(device + offsetof(RenderDevice, compute_shaders[68].shader)));
            const u32 groups = (vertices + 0x3f) >> 6;
            dispatch(groups, true, At::AfterSkinClear);
            const u64 inner = R<u64>(rd + offsetof(MeshBufferHolder, buffers));
            const std::array<u64, 2> srv_a{R<u64>(R<u64>(R<u64>(inner + offsetof(GpuBuffers, index_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view)), R<u64>(R<u64>(R<u64>(inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view))};
            set_srv(0, 2, srv_a.data());
            set_shader(R<u64>(device + offsetof(RenderDevice, compute_shaders[69].shader)));
            dispatch(((triangles / 3) + 0x3f) >> 6, true, At::AfterSkinCalculate);
            const u64 zero = 0;
            set_uav(0, 1, &zero);
            const std::array<u64, 2> srv_b{R<u64>(S_live + offsetof(SkinSystem, normal_input_view)), 0};
            set_srv(0, 2, srv_b.data());
            const u64 uav_normal = R<u64>(R<u64>(R<u64>(inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, write_view));
            set_uav(0, 1, &uav_normal);
            set_shader(R<u64>(device + offsetof(RenderDevice, compute_shaders[70].shader)));
            dispatch(groups, true, At::AfterSkinNormalize);
            set_uav(0, 1, &zero);
            const std::array<u64, 2> srv_c{};
            set_srv(0, 2, srv_c.data());
            (void)object;
        }
        flush_wait();
        const std::array<u64, 11> zeros{};
        set_srv(0, 11, zeros.data());
        set_uav(0, 8, zeros.data());
        const u64 zero = 0;
        set_cb(0, 1, &zero);
        set_shader(0);
    }
}

struct SConfig {
    bool on{false};
};
const SConfig& SCfg() {
    static const SConfig config = [] {
        SConfig c;
        c.on = Core::Diag::On("TLG_SKIN_GEN", true); // TLG_SKIN_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct SStats {
    ViewStats v;
    u64 eligible{0};
    u64 loops_without_work{0};
};
SStats& SS() {
    static SStats stats;
    return stats;
}

struct WetPlan {
    bool scanned{false};
    bool no_work{false};
    bool async{false};
    std::vector<const char*> reasons;
    u64 system{0}, ctx{0}, scene{0}, device{0}, context_global{0};
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct WetScanArgs {
    WetPlan* plan;
};

constexpr u32 WetSystemsMax = 64, WetJobsMax = 4096;

void ScanWet(WetScanArgs& a) {
    WetPlan& p = *a.plan;
    const u64 Wsys = p.system;
    p.scanned = true;
    p.device = R<u64>(Global(At::RenderDevice));
    p.context_global = R<u64>(Global(At::App));
    if (R<s32>(Wsys + offsetof(WetSystemList, update_wanted)) == 0 || !(1e-5f <= R<float>(p.context_global + offsetof(GameApp, scaled_step)))) {
        p.no_work = true; // the function does nothing
        return;
    }
    if (p.device == 0 || p.context_global == 0) {
        p.Decline("no device");
        return;
    }
    // the context the system is called with is one of the frame's contexts, not always the device's current one: its class (graphics or async compute) is its vtable
    const u64 graphics = R<u64>(p.device + offsetof(RenderDevice, context));
    const u64 asc_holder = R<u64>(p.device + offsetof(RenderDevice, graphics_device));
    const u64 asc = asc_holder != 0 ? R<u64>(asc_holder + offsetof(GraphicsDevice, async_context)) : 0;
    const u64 vtable = R<u64>(p.ctx);
    if (graphics != 0 && vtable == R<u64>(graphics)) {
        p.async = false;
    } else if (asc != 0 && vtable == R<u64>(asc)) {
        p.async = true;
    } else {
        static std::atomic<u32> logged{0};
        if (logged.fetch_add(1) < 3) {
            TLG_LOG(GEN, Warn, "wet: context {:#x} (vtable {:#x}), graphics {:#x} (vtable {:#x}), async {:#x}", p.ctx, vtable, graphics, graphics != 0 ? R<u64>(graphics) : 0, asc);
        }
        p.Decline("a device context the generator does not know");
        return;
    }
    if (R<u64>(Wsys + offsetof(WetSystemList, step_constant_buffer)) == 0) {
        p.Decline("the wet system's constant buffer is not created");
        return;
    }
    const u32 count = R<u32>(Wsys + offsetof(WetSystemList, systems.count));
    const u64 systems = R<u64>(Wsys + offsetof(WetSystemList, systems.data));
    if (count > WetSystemsMax || (count != 0 && systems == 0)) {
        p.Decline("the system list is not plausible");
        return;
    }
    const u64 def = R<u64>(R<u64>(p.context_global + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object));
    const u64 water = R<u64>(p.scene + offsetof(FrameData, particle_index_buffer));
    const bool water_on = water != 0 && R<s32>(water + offsetof(GpuBufferObject, used_count)) != 0;
    if (water_on && R<u64>(water + offsetof(GpuBufferObject, buffer)) == 0) {
        p.Decline("render data not created yet (the wet loop creates it at first use)");
    }
    const auto has_rd = [&](u64 object) { return object != 0 && R<u64>(object + offsetof(GpuBufferObject, buffer)) != 0; };
    for (u32 i = 0; i < count; ++i) {
        const u64 s = R<u64>(systems + i * 8);
        if (s == 0) {
            p.Decline("the system list is not plausible");
            return;
        }
        if (R<s32>(s + offsetof(WetSystem, active)) == 0) {
            continue;
        }
        if (R<u64>(s + offsetof(WetSystem, intersect_constant_buffer)) == 0 || R<u64>(s + offsetof(WetSystem, force_constant_buffer)) == 0) {
            p.Decline("a system's constant buffer is not created");
            return;
        }
        if (R<s32>(s + offsetof(WetSystem, jobs_wanted)) == 0) {
            continue;
        }
        const u32 jobs = R<u32>(s + offsetof(WetSystem, jobs.count));
        const u64 list = R<u64>(s + offsetof(WetSystem, jobs.data));
        if (jobs > WetJobsMax || (jobs != 0 && list == 0)) {
            p.Decline("the job list is not plausible");
            return;
        }
        const bool readback = (R<u32>(s + offsetof(WetSystem, readback_flags)) & 4) != 0;
        if (readback) {
            // the CPU readback (CopyResource, Map, memcpy, Unmap) is written in GenerateWet but no scene of the regression set asks for it, so it has never been verified: the engine keeps it
            Core::RareEvents::Note("wet_cpu_readback", fmt::format("wet system {:#x}, flags {:#x}, {} jobs: the generator declined, the engine's loop did the readback", s, R<u32>(s + offsetof(WetSystem, readback_flags)), jobs));
            p.Decline("a CPU readback is pending (the engine's loop does it until the generator's is verified)");
            return;
        }
        for (u32 j = 0; j < jobs; ++j) {
            const u64 e = list + u64{j} * sizeof(WetJob);
            const u64 object = R<u64>(e);
            if (object == 0) {
                p.Decline("a job without its object");
                return;
            }
            const u64 x = R<u64>(object + offsetof(GpuBuffers, vertex_object));
            const u64 y = R<u64>(ItemAt<u64>(R<u64>(object + offsetof(GpuBuffers, streams)), StreamNumber::Wetness));
            if (!has_rd(x) || !has_rd(y)) {
                p.Decline("render data not created yet (the wet loop creates it at first use)");
                return;
            }
            if (R<u32>(object + offsetof(GpuBuffers, extra_object_count)) > 0xd) {
                const u64 c = R<u64>(ItemAt<u64>(R<u64>(object + offsetof(GpuBuffers, streams)), StreamNumber::OtherWetness));
                if (c != def && c != 0) {
                    if (!has_rd(c)) {
                        p.Decline("render data not created yet (the wet loop creates it at first use)");
                        return;
                    }
                    if (readback) {
                        const u64 staging = R<u64>(e + offsetof(WetJob, staging_buffer));
                        if (staging == 0 || R<u64>(e + offsetof(WetJob, destination)) == 0) {
                            p.Decline("the readback destination is not allocated yet (the wet loop allocates it at first use)");
                            return;
                        }
                        if (!has_rd(staging)) {
                            p.Decline("render data not created yet (the wet loop creates it at first use)");
                            return;
                        }
                    }
                }
            }
        }
    }
}

/// The ticket the engine's ReaderLock takes on a system (+ 0x250): the counter moves only while its high half is zero.
void WetTicketAcquire(u64 address) {
    auto* word = reinterpret_cast<std::atomic<u32>*>(address);
    for (u32 spin = 0;; ++spin) {
        u32 expected = word->load(std::memory_order_relaxed) & 0xffffu;
        if (word->compare_exchange_strong(expected, (expected & 0xffffu) + 1u, std::memory_order_acq_rel)) {
            return;
        }
        if (spin > 64) {
            SwitchToThread();
        }
    }
}

/// A lock word the engine spins on (0 free, 1 taken): the wet system's (+ 0x70) and the job lists' (+ 0x1b4, SkinSetSettle).
void WetLockAcquire(u64 address) {
    auto* word = reinterpret_cast<std::atomic<s32>*>(address);
    for (u32 spin = 0;; ++spin) {
        s32 expected = 0;
        if (word->compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            return;
        }
        if (spin > 64) {
            SwitchToThread();
        }
    }
}

void WetLockRelease(u64 address) {
    auto* word = reinterpret_cast<std::atomic<s32>*>(address);
    s32 expected = 1;
    word->compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
}

std::atomic<u64> wet_skipped_jobs{0};
std::array<std::atomic<u64>, 4> wet_dispatches{}; // by phase: elapse, intersect, force; and the readbacks done

/// The blocks of the wet loop as functions of the engine's objects, so the verify run can build them again when it compares (the objects are rewritten by the game's thread).
void WetBuildStep(u64 s, u64 G, std::array<u8, sizeof(WetStepConstants)>& block) {
    block = {};
    const u32 step = R<u32>(s + offsetof(WetSystem, step_number));
    const u32 time = R<u32>(G + offsetof(GameApp, scaled_step));
    std::memcpy(block.data() + offsetof(WetStepConstants, step_number), &step, 4);
    std::memcpy(block.data() + offsetof(WetStepConstants, frame_step), &time, 4);
}

void WetBuildIntersect(u64 s, u64 P, u64 object, u64 B, std::array<u8, sizeof(WetIntersectConstants)>& block) {
    block = {};
    // WetSystem.intersect_constants
    const auto put32 = [&](u32 at, u32 v) { std::memcpy(block.data() + at, &v, 4); };
    const auto putf = [&](u32 at, float v) { std::memcpy(block.data() + at, &v, 4); };
    const auto put64 = [&](u32 at, u64 v) { std::memcpy(block.data() + at, &v, 8); };
    const auto Pf = [&](u32 cell) { return R<float>(P + offsetof(WetPlacement, matrix[0]) + cell * sizeof(float)); };
    const auto Bf = [&](u32 o) { return R<float>(B + o); };
    const u64 c1c0 = R<u64>(s + offsetof(WetSystem, paired_words));
    put32(offsetof(WetIntersectConstants, step_word), R<u32>(s + offsetof(WetSystem, step_word)));
    putf(offsetof(WetIntersectConstants, fade_share), NativeFrameRates::WetFadeShare(std::bit_cast<float>(static_cast<u32>(c1c0))));
    put32(offsetof(WetIntersectConstants, paired_word), static_cast<u32>(c1c0 >> 32));
    put64(offsetof(WetIntersectConstants, zero[0]), 0);
    put64(offsetof(WetIntersectConstants, zero[2]), 0);
    put32(offsetof(WetIntersectConstants, zero[4]), 0);
    putf(offsetof(WetIntersectConstants, inverse_size[0]), 1.0f / R<float>(object + offsetof(WetSurface, size[0])));
    putf(offsetof(WetIntersectConstants, inverse_size[1]), 1.0f / R<float>(object + offsetof(WetSurface, size[1])));
    put32(offsetof(WetIntersectConstants, surface_words[0]), R<u32>(object + offsetof(WetSurface, first_word)));
    put32(offsetof(WetIntersectConstants, surface_words[1]), R<u32>(object + offsetof(WetSurface, second_word)));
    // the four rows of the object's matrix and the system's two 4x4 factors, in the engine's operation order
    float row[4][4];
    for (u32 r = 0; r < 4; ++r) {
        for (u32 c = 0; c < 4; ++c) {
            row[r][c] = Bf(offsetof(WetBoxRecord, matrix[0]) + r * u32{sizeof(Float4)} + c * 4);
        }
    }
    const float P70 = Pf(0), P74 = Pf(1), P78 = Pf(2), P7c = Pf(3), P80 = Pf(4), P84 = Pf(5), P88 = Pf(6), P8c = Pf(7), P90 = Pf(8), P94 = Pf(9),
                P98 = Pf(10), P9c = Pf(11), Pa0 = Pf(12), Pa4 = Pf(13), Pa8 = Pf(14), Pac = Pf(15);
    // the engine adds the four products as (row 1 + row 0) + (row 2 + row 3) (read off the disassembly: ymm lanes and scalar chains, not the decompiler's left to right sum)
    const auto tree = [](float r1, float r0, float r2, float r3) { return (r1 + r0) + (r2 + r3); };
    for (u32 c = 0; c < 4; ++c) {
        putf(offsetof(WetIntersectConstants, matrix[0]) + c * 4, tree(row[1][c] * P74, row[0][c] * P70, row[2][c] * P78, row[3][c] * P7c));
        putf(offsetof(WetIntersectConstants, matrix[4]) + c * 4, tree(P84 * row[1][c], P80 * row[0][c], P88 * row[2][c], P8c * row[3][c]));
    }
    const float Pm[4][2] = {{P94, P90}, {P98, P9c}, {Pa4, Pa0}, {Pa8, Pac}};
    for (u32 c = 0; c < 4; ++c) {
        putf(offsetof(WetIntersectConstants, matrix[8]) + c * 4, tree(P94 * row[1][c], P90 * row[0][c], P98 * row[2][c], P9c * row[3][c]));
        putf(offsetof(WetIntersectConstants, matrix[12]) + c * 4, tree(Pa4 * row[1][c], Pa0 * row[0][c], Pa8 * row[2][c], Pac * row[3][c]));
    }
    (void)Pm;
    for (u32 k = 0; k < 4; ++k) {
        put64(offsetof(WetIntersectConstants, paired_words[0]) + k * 8, R<u64>(B + offsetof(WetBoxRecord, paired_words[0]) + k * 8));
        put64(offsetof(WetIntersectConstants, other_paired_words[0]) + k * 8, R<u64>(B + offsetof(WetBoxRecord, other_paired_words[0]) + k * 8));
    }
    put32(offsetof(WetIntersectConstants, box_words[0]), R<u32>(B + offsetof(WetBoxRecord, first_word)));
    put32(offsetof(WetIntersectConstants, box_words[1]), R<u32>(B + offsetof(WetBoxRecord, second_word)));
    put32(offsetof(WetIntersectConstants, box_words[2]), R<u32>(B + offsetof(WetBoxRecord, third_word)));
    put32(offsetof(WetIntersectConstants, box_words[3]), R<u32>(B + offsetof(WetBoxRecord, fourth_word)));
}

void WetBuildForce(u64 s, u64 P, u64 water, std::array<u8, sizeof(WetForceConstants)>& block) {
    block = {};
    // WetSystem.force_constants: the system's parameters, the water's value and the colour
    for (u32 k = 0; k < 8; ++k) {
        const u64 v = R<u64>(P + offsetof(WetPlacement, matrix[0]) + k * 8); // two numbers at a time
        std::memcpy(block.data() + offsetof(WetForceConstants, placement_matrix[0]) + k * 8, &v, 8);
    }
    const u32 water_value = R<u32>(water + offsetof(GpuBufferObject, used_count));
    std::memcpy(block.data() + offsetof(WetForceConstants, water_count), &water_value, 4);
    const float f = R<float>(s + offsetof(WetSystem, brightness)) * std::bit_cast<float>(0x3b808081u);
    const u32 packed = R<u32>(s + offsetof(WetSystem, colour[0]));
    const std::array<u32, 4> channels{static_cast<u32>(R<u8>(s + offsetof(WetSystem, colour[2]))), static_cast<u32>(R<u8>(s + offsetof(WetSystem, colour[1]))), packed, packed >> 24};
    const float scale[4] = {f, f, f, std::bit_cast<float>(0x3b808081u)};
    for (u32 c = 0; c < 4; ++c) {
        const float v = scale[c] * static_cast<float>(static_cast<s32>(channels[c] & 0xffu));
        std::memcpy(block.data() + offsetof(WetForceConstants, colour[0]) + c * 4, &v, 4);
    }
}

void GenerateWet(Target& t, const WetPlan& p) {
    const u64 Wsys = p.system, F = p.scene, device = p.device, ctx = p.ctx, G = p.context_global;
    const bool live = t.live;
    using Virtual = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
    const auto vcall = [&](u32 slot, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) { return reinterpret_cast<Virtual>(R<u64>(R<u64>(ctx) + slot))(ctx, a1, a2, a3, a4, a5, 0); };
    const u32 set_shader_offset = p.async ? u32{offsetof(AsyncContext, compute_shader)} : u32{offsetof(GraphicsContext, compute_shader)}, cb_table = p.async ? u32{offsetof(AsyncContext, constant_buffers[0])} : u32{offsetof(GraphicsContext, compute_constant_buffers[0])}, srv_table = p.async ? u32{offsetof(AsyncContext, compute_inputs[0])} : u32{offsetof(GraphicsContext, compute_shader_views[0])}, uav_table = p.async ? u32{offsetof(AsyncContext, compute_outputs[0])} : u32{offsetof(GraphicsContext, compute_write_views[0])};
    const auto set_srv = [&](u32 start, u32 count, const u64* values) { t.Put(srv_table + start * 8, values, count * 8); };
    const auto set_uav = [&](u32 start, u32 count, const u64* values) {
        t.Put(uav_table + start * 8, values, count * 8);
        if (p.async && live) {
            for (u32 i = 0; i < count; ++i) {
                if (values[i] != 0) {
                    W<u32>(values[i] + offsetof(GpuOutputView, count), 0xffffffffu); // the async context resets the counter index of every view it is given (no counter array)
                }
            }
        }
    };
    // table entries with the object word each was read from, so the verify run can tell a word the engine's other threads replaced between the two reads
    struct Src {
        u64 value;
        u64 owner;
        u32 offset;
    };
    const auto put_table = [&](u32 table, u32 start, std::initializer_list<Src> sources, bool uav) {
        u32 i = 0;
        for (const Src& src : sources) {
            t.direct_object = src.owner;
            t.direct_offset = src.offset;
            t.Put(table + (start + i) * 8, &src.value, 8);
            t.direct_object = 0;
            if (uav && p.async && live && src.value != 0) {
                W<u32>(src.value + offsetof(GpuOutputView, count), 0xffffffffu);
            }
            ++i;
        }
    };
    const auto put_cb = [&](u32 start, std::initializer_list<Src> sources) { put_table(cb_table, start, sources, false); };
    const auto put_srv = [&](u32 start, std::initializer_list<Src> sources) { put_table(srv_table, start, sources, false); };
    const auto put_uav = [&](u32 start, std::initializer_list<Src> sources) { put_table(uav_table, start, sources, true); };
    const auto set_shader = [&](u64 shader) { t.Set<u64>(set_shader_offset, shader); };
    u32 wet_kind = 0;
    u64 wet_system = 0, wet_object = 0, wet_water = 0, wet_block = 0;
    const auto dispatch = [&](u32 x, u64 site) {
        wet_dispatches[site == At::AfterWetElapseDispatch ? 0 : site == At::AfterWetIntersectDispatch ? 1 : 2].fetch_add(1, std::memory_order_relaxed);
        if (live) {
            NativeDraw::IssueDispatch(ctx, x, 1, 1, false, site, p.async);
        } else {
            t.marks.push_back({t.arena.size(), p.async ? 4u : 3u, x, 1, 1, t.Get<u64>(set_shader_offset), 0});
            t.marks.back().blocks = std::move(t.blocks);
            t.blocks.clear();
            Mark& mk = t.marks.back();
            mk.wet_kind = wet_kind;
            mk.wet_system = wet_system;
            mk.wet_object = wet_object;
            mk.wet_water = wet_water;
            mk.wet_block = wet_block;
            mk.wet_context_global = G;
        }
        ++t.draws;
    };
    const auto wait = [&] {
        if (live) {
            vcall(offsetof(ContextFunctions, wait_for_dispatches), 0, 0, 0, 0, 0);
        }
    };
    // UpdateSubresource of a staged block: the engine writes its fields into its own memory and the virtual copies the destination's byte width from there. The live run does the same;
    // the verify run keeps the bytes for the comparison at the next dispatch (a block staged again at the same address replaces the pending one: no dispatch consumed it)
    const auto update = [&](u64 resource, u64 source, const u8* bytes, u32 size) {
        if (live) {
            std::memcpy(reinterpret_cast<void*>(source), bytes, size);
            vcall(offsetof(ContextFunctions, update_buffer), resource, 0, 0, source, 0);
        } else {
            const u32 n = std::min<u32>(R<u32>(resource + offsetof(ConstantBuffer, byte_count)), size);
            for (auto& [address, block] : t.blocks) {
                if (address == source) {
                    block.assign(bytes, bytes + n);
                    return;
                }
            }
            t.blocks.push_back({source, std::vector<u8>(bytes, bytes + n)});
        }
    };
    const auto lock_list = [&](u64 s) {
        if (live) {
            WetLockAcquire(s + offsetof(WetSystem, jobs.lock));
        }
    };
    const auto unlock_list = [&](u64 s) {
        if (live) {
            WetLockRelease(s + offsetof(WetSystem, jobs.lock));
        }
    };
    const auto render_data = [&](u64 object) -> u64 {
        const u64 rd = object != 0 ? R<u64>(object + offsetof(WetSurface, box_holder)) : 0;
        if (rd == 0 && live) {
            wet_skipped_jobs.fetch_add(1, std::memory_order_relaxed); // created between the scan and now: the engine would create it here
        }
        return rd;
    };
    const auto skip_gt = [](float a, float b) { return a > b; };
    const auto skip_lt = [](float a, float b) { return !(a >= b); };

    if (live) {
        W<s32>(Wsys + offsetof(WetSystemList, update_state), 2);
    }
    const float dt = R<float>(G + offsetof(GameApp, scaled_step));
    const u64 ring = static_cast<u64>(static_cast<s64>(R<s32>(Wsys + offsetof(WetSystemList, ring_index))) ^ 1);
    const u64 list_count_at = Wsys + offsetof(WetSystemList, surfaces[0].count) + ring * sizeof(GameArray);
    // the objects with render data that is in use (the list the engine builds before it starts)
    static thread_local std::vector<u64> wet_objects; // (keeps its memory from pass to pass)
    wet_objects.clear();
    if (const u32 n = R<u32>(list_count_at); n != 0) {
        const u64 array = R<u64>(Wsys + offsetof(WetSystemList, surfaces) + ring * sizeof(GameArray));
        for (u32 i = 0; i < n; ++i) {
            const u64 object = R<u64>(array + u64{i} * sizeof(WetSurfaceEntry));
            const u64 rd = R<u64>(object + offsetof(WetSurface, box_holder));
            if (rd != 0 && R<s32>(rd + offsetof(WetBoxHolder, in_use)) != 0) {
                wet_objects.push_back(object);
            }
        }
    }
    const u64 systems = R<u64>(Wsys + offsetof(WetSystemList, systems.data));
    const u32 system_count = R<u32>(Wsys + offsetof(WetSystemList, systems.count));
    const u64 constants = R<u64>(Wsys + offsetof(WetSystemList, step_constant_buffer));
    put_cb(0, {{constants, Wsys, offsetof(WetSystemList, step_constant_buffer)}});
    if (live) {
        WetLockAcquire(Wsys + offsetof(WetSystemList, lock));
        vcall(offsetof(ContextFunctions, set_compute_limit), 0xd8, 0, 0, 0, 0);
    }
    set_shader(R<u64>(device + offsetof(RenderDevice, compute_shaders[22].shader)));
    // ---- phase 1: the time step
    if (system_count != 0) {
        bool any = false;
        for (u32 i = 0; i < system_count; ++i) {
            const u64 s = R<u64>(systems + u64{i} * 8);
            if (R<s32>(s + offsetof(WetSystem, active)) == 0) {
                continue;
            }
            std::array<u8, sizeof(WetStepConstants)> block{};
            WetBuildStep(s, G, block);
            update(constants, Wsys + offsetof(WetSystemList, step_constants), block.data(), 16);
            wet_kind = 1;
            wet_system = s;
            wet_block = Wsys + offsetof(WetSystemList, step_constants);
            any = true;
            if (R<s32>(s + offsetof(WetSystem, jobs_wanted)) != 0) {
                lock_list(s);
                const u32 jobs = R<u32>(s + offsetof(WetSystem, jobs.count));
                const u64 list = R<u64>(s + offsetof(WetSystem, jobs.data));
                for (u32 j = 0; j < jobs; ++j) {
                    const u64 e = list + u64{j} * sizeof(WetJob);
                    const u64 object = R<u64>(e);
                    const s32 amount = R<s32>(e + offsetof(WetJob, value_count));
                    const u64 rd_a = render_data(R<u64>(object + offsetof(GpuBuffers, vertex_object)));
                    const u64 rd_b = render_data(R<u64>(ItemAt<u64>(R<u64>(object + offsetof(GpuBuffers, streams)), StreamNumber::Wetness)));
                    if (rd_a == 0 || rd_b == 0) {
                        continue;
                    }
                    put_cb(1, {{R<u64>(s + offsetof(WetSystem, intersect_constant_buffer)), s, offsetof(WetSystem, intersect_constant_buffer)}});
                    put_srv(0, {{R<u64>(rd_a + offsetof(GpuBuffer, input_view)), rd_a, offsetof(GpuBuffer, input_view)}});
                    put_uav(0, {{R<u64>(rd_b + offsetof(GpuBuffer, write_view)), rd_b, offsetof(GpuBuffer, write_view)}});
                    dispatch((static_cast<u32>(amount) + 0xffu) >> 8, At::AfterWetElapseDispatch);
                }
                unlock_list(s);
            }
        }
        if (any) {
            wait();
        }
    }
    (void)dt;
    // ---- phase 2: the objects' boxes against the systems' boxes
    if (R<u32>(list_count_at) != 0) {
        set_shader(R<u64>(device + offsetof(RenderDevice, compute_shaders[23].shader)));
        if (system_count != 0) {
            bool any = false;
            for (u32 i = 0; i < system_count; ++i) {
                const u64 s = R<u64>(systems + u64{i} * 8);
                if (R<s32>(s + offsetof(WetSystem, active)) == 0) {
                    continue;
                }
                const u64 P = R<u64>(s + offsetof(WetSystem, placement));
                if (R<s32>(s + offsetof(WetSystem, jobs_wanted)) != 0 && P != 0 && !wet_objects.empty()) {
                    const u64 box = (static_cast<u64>(static_cast<s64>(R<s32>(s + offsetof(WetSystem, box_index))) ^ 1)) * sizeof(WetBox);
                    const u64 hi = s + offsetof(WetSystem, boxes[0].high) + box, lo = s + offsetof(WetSystem, boxes) + box;
                    for (const u64 object : wet_objects) {
                        const u64 B = R<u64>(R<u64>(object + offsetof(WetSurface, box_holder)) + offsetof(WetBoxHolder, box_record));
                        if (B == 0 || (R<u8>(B + offsetof(WetBoxRecord, box_flags)) & 1) == 0) {
                            continue;
                        }
                        if (skip_gt(R<float>(B + offsetof(WetBoxRecord, box_low[0])), R<float>(hi)) || skip_lt(R<float>(B + offsetof(WetBoxRecord, box_high[0])), R<float>(lo)) || skip_gt(R<float>(B + offsetof(WetBoxRecord, box_low[1])), R<float>(ItemAt<float>(hi, 1))) ||
                            skip_lt(R<float>(B + offsetof(WetBoxRecord, box_high[1])), R<float>(ItemAt<float>(lo, 1))) || skip_gt(R<float>(B + offsetof(WetBoxRecord, box_low[2])), R<float>(ItemAt<float>(hi, 2))) || skip_lt(R<float>(B + offsetof(WetBoxRecord, box_high[2])), R<float>(ItemAt<float>(lo, 2)))) {
                            continue;
                        }
                        std::array<u8, sizeof(WetIntersectConstants)> block{};
                        WetBuildIntersect(s, P, object, B, block);
                        update(R<u64>(s + offsetof(WetSystem, intersect_constant_buffer)), s + offsetof(WetSystem, intersect_constants), block.data(), sizeof(WetIntersectConstants));
                        wet_kind = 2;
                        wet_system = s;
                        wet_object = object;
                        wet_block = s + offsetof(WetSystem, intersect_constants);
                        // the second shader resource: the object's wetness texture or the default one
                        u64 handle;
                        const u64 texture = R<u64>(object + offsetof(WetSurface, wetness_texture));
                        if (texture == 0 || static_cast<u32>(R<u64>(texture + offsetof(WetnessTexture, size_words[0]))) == 0 || (R<u64>(texture + offsetof(WetnessTexture, size_words[0])) >> 32) == 0 || R<s32>(texture + offsetof(WetnessTexture, made)) == 0 || R<s32>(texture + offsetof(WetnessTexture, ready)) == 0) {
                            handle = R<u64>(object + offsetof(WetSurface, default_texture));
                        } else {
                            handle = R<u64>(R<u64>(texture + offsetof(WetnessTexture, render_texture)) + offsetof(WetnessTarget, view));
                        }
                        if (handle == 0) {
                            handle = R<u64>(R<u64>(G + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, empty_texture));
                        }
                        const u64 looked = HandleLookup(device, handle);
                        lock_list(s);
                        const u32 jobs = R<u32>(s + offsetof(WetSystem, jobs.count));
                        const u64 list = R<u64>(s + offsetof(WetSystem, jobs.data));
                        for (u32 j = 0; j < jobs; ++j) {
                            const u64 e = list + u64{j} * sizeof(WetJob);
                            const u64 job = R<u64>(e);
                            const s32 amount = R<s32>(e + offsetof(WetJob, value_count));
                            const u64 rd_a = render_data(R<u64>(job + offsetof(GpuBuffers, vertex_object)));
                            const u64 rd_b = render_data(R<u64>(ItemAt<u64>(R<u64>(job + offsetof(GpuBuffers, streams)), StreamNumber::Wetness)));
                            if (rd_a == 0 || rd_b == 0 || looked == 0) {
                                continue;
                            }
                            put_cb(1, {{R<u64>(s + offsetof(WetSystem, intersect_constant_buffer)), s, offsetof(WetSystem, intersect_constant_buffer)}});
                            put_srv(0, {{R<u64>(rd_a + offsetof(GpuBuffer, input_view)), rd_a, offsetof(GpuBuffer, input_view)}, {R<u64>(looked + offsetof(GpuTexture, shader_view)), looked, offsetof(GpuTexture, shader_view)}});
                            put_uav(0, {{R<u64>(rd_b + offsetof(GpuBuffer, write_view)), rd_b, offsetof(GpuBuffer, write_view)}});
                            dispatch((static_cast<u32>(amount) + 0xffu) >> 8, At::AfterWetIntersectDispatch);
                        }
                        unlock_list(s);
                    }
                }
                any = true;
            }
            if (any) {
                wait();
            }
        }
    }
    // ---- phase 3: the water modifier's force, and the readback
    const u64 water = R<u64>(F + offsetof(FrameData, particle_index_buffer));
    if (water != 0 && R<s32>(water + offsetof(GpuBufferObject, used_count)) != 0 && system_count != 0) {
        const u64 def = R<u64>(R<u64>(G + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object));
        // picks.h bit 2: no force in the list can act, so the step's dispatches would write back what they read. The list is the one the upload is made from
        const u64 forces = R<u64>(water + offsetof(GpuBufferObject, memory));
        const u32 force_count = R<u32>(water + offsetof(GpuBufferObject, used_count));
        const bool no_force_acts = live && Core::Picks::WetNoForceActs(forces, force_count);
        if (live) {
            Core::Picks::wet_lists.fetch_add(1, std::memory_order_relaxed);
            Core::Picks::wet_lists_idle.fetch_add(no_force_acts ? 1 : 0, std::memory_order_relaxed);
            if (Core::Picks::On(Core::Picks::Check)) [[unlikely]] {
                const u64 holder = R<u64>(water + offsetof(GpuBufferObject, buffer));
                Core::Picks::CheckWetList(holder != 0 ? R<u64>(holder + offsetof(MappedBufferHolder, buffer)) : 0, forces, force_count);
            }
        }
        bool any = false;
        for (u32 i = 0; i < system_count; ++i) {
            const u64 s = R<u64>(systems + u64{i} * 8);
            if (R<s32>(s + offsetof(WetSystem, active)) == 0) {
                continue;
            }
            any = true;
            const u64 P = R<u64>(s + offsetof(WetSystem, placement));
            if (R<s32>(s + offsetof(WetSystem, jobs_wanted)) == 0 || P == 0) {
                continue;
            }
            const u64 box = (static_cast<u64>(static_cast<s64>(R<s32>(s + offsetof(WetSystem, box_index))) ^ 1)) * sizeof(WetBox);
            const u64 hi = s + offsetof(WetSystem, boxes[0].high) + box, lo = s + offsetof(WetSystem, boxes) + box;
            const bool inside = !(skip_gt(R<float>(F + offsetof(FrameData, far_box_low[0])), R<float>(hi)) || skip_lt(R<float>(F + offsetof(FrameData, far_box_high[0])), R<float>(lo)) || skip_gt(R<float>(F + offsetof(FrameData, far_box_low[1])), R<float>(ItemAt<float>(hi, 1))) ||
                                  skip_lt(R<float>(F + offsetof(FrameData, far_box_high[1])), R<float>(ItemAt<float>(lo, 1))) || skip_gt(R<float>(F + offsetof(FrameData, far_box_low[2])), R<float>(ItemAt<float>(hi, 2))) || skip_lt(R<float>(F + offsetof(FrameData, far_box_high[2])), R<float>(ItemAt<float>(lo, 2))));
            u32 flags = 0;
            if (inside || ((flags = R<u32>(s + offsetof(WetSystem, readback_flags))) & 4) != 0) {
                if (live) {
                    WetTicketAcquire(s + offsetof(WetSystem, user_count));
                }
                lock_list(s);
                const u32 jobs = R<u32>(s + offsetof(WetSystem, jobs.count));
                const u64 list = R<u64>(s + offsetof(WetSystem, jobs.data));
                for (u32 j = 0; j < jobs; ++j) {
                    const u64 e = list + u64{j} * sizeof(WetJob);
                    const u64 object = R<u64>(e);
                    u64 second = 0;
                    if (R<u32>(object + offsetof(GpuBuffers, extra_object_count)) > 0xd) {
                        const u64 c = R<u64>(ItemAt<u64>(R<u64>(object + offsetof(GpuBuffers, streams)), StreamNumber::OtherWetness));
                        second = c != def ? c : 0;
                    }
                    set_shader(R<u64>(device + offsetof(RenderDevice, compute_shaders[24]) + (second != 0 ? sizeof(ShaderSlot) : 0)));
                    const s32 amount = R<s32>(e + offsetof(WetJob, value_count));
                    std::array<u8, sizeof(WetForceConstants)> block{};
                    WetBuildForce(s, P, water, block);
                    update(R<u64>(s + offsetof(WetSystem, force_constant_buffer)), s + offsetof(WetSystem, force_constants), block.data(), sizeof(WetForceConstants));
                    const u64 rd_a = render_data(R<u64>(object + offsetof(GpuBuffers, vertex_object)));
                    const u64 rd_w = render_data(water);
                    const u64 rd_b = render_data(R<u64>(ItemAt<u64>(R<u64>(object + offsetof(GpuBuffers, streams)), StreamNumber::Wetness)));
                    const u64 rd_c = second != 0 ? render_data(second) : 0;
                    if (rd_a == 0 || rd_w == 0 || rd_b == 0 || (second != 0 && rd_c == 0)) {
                        continue;
                    }
                    put_cb(1, {{R<u64>(s + offsetof(WetSystem, force_constant_buffer)), s, offsetof(WetSystem, force_constant_buffer)}});
                    put_uav(0, {{R<u64>(rd_b + offsetof(GpuBuffer, write_view)), rd_b, offsetof(GpuBuffer, write_view)}, {second != 0 ? R<u64>(rd_c + offsetof(GpuBuffer, write_view)) : 0, second != 0 ? rd_c : 0, offsetof(GpuBuffer, write_view)}});
                    put_srv(0, {{R<u64>(rd_a + offsetof(GpuBuffer, input_view)), rd_a, offsetof(GpuBuffer, input_view)}, {R<u64>(rd_w + offsetof(GpuBuffer, input_view)), rd_w, offsetof(GpuBuffer, input_view)}});
                    wet_kind = 3;
                    wet_system = s;
                    wet_water = water;
                    wet_block = s + offsetof(WetSystem, force_constants);
                    if (no_force_acts && Core::Picks::On(Core::Picks::WetForce)) {
                        Core::Picks::wet_left_out.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        dispatch((static_cast<u32>(amount) + 0xffu) >> 8, At::AfterWetForceDispatch);
                        if (live) {
                            Core::Picks::wet_steps.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
                if (live) {
                    reinterpret_cast<std::atomic<s32>*>(s + offsetof(WetSystem, user_count))->fetch_sub(1, std::memory_order_acq_rel);
                }
                if ((R<u32>(s + offsetof(WetSystem, readback_flags)) & 4) != 0) {
                    wait();
                }
                unlock_list(s);
                flags = R<u32>(s + offsetof(WetSystem, readback_flags));
            }
            if ((flags & 4) != 0) {
                lock_list(s);
                const u32 jobs = R<u32>(s + offsetof(WetSystem, jobs.count));
                const u64 list = R<u64>(s + offsetof(WetSystem, jobs.data));
                bool left_out = false; // a job without its buffers yet (the request came between two steps): the request stays for the next frame
                for (u32 j = 0; live && j < jobs; ++j) {
                    const u64 e = list + u64{j} * sizeof(WetJob);
                    const u64 object = R<u64>(e);
                    if (R<u32>(object + offsetof(GpuBuffers, extra_object_count)) <= 0xd) {
                        continue;
                    }
                    const u64 c = R<u64>(ItemAt<u64>(R<u64>(object + offsetof(GpuBuffers, streams)), StreamNumber::OtherWetness));
                    if (c == def || c == 0) {
                        continue;
                    }
                    const u64 rd_c = render_data(c);
                    const u64 staging = R<u64>(e + offsetof(WetJob, staging_buffer));
                    const u64 destination = R<u64>(e + offsetof(WetJob, destination));
                    const u32 dwords = R<u32>(e + offsetof(WetJob, value_count));
                    const u64 rd_s = staging != 0 ? render_data(staging) : 0;
                    if (rd_c == 0 || rd_s == 0 || destination == 0) {
                        left_out = true;
                        continue;
                    }
                    wet_dispatches[3].fetch_add(1, std::memory_order_relaxed);
                    vcall(offsetof(ContextFunctions, copy_buffer), R<u64>(rd_s + offsetof(GpuBuffer, buffer)), R<u64>(rd_c + offsetof(GpuBuffer, buffer)), 0, 0, 0);
                    u64 mapped[2] = {}; // the engine's mapped-subresource record is 16 bytes (pointer, row pitch, depth pitch)
                    const u64 status = reinterpret_cast<Virtual>(NativeGuest::Vcall(ctx, offsetof(ContextFunctions, map_for_reading)))(ctx, R<u64>(rd_s + offsetof(GpuBuffer, buffer)), 0, 1, 0, reinterpret_cast<u64>(mapped), 0);
                    if (static_cast<s32>(status) >= 0) {
                        std::memcpy(reinterpret_cast<void*>(destination), reinterpret_cast<const void*>(mapped[0]), u64{dwords} << 2);
                        vcall(offsetof(ContextFunctions, unmap), R<u64>(rd_s + offsetof(GpuBuffer, buffer)), 0, 0, 0, 0);
                    }
                }
                if (live && !left_out) {
                    W<u8>(s + offsetof(WetSystem, readback_flags), static_cast<u8>(R<u8>(s + offsetof(WetSystem, readback_flags)) & 0xfbu));
                }
                unlock_list(s);
            }
        }
        if (any) {
            wait();
            if (live) {
                vcall(offsetof(ContextFunctions, set_compute_limit), 0, 0, 0, 0, 0);
            }
        }
    }
    // ---- the end: the lock, and the views are cleared
    if (live) {
        WetLockRelease(Wsys + offsetof(WetSystemList, lock));
    }
    const std::array<u64, 2> zeros{};
    set_srv(0, 2, zeros.data());
    set_uav(0, 2, zeros.data());
}

struct WConfig {
    bool on{false};
};
const WConfig& WCfg() {
    static const WConfig config = [] {
        WConfig c;
        c.on = Core::Diag::On("TLG_WET_GEN", true); // TLG_WET_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct WStats {
    ViewStats v;
    u64 eligible{0};
    u64 loops_without_work{0};
};
WStats& WS() {
    static WStats stats;
    return stats;
}

struct InstPlan {
    bool scanned{false};
    bool no_work{false};
    std::vector<const char*> reasons;
    u64 holder{0}, scene{0}, device{0}, ctx{0};
    bool Ok() const { return scanned && reasons.empty(); }
    void Decline(const char* r) {
        for (const char* x : reasons) {
            if (x == r) {
                return;
            }
        }
        reasons.push_back(r);
    }
};

struct InstScanArgs {
    InstPlan* plan;
};

constexpr u32 InstSystemsMax = 4096;
std::array<std::atomic<u64>, 5> inst_dispatches{}; // by loop: 1, 2, 3, 4, 5

void ScanInst(InstScanArgs& a) {
    InstPlan& p = *a.plan;
    const u64 H = p.holder, F = p.scene;
    p.scanned = true;
    if (R<u64>(F + offsetof(FrameData, first_shared_node)) == 0) {
        p.no_work = true;
        return;
    }
    p.device = R<u64>(Global(At::RenderDevice));
    p.ctx = p.device != 0 ? R<u64>(p.device + offsetof(RenderDevice, context)) : 0;
    if (p.device == 0 || p.ctx == 0) {
        p.Decline("no device context");
        return;
    }
    const u64 object = R<u64>(H);
    const u64 block = R<u64>(H + offsetof(InstanceConstants, holder_block));
    if (object == 0 || block == 0 || R<u64>(object + offsetof(GpuBufferObject, buffer)) == 0 || R<u64>(block + offsetof(InstanceBlock, constant_buffer)) == 0 || R<u64>(block) == 0) {
        p.Decline("the instance holder is not set up yet (the loop creates its objects at first use)");
        return;
    }
    u32 guard = 0;
    for (u64 node = R<u64>(F + offsetof(FrameData, first_shared_node)); node != 0; node = R<u64>(node), ++guard) {
        if (guard > InstSystemsMax) {
            p.Decline("the system list is not plausible");
            return;
        }
        const u64 sys = R<u64>(node + offsetof(SharedObjectNode, shared_object));
        if (sys == 0) {
            p.Decline("a system without its object");
            return;
        }
        const u32 flags = R<u32>(sys + offsetof(InstanceSystem, system_flags[0]));
        const u64 rd = R<u64>(sys + offsetof(InstanceSystem, group));
        if (NativePhysicsTrico::DbgViewCheckOn()) {
            NativePhysicsTrico::DbgInstNote(sys, (flags & 0x40000000u) != 0 ? "B4 scan sees the mark (declines: the engine loop refreshes)" : "B4 scan visits");
        }
        if (NativePhysicsTrico::InstPendingClaimed(sys)) {
            p.Decline("a system with a source change published after the refresh claimed its mark (TLG_INST_CLAIM)");
            return;
        }
        if (static_cast<s32>(flags) < 0 || rd == 0 || (flags & 0x40000000u) != 0) {
            p.Decline("a system's render object is not ready (the loop creates or rebuilds it)");
            return;
        }
        if (R<u64>(rd + offsetof(InstanceGroup, instances)) == 0) {
            p.Decline("a system's render object is not ready (the loop creates or rebuilds it)");
            return;
        }
        if ((flags & 0x20000000u) != 0 && R<u64>(rd + offsetof(InstanceGroup, copy_destination)) == 0) {
            p.Decline("a resource copy target is not created yet (the loop creates it at first use)");
            return;
        }
        if ((flags & 0x2000000u) != 0 && R<u64>(rd + offsetof(InstanceGroup, second_copy_destination)) == 0) {
            p.Decline("a resource copy target is not created yet (the loop creates it at first use)");
            return;
        }
        const s32 count = R<s32>(R<u64>(rd + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count));
        if (count != 0 && (R<u8>(sys + offsetof(InstanceSystem, system_flags[3])) & 1) == 0 && (R<u32>(sys + offsetof(InstanceSystem, cull_shader)) != 0 || R<u32>(sys + offsetof(InstanceSystem, second_cull_shader)) != 0)) {
            // loops 1 and 2: the shapes the engine asserts on are declined (no views, too many views)
            const u32 srvs = R<u32>(rd + offsetof(InstanceGroup, cull_input_count)), uavs = R<u32>(rd + offsetof(InstanceGroup, ring_buffer_count));
            if (srvs == 0 || srvs >= 0x80 || uavs == 0 || uavs > 8) {
                p.Decline("a system with a view count the engine asserts on");
                return;
            }
        }
        if (count != 0 && R<u32>(F) != 0) {
            // loop 4: the views of the nine passes
            const s32 n = R<s32>(rd + offsetof(InstanceGroup, update_input_count));
            const u64 current = R<u64>(R<u64>(rd + offsetof(InstanceGroup, ring_buffers)) + u64{R<u32>(rd + offsetof(InstanceGroup, ring_index))} * 8);
            if (n < 0 || n >= 0x7f || R<u32>(rd + offsetof(InstanceGroup, update_output_count)) + 2 > 8 || current == 0) {
                p.Decline("a system with a view count the engine asserts on");
                return;
            }
        }
    }
}

void GenerateInst(Target& t, const InstPlan& p) {
    const u64 H = p.holder, F = p.scene, D = p.device, ctx = p.ctx;
    const bool live = t.live;
    using Virtual = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
    const auto vcall = [&](u32 slot, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) { return reinterpret_cast<Virtual>(R<u64>(R<u64>(ctx) + slot))(ctx, a1, a2, a3, a4, a5, 0); };
    constexpr u32 ShaderWord = offsetof(GraphicsContext, compute_shader), CbTable = offsetof(GraphicsContext, compute_constant_buffers[0]), SrvTable = offsetof(GraphicsContext, compute_shader_views[0]), UavTable = offsetof(GraphicsContext, compute_write_views[0]);
    struct Src {
        u64 value;
        u64 owner;
        u32 offset;
    };
    // a table entry with the engine word it was read from, so the verify run can tell a word the engine's other threads replaced between the two reads
    const auto put = [&](u32 address, const Src& src) {
        t.direct_object = src.owner;
        t.direct_offset = src.offset;
        t.Put(address, &src.value, 8);
        t.direct_object = 0;
    };
    const auto set_shader = [&](u64 shader) { t.Set<u64>(ShaderWord, shader); };
    u32 inst_kind = 0;
    // the verify run does not toggle the systems' current buffer (the loop does, before its dispatches): the generator keeps its own copy of the value it would have left
    std::unordered_map<u64, u32> current_buffer;
    const auto current_of = [&](u64 rd) -> u32 {
        const auto it = current_buffer.find(rd);
        return it != current_buffer.end() ? it->second : R<u32>(rd + offsetof(InstanceGroup, ring_index));
    };
    const auto dispatch = [&](u32 x, u32 y, u32 z, u64 site) {
        inst_dispatches[site == At::AfterInstancingDraw1 ? 0 : site == At::AfterInstancingDraw2 ? 1 : site == At::AfterInstancingDraw3 ? 2 : site == At::AfterInstancingDraw4 ? 3 : 4].fetch_add(1, std::memory_order_relaxed);
        if (site == At::AfterInstancingDraw1) {
            Core::RareEvents::Note("instancing_loop1", fmt::format("a dispatch of loop 1 ({}, {} x {} x {}), shader {:#x}: written from the engine's code, never verified before", live ? "generated" : "verify shadow", x, y, z, t.Get<u64>(ShaderWord)));
        }
        if (live) {
            NativeDraw::IssueDispatch(ctx, x, y, z, false, site, false);
        } else {
            t.marks.push_back({t.arena.size(), 3u, x, y, z, t.Get<u64>(ShaderWord), 0});
            t.marks.back().blocks = std::move(t.blocks);
            t.blocks.clear();
            t.marks.back().site = site;
        }
        ++t.draws;
        (void)inst_kind;
    };
    const auto wait = [&] {
        if (live) {
            vcall(offsetof(ContextFunctions, wait_for_dispatches), 0, 0, 0, 0, 0);
        }
    };
    // UpdateSubresource of a staged block: live, the bytes are in the engine's memory and the virtual copies from there; the verify run keeps (address, bytes) for the comparison at the next
    // dispatch (a block staged again at the same address replaces the pending one)
    const auto stage = [&](u64 resource, u64 source, const u8* bytes, u32 size) {
        if (!live) {
            const u32 n = std::min<u32>(R<u32>(resource + offsetof(ConstantBuffer, byte_count)), size);
            for (auto& [address, block] : t.blocks) {
                if (address == source) {
                    block.assign(bytes, bytes + n);
                    return;
                }
            }
            t.blocks.push_back({source, std::vector<u8>(bytes, bytes + n)});
        }
    };
    const auto update_live = [&](u64 resource, u64 source) { vcall(offsetof(ContextFunctions, update_buffer), resource, 0, 0, source, 0); };
    const auto upload_flush = [&](u64 rd, u64 object) {
        if (live) {
            reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Global(At::UpdateDynamicResource))(rd, ctx, object, 0);
        }
    };
    const auto nodes = [&](auto&& fn) {
        for (u64 node = R<u64>(F + offsetof(FrameData, first_shared_node)); node != 0; node = R<u64>(node)) {
            fn(node, R<u64>(node + offsetof(SharedObjectNode, shared_object)));
        }
    };

    // ---- the holder's constant block and the first two table words
    const u64 holder_object = R<u64>(H);
    const u64 holder_block = R<u64>(H + offsetof(InstanceConstants, holder_block));
    const u64 holder_rd = R<u64>(holder_object + offsetof(GpuBufferObject, buffer));
    upload_flush(holder_rd, holder_object);
    {
        const u64 destination = R<u64>(holder_block + offsetof(InstanceBlock, constant_buffer));
        const u64 source = R<u64>(holder_block);
        const u32 size = R<u32>(holder_block + offsetof(InstanceBlock, byte_count));
        if (live) {
            update_live(destination, source);
        } else {
            std::vector<u8> bytes(size);
            std::memcpy(bytes.data(), reinterpret_cast<const void*>(source), size);
            stage(destination, source, bytes.data(), size);
        }
        put(CbTable, {destination, holder_block, offsetof(InstanceBlock, constant_buffer)});
        put(SrvTable, {R<u64>(holder_rd + offsetof(GpuBuffer, input_view)), holder_rd, offsetof(GpuBuffer, input_view)});
    }
    // ---- the systems' ring updates and uploads
    nodes([&](u64, u64 sys) {
        const u64 rd = R<u64>(sys + offsetof(InstanceSystem, group));
        if (R<s32>(R<u64>(rd + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count)) == 0) {
            return;
        }
        const u32 flags = R<u32>(sys + offsetof(InstanceSystem, system_flags[0]));
        if ((flags & 0x1000000u) == 0) {
            if (live) {
                W<u8>(rd + offsetof(InstanceGroup, ring_index), static_cast<u8>(R<u8>(rd + offsetof(InstanceGroup, ring_index)) ^ 1));
            } else {
                current_buffer[rd] = R<u32>(rd + offsetof(InstanceGroup, ring_index)) ^ 1u;
            }
        }
        const u64 rings[3] = {R<u64>(rd + offsetof(InstanceGroup, cull_uploader)), R<u64>(rd + offsetof(InstanceGroup, second_cull_uploader)), R<u64>(rd + offsetof(InstanceGroup, update_uploader))};
        for (u32 i = 0; i < 3; ++i) {
            const u64 A = rings[i];
            if (A == 0 || (i > 0 && A == rings[0])) {
                continue;
            }
            const s32 index = R<s32>(A + offsetof(InstanceUploader, staged_index));
            const u64 destination = R<u64>(A + offsetof(InstanceUploader, staged_destinations) + static_cast<u64>(static_cast<s64>(index)) * 8);
            const u64 source = R<u64>(A + offsetof(InstanceUploader, staged_source));
            const s32 size = R<s32>(A + offsetof(InstanceUploader, staged_byte_count));
            const u64 block = R<u64>(A);
            if (live) {
                std::memcpy(reinterpret_cast<void*>(destination), reinterpret_cast<const void*>(source), static_cast<size_t>(static_cast<s64>(size)));
                W<u64>(block, destination);
                update_live(R<u64>(block + offsetof(InstanceBlock, constant_buffer)), destination);
                W<u8>(A + offsetof(InstanceUploader, staged_index), static_cast<u8>(R<u8>(A + offsetof(InstanceUploader, staged_index)) ^ 1));
            } else {
                std::vector<u8> bytes(static_cast<size_t>(size));
                std::memcpy(bytes.data(), reinterpret_cast<const void*>(source), bytes.size());
                stage(R<u64>(block + offsetof(InstanceBlock, constant_buffer)), destination, bytes.data(), static_cast<u32>(size));
            }
        }
        for (const u32 array : {u32{offsetof(InstanceGroup, cull_inputs)}, u32{offsetof(InstanceGroup, other_inputs)}, u32{offsetof(InstanceGroup, update_inputs)}}) {
            const u32 count = R<u32>(rd + array + offsetof(GameArray, count));
            for (u32 k = 0; k < count; ++k) {
                const u64 entry = R<u64>(R<u64>(rd + array) + u64{k} * 8);
                if (entry != 0) {
                    upload_flush(R<u64>(entry + offsetof(GpuBufferObject, buffer)), entry);
                }
            }
        }
    });
    // ---- loops 1 and 2: per system, its views, its shader, one dispatch
    const auto fill_views = [&](u64 sys, u64 rd, u32 shader_index, bool clear_after, u64 site) {
        const u64 ring0 = R<u64>(rd + offsetof(InstanceGroup, cull_uploader));
        const u64 cb1 = ring0 != 0 ? R<u64>(R<u64>(ring0) + offsetof(InstanceBlock, constant_buffer)) : 0;
        const u32 n = R<u32>(rd + offsetof(InstanceGroup, cull_input_count));
        std::array<Src, 128> srv{};
        for (u32 i = 0; i < n; ++i) {
            const u64 entry = R<u64>(R<u64>(rd + offsetof(InstanceGroup, cull_inputs)) + u64{i} * 8);
            srv[i] = {entry != 0 ? R<u64>(R<u64>(entry + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view)) : 0, entry != 0 ? R<u64>(entry + offsetof(GpuBufferObject, buffer)) : 0, offsetof(GpuBuffer, input_view)};
        }
        const u32 m = R<u32>(rd + offsetof(InstanceGroup, ring_buffer_count));
        std::array<Src, 8> uav{};
        for (u32 i = 0; i < m && i < 8; ++i) {
            const u32 index = i < 2 ? (current_of(rd) ^ i) : i;
            const u64 entry = R<u64>(R<u64>(rd + offsetof(InstanceGroup, ring_buffers)) + u64{index} * 8);
            uav[i] = {entry != 0 ? R<u64>(entry + offsetof(GpuBuffer, write_view)) : 0, entry, offsetof(GpuBuffer, write_view)};
        }
        put(CbTable + 8, {cb1, ring0 != 0 ? R<u64>(ring0) : 0, offsetof(InstanceBlock, constant_buffer)});
        for (u32 i = 0; i < m && i < 8; ++i) {
            put(UavTable + i * 8, uav[i]);
        }
        for (u32 i = 0; i < n; ++i) {
            put(SrvTable + 8 + i * 8, srv[i]);
        }
        set_shader(R<u64>(D + offsetof(RenderDevice, compute_shaders) + u64{shader_index} * sizeof(ShaderSlot)));
        const s32 count = R<s32>(R<u64>(rd + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count));
        dispatch((static_cast<u32>(count) + 0x3fu) >> 6, 1, 1, site);
        if (clear_after) {
            const u64 zero = 0;
            put(CbTable + 8, {0, 0, 0});
            for (u32 i = 0; i < n; ++i) {
                put(SrvTable + 8 + i * 8, {0, 0, 0});
            }
            for (u32 i = 0; i < m && i < 8; ++i) {
                put(UavTable + i * 8, {0, 0, 0});
            }
            (void)zero;
            set_shader(0);
        }
    };
    nodes([&](u64, u64 sys) {
        const u64 rd = R<u64>(sys + offsetof(InstanceSystem, group));
        if ((R<u8>(sys + offsetof(InstanceSystem, system_flags[3])) & 1) != 0 || R<s32>(R<u64>(rd + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count)) == 0 || R<u32>(sys + offsetof(InstanceSystem, cull_shader)) == 0) {
            return;
        }
        fill_views(sys, rd, R<u32>(sys + offsetof(InstanceSystem, cull_shader)), false, At::AfterInstancingDraw1);
        if ((R<u8>(sys + offsetof(InstanceSystem, system_flags[2])) & 0x80) != 0 && live) {
            W<u32>(sys + offsetof(InstanceSystem, cull_shader), 0);
        }
    });
    nodes([&](u64, u64 sys) {
        const u64 rd = R<u64>(sys + offsetof(InstanceSystem, group));
        if ((R<u8>(sys + offsetof(InstanceSystem, system_flags[3])) & 1) != 0 || R<s32>(R<u64>(rd + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count)) == 0 || R<u32>(sys + offsetof(InstanceSystem, second_cull_shader)) == 0) {
            return;
        }
        fill_views(sys, rd, R<u32>(sys + offsetof(InstanceSystem, second_cull_shader)), true, At::AfterInstancingDraw2);
        // The fur's state for the CPU, asked for when the game saves a checkpoint. The fur task sets these flags on another thread, so also after ScanInst looked. The game makes the copy's
        // destination here at first use; we leave that to its own loop (ScanInst declines while it is missing). Without a destination the request stays for the next pass.
        const u32 flags = R<u32>(sys + offsetof(InstanceSystem, system_flags[0]));
        const u64 destination = R<u64>(rd + offsetof(InstanceGroup, copy_destination)), second_destination = R<u64>(rd + offsetof(InstanceGroup, second_copy_destination));
        std::atomic_ref<u32> request(*reinterpret_cast<u32*>(sys + offsetof(InstanceSystem, system_flags[0])));
        if ((flags & 0x20000000u) != 0 && live && destination != 0) {
            request.fetch_and(~0x20000000u);
            vcall(offsetof(ContextFunctions, copy_buffer), destination, R<u64>(rd + offsetof(InstanceGroup, copy_source)), 0, 0, 0);
            W<u32>(rd + offsetof(InstanceGroup, copied), 1);
        }
        if ((flags & 0x2000000u) != 0 && live && second_destination != 0) {
            Core::RareEvents::Note("instancing_flag_0x2000000", fmt::format("system {:#x}, flags {:#x}: the second resource copy of loop 2 (never verified before)", sys, flags));
            request.fetch_and(~0x2000000u);
            vcall(offsetof(ContextFunctions, copy_buffer), second_destination, R<u64>(rd + offsetof(InstanceGroup, second_copy_source)), 0, 0, 0);
            W<u32>(rd + offsetof(InstanceGroup, copied), 1);
        }
    });
    // ---- the scene's pass mask: the scene block and loops 3 to 5
    const u32 mask = R<u32>(F);
    if (mask != 0) {
        {
            const u64 destination = R<u64>(H + offsetof(InstanceConstants, scene_constant_buffer));
            if (live) {
                std::memcpy(reinterpret_cast<void*>(H + offsetof(InstanceConstants, scene_constants)), reinterpret_cast<const void*>(F), sizeof(InstanceConstants::scene_constants));
                update_live(destination, H + offsetof(InstanceConstants, scene_constants));
            } else {
                stage(destination, H + offsetof(InstanceConstants, scene_constants), reinterpret_cast<const u8*>(F), sizeof(InstanceConstants::scene_constants));
            }
            put(CbTable + 4 * u32{sizeof(u64)}, {destination, H, offsetof(InstanceConstants, scene_constant_buffer)});
            put(CbTable + 5 * u32{sizeof(u64)}, {R<u64>(H + offsetof(InstanceConstants, pass_constant_buffer)), H, offsetof(InstanceConstants, pass_constant_buffer)});
        }
        nodes([&](u64, u64 sys) {
            if (sys == 0) {
                return;
            }
            const u64 rd = R<u64>(sys + offsetof(InstanceSystem, group));
            if (rd == 0 || R<s32>(R<u64>(rd + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count)) == 0) {
                return;
            }
            set_shader(R<u64>(D + offsetof(RenderDevice, compute_shaders[54].shader)));
            put(UavTable, {R<u64>(rd + offsetof(InstanceGroup, indirect_write_view)), rd, offsetof(InstanceGroup, indirect_write_view)});
            dispatch(9, R<u32>(rd + offsetof(InstanceGroup, indirect_count)), 1, At::AfterInstancingDraw3);
        });
        wait();
        for (u32 k = 0; k < 9; ++k) {
            if (((mask >> (k & 0x1f)) & 1) == 0) {
                continue;
            }
            nodes([&](u64, u64 sys) {
                if (sys == 0) {
                    return;
                }
                const u64 rd = R<u64>(sys + offsetof(InstanceSystem, group));
                if (rd == 0) {
                    return;
                }
                const s32 count = R<s32>(R<u64>(rd + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count));
                if (count == 0) {
                    return;
                }
                // the counter block: H + 0x5d4 = count - 1, H + 0x5d8 = the pass
                const u64 destination = R<u64>(H + offsetof(InstanceConstants, pass_constant_buffer));
                const u32 width = std::min<u32>(R<u32>(destination + offsetof(ConstantBuffer, byte_count)), sizeof(InstancePassConstants));
                std::array<u8, sizeof(InstancePassConstants)> block{};
                std::memcpy(block.data(), reinterpret_cast<const void*>(H + offsetof(InstanceConstants, pass_constants)), sizeof(InstancePassConstants));
                const u32 counter = static_cast<u32>(count - 1);
                std::memcpy(block.data() + offsetof(InstancePassConstants, last_instance), &counter, 4);
                std::memcpy(block.data() + offsetof(InstancePassConstants, pass_index), &k, 4);
                if (live) {
                    W<u32>(H + offsetof(InstanceConstants, pass_constants.last_instance), counter);
                    W<u32>(H + offsetof(InstanceConstants, pass_constants.pass_index), k);
                    update_live(destination, H + offsetof(InstanceConstants, pass_constants));
                } else {
                    stage(destination, H + offsetof(InstanceConstants, pass_constants), block.data(), width);
                }
                // views: shader resource 0 is the object's current buffer, then its list; unordered access 0 / 1 / then its list
                const u32 current = current_of(rd);
                const u64 first = R<u64>(R<u64>(rd + offsetof(InstanceGroup, ring_buffers)) + u64{current} * 8);
                put(SrvTable, {R<u64>(first + offsetof(GpuBuffer, input_view)), first, offsetof(GpuBuffer, input_view)});
                const s32 n = R<s32>(rd + offsetof(InstanceGroup, update_input_count));
                for (s32 i = 0; i < n; ++i) {
                    const u64 entry = R<u64>(R<u64>(rd + offsetof(InstanceGroup, update_inputs)) + u64{static_cast<u32>(i)} * 8);
                    put(SrvTable + 8 + static_cast<u32>(i) * 8, {entry != 0 ? R<u64>(R<u64>(entry + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view)) : 0, entry != 0 ? R<u64>(entry + offsetof(GpuBufferObject, buffer)) : 0, offsetof(GpuBuffer, input_view)});
                }
                put(UavTable, {R<u64>(rd + offsetof(InstanceGroup, indirect_write_view)), rd, offsetof(InstanceGroup, indirect_write_view)});
                put(UavTable + 8, {R<u64>(rd + offsetof(InstanceGroup, pass_write_views) + u64{k} * 8), rd, u32{offsetof(InstanceGroup, pass_write_views)} + k * 8});
                const u32 extra = R<u32>(rd + offsetof(InstanceGroup, update_output_count));
                for (u32 i = 0; i < extra; ++i) {
                    const u32 index = i < 2 ? (current ^ i) : i;
                    const u64 entry = R<u64>(R<u64>(rd + offsetof(InstanceGroup, update_outputs)) + u64{index} * 8);
                    put(UavTable + (i + 2) * 8, {entry != 0 ? R<u64>(entry + offsetof(GpuBuffer, write_view)) : 0, entry, offsetof(GpuBuffer, write_view)});
                }
                if (const u64 ring = R<u64>(rd + offsetof(InstanceGroup, update_uploader)); ring != 0) {
                    put(CbTable + 6 * u32{sizeof(u64)}, {R<u64>(R<u64>(ring) + offsetof(InstanceBlock, constant_buffer)), R<u64>(ring), offsetof(InstanceBlock, constant_buffer)});
                }
                u32 shader_index = R<u32>(sys + offsetof(InstanceSystem, update_shader));
                if (shader_index == 0) {
                    shader_index = 0x33;
                }
                set_shader(R<u64>(D + offsetof(RenderDevice, compute_shaders) + u64{shader_index} * sizeof(ShaderSlot)));
                dispatch(1, 1, 1, At::AfterInstancingDraw4);
            });
        }
        wait();
        nodes([&](u64, u64 sys) {
            if (sys == 0) {
                return;
            }
            const u64 rd = R<u64>(sys + offsetof(InstanceSystem, group));
            if (rd == 0 || R<s32>(R<u64>(rd + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count)) == 0 || R<u32>(rd + offsetof(InstanceGroup, indirect_count)) <= 1) {
                return;
            }
            set_shader(R<u64>(D + offsetof(RenderDevice, compute_shaders[55].shader)));
            put(UavTable, {R<u64>(rd + offsetof(InstanceGroup, indirect_write_view)), rd, offsetof(InstanceGroup, indirect_write_view)});
            dispatch(9, R<u32>(rd + offsetof(InstanceGroup, indirect_count)) - 1, 1, At::AfterInstancingDraw5);
        });
        put(SrvTable, {0, 0, 0});
        put(UavTable, {0, 0, 0});
        put(UavTable + 8, {0, 0, 0});
    }
    put(CbTable, {0, 0, 0});
    put(SrvTable, {0, 0, 0});
}

struct IConfig {
    bool on{false};
};
const IConfig& ICfg() {
    static const IConfig config = [] {
        IConfig c;
        c.on = Core::Diag::On("TLG_INST_GEN", true); // TLG_INST_GEN=0 turns it off
        return c;
    }();
    return config;
}

struct IStats {
    ViewStats v;
    u64 eligible{0};
    u64 loops_without_work{0};
};
IStats& IS() {
    static IStats stats;
    return stats;
}

} // namespace

bool Enabled() {
    return Cfg().on;
}

// ------------------------------------------------------------------------------------------------------------------------------- P1: parallel passes
// TLG_VKB_PAR_ZPASS=1 (experiment, branch experimental-native-passes; with TLG_ZPASS_GEN=1 TLG_ZPASS_GEN_VIEWS=1+2): a shadow cascade pass (Z pass, view types 1 and 2) runs on a
// worker thread. The engine's thread only copies the device context (the pass's start state), makes the context's end state (the loop's prologue and epilogue words: what the next
// pass relies on), adds the counters of the worker's earlier passes, takes a block of the frame ring for the worker, puts a placeholder into our stream (Stream::OpenSplice) and
// returns. The worker scans the pass, writes it into its private context copy and draws from it: its jobs fill the placeholder; the resolver waits there, so the GPU order is the
// API order. The per-primitive matrices (BindMaterialResources) and the instance data (BindInstanceGroup) go into the worker's own copies of the engine's buffer objects and its ring block
// (the engine's thread keeps renaming the real ones for its own passes). What the scan cannot take yet (a variant not learned, mesh render data or a visibility cache entry not
// made: the engine's loop makes them at first use) is left out of this frame's pass and the next pass of that view runs on the engine's thread (the loop, and the generator learns).
// Another reason the scan declines switches the view back to the engine's thread for good.
namespace {
bool ParOn() { // default on since 2026-11-21 (owner play: heaviest and spears saves); TLG_VKB_PAR_ZPASS=0: the engine's loop
    return ParZpassSwitch();
}
std::atomic<u64> c_par_group_publish{0}; // P2: instance group binds made on the engine's thread at hand-overs
constexpr size_t ParCtxBytes = GraphicsContextCopyBytes; // the device context's words our draw path reads
constexpr u32 ParSlots = 8; // (2026-12-02: 4 -> 8, room for the G-buffer chunks next to the cascade passes)
// the render device's words the worker reads (the last ones: the visibility lists): copied at the hand-over like the context.
// The worker used to read the live render device after the engine's thread had moved on to its next pass (a cascade drawn with the next pass's setup: the sun's shadow
// map wrong for a frame or two, owner play 2026-11-21)
constexpr size_t ParRdBytes = RenderDeviceCopyBytes;
constexpr u32 ParRdMaxList = static_cast<u32>(RenderDeviceCopyQueryLists) - 1;
struct ParTask {
    u64 rd{}, desc{};
    u32 kind{0}; // 0 a shadow cascade (Z pass), 1 a G-buffer pass
    u64 mode{}, list{}, args{}, flags{}, query_mode{};
    u32 view{}, slot{};
    std::shared_ptr<std::unordered_map<u64, std::pair<u64, u64>>> moved; // P2 census (TLG_VKB_PAR_MOVED=1)
    u64 v_b60{0}; // P2: the G-buffer pass's texture at ctx + 0xb60, looked up on the engine's thread (GetGpuTexture refreshes this texture at each lookup)
    Core::Device::PassPlace* place{};
    u8* arena{};
    u64 arena_size{};
    u64 arena_bytes{0}; ///< issue 323: a G-buffer pass's arena from its own content (ParKickG); 0: from the view's last need (depth passes)
    u64 xtick_gen{0};
    u32 twin_image{~0u}; ///< decoupling stage 2 census: the image that handed this pass over (the worker may still run when the next image starts)
    Core::Device::PassFrame frame_state{}; ///< the frame's state at the hand-over: the render thread moves on to the next frame's while the worker draws
};
struct ParState {
    std::mutex m;
    std::condition_variable cv;
    std::deque<ParTask> tasks;
    std::array<std::vector<u8>, ParSlots> snapshots;
    std::array<std::vector<u8>, ParSlots> rd_snapshots; ///< the render device at the hand-over (ParRdBytes)
    std::array<std::array<u8, ConstantBufferCopyBytes>, ParSlots> rs_objects{}; ///< the resource set's buffer object at the hand-over
    // the pass's draw list as the hand-over left it: the engine may rebuild or reuse the list once its loop has returned (a cascade scanned late missed 34 or 58 casters:
    // the sun's shadow map wrong for two frames, owner play 2026-11-21). desc (0x40 bytes) -> list header (0x20) -> the batch pointer array, copied; the batches are the
    // engine's objects (read in place)
    struct ListCopy {
        std::array<u8, 0x40> desc{};
        std::array<u8, 0x20> list{};
        std::vector<u64> batches;
        u64 live_list{}; ///< the engine's list (census: changed by the time the worker reads it?)
    };
    std::array<ListCopy, ParSlots> lists;
    // the constant buffers bound in the context at the hand-over, frozen: the draw path reads a constant buffer's data address from its engine object (+ 0x60) at the draw,
    // and the engine's thread renames the same object for its next pass (both sun cascades drawn with one cascade's view constants, owner play 2026-11-21, spears).
    // Per slot: up to ParCbClones copies of engine buffer objects in the game heap (the backend tells engine objects by address)
    static constexpr u32 ParCbClones = 80;
    std::array<u8*, ParSlots> cb_clones{};
    std::atomic<u64> cbs_frozen{0};
    std::atomic<u64> list_changed{0}, list_checked{0};
    std::array<std::atomic<bool>, ParSlots> busy{};
    std::array<std::atomic<bool>, 16> serial_next{}, view_off{};
    // issue 130 (floors): a G-buffer frame has several passes, all on view 15, so one per-view "run the engine's loop next" flag was taken by whichever pass came next
    // and the pass that needed the loop (to create its variants / render data) never got it: its pieces stayed out for good (s17_SentinelTower roof floors). The request
    // is kept per pass (the engine's list header) instead; g_held counts passes the engine's thread kept (pieces to learn found before the hand-over)
    std::mutex g_serial_mutex;
    std::vector<u64> g_serial;
    std::atomic<u64> g_held{0}, g_learn_asked{0};
    std::mutex special_mutex; ///< draw lists (by their header) the worker found a vertex modifier batch in: ParKick keeps them on the engine's thread
    struct SpecialList {
        u64 list;
        u32 clean; ///< passes in a row without one
    };
    std::vector<SpecialList> special_lists;
    std::atomic<u32> special_count{0};
    std::array<std::atomic<u64>, 16> need{};
    std::atomic<s64> pend_draws{0}, pend_triangles{0};
    std::atomic<u64> calls{0}, passes{0}, no_slot{0}, copy_faults{0}, scan_faults{0}, worker_faults{0}, learn_frames{0}, views_off{0};
    std::atomic<u64> steps{0}, drawn{0}, refused{0}, unlearned{0}, rs_fail{0}, group_fail{0}, arena_more{0}, worker_ns{0};
    std::atomic<u64> moved_checked{0}, moved_cb{0}, moved_vb{0};
    std::mutex reasons_mutex;
    std::map<std::string, u64> reasons;
    struct WorkerMem {
        std::vector<u8> rs_clone = std::vector<u8>(0x200), group_clone = std::vector<u8>(0x200), rs_stage = std::vector<u8>(4096);
        // the copies of engine buffer objects live in the game's heap: our backend tells engine objects from anything else by address (IsHeapPointer; ObjectClass of
        // anything else is "not an engine object", which picks another pipeline and leaves the slot unbound)
        u8* rs_object{nullptr};
        u8* group_object{nullptr};
    };
    std::array<WorkerMem, 4> mem; // per worker thread
    bool started{false};
};
ParState& PS() {
    static ParState state;
    return state;
}
bool ParGOn() { // P2: the G-buffer passes on the workers too; default again since 2026-11-27, TLG_VKB_PAR_GBUFFER=0: off
    return ParGbufferSwitch();
}
constexpr u32 ParGView = 15; // the G-buffer's entry in the per-view switches
bool Learnable(const char* reason) {
    // 2026-12-02: "material without a render object" too (a material still loading: seen once in a heavy-scene session, it turned the G-buffer workers off for
    // the rest of the session, look-up view 119 -> 86-96 fps); the pass goes to the engine's loop once and back to the workers after
    for (const char* prefix : {"mesh render data not created yet", "variant key not learned yet", "visibility cache entry missing", "second render data not created yet",
                               "primitive without a cached variant", "material without a render object"}) {
        if (std::strncmp(reason, prefix, std::strlen(prefix)) == 0) {
            return true;
        }
    }
    return false;
}
u32 ParWorkers() { // TLG_VKB_PAR_WORKERS (1 to 4, default 2 since 2026-11-21: shadows alone gained nothing from 2, 121.0 vs 124.3; with the G-buffer passes 2 is the played set)
    static const u32 n = Core::Diag::IsSet("TLG_VKB_PAR_WORKERS") ? std::clamp<u32>(static_cast<u32>(Core::Diag::Int("TLG_VKB_PAR_WORKERS", 0)), 1, 4) : 2u;
    return n;
}
void ParTarget(Target& t, const ParTask& task, u32 index) {
    ParState& ps = PS();
    t.live = true;
    t.worker = true;
    t.base = ps.snapshots[task.slot].data();
    t.ring = task.arena;
    t.arena_size = task.arena_size;
    t.rs_clone = ps.mem[index].rs_object != nullptr ? ps.mem[index].rs_object : ps.mem[index].rs_clone.data();
    t.group_clone = ps.mem[index].group_object != nullptr ? ps.mem[index].group_object : ps.mem[index].group_clone.data();
    t.rs_stage = ps.mem[index].rs_stage.data();
}
void ParAskLoopFor(u64 list) { // the G-buffer pass with this list runs the engine's loop at its next hand-over
    ParState& ps = PS();
    std::scoped_lock lock{ps.g_serial_mutex};
    if (std::find(ps.g_serial.begin(), ps.g_serial.end(), list) == ps.g_serial.end() && ps.g_serial.size() < 64) {
        ps.g_serial.push_back(list);
    }
    ps.g_learn_asked.fetch_add(1, std::memory_order_relaxed);
}
bool ParTakeLoopFor(u64 list) {
    ParState& ps = PS();
    std::scoped_lock lock{ps.g_serial_mutex};
    if (const auto it = std::find(ps.g_serial.begin(), ps.g_serial.end(), list); it != ps.g_serial.end()) {
        ps.g_serial.erase(it);
        return true;
    }
    return false;
}
void ParReasons(const std::vector<const char*>& reasons, u32 view, u64 g_list = 0) {
    ParState& ps = PS();
    bool learn = false, off = false;
    for (const char* r : reasons) {
        (Learnable(r) ? learn : off) = true;
        std::scoped_lock lock{ps.reasons_mutex};
        ++ps.reasons[r];
    }
    if (off) {
        ps.view_off[view].store(true, std::memory_order_relaxed);
        ps.views_off.fetch_add(1, std::memory_order_relaxed);
    } else if (learn) {
        if (g_list != 0) {
            ParAskLoopFor(g_list);
        } else {
            ps.serial_next[view].store(true, std::memory_order_relaxed);
        }
        ps.learn_frames.fetch_add(1, std::memory_order_relaxed);
    }
}
/// Issue 323: a worker left pieces of its pass out (the engine's loop would have drawn them): a fault, counted (refused, rs_fail, group_fail) and
/// logged here (the first 16, then 32, 64, ...), so a case the hand-over's checks miss shows in every log
void ParNoteRefused(const Target& t, const ParTask& task) {
    static std::atomic<u64> n{0};
    const u64 k = n.fetch_add(1, std::memory_order_relaxed) + 1;
    if (k <= 16 || (k & (k - 1)) == 0) {
        LOG_WARNING(Render_Vulkan, "vkb pass worker: {} pass (view {}) left {} pieces out (#{}): binding failed {} ({} bytes of frame memory taken, {} at first), instance group failed {}",
                    task.kind == 1 ? "G-buffer" : "depth", task.view, t.refused, k, t.rs_fail, t.arena_need, task.arena_size, t.group_fail);
    }
}

void ParDone(const Target& t, const ParTask& task, u64 steps) {
    ParState& ps = PS();
    ps.pend_draws.fetch_add(t.draws, std::memory_order_relaxed);
    ps.pend_triangles.fetch_add(t.triangles, std::memory_order_relaxed);
    ps.need[task.view].store(t.arena_need, std::memory_order_relaxed);
    if (t.arena_more != 0) {
        ps.arena_more.fetch_add(1, std::memory_order_relaxed);
    }
    if (t.refused != 0) {
        ParNoteRefused(t, task);
    }
    if (t.special_left != 0 && task.kind == 0) {
        if (const u64 list = ps.lists[task.slot].live_list; list != 0) {
            std::scoped_lock lock{ps.special_mutex};
            if (std::none_of(ps.special_lists.begin(), ps.special_lists.end(), [&](const ParState::SpecialList& s) { return s.list == list; }) && ps.special_lists.size() < 64) {
                ps.special_lists.push_back({list, 0});
                ps.special_count.store(static_cast<u32>(ps.special_lists.size()), std::memory_order_relaxed);
            }
        }
    }
    ps.steps.fetch_add(steps, std::memory_order_relaxed);
    ps.drawn.fetch_add(static_cast<u64>(t.draws), std::memory_order_relaxed);
    ps.refused.fetch_add(t.refused, std::memory_order_relaxed);
    ps.unlearned.fetch_add(t.unlearned, std::memory_order_relaxed);
    ps.rs_fail.fetch_add(t.rs_fail, std::memory_order_relaxed);
    ps.group_fail.fetch_add(t.group_fail, std::memory_order_relaxed);
}
u64 ParListFor(u32 slot, bool desc);
void ParWorkG(ParTask& task, u32 index) {
    ParState& ps = PS();
    if (Core::TestDelay::GSkip()) [[unlikely]] { // bound test: no walk, no jobs (the caller still closes the placeholder and frees the slot)
        return;
    }
    KeptPlan<GPlan> kept_plan;
    GPlan& plan = kept_plan.Get();
    plan.mode = static_cast<u32>(task.mode);
    plan.flags = static_cast<u32>(task.flags);
    plan.query_mode = static_cast<u32>(task.query_mode);
    const u64 rd = reinterpret_cast<u64>(ps.rd_snapshots[task.slot].data()); // the render device as the hand-over left it
    GScanArgs scan_args{&plan, rd, ParListFor(task.slot, false), task.args, true};
    if (!NativeDraw::GuardedCall([](void* p) { ScanGBuffer(*static_cast<GScanArgs*>(p)); }, &scan_args)) {
        plan.scanned = false;
    }
    t_par_lookup_failed = false;
    plan.v_b60 = task.v_b60;
    if (!plan.scanned) {
        ps.scan_faults.fetch_add(1, std::memory_order_relaxed);
        ParAskLoopFor(task.list);
        return;
    }
    ParReasons(plan.reasons, ParGView, task.list);
    struct Args {
        Target t;
        const GPlan* plan;
        u64 rd;
        const u8* rs_object;
    } args{};
    ParTarget(args.t, task, index);
    args.t.moved_check = task.moved.get();
    args.plan = &plan;
    args.rd = rd;
    args.rs_object = ps.rs_objects[task.slot].data();
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<Args*>(p);
                const u64 rs_buffer = R<u64>(a->rd + offsetof(RenderDevice, frame_constants) + offsetof(ResourceBindings, buffer));
                if (rs_buffer != 0) {
                    std::memcpy(a->t.rs_clone, a->rs_object, ConstantBufferCopyBytes); // (the object as the hand-over left it)
                    const u32 size = std::min<u32>(R<u32>(reinterpret_cast<u64>(a->rs_object) + offsetof(ConstantBuffer, byte_count)), 4096);
                    std::memcpy(a->t.rs_stage, reinterpret_cast<const void*>(a->rd + offsetof(RenderDevice, frame_constants) + offsetof(ResourceBindings, rows[0])), size);
                } else {
                    a->t.rs_clone = nullptr;
                }
                GenerateGBuffer(a->t, *a->plan, a->plan->flags);
            },
            &args)) {
        ps.worker_faults.fetch_add(1, std::memory_order_relaxed);
    }
    ps.moved_checked.fetch_add(args.t.moved_checked, std::memory_order_relaxed);
    ps.moved_cb.fetch_add(args.t.moved_cb, std::memory_order_relaxed);
    ps.moved_vb.fetch_add(args.t.moved_vb, std::memory_order_relaxed);
    ParDone(args.t, task, plan.steps.size());
}
void ParWork(ParTask& task, u32 index) {
    if (task.kind == 1) {
        ParWorkG(task, index);
        return;
    }
    ParState& ps = PS();
    State& s = S();
    KeptPlan<Plan> kept_plan;
    Plan& plan = kept_plan.Get();
    const u64 rd = reinterpret_cast<u64>(ps.rd_snapshots[task.slot].data()); // the render device as the hand-over left it
    ScanArgs scan_args{&plan, rd, ParListFor(task.slot, true), &s.table, true};
    {
        std::unique_lock whole{s.mutex, std::defer_lock};
        if (!Core::Trims::On(Core::Trims::ScanTogether)) { // (as it was: the render thread and the other worker wait until this scan is over)
            whole.lock();
        }
        const auto table = HoldTable(s, rd);
        if (!NativeDraw::GuardedCall([](void* p) { ScanImpl(*static_cast<ScanArgs*>(p)); }, &scan_args)) {
            plan.scanned = false;
        }
    }
    if (!plan.scanned) {
        ps.scan_faults.fetch_add(1, std::memory_order_relaxed);
        ps.serial_next[task.view].store(true, std::memory_order_relaxed);
        return;
    }
    t_par_lookup_failed = false;
    ParReasons(plan.reasons, task.view);
    struct Args {
        Target t;
        const Plan* plan;
        u64 rd;
        const u8* rs_object;
    } args{};
    Target& t = args.t;
    ParTarget(t, task, index);
    args.plan = &plan;
    args.rd = rd;
    args.rs_object = ps.rs_objects[task.slot].data();
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* a = static_cast<Args*>(p);
                // the worker's copies of the resource set's buffer object and of its staging block (renamed / filled per primitive below)
                const u64 rs_buffer = R<u64>(a->rd + offsetof(RenderDevice, frame_constants) + offsetof(ResourceBindings, buffer));
                if (rs_buffer != 0) {
                    std::memcpy(a->t.rs_clone, a->rs_object, ConstantBufferCopyBytes); // (the object as the hand-over left it)
                    const u32 size = std::min<u32>(R<u32>(reinterpret_cast<u64>(a->rs_object) + offsetof(ConstantBuffer, byte_count)), 4096);
                    std::memcpy(a->t.rs_stage, reinterpret_cast<const void*>(a->rd + offsetof(RenderDevice, frame_constants) + offsetof(ResourceBindings, rows[0])), size);
                } else {
                    a->t.rs_clone = nullptr;
                }
                Generate(a->t, *a->plan);
            },
            &args)) {
        ps.worker_faults.fetch_add(1, std::memory_order_relaxed);
    }
    ParDone(t, task, plan.steps.size());
}
std::array<std::atomic<u64>, 16> g_worker_ns_by{}, g_worker_tasks_by{}; ///< census: worker walk time and tasks by pass (view, 15 = G-buffer chunk)
void ParWorkerMain(u32 index) {
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), index == 0 ? L"vkb:Pass1" : index == 1 ? L"vkb:Pass2" : index == 2 ? L"vkb:Pass3" : L"vkb:Pass4");
#endif
    ParState& ps = PS();
    t_par_worker = true;
    for (;;) {
        ParTask task;
        {
            std::unique_lock lock{ps.m};
            ps.cv.wait(lock, [&] { return !ps.tasks.empty(); });
            task = ps.tasks.front();
            ps.tasks.pop_front();
        }
        const auto t0 = std::chrono::steady_clock::now();
        Core::Device::Stream().DrawInto(task.place);
        Core::TestDelay::TwinImageThread(true, task.twin_image);
        Core::TestDelay::XtickThread(true, task.xtick_gen);
        Core::Device::Rules().UsePassFrame(&task.frame_state);
        ParWork(task, index);
        Core::TestDelay::TwinImageThread(false, ~0u);
        Core::TestDelay::XtickThread(false, 0);
        Core::Device::Stream().EndBatch();
        Core::Device::Rules().UsePassFrame(nullptr);
        Core::Device::Stream().DrawInto(nullptr);
        Core::Device::Stream().ClosePlace(task.place);
        ps.busy[task.slot].store(false, std::memory_order_release);
        const u64 worked = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        ps.worker_ns.fetch_add(worked, std::memory_order_relaxed);
        g_worker_ns_by[task.kind == 1 ? 15u : (task.view & 15u)].fetch_add(worked, std::memory_order_relaxed);
        g_worker_tasks_by[task.kind == 1 ? 15u : (task.view & 15u)].fetch_add(1, std::memory_order_relaxed);
    }
}
std::array<std::array<std::atomic<u64>, 2>, 13> g_refuse{}; ///< ParKickG census: [reason][passes, batches]
std::atomic<u64> c_gsplit{0}, c_gchunks{0}; ///< G-buffer passes split over the workers, their chunks
constexpr u32 GSplitMinBatches = 64;
void ParPublish() {
    ParState& ps = PS();
    nlohmann::json reasons = nlohmann::json::object();
    {
        std::scoped_lock lock{ps.reasons_mutex};
        for (const auto& [r, n] : ps.reasons) {
            reasons[r] = n;
        }
    }
    nlohmann::json out = {{"calls", ps.calls.load()}, {"passes", ps.passes.load()}, {"no_slot", ps.no_slot.load()}, {"copy_faults", ps.copy_faults.load()},
                          {"scan_faults", ps.scan_faults.load()}, {"worker_faults", ps.worker_faults.load()}, {"learn_frames", ps.learn_frames.load()}, {"g_held", ps.g_held.load()}, {"g_learn_asked", ps.g_learn_asked.load()},{"list_checked", ps.list_checked.load()}, {"cbs_frozen", ps.cbs_frozen.load()}, {"list_changed", ps.list_changed.load()},
                          {"views_off", ps.views_off.load()}, {"steps", ps.steps.load()}, {"drawn", ps.drawn.load()}, {"refused", ps.refused.load()},
                          {"unlearned", ps.unlearned.load()}, {"rs_fail", ps.rs_fail.load()}, {"group_fail", ps.group_fail.load()}, {"arena_more", ps.arena_more.load()},
                          {"worker_ms", static_cast<double>(ps.worker_ns.load()) / 1e6}, {"reasons", reasons},
                          {"groups_published", c_par_group_publish.load()}, {"moved_checked", ps.moved_checked.load()}, {"moved_cb", ps.moved_cb.load()}, {"moved_vb", ps.moved_vb.load()}, {"draw", NativeDraw::WorkerDrawStats()}};
    {
        static const char* why[13] = {"no list", "mode 1", "query mode 1", "query mode 2", "query mode 5", "view off", "loop asked (learn)", "list unreadable",
                                      "first-use pieces missing (learn)", "no worker slot", "list copy failed", "TAKEN by a worker",
                                      "the worker could not bind all of it (arena or resource set block)"};
        nlohmann::json g = nlohmann::json::object();
        for (u32 i = 0; i < 13; ++i) {
            g[why[i]] = {g_refuse[i][0].load(), g_refuse[i][1].load()};
        }
        out["gbuffer_kick_passes_batches"] = g;
        out["gbuffer_split_passes"] = c_gsplit.load();
        out["gbuffer_split_chunks"] = c_gchunks.load();
        nlohmann::json wb = nlohmann::json::array();
        for (u32 i = 0; i < 16; ++i) {
            wb.push_back({g_worker_tasks_by[i].load(), g_worker_ns_by[i].load() / 1000});
        }
        out["worker_tasks_us_by_pass"] = wb;
    }
    DebugServer::Publish("par_zpass", std::move(out));
}
/// P2: the engine-visible part of the pass's instance group binds (BindInstanceGroup's uploader: the staged data into a new ring block, the node's buffer renamed, the
/// double buffer toggled), made on the engine's thread at the hand-over, in the pass's batch order: later passes read a group's buffer as the pass left it. The worker draws
/// from its own copies of the same staged data.
void ParPublishGroups(u64 list, u32 stamp) {
    struct Args {
        u64 list;
        u32 stamp;
    } args{list, stamp};
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<Args*>(p);
            const u64 array = R<u64>(a->list);
            const u32 count = R<u32>(a->list + offsetof(GameArray, count));
            const u64 holder = R<u64>(Global(At::GraphicsLibraryDevice));
            for (u32 b = 0; b < count && b < 100000; ++b) {
                const u64 batch = R<u64>(array + u64{b} * 8);
                const u64 group = batch != 0 && R<u64>(batch + offsetof(BatchHead, mesh_buffer)) != 0 ? R<u64>(batch + offsetof(BatchHead, shared_node)) : 0;
                const u64 group_inner = group != 0 ? R<u64>(group + offsetof(SharedObjectNode, shared_object)) : 0;
                const u64 group_object = group_inner != 0 ? R<u64>(group_inner + offsetof(InstanceSystem, group)) : 0;
                if (group_object == 0 || R<u32>(R<u64>(group_object + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count)) == 0) {
                    continue;
                }
                const u64 uploader = R<u64>(group_object + offsetof(InstanceGroup, draw_uploader));
                if (uploader == 0) {
                    continue;
                }
                const u64 node = R<u64>(uploader);
                const u64 buffer = R<u64>(node + offsetof(InstanceBlock, constant_buffer));
                const s32 index = R<s32>(uploader + offsetof(InstanceUploader, staged_index));
                const u64 value = R<u64>(uploader + offsetof(InstanceUploader, staged_destinations) + static_cast<u64>(index & 1) * 8);
                const u64 staged = R<u64>(uploader + offsetof(InstanceUploader, staged_source));
                const s32 staged_bytes = R<s32>(uploader + offsetof(InstanceUploader, staged_byte_count));
                if ((index != 0 && index != 1) || buffer == 0 || R<s32>(buffer + offsetof(ConstantBuffer, usage)) != 1 || (R<u8>(buffer + offsetof(ConstantBuffer, access_flags)) & 4) == 0 || R<u32>(buffer + offsetof(ConstantBuffer, byte_count)) == 0 ||
                    staged_bytes < 0 || value == 0) {
                    continue;
                }
                std::memcpy(reinterpret_cast<void*>(value), reinterpret_cast<const void*>(staged), static_cast<size_t>(staged_bytes));
                W<u64>(node, value);
                const u32 size = R<u32>(buffer + offsetof(ConstantBuffer, byte_count));
                void* block = reinterpret_cast<void*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(holder + offsetof(GraphicsDevice, frame_memory)), size, 0x10));
                Core::NativeDraw::NoteLongLived(buffer, reinterpret_cast<u64>(block), size);
                std::memcpy(block, reinterpret_cast<const void*>(value), size);
                WriteRename(buffer, reinterpret_cast<u64>(block), size, a->stamp);
                W<u8>(uploader + offsetof(InstanceUploader, staged_index), R<u8>(uploader + offsetof(InstanceUploader, staged_index)) ^ 1);
                c_par_group_publish.fetch_add(1, std::memory_order_relaxed);
            }
        },
        &args);
}
/// The words of the context a draw reads and leaves behind lie at its two ends (all offsets of the draw path: below 0x4800, and 0x130c8, 0x130e0); between them is the engine's
/// constant update engine, which only its own PrepareDraw uses (never on a worker)
constexpr size_t ParCtxFront = 0x5000, ParCtxBack = 0x12f00;
/// A free context copy slot with the context copied into it (ParSlots: none)
u32 ParSnapshot(u64 ctx, u64 rd) {
    ParState& ps = PS();
    u32 slot = ParSlots;
    for (u32 i = 0; i < ParSlots; ++i) {
        bool expected = false;
        if (ps.busy[i].compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            slot = i;
            break;
        }
    }
    if (slot == ParSlots) {
        ps.no_slot.fetch_add(1, std::memory_order_relaxed);
        return ParSlots;
    }
    std::vector<u8>& snap = ps.snapshots[slot];
    if (snap.size() != ParCtxBytes) {
        snap.assign(ParCtxBytes, 0);
    }
    std::vector<u8>& rd_snap = ps.rd_snapshots[slot];
    if (rd_snap.size() != ParRdBytes) {
        rd_snap.assign(ParRdBytes, 0);
    }
    struct CopyArgs {
        u8* dst;
        u64 src;
        u8* rd_dst;
        u64 rd;
        u8* rs_dst;
        bool ok, small;
    } copy{snap.data(), ctx, rd_snap.data(), rd, ps.rs_objects[slot].data(), false, Core::Trims::On(Core::Trims::Ahead)};
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* c = static_cast<CopyArgs*>(p);
                if (c->small) {
                    std::memcpy(c->dst, reinterpret_cast<const void*>(c->src), ParCtxFront);
                    std::memcpy(c->dst + ParCtxBack, reinterpret_cast<const void*>(c->src + ParCtxBack), ParCtxBytes - ParCtxBack);
                } else {
                    std::memcpy(c->dst, reinterpret_cast<const void*>(c->src), ParCtxBytes);
                }
                std::memcpy(c->rd_dst, reinterpret_cast<const void*>(c->rd), ParRdBytes);
                if (const u64 rs_buffer = R<u64>(c->rd + offsetof(RenderDevice, frame_constants) + offsetof(ResourceBindings, buffer)); rs_buffer != 0) {
                    std::memcpy(c->rs_dst, reinterpret_cast<const void*>(rs_buffer), ConstantBufferCopyBytes);
                }
                c->ok = R<u32>(c->rd + offsetof(RenderDevice, query_frame)) <= ParRdMaxList;
            },
            &copy) ||
        !copy.ok) {
        ps.busy[slot].store(false, std::memory_order_release);
        ps.copy_faults.fetch_add(1, std::memory_order_relaxed);
        return ParSlots;
    }
    {
        std::scoped_lock lock{ps.m};
        if (!ps.started) {
            ps.started = true;
            using GuestMalloc = u64(PS4_SYSV_ABI*)(u64);
            for (auto& mem : ps.mem) { // the game's malloc (libc thunk Malloc), on the engine's thread
                const u64 a = reinterpret_cast<GuestMalloc>(Global(At::Malloc))(0x200);
                const u64 b = reinterpret_cast<GuestMalloc>(Global(At::Malloc))(0x200);
                mem.rs_object = IsHeapPointer(a) ? reinterpret_cast<u8*>(a) : nullptr;
                mem.group_object = IsHeapPointer(b) ? reinterpret_cast<u8*>(b) : nullptr;
                LOG_INFO(Core, "P2: worker buffer object copies in the game heap: {:#x} {:#x}", a, b);
            }
            for (auto& pool : ps.cb_clones) {
                const u64 a = reinterpret_cast<GuestMalloc>(Global(At::Malloc))(u64{ParState::ParCbClones} * 0x200);
                pool = IsHeapPointer(a) ? reinterpret_cast<u8*>(a) : nullptr;
            }
            for (u32 i = 0; i < ParWorkers(); ++i) {
                std::thread{ParWorkerMain, i}.detach();
            }
        }
    }
    if (u8* pool = ps.cb_clones[slot]; pool != nullptr) {
        struct FreezeArgs {
            u8* snap;
            u8* pool;
            u32 used;
            std::array<u64, ParState::ParCbClones> originals;
        } f{snap.data(), pool, 0, {}};
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* f = static_cast<FreezeArgs*>(p);
                for (u32 stage = 0; stage < 5; ++stage) {
                    for (u32 i = 0; i < 16; ++i) {
                        const u64 at = offsetof(GraphicsContext, vertex_constant_buffers[0]) + stage * sizeof(GraphicsContext::vertex_constant_buffers) + i * 8;
                        u64 object = 0;
                        std::memcpy(&object, f->snap + at, 8);
                        if (object == 0 || !IsHeapPointer(object) || (object & 7) != 0) {
                            continue;
                        }
                        u64 clone = 0;
                        for (u32 k = 0; k < f->used; ++k) { // (the same object in two slots: one clone)
                            if (f->originals[k] == object) {
                                clone = reinterpret_cast<u64>(f->pool + k * 0x200);
                                break;
                            }
                        }
                        if (clone == 0) {
                            if (f->used == ParState::ParCbClones) {
                                continue;
                            }
                            u8* c = f->pool + f->used * 0x200;
                            std::memcpy(c, reinterpret_cast<const void*>(object), 0x200);
                            f->originals[f->used++] = object;
                            clone = reinterpret_cast<u64>(c);
                        }
                        std::memcpy(f->snap + at, &clone, 8);
                    }
                }
            },
            &f);
        ps.cbs_frozen.fetch_add(f.used, std::memory_order_relaxed);
    }
    return slot;
}
/// Copies the pass's draw list into the slot (the engine's thread, at the hand-over). `desc` 0: a G-buffer pass (only the list). False: unreadable (no hand-over).
bool ParCopyList(u32 slot, u64 desc, u64 list) {
    ParState::ListCopy& c = PS().lists[slot];
    struct Args {
        ParState::ListCopy* c;
        u64 desc, list;
        bool ok;
    } a{&c, desc, list, false};
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<Args*>(p);
            ParState::ListCopy& c = *a->c;
            if (a->desc != 0) {
                std::memcpy(c.desc.data(), reinterpret_cast<const void*>(a->desc), c.desc.size());
                a->list = R<u64>(a->desc);
            }
            c.live_list = a->list;
            if (a->list == 0) {
                a->ok = true; // (the scan declines it)
                return;
            }
            std::memcpy(c.list.data(), reinterpret_cast<const void*>(a->list), c.list.size());
            const u64 array = R<u64>(a->list);
            const u32 count = R<u32>(a->list + offsetof(GameArray, count));
            if (array == 0 || count > 100000) {
                a->ok = true; // (the scan declines it)
                return;
            }
            c.batches.resize(count);
            std::memcpy(c.batches.data(), reinterpret_cast<const void*>(array), u64{count} * 8);
            const u64 copied = reinterpret_cast<u64>(c.batches.data());
            std::memcpy(c.list.data(), &copied, 8);
            a->ok = true;
        },
        &a);
    if (!a.ok) {
        return false;
    }
    if (desc != 0) {
        const u64 list_copy = c.live_list != 0 ? reinterpret_cast<u64>(c.list.data()) : 0;
        std::memcpy(c.desc.data(), &list_copy, 8);
    }
    return true;
}
/// The worker: the copied desc / list for the scan; counts whether the engine's list changed since the hand-over
u64 ParListFor(u32 slot, bool desc) {
    ParState& ps = PS();
    ParState::ListCopy& c = ps.lists[slot];
    struct Args {
        ParState::ListCopy* c;
        bool changed;
    } a{&c, false};
    if (c.live_list != 0 && NativeDraw::GuardedCall(
                                [](void* p) {
                                    auto* a = static_cast<Args*>(p);
                                    const ParState::ListCopy& c = *a->c;
                                    const u64 array = R<u64>(c.live_list);
                                    const u32 count = R<u32>(c.live_list + offsetof(GameArray, count));
                                    a->changed = count != c.batches.size() ||
                                                 (array != 0 && count <= 100000 && std::memcmp(reinterpret_cast<const void*>(array), c.batches.data(), u64{count} * 8) != 0);
                                },
                                &a)) {
        ps.list_checked.fetch_add(1, std::memory_order_relaxed);
        if (a.changed) {
            ps.list_changed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (desc) {
        return reinterpret_cast<u64>(c.desc.data());
    }
    return c.live_list != 0 ? reinterpret_cast<u64>(c.list.data()) : 0;
}
/// The shared tail of a hand-over: the counters of the worker's earlier passes, its ring block, the placeholder, the task
void ParSend(ParTask task) {
    ParState& ps = PS();
    task.frame_state = Core::Device::Rules().TakePassFrame();
    const u64 rd = task.rd;
    if (const s64 d = ps.pend_draws.exchange(0, std::memory_order_relaxed); d != 0) {
        W<s32>(rd + offsetof(RenderDevice, draw_count), R<s32>(rd + offsetof(RenderDevice, draw_count)) + static_cast<s32>(d));
    }
    if (const s64 tr = ps.pend_triangles.exchange(0, std::memory_order_relaxed); tr != 0) {
        W<s32>(rd + offsetof(RenderDevice, triangle_count), R<s32>(rd + offsetof(RenderDevice, triangle_count)) + static_cast<s32>(tr));
    }
    // issue 323: a G-buffer pass brings its own size (ParKickG); a depth pass (one per shadow view) takes twice its view's last need
    const u64 bytes = task.arena_bytes != 0 ? task.arena_bytes : std::clamp<u64>(ps.need[task.view].load(std::memory_order_relaxed) * 2, ParArenaMin, ParArenaMax);
    const u64 holder = R<u64>(Global(At::GraphicsLibraryDevice));
    task.arena = reinterpret_cast<u8*>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64)>(Global(At::AllocateFrameMemory))(R<u64>(holder + offsetof(GraphicsDevice, frame_memory)), bytes, 0x100));
    task.arena_size = task.arena != nullptr ? bytes : 0;
    // debug (TLG_VKB_PAR_INLINE=1): the worker's code runs here, on the engine's thread, without a placeholder (the worker's inputs without another thread)
    static const bool inline_run = Core::Diag::On("TLG_VKB_PAR_INLINE", false, Core::Diag::Off::NotOne);
    if (inline_run) {
        const bool was = t_par_worker;
        t_par_worker = true;
        ParWork(task, 3);
        static const bool copy_back = Core::Diag::On("TLG_VKB_PAR_COPYBACK", false, Core::Diag::Off::NotOne);
        if (copy_back) { // debug: the context words the pass loop writes (up to the end of its tables) as the worker's copy left them (is the end state the difference?)
            std::memcpy(reinterpret_cast<void*>(R<u64>(task.rd + offsetof(RenderDevice, context))), ps.snapshots[task.slot].data(), GraphicsContextTablesEnd);
        }
        Core::Device::Stream().EndBatch();
        t_par_worker = was;
        ps.busy[task.slot].store(false, std::memory_order_release);
        ps.passes.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    task.place = Core::Device::Stream().OpenPlace(task.kind == 1 ? 15u : (task.view & 15u)); // the number: census, the wait by pass
    task.twin_image = Core::TestDelay::TwinImageNow();
    task.xtick_gen = Core::TestDelay::XtickGenNow();
    {
        std::scoped_lock lock{ps.m};
        ps.tasks.push_back(task);
    }
    ps.cv.notify_one();
    ps.passes.fetch_add(1, std::memory_order_relaxed);
    // debug (TLG_VKB_PAR_SYNC=1, no gain by design): the engine's thread waits until the worker is done (rules a timing race in or out)
    static const bool sync = Core::Diag::On("TLG_VKB_PAR_SYNC", false, Core::Diag::Off::NotOne);
    if (sync) {
        while (ps.busy[task.slot].load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }
}
/// P2: a G-buffer pass (DrawGBufferPrimitives) handed to the worker. The context's end state as the loop leaves it: the stage mode word, ctx + 0x68 (the last
/// batch with a mesh: its group's word or 0), the epilogue (ctx + 0x580 and + 0x980, 0x400 bytes each, cleared; the default raster state; the flags state object and the last
/// batch's flags value when the pass has flags)
bool ParKickG(u64 rd, u64 mode, u64 list, u64 args, u64 flags, u64 query_mode) {
    ParState& ps = PS();
    const u64 batches = list != 0 ? R<u32>(list + offsetof(GameArray, count)) : 0;
    const auto refuse = [&](u32 why) { // census: the G-buffer passes left on the engine's thread, by reason, with their batches
        g_refuse[why][0].fetch_add(1, std::memory_order_relaxed);
        g_refuse[why][1].fetch_add(batches, std::memory_order_relaxed);
        return false;
    };
    if ((ps.calls.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        ParPublish();
    }
    if (list == 0) {
        return refuse(0);
    }
    if (mode == 1) {
        return refuse(1);
    }
    if (query_mode == 1 || query_mode == 2 || query_mode == 5) {
        return refuse(2 + (query_mode == 2 ? 1 : query_mode == 5 ? 2 : 0));
    }
    if (ps.view_off[ParGView].load(std::memory_order_relaxed)) {
        return refuse(5);
    }
    if (ParTakeLoopFor(list)) {
        return refuse(6);
    }
    struct Head {
        u64 rd, list, flags, ctx, v68;
        u32 last_flags;
        bool ok, learn;
        u64 arena;  // issue 323: what the worker can take from its arena for this pass (an upper bound)
        bool unfit; // issue 323: a block the worker cannot make (the resource set's constant buffer of another shape or larger than its staging block)
    } head{rd, list, flags, 0, 0, 0, false, false, 0, false};
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* h = static_cast<Head*>(p);
                h->ctx = R<u64>(h->rd + offsetof(RenderDevice, context));
                const u64 array = R<u64>(h->list);
                const u32 count = R<u32>(h->list + offsetof(GameArray, count));
                if (h->ctx == 0 || (count != 0 && (array == 0 || count > 100000))) {
                    return;
                }
                const s32 indirect_mode = R<s32>(h->rd + offsetof(RenderDevice, indirect_draws_wanted[0]));
                h->v68 = R<u64>(h->rd + offsetof(RenderDevice, vertex_layouts[5]));
                h->last_flags = static_cast<u32>(h->flags);
                for (u32 b = count; b-- > 0;) {
                    const u64 batch = R<u64>(array + u64{b} * 8);
                    if (batch == 0) {
                        continue;
                    }
                    if (b == count - 1) {
                        h->last_flags = (static_cast<u32>(R<u16>(batch + offsetof(BatchHead, batch_flags)) & 4) << 4) | static_cast<u32>(h->flags);
                    }
                    if (R<u64>(batch + offsetof(BatchHead, mesh_buffer)) != 0) {
                        h->v68 = R<u64>(batch + offsetof(BatchHead, shared_node)) != 0 ? (indirect_mode == 0 ? R<u64>(h->rd + offsetof(RenderDevice, vertex_layouts[8])) : R<u64>(h->rd + offsetof(RenderDevice, vertex_layouts[5]))) : 0;
                        break;
                    }
                }
                // issue 130 (floors): what ScanGBuffer leaves out because the engine's loop creates it at first use (render data, the primitive's cached variant). A worker
                // would draw the pass without those pieces and the loop would never run to create them, so such a pass stays on this thread this time (the loop then makes
                // them and the worker takes the pass from the next frame on). Same tests as the scan, any pass, read on the live list before the hand-over
                for (u32 b = 0; b < count && !h->learn; ++b) {
                    const u64 batch = R<u64>(array + u64{b} * 8);
                    if (batch == 0 || R<u64>(batch + offsetof(BatchHead, instance_source)) != 0) {
                        continue;
                    }
                    if (const u64 second = R<u64>(batch + offsetof(BatchHead, skinned_source)); second != 0) {
                        const u64 second_data = R<u64>(second + offsetof(MeshBuffer, holder));
                        if (second_data == 0 || R<u64>(second_data + offsetof(MeshBufferHolder, buffers)) == 0) {
                            h->learn = true;
                            break;
                        }
                    }
                    const u64 mesh = R<u64>(batch + offsetof(BatchHead, mesh_buffer));
                    if (mesh == 0) {
                        continue;
                    }
                    const u64 render_data = R<u64>(mesh + offsetof(MeshBuffer, holder));
                    if (render_data == 0 || R<u64>(render_data + offsetof(MeshBufferHolder, buffers)) == 0) {
                        h->learn = true;
                        break;
                    }
                    if (const u64 group = R<u64>(batch + offsetof(BatchHead, shared_node)); group != 0) {
                        const u64 group_inner = R<u64>(group + offsetof(SharedObjectNode, shared_object));
                        const u64 group_object = group_inner != 0 ? R<u64>(group_inner + offsetof(InstanceSystem, group)) : 0;
                        if (group_object == 0 || R<u32>(R<u64>(group_object + offsetof(InstanceGroup, instances)) + offsetof(GpuBufferObject, used_count)) == 0) {
                            continue; // the scan reads no primitives of this batch
                        }
                    }
                    const u16 prim_count = R<u16>(batch + offsetof(BatchHead, part_count));
                    const u64 prim_array = R<u64>(batch + offsetof(BatchHead, parts));
                    for (u32 p = 0; p < prim_count; ++p) {
                        const u64 record = prim_array + u64{p} * sizeof(InstanceRecord);
                        const u64 data = R<u64>(record + offsetof(InstanceRecord, part_data));
                        if (data == 0 || R<s32>(record + offsetof(InstanceRecord, stored_variant)) >= 0) {
                            continue;
                        }
                        if (R<u64>(data + offsetof(PartDrawData, colour_variant)) == 0 || R<u32>(record + offsetof(InstanceRecord, not_ready)) != 0) {
                            h->learn = true;
                            break;
                        }
                    }
                }
                // issue 323: the worker's arena, from this pass: each primitive takes at most one block of the resource set's constant buffer (ResourceSetStep), each
                // instance group batch one block of its group's buffer (GroupBindWorker); WorkerAlloc puts each block at a 256 byte boundary. The same buffer the
                // worker's copy of the render device holds (its snapshot is taken below); a buffer of another shape is refused by the worker for every primitive
                const auto block = [](u64 bytes) { return (bytes + 255) & ~u64{255}; };
                const u64 rs_buffer = R<u64>(h->rd + offsetof(RenderDevice, frame_constants) + offsetof(ResourceBindings, buffer));
                const u32 rs_size = rs_buffer != 0 ? R<u32>(rs_buffer + offsetof(ConstantBuffer, byte_count)) : 0;
                h->unfit = rs_buffer == 0 || R<s32>(rs_buffer + offsetof(ConstantBuffer, usage)) != 1 || (R<u8>(rs_buffer + offsetof(ConstantBuffer, access_flags)) & 4) == 0 || rs_size < 112 || rs_size > ParStageBytes;
                for (u32 b = 0; b < count && !h->unfit; ++b) {
                    const u64 batch = R<u64>(array + u64{b} * 8);
                    if (batch == 0) {
                        continue;
                    }
                    h->arena += u64{R<u16>(batch + offsetof(BatchHead, part_count))} * block(rs_size);
                    if (const u64 group = R<u64>(batch + offsetof(BatchHead, shared_node)); group != 0) {
                        const u64 group_inner = R<u64>(group + offsetof(SharedObjectNode, shared_object));
                        const u64 group_object = group_inner != 0 ? R<u64>(group_inner + offsetof(InstanceSystem, group)) : 0;
                        const u64 uploader = group_object != 0 ? R<u64>(group_object + offsetof(InstanceGroup, draw_uploader)) : 0;
                        const u64 buffer = uploader != 0 ? R<u64>(R<u64>(uploader) + offsetof(InstanceBlock, constant_buffer)) : 0;
                        if (buffer != 0) {
                            h->arena += block(R<u32>(buffer + offsetof(ConstantBuffer, byte_count)));
                        }
                    }
                }
                h->ok = true;
            },
            &head) ||
        !head.ok) {
        return refuse(7);
    }
    if (head.learn) {
        ps.g_held.fetch_add(1, std::memory_order_relaxed);
        return refuse(8);
    }
    // issue 323: a pass the worker cannot bind in full is drawn by the engine's loop (the worker has no way back once it has the pass)
    if (head.unfit || head.arena > ParArenaMax) {
        return refuse(12);
    }
    const u64 ctx = head.ctx;
    const u32 slot = ParSnapshot(ctx, rd);
    if (slot == ParSlots) {
        return refuse(9);
    }
    if (!ParCopyList(slot, 0, list)) {
        PS().busy[slot].store(false, std::memory_order_release);
        return refuse(10);
    }
    // 2026-12-02 (look-up view of the heaviest save: one worker walking ~3,500 draws was the frame's chain, the recorder waiting at its splice 6 ms a frame):
    // a large pass is split in two chunks of about equal primitives, each with its own copy slot taken here, before the hand-over below changes the context
    // (both chunks start from the pass's state), and its own splice placeholder, opened in order. The engine-visible end state stays the whole list's.
    if (Core::TestDelay::GbufHalf()) [[unlikely]] { // bound test: half the batches
        ParState::ListCopy& lc = PS().lists[slot];
        u32 n;
        std::memcpy(&n, lc.list.data() + offsetof(GameArray, count), 4);
        n /= 2;
        std::memcpy(lc.list.data() + offsetof(GameArray, count), &n, 4);
    }
    // N chunks (TLG_VKB_PAR_GCHUNKS / /test_delay?gchunks=N, at most the pass workers), cut at equal shares of the primitives
    std::array<u32, 4> slots{slot, ParSlots, ParSlots, ParSlots};
    u32 chunks = 1;
    const u32 want = Core::TestDelay::GSplit() && batches >= GSplitMinBatches ? std::min<u32>({Core::TestDelay::GChunks(), ParWorkers(), 4u}) : 1u;
    for (; chunks < want; ++chunks) {
        const u32 extra = ParSnapshot(ctx, rd);
        if (extra == ParSlots) {
            break;
        }
        if (!ParCopyList(extra, 0, list)) {
            PS().busy[extra].store(false, std::memory_order_release);
            break;
        }
        slots[chunks] = extra;
    }
    if (chunks > 1) {
        std::vector<u64> all = PS().lists[slot].batches;
        {
            u32 listed; // (the half bound test shortens the copy's count, not its vector)
            std::memcpy(&listed, PS().lists[slot].list.data() + offsetof(GameArray, count), 4);
            if (listed < all.size()) {
                all.resize(listed);
            }
        }
        const u32 count = static_cast<u32>(all.size());
        std::vector<u32> weight(count, 1);
        std::pair<std::vector<u32>*, const std::vector<u64>*> weigh{&weight, &all}; // each batch weighs its primitive count
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* w = static_cast<std::pair<std::vector<u32>*, const std::vector<u64>*>*>(p);
                for (size_t i = 0; i < w->second->size(); ++i) {
                    const u64 batch = (*w->second)[i];
                    (*w->first)[i] = batch != 0 ? std::max<u32>(1, R<u16>(batch + offsetof(BatchHead, part_count))) : 1;
                }
            },
            &weigh);
        u64 total = 0;
        for (const u32 w : weight) {
            total += w;
        }
        std::array<u32, 5> cut{};
        cut[chunks] = count;
        u64 acc = 0;
        u32 i = 0;
        for (u32 c = 1; c < chunks; ++c) {
            for (; i < count && acc * chunks < total * c; ++i) {
                acc += weight[i];
            }
            cut[c] = i;
        }
        bool ok = true;
        for (u32 c = 0; c < chunks; ++c) {
            ok &= cut[c + 1] > cut[c];
        }
        if (!ok) {
            for (u32 c = 1; c < chunks; ++c) {
                PS().busy[slots[c]].store(false, std::memory_order_release);
                slots[c] = ParSlots;
            }
            chunks = 1;
        } else {
            for (u32 c = 0; c < chunks; ++c) {
                ParState::ListCopy& lc = PS().lists[slots[c]];
                lc.batches.assign(all.begin() + cut[c], all.begin() + cut[c + 1]);
                const u64 array = reinterpret_cast<u64>(lc.batches.data());
                const u32 n = cut[c + 1] - cut[c];
                std::memcpy(lc.list.data(), &array, 8);
                std::memcpy(lc.list.data() + offsetof(GameArray, count), &n, 4);
            }
            c_gsplit.fetch_add(1, std::memory_order_relaxed);
            c_gchunks.fetch_add(chunks, std::memory_order_relaxed);
        }
    }
    g_refuse[11][0].fetch_add(1, std::memory_order_relaxed); // taken
    g_refuse[11][1].fetch_add(batches, std::memory_order_relaxed);
    NativeDraw::HandOverTargets(ctx);
    ParPublishGroups(list, R<u32>(ctx + offsetof(GraphicsContext, frame_stamp)));
    if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != 4) {
        W<u32>(ctx + offsetof(GraphicsContext, topology), 4);
        W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
    }
    W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), head.v68);
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, vertex_shader_views)), 0, sizeof(GraphicsContext::vertex_shader_views));
    std::memset(reinterpret_cast<void*>(ctx + offsetof(GraphicsContext, pixel_shader_views)), 0, sizeof(GraphicsContext::pixel_shader_views));
    if (const u64 raster = R<u64>(rd + offsetof(RenderDevice, rasterizer_states[0])); R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != raster) {
        W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), raster);
        W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
    }
    W<u64>(ctx + offsetof(GraphicsContext, depth_stencil_state), R<u64>(rd + offsetof(RenderDevice, depth_stencil_states[3])));
    W<u32>(ctx + offsetof(GraphicsContext, stencil_reference), flags != 0 ? head.last_flags : 0);
    W<u8>(ctx + offsetof(GraphicsContext, depth_stencil_changed), 1);
    ParTask task;
    static const bool moved_census = Core::Diag::On("TLG_VKB_PAR_MOVED", false, Core::Diag::Off::NotOne);
    if (moved_census) {
        struct Walk {
            u64 list;
            std::unordered_map<u64, std::pair<u64, u64>>* out;
        } walk{list, nullptr};
        task.moved = std::make_shared<std::unordered_map<u64, std::pair<u64, u64>>>();
        walk.out = task.moved.get();
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* w = static_cast<Walk*>(p);
                const u64 array = R<u64>(w->list);
                const u32 count = R<u32>(w->list + offsetof(GameArray, count));
                for (u32 b = 0; b < count && b < 100000; ++b) {
                    const u64 batch = R<u64>(array + u64{b} * 8);
                    const u64 mesh = batch != 0 ? R<u64>(batch + offsetof(BatchHead, mesh_buffer)) : 0;
                    const u64 render_data = mesh != 0 ? R<u64>(mesh + offsetof(MeshBuffer, holder)) : 0;
                    const u64 inner = render_data != 0 ? R<u64>(render_data + offsetof(MeshBufferHolder, buffers)) : 0;
                    if (inner == 0) {
                        continue;
                    }
                    const u64 obj = R<u64>(R<u64>(batch + offsetof(BatchHead, scene_slot)) + offsetof(SceneSlot, buffer));
                    const u64 cb = obj != 0 ? (u64{R<u32>(obj + offsetof(ConstantBuffer, address_low))} | u64{R<u32>(obj + offsetof(ConstantBuffer, address_high)) & 0xffu} << 32) : 0;
                    const u64 view = R<u64>(R<u64>(R<u64>(inner + offsetof(GpuBuffers, vertex_object)) + offsetof(GpuBufferObject, buffer)) + offsetof(GpuBuffer, input_view));
                    const u64 vb = view != 0 && R<u64>(view + offsetof(GraphicsView, texture)) != 0 ? R<u64>(R<u64>(view + offsetof(GraphicsView, texture)) + offsetof(GraphicsTexture, memory)) : 0;
                    (*w->out)[batch] = {cb, vb};
                }
            },
            &walk);
    }
    {
        struct B60 {
            u64 args, value;
        } b60{args, 0};
        (void)NativeDraw::GuardedCall(
            [](void* p) {
                auto* b = static_cast<B60*>(p);
                const u64 object = HandleLookup(R<u64>(Global(At::RenderDevice)), R<u64>(R<u64>(b->args + offsetof(GBufferArguments, lookup_source)) + offsetof(LookupSource, handle)));
                b->value = object != 0 ? R<u64>(object + offsetof(GpuTexture, shader_view)) : 0;
            },
            &b60);
        task.v_b60 = b60.value;
    }
    task.rd = rd;
    task.kind = 1;
    task.mode = mode, task.list = list, task.args = args, task.flags = flags, task.query_mode = query_mode;
    task.view = ParGView;
    task.slot = slot;
    task.arena_bytes = std::max<u64>(head.arena, 256); // issue 323: every chunk gets the whole pass's bound
    for (u32 c = 0; c < chunks; ++c) { // in order: each chunk's splice placeholder opens after the one before
        ParTask t = task;
        t.slot = slots[c];
        ParSend(t);
    }
    return true;
}
/// A draw list the worker found a batch with an entry at + 0x48 in (the vertex modifier: a water mesh), which only the engine's thread can draw. Such a list stays on
/// this thread as long as it holds one; only the lists in the (normally empty) set are read here. A list leaves the set after 1,000 passes without one, so a mesh that comes and
/// goes loses its shadow only the first time.
bool ParListHasSpecial(u64 desc) {
    ParState& ps = PS();
    if (ps.special_count.load(std::memory_order_relaxed) == 0) {
        return false;
    }
    struct Args {
        u64 desc, list;
        bool special;
    } a{desc, 0, false};
    (void)NativeDraw::GuardedCall([](void* p) { auto* a = static_cast<Args*>(p); a->list = R<u64>(a->desc); }, &a);
    std::scoped_lock lock{ps.special_mutex};
    const auto it = std::find_if(ps.special_lists.begin(), ps.special_lists.end(), [&](const ParState::SpecialList& s) { return s.list == a.list; });
    if (it == ps.special_lists.end()) {
        return false;
    }
    (void)NativeDraw::GuardedCall(
        [](void* p) {
            auto* a = static_cast<Args*>(p);
            const u64 array = R<u64>(a->list);
            const u32 count = R<u32>(a->list + offsetof(GameArray, count));
            for (u32 b = 0; array != 0 && count <= 100000 && b < count && !a->special; ++b) {
                const u64 batch = R<u64>(array + u64{b} * 8);
                a->special = batch != 0 && R<u64>(batch + offsetof(BatchHead, instance_source)) != 0;
            }
        },
        &a);
    if (a.special) {
        it->clean = 0;
    } else if (++it->clean >= 1000) {
        ps.special_lists.erase(it);
        ps.special_count.store(static_cast<u32>(ps.special_lists.size()), std::memory_order_relaxed);
    }
    return a.special;
}
/// The sun's two near shadow maps (view types 5 and 6: cascade i has type i + 5, native_render_scene.cpp S1) go to a pass worker too. The types 1 and 2 below are the first two
/// slots of the spot light atlas: indoors they are most of the shadow work, outdoors (s03_Canyon) it is type 6 with half of all draws of a picture, and that stayed on the engine's
/// thread. Type 7 stays there: its result is kept over many pictures (view + 0xa28), so a piece left out once would stay out.
/// At that place, 1080p: this thread 6.7 to 5.0 ms a picture, +17.6 % pictures, a frozen moment the same bit for bit. TLG_VKB_PAR_SUN=0: off, live: /test_delay?par_sun=
bool ParSunOn() {
    static const bool env = Core::Diag::On("TLG_VKB_PAR_SUN", true);
    const s32 live = Core::TestDelay::ParSun();
    return live >= 0 ? live != 0 : env;
}
/// The engine's thread: hand the pass to the worker. False: nothing done (the caller runs the pass as before).
bool ParKick(u64 rd, u64 desc, u32 view) {
    ParState& ps = PS();
    if ((ps.calls.fetch_add(1, std::memory_order_relaxed) & 255) == 0) {
        ParPublish();
    }
    if (ps.view_off[view].load(std::memory_order_relaxed) || ps.serial_next[view].exchange(false, std::memory_order_relaxed)) {
        return false;
    }
    struct Head {
        u64 rd, desc, ctx;
        u32 kind; ///< of the pass: 3 a spot light's shadow (with the visibility cache), 0 the sun's
        bool ok;
    } head{rd, desc, 0, view >= 5 ? 0u : 3u, false};
    // what the scan would refuse for the whole pass, read here (the worker has no way back once the pass is handed over)
    if (!NativeDraw::GuardedCall(
            [](void* p) {
                auto* h = static_cast<Head*>(p);
                h->ctx = R<u64>(h->rd + offsetof(RenderDevice, context));
                h->ok = h->ctx != 0 && R<u64>(h->desc) != 0 && R<u32>(h->desc + offsetof(PassDescription, pass_kind)) == h->kind && R<u64>(h->rd + offsetof(RenderDevice, checkerboard_targets[0])) == 0;
            },
            &head) ||
        !head.ok) {
        return false;
    }
    if (ParListHasSpecial(desc)) {
        return false;
    }
    const u32 slot = ParSnapshot(head.ctx, rd);
    if (slot == ParSlots) {
        return false;
    }
    if (!ParCopyList(slot, desc, 0)) {
        PS().busy[slot].store(false, std::memory_order_release);
        return false;
    }
    NativeDraw::HandOverTargets(head.ctx);
    const u64 ctx = head.ctx;
    ParPublishGroups(R<u64>(desc), R<u32>(ctx + offsetof(GraphicsContext, frame_stamp)));
    // the context as the loop leaves it: its prologue (the stage mode word and its dirty bit, no input layout) and its epilogue (no material block, the default raster state)
    if (R<u32>(ctx + offsetof(GraphicsContext, topology)) != 4) {
        W<u32>(ctx + offsetof(GraphicsContext, topology), 4);
        W<u8>(ctx + offsetof(GraphicsContext, changed_bits), R<u8>(ctx + offsetof(GraphicsContext, changed_bits)) | 1);
    }
    W<u64>(ctx + offsetof(GraphicsContext, vertex_layout), 0);
    W<u64>(ctx + offsetof(GraphicsContext, pixel_shader_views[0]), 0);
    if (const u64 raster = R<u64>(rd + offsetof(RenderDevice, rasterizer_states[0])); R<u64>(ctx + offsetof(GraphicsContext, rasterizer_state)) != raster) {
        W<u64>(ctx + offsetof(GraphicsContext, rasterizer_state), raster);
        W<u8>(ctx + offsetof(GraphicsContext, rasterizer_changed), 1);
    }
    ParTask task;
    task.rd = rd;
    task.desc = desc;
    task.kind = 0;
    task.view = view;
    if (view >= 5 && PS().need[view].load(std::memory_order_relaxed) == 0) {
        task.arena_bytes = ParArenaMax; // the first time nobody knows what it takes, and it is a large pass (about 1,000 draws)
    }
    task.slot = slot;
    ParSend(task);
    return true;
}
} // namespace

bool HandlePass(u64 render_device, u64 desc, u64 original_loop) {
    const Config& cfg = Cfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64);
    if (ParOn() && Core::Device::Stream().KeepsPlaces()) { // P1: the cascades on the worker
        struct ViewArgs {
            u64 desc;
            u32 view;
        } va{desc, 0xffffffffu};
        if (NativeDraw::GuardedCall([](void* p) { auto* v = static_cast<ViewArgs*>(p); v->view = static_cast<u32>(R<u64>(v->desc + offsetof(PassDescription, view_type))); }, &va) &&
            (va.view == 1 || va.view == 2 || ((va.view == 5 || va.view == 6) && ParSunOn())) &&
            cfg.views[va.view] && ParKick(render_device, desc, va.view)) {
            return true;
        }
    }
    State& s = S();
    KeptPlan<Plan> kept_plan;
    Plan& plan = kept_plan.Get();
    ScanArgs scan_args{&plan, render_device, desc, &s.table};
    // the scan and the learning read the engine's objects: guarded, and under the state lock for the table
    bool handled_view = false;
    {
        std::scoped_lock lock{s.mutex};
        u32 view = 0xffffffffu;
        struct HeaderArgs {
            u64 desc;
            u32 view;
        } header{desc, view};
        if (!NativeDraw::GuardedCall([](void* p) { auto* h = static_cast<HeaderArgs*>(p); h->view = static_cast<u32>(R<u64>(h->desc + offsetof(PassDescription, view_type))); }, &header)) {
            return false;
        }
        view = header.view;
        handled_view = view < cfg.views.size() && cfg.views[view];
        if (!handled_view) {
            return false;
        }
        bool cache_faulted = false;
        const auto table = HoldTable(s, render_device, &cache_faulted);
        if (cache_faulted) {
            ++s.scan_faults;
        }
        ViewStats& vs = s.views[view];
        ++vs.passes;
        struct KindArgs {
            u64 desc;
            u32 kind;
        } kind_args{desc, 0xffffffffu};
        if (NativeDraw::GuardedCall([](void* p) { auto* k = static_cast<KindArgs*>(p); k->kind = R<u32>(k->desc + offsetof(PassDescription, pass_kind)); }, &kind_args)) {
            ++vs.kinds[kind_args.kind];
        }
        if (vs.disabled) {
            plan.Decline("generator switched off for this view type by a verify difference");
        } else if (!NativeDraw::GuardedCall([](void* p) { ScanImpl(*static_cast<ScanArgs*>(p)); }, &scan_args)) {
            ++s.scan_faults;
            ++vs.not_scanned;
            plan.scanned = false;
            plan.steps.clear();
            plan.batches.clear();
            plan.Decline("scan faulted");
        }
        plan.view_type = view;
        if (!plan.Ok()) {
            for (const char* r : plan.reasons) {
                ++vs.declines[r];
            }
        }
    }
    ViewStats* stats = nullptr;
    {
        std::scoped_lock lock{s.mutex};
        stats = &s.views[plan.view_type];
        if (plan.Ok()) {
            ++stats->eligible;
        }
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        Generate(live, plan);
        std::scoped_lock lock{s.mutex};
        ++stats->generated;
        stats->generated_batches += plan.batches.size();
        stats->generated_draws += plan.steps.size();
        stats->group_batches += plan.group_batches;
        stats->group_batches_skipped += plan.group_batches_skipped;
        return true;
    }
    reinterpret_cast<Loop>(original_loop)(render_device, desc);
    // learn what the loop chose
    {
        std::scoped_lock lock{s.mutex};
        ++stats->loop_passes;
        if (plan.scanned && !plan.steps.empty()) {
            std::unique_lock alone{s.table_mutex};
            CacheArgs cache_args{&s, render_device};
            if (!NativeDraw::GuardedCall([](void* p) { CheckCacheImpl(*static_cast<CacheArgs*>(p)); }, &cache_args)) {
                ++s.scan_faults;
            }
            LearnArgs learn_args{&plan, &s};
            if (!NativeDraw::GuardedCall([](void* p) { LearnImpl(*static_cast<LearnArgs*>(p)); }, &learn_args)) {
                ++s.learn_faults;
            }
        }
    }
    return true;
}

bool GBufferEnabled() {
    return GCfg().on;
}

bool HandleGBuffer(u64 render_device, u64 mode, u64 list, u64 args, u64 flags, u64 query_mode, u64 param7, u64 original_loop) {
    const GConfig& cfg = GCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    (void)param7;
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
    if (ParOn() && ParGOn() && Core::Device::Stream().KeepsPlaces() && ParKickG(render_device, mode, list, args, flags, query_mode)) {
        return true; // P2: the pass is the worker's
    }
    State& s = S();
    GStats& gs = GS();
    KeptPlan<GPlan> kept_plan;
    GPlan& plan = kept_plan.Get();
    plan.mode = static_cast<u32>(mode);
    plan.flags = static_cast<u32>(flags);
    plan.query_mode = static_cast<u32>(query_mode);
    GScanArgs scan_args{&plan, render_device, list, args};
    {
        std::scoped_lock lock{s.mutex};
        ++gs.v.passes;
        ++gs.arguments[static_cast<u32>(mode) * 1000 + static_cast<u32>(query_mode)];
        if (gs.v.disabled) {
            plan.Decline("generator switched off by a verify difference");
        } else if (!NativeDraw::GuardedCall([](void* p) { ScanGBuffer(*static_cast<GScanArgs*>(p)); }, &scan_args)) {
            ++gs.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (!plan.Ok()) {
            for (const char* r : plan.reasons) {
                ++gs.v.declines[r];
            }
        }
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++gs.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        live.indexed_site = At::AfterGBufferIndexedDraw;
        live.indirect_site = At::AfterGBufferIndirectDraw;
        live.indexed_a4 = 0;
        GenerateGBuffer(live, plan, plan.flags);
        std::scoped_lock lock{s.mutex};
        ++gs.v.generated;
        gs.v.generated_batches += plan.batches.size();
        gs.v.generated_draws += plan.steps.size();
        gs.v.group_batches += plan.group_batches;
        return true;
    }
    reinterpret_cast<Loop>(original_loop)(render_device, mode, list, args, flags, query_mode, param7);
    std::scoped_lock lock{s.mutex};
    ++gs.v.loop_passes;
    return true;
}

bool ForwardEnabled() {
    return FCfg().on;
}

bool HandleForward(u64 render_device, u64 a1, u64 a2, u64 list, u64 mode, u64 original_loop) {
    const FConfig& cfg = FCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64);
    State& s = S();
    FStats& fs = FS();
    KeptPlan<FPlan> kept_plan;
    FPlan& plan = kept_plan.Get();
    plan.render_device = render_device;
    plan.a1 = a1;
    plan.a2 = a2;
    plan.mode = static_cast<u32>(mode);
    last_forward_ctx.store(R<u64>(render_device + offsetof(RenderDevice, context)), std::memory_order_relaxed);
    FScanArgs scan_args{&plan, list};
    {
        std::scoped_lock lock{s.mutex};
        ++fs.v.passes;
        if (fs.v.disabled) {
            plan.Decline("generator switched off by a verify difference");
        } else if (!NativeDraw::GuardedCall([](void* p) { ScanForwardPass(*static_cast<FScanArgs*>(p)); }, &scan_args)) {
            ++fs.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (!plan.Ok()) {
            for (const char* r : plan.reasons) {
                ++fs.v.declines[r];
            }
        }
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++fs.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        live.indexed_site = At::AfterForwardIndexedDraw;
        live.indexed_a4 = 1;
        GenerateForward(live, plan);
        std::scoped_lock lock{s.mutex};
        ++fs.v.generated;
        fs.v.generated_batches += plan.batches.size();
        fs.v.generated_draws += plan.steps.size();
        return true;
    }
    reinterpret_cast<Loop>(original_loop)(render_device, a1, a2, list, mode);
    std::scoped_lock lock{s.mutex};
    ++fs.v.loop_passes;
    return true;
}

bool DecalEnabled() {
    return DCfg().on;
}

bool HandleDecal(u64 render_device, u64 view, u64 a3, u64 a4, u64 desc, u32 flags, s32 type, u32 width, u32 height, u64 original_loop) {
    const DConfig& cfg = DCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, u64, u64);
    const auto run_loop = [&] {
        reinterpret_cast<Loop>(original_loop)(render_device, view, a3, a4, desc, flags, static_cast<u64>(static_cast<u32>(type)), width, height);
    };
    State& s = S();
    DStats& ds = DS();
    KeptPlan<DPlan> kept_plan;
    DPlan& plan = kept_plan.Get();
    plan.render_device = render_device;
    plan.view = view;
    plan.a3 = a3;
    plan.a4 = a4;
    plan.desc = desc;
    plan.flags = flags;
    plan.type = type;
    plan.width = width;
    plan.height = height;
    DScanArgs scan_args{&plan};
    {
        std::scoped_lock lock{s.mutex};
        if (ds.v.disabled) {
            plan.Decline("generator switched off by a verify difference");
        } else if (!NativeDraw::GuardedCall([](void* p) { ScanDecalPass(*static_cast<DScanArgs*>(p)); }, &scan_args)) {
            ++ds.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (plan.no_work) {
            ++ds.loops_without_work;
        } else {
            ++ds.v.passes;
            if (!plan.Ok()) {
                for (const char* r : plan.reasons) {
                    ++ds.v.declines[r];
                }
            }
        }
    }
    if (plan.no_work) {
        run_loop(); // the engine's function does nothing for an empty list
        return true;
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++ds.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        GenerateDecal(live, plan);
        std::scoped_lock lock{s.mutex};
        ++ds.v.generated;
        ds.v.generated_batches += plan.batches.size();
        ds.v.generated_draws += plan.steps.size();
        return true;
    }
    run_loop();
    std::scoped_lock lock{s.mutex};
    ++ds.v.loop_passes;
    return true;
}

bool SkinEnabled() {
    return SCfg().on;
}

bool HandleSkin(u64 system, u64 scene, u64 async_flag, u64 original_loop) {
    const SConfig& cfg = SCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64);
    State& s = S();
    SStats& ss = SS();
    KeptPlan<SkinPlan> kept_plan;
    SkinPlan& plan = kept_plan.Get();
    plan.system = system;
    plan.scene = scene;
    plan.async = (async_flag & 0xff) != 0;
    const auto run_loop = [&] { reinterpret_cast<Loop>(original_loop)(system, scene, async_flag); };
    SkinScanArgs scan_args{&plan};
    {
        std::scoped_lock lock{s.mutex};
        if (ss.v.disabled) {
            plan.Decline("generator switched off by a verify difference");
        } else if (!NativeDraw::GuardedCall([](void* p) { ScanSkin(*static_cast<SkinScanArgs*>(p)); }, &scan_args)) {
            ++ss.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (plan.no_work) {
            ++ss.loops_without_work;
        } else {
            ++ss.v.passes;
            if (!plan.Ok()) {
                for (const char* r : plan.reasons) {
                    ++ss.v.declines[r];
                }
            }
        }
    }
    if (plan.no_work) {
        run_loop();
        return true;
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++ss.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        GenerateSkin(live, plan);
        std::scoped_lock lock{s.mutex};
        ++ss.v.generated;
        ss.v.generated_batches += plan.nodes.size();
        ss.v.generated_draws += live.draws;
        return true;
    }
    run_loop();
    std::scoped_lock lock{s.mutex};
    ++ss.v.loop_passes;
    return true;
}

bool WetEnabled() {
    return WCfg().on;
}

bool HandleWet(u64 system, u64 ctx, u64 scene, u64 original_loop) {
    const WConfig& cfg = WCfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64, u64);
    State& s = S();
    WStats& ws = WS();
    KeptPlan<WetPlan> kept_plan;
    WetPlan& plan = kept_plan.Get();
    plan.system = system;
    plan.ctx = ctx;
    plan.scene = scene;
    const auto run_loop = [&] { reinterpret_cast<Loop>(original_loop)(system, ctx, scene); };
    WetScanArgs scan_args{&plan};
    {
        std::scoped_lock lock{s.mutex};
        if (ws.v.disabled) {
            plan.scanned = true;
            plan.Decline("generator switched off by a verify difference");
        } else if (!NativeDraw::GuardedCall([](void* p) { ScanWet(*static_cast<WetScanArgs*>(p)); }, &scan_args)) {
            ++ws.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (plan.no_work) {
            ++ws.loops_without_work;
        } else {
            ++ws.v.passes;
            if (!plan.Ok()) {
                for (const char* r : plan.reasons) {
                    ++ws.v.declines[r];
                }
            }
        }
    }
    if (plan.no_work) {
        run_loop();
        return true;
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++ws.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        GenerateWet(live, plan);
        std::scoped_lock lock{s.mutex};
        ++ws.v.generated;
        ws.v.generated_draws += live.draws;
        return true;
    }
    run_loop();
    std::scoped_lock lock{s.mutex};
    ++ws.v.loop_passes;
    return true;
}

bool InstEnabled() {
    return ICfg().on;
}

bool HandleInst(u64 holder, u64 scene, u64 original_loop) {
    if (NativePhysicsTrico::DbgViewCheckOn()) {
        NativePhysicsTrico::DbgInstNote(1, "HandleInst called");
    }
    const IConfig& cfg = ICfg();
    if (!cfg.on || original_loop == 0) {
        return false;
    }
    using Loop = void(PS4_SYSV_ABI*)(u64, u64);
    State& s = S();
    IStats& is = IS();
    InstPlan plan;
    plan.holder = holder;
    plan.scene = scene;
    const auto run_loop = [&] { reinterpret_cast<Loop>(original_loop)(holder, scene); };
    InstScanArgs scan_args{&plan};
    {
        std::scoped_lock lock{s.mutex};
        if (is.v.disabled) {
            plan.scanned = true;
            plan.Decline("generator switched off by a verify difference");
        } else if (!NativeDraw::GuardedCall([](void* p) { ScanInst(*static_cast<InstScanArgs*>(p)); }, &scan_args)) {
            ++is.v.not_scanned;
            plan.scanned = false;
            plan.Decline("scan faulted");
        }
        if (plan.no_work) {
            ++is.loops_without_work;
        } else {
            ++is.v.passes;
            if (!plan.Ok()) {
                for (const char* r : plan.reasons) {
                    ++is.v.declines[r];
                }
            }
        }
    }
    if (plan.no_work) {
        run_loop();
        return true;
    }
    if (plan.Ok()) {
        std::scoped_lock lock{s.mutex};
        ++is.eligible;
    }
    if (plan.Ok()) {
        Target live;
        live.live = true;
        live.base = reinterpret_cast<u8*>(plan.ctx);
        GenerateInst(live, plan);
        std::scoped_lock lock{s.mutex};
        ++is.v.generated;
        is.v.generated_draws += live.draws;
        return true;
    }
    run_loop();
    std::scoped_lock lock{s.mutex};
    ++is.v.loop_passes;
    return true;
}

nlohmann::json Report() {
    auto& s = S();
    std::scoped_lock lock{s.mutex};
    const std::shared_lock table{s.table_mutex};
    const std::scoped_lock classes{s.classes_mutex};
    const Config& cfg = Cfg();
    nlohmann::json out = nlohmann::json::object();
    out["enabled"] = cfg.on;
    out["job_loop"] = NativeJobGen::Report(); // B7 (core/native_job_gen.cpp)
    out["render_frame"] = NativeRenderFrame::Report(); // A4 (native_render_frame.cpp)
    out["pass_loops"] = NativePassLoops::Report(); // A5b (native_pass_loops.cpp)
    out["scene_prepare"] = NativeScenePrepare::Report(); // A1b / A1c (native_scene_prepare.cpp)
    out["physics"] = NativePhysics::Report(); // A15 (native_physics.cpp)
    out["physics_delay"] = NativePhysicsDelay::Report(); // A15 delayed tasks (native_physics_delay.cpp)
    out["physics_trico"] = NativePhysicsTrico::Report(); // A15 Trico (native_physics_trico.cpp)
    out["render_scene"] = NativeRenderScene::Report(); // A6b (native_render_scene.cpp)
    out["frame_start"] = NativeFrameStart::Report(); // A8 (native_frame_start.cpp)
    out["begin_recording"] = NativeBeginRecording::Report(); // A8b (native_begin_recording.cpp)
    out["post_effects"] = NativePostEffects::Report(); // A10 (native_post_effects.cpp)
    out["readbacks"] = NativeReadbacks::Report(); // A11 (native_readbacks.cpp)
    out["animation"] = NativeAnimation::Report(); // A12 (native_animation.cpp)
    out["scripts"] = NativeScripts::Report(); // A13 (native_scripts.cpp)
    out["ai"] = NativeAi::Report(); // A14 (native_ai.cpp)
    out["frame"] = NativeFrame::Report(); // A16 (native_frame.cpp)
    out["scene_prep"] = NativeScenePrep::Report(); // A9 / A2 / A3 (native_scene_prep.cpp)
    out["memory"] = NativeMemory::Report(); // A17a (native_memory.cpp)
    out["loading"] = NativeLoading::Report(); // A17b (native_loading.cpp)
    out["sound"] = NativeSound::Report(); // A17c (native_sound.cpp)
    out["world"] = NativeWorld::Report(); // A17d (native_world.cpp)
    out["site_generators"] = NativeSiteGen::Report(); // B7 (core/native_site_gen.cpp)
    nlohmann::json views_on = nlohmann::json::array();
    for (u32 i = 0; i < cfg.views.size(); ++i) {
        if (cfg.views[i]) {
            views_on.push_back(i);
        }
    }
    out["view_types_handled"] = views_on;
    u64 ambiguous = 0;
    for (const auto& [key, entry] : s.table) {
        ambiguous += entry.ambiguous ? 1 : 0;
    }
    out["variant_table"] = {{"keys", s.table.size()}, {"ambiguous_keys", ambiguous}, {"learned", s.learned}, {"conflicts", s.conflicts}, {"resets_after_a_cache_change", s.table_resets},
                            {"variants_not_in_the_engine_cache", s.learn_not_in_cache}, {"learn_faults", s.learn_faults}, {"scan_faults", s.scan_faults}, {"cache_entries", s.cache_seen.size()}};
    auto& views = out["views"] = nlohmann::json::object();
    for (const auto& [view, v] : s.views) {
        nlohmann::json entry = {{"passes", v.passes},
                                {"generated_passes_without_the_loop", v.generated},
                                {"generated_batches", v.generated_batches},
                                {"generated_draws", v.generated_draws},
                                {"passes_run_by_the_loop", v.loop_passes},
                                {"switched_off_by_verify", v.disabled},
                                {"scan_faults", v.not_scanned},
                                {"instance_group_batches_generated", v.group_batches},
                                {"instance_group_batches_with_no_instances", v.group_batches_skipped}};
        nlohmann::json kinds = nlohmann::json::object();
        for (const auto& [kind, count] : v.kinds) {
            kinds[std::to_string(kind)] = count;
        }
        entry["passes_by_kind_desc_0x10"] = kinds;
        nlohmann::json declines = nlohmann::json::object();
        for (const auto& [reason, count] : v.declines) {
            declines[reason] = count;
        }
        entry["declined_passes_by_reason"] = declines;
        views[std::to_string(view)] = entry;
    }
    {
        const GStats& gs = GS();
        const ViewStats& v = gs.v;
        nlohmann::json g = {{"enabled", GCfg().on},
                            {"passes", v.passes},
                            {"generated_passes_without_the_loop", v.generated},
                            {"generated_batches", v.generated_batches},
                            {"generated_draws", v.generated_draws},
                            {"instance_group_batches", v.group_batches},
                            {"passes_run_by_the_loop", v.loop_passes},
                            {"switched_off_by_verify", v.disabled},
                            {"scan_faults", v.not_scanned},
                            {"passes_by_mode_times_1000_plus_query_mode", gs.arguments}};
        nlohmann::json declines = nlohmann::json::object();
        for (const auto& [reason, count] : v.declines) {
            declines[reason] = count;
        }
        g["declined_passes_by_reason"] = declines;
        out["gbuffer"] = g;
        const ViewStats& f = FS().v;
        nlohmann::json fj = {{"enabled", FCfg().on},
                             {"passes", f.passes},
                             {"generated_passes_without_the_loop", f.generated},
                             {"generated_batches", f.generated_batches},
                             {"generated_draws", f.generated_draws},
                             {"passes_run_by_the_loop", f.loop_passes},
                             {"switched_off_by_verify", f.disabled},
                             {"scan_faults", f.not_scanned}};
        nlohmann::json fdeclines = nlohmann::json::object();
        for (const auto& [reason, count] : f.declines) {
            fdeclines[reason] = count;
        }
        fj["declined_passes_by_reason"] = fdeclines;
        out["forward"] = fj;
        const ViewStats& dj = DS().v;
        nlohmann::json dd = {{"enabled", DCfg().on},
                             {"passes", dj.passes},
                             {"loops_without_work", DS().loops_without_work},
                             {"generated_passes_without_the_loop", dj.generated},
                             {"generated_batches", dj.generated_batches},
                             {"generated_draws", dj.generated_draws},
                             {"passes_run_by_the_loop", dj.loop_passes},
                             {"switched_off_by_verify", dj.disabled},
                             {"scan_faults", dj.not_scanned}};
        nlohmann::json ddeclines = nlohmann::json::object();
        for (const auto& [reason, count] : dj.declines) {
            ddeclines[reason] = count;
        }
        dd["declined_passes_by_reason"] = ddeclines;
        out["decal"] = dd;
        const ViewStats& sj = SS().v;
        nlohmann::json sk = {{"enabled", SCfg().on},
                             {"passes", sj.passes},
                             {"loops_without_work", SS().loops_without_work},
                             {"generated_passes_without_the_loop", sj.generated},
                             {"generated_dispatches", sj.generated_draws},
                             {"passes_run_by_the_loop", sj.loop_passes},
                             {"switched_off_by_verify", sj.disabled},
                             {"scan_faults", sj.not_scanned}};
        nlohmann::json sdeclines = nlohmann::json::object();
        for (const auto& [reason, count] : sj.declines) {
            sdeclines[reason] = count;
        }
        sk["declined_passes_by_reason"] = sdeclines;
        out["skinning"] = sk;
        const ViewStats& wj = WS().v;
        nlohmann::json wt = {{"enabled", WCfg().on},
                             {"passes", wj.passes},
                             {"loops_without_work", WS().loops_without_work},
                             {"generated_passes_without_the_loop", wj.generated},
                             {"generated_dispatches", wj.generated_draws},
                             {"passes_run_by_the_loop", wj.loop_passes},
                             {"jobs_skipped_for_render_data_created_late", wet_skipped_jobs.load()},
                             {"dispatches_by_phase", {{"elapse", wet_dispatches[0].load()}, {"intersect", wet_dispatches[1].load()}, {"force", wet_dispatches[2].load()}, {"readbacks_done_live", wet_dispatches[3].load()}}},
                             {"switched_off_by_verify", wj.disabled},
                             {"scan_faults", wj.not_scanned}};
        nlohmann::json wdeclines = nlohmann::json::object();
        for (const auto& [reason, count] : wj.declines) {
            wdeclines[reason] = count;
        }
        wt["declined_passes_by_reason"] = wdeclines;
        out["wet"] = wt;
        const ViewStats& ij = IS().v;
        nlohmann::json inst = {{"enabled", ICfg().on},
                               {"passes", ij.passes},
                               {"loops_without_work", IS().loops_without_work},
                               {"generated_passes_without_the_loop", ij.generated},
                               {"generated_dispatches", ij.generated_draws},
                               {"passes_run_by_the_loop", ij.loop_passes},
                               {"switched_off_by_verify", ij.disabled},
                               {"scan_faults", ij.not_scanned},
                               {"dispatches_by_loop", {{"loop1", inst_dispatches[0].load()}, {"loop2", inst_dispatches[1].load()}, {"loop3_counts", inst_dispatches[2].load()}, {"loop4_nine_passes", inst_dispatches[3].load()}, {"loop5", inst_dispatches[4].load()}}}};
        nlohmann::json ideclines = nlohmann::json::object();
        for (const auto& [reason, count] : ij.declines) {
            ideclines[reason] = count;
        }
        inst["declined_passes_by_reason"] = ideclines;
        out["instancing"] = inst;
    }
    out["forward_prologue"] = {{"made_natively_live_and_shadow", Leaf().prologue_native.load()},
                                            {"blocks_compared_with_the_engines", Leaf().block_compared.load()},
                                            {"blocks_differing", Leaf().block_differing.load()}};
    if (const u64 ctx = last_forward_ctx.load(); ctx != 0) {
        nlohmann::json vt = nlohmann::json::object();
        const u64 table = R<u64>(ctx);
        for (u32 slot = 0; slot < 0x120 / 8; ++slot) {
            vt[fmt::format("{:#x}", slot * 8)] = fmt::format("{:#x}", Binding::GameAddressOf(R<u64>(table + slot * 8)));
        }
        out["study_device_context_functions"] = vt;
    }
    out["native_resource_set"] = {{"made_natively", RsStats().native.load()}, {"engine_special_entry", RsStats().engine_special.load()},
                                              {"engine_other_buffer_shape", RsStats().engine_shape.load()}, {"verify_draws_compared", RsStats().compared.load()},
                                              {"verify_draws_differing", RsStats().differing.load()}};
    out["native_group_bind"] = {{"made_natively", GbStats().native.load()}, {"engine_other_buffer_shape", GbStats().engine_shape.load()},
                                            {"verify_draws_compared", GbStats().compared.load()}, {"verify_draws_differing", GbStats().differing.load()}};
    out["verify_difference_kinds"] = s.mismatch_kinds;
    out["special_entry_classes"] = s.special_classes;
    out["verify_words_that_moved_by_view_kind_offset"] = s.raced_words;
    out["verify_difference_samples"] = s.samples;
    return out;
}

} // namespace Core::NativeZPassGen
