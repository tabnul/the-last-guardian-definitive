// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's form of Refresh (places) and RefreshNodeTree (boxes, "shown", last step's matrix) for one object and all below it: see node_walks.h. Same results as the game's; the game's
// code is only called for a node that has something to do.

#include "arico/systems/new_engine/node_walks.h"

#include <atomic>
#include <string_view>

#include "arico/binding/game_app.h"
#include "arico/binding/game_functions.h"
#include "arico/binding/game_variables.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/system_functions.h"
#include "platform/native_intrin.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/positions.h"

namespace Core::NewEngine::NodeWalks {
namespace {
using namespace Core::NativeGuest;
namespace At = Binding::At;
using Binding::GameApp, Binding::GameArray, Binding::SceneNode, Binding::SceneNodeFunctions;

u32 Transforms(u64 node) {
    u32 changed = 0;
    const u64 update = R<u64>(R<u64>(node) + offsetof(SceneNodeFunctions, placement_changed));
    static const u64 plain = Global(At::RefreshDirtyTransforms), bone = Global(At::RefreshBoneNode);
    // Both take the node's lock, look at the flag and leave when it is clear. Who changes the node takes the lock before clearing the flag: flag clear, then lock free = done
    const bool clean = (update == plain || update == bone) && (std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + offsetof(SceneNode, dirty_bits))).load(std::memory_order_acquire) & 1) == 0 &&
                       std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + offsetof(SceneNode, place_lock))).load(std::memory_order_acquire) == 0;
    if (!clean) {
        changed = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(update)(node));
    }
    const u32 n = R<u32>(node + offsetof(SceneNode, children) + offsetof(GameArray, count));
    if (n == 0) {
        return changed;
    }
    const u64 list = R<u64>(node + offsetof(SceneNode, children)); // (the game too takes list and number once, after the node's own update)
    for (u32 i = 0; i < n; ++i) {
        changed += Transforms(R<u64>(list + 8ull * i));
    }
    return changed;
}
/// 64 bytes, written only when they differ (most do not, and a written line has to go back to memory)
void Copy64(u64 to, u64 from) {
    __m128i v[4], same = _mm_setzero_si128();
    for (u32 i = 0; i < 4; ++i) {
        v[i] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + sizeof(__m128i) * i));
        same = _mm_or_si128(same, _mm_xor_si128(v[i], _mm_loadu_si128(reinterpret_cast<const __m128i*>(to + sizeof(__m128i) * i))));
    }
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(same, _mm_setzero_si128())) != 0xffff) {
        for (u32 i = 0; i < 4; ++i) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(to + sizeof(__m128i) * i), v[i]);
        }
    }
}
u32 Bounds(u64 node, u64 original, u32 frame) {
    const u32 n = R<u32>(node + offsetof(SceneNode, children) + offsetof(GameArray, count)), kind = R<u32>(node + offsetof(SceneNode, state_flags));
    const auto game = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(original);
    if ((n == 0 && (kind & 0x40) != 0) || ((kind & 0x80) != 0 && (kind & 0x2000) == 0)) {
        return static_cast<u32>(game(node, 0)); // (a node that is to go)
    }
    if ((kind & 8) != 0) {
        Copy64(node + offsetof(SceneNode, previous_world_matrix), node + offsetof(SceneNode, local_to_world));
    } else if (R<u32>(node + offsetof(SceneNode, handed_step)) != frame) {
        Copy64(node + offsetof(SceneNode, previous_world_matrix), node + offsetof(SceneNode, world_matrix));
        W<u32>(node + offsetof(SceneNode, handed_step), frame);
    }
    Copy64(node + offsetof(SceneNode, world_matrix), node + offsetof(SceneNode, local_to_world));
    const auto shown = [&](u32 v) {
        if (R<u32>(node + offsetof(SceneNode, shown)) != v) {
            W<u32>(node + offsetof(SceneNode, shown), v);
        }
    };
    if ((kind & 0x600) != 0) {
        shown(~(kind >> 9) & 1);
    } else if (const u64 parent = R<u64>(node + offsetof(SceneNode, parent)); parent != 0) {
        const u32 region = R<u32>(parent + offsetof(SceneNode, shown_region));
        shown(region == 0xffffffffu ? R<u32>(parent + offsetof(SceneNode, shown)) : R<u32>(node + offsetof(SceneNode, region)) == region ? 1 : 0);
    }
    u32 below = 1;
    if (n != 0) {
        for (u32 i = 0; i < n; ++i) { // (the list is looked up again for each child, as the game does: a child may leave it)
            const u64 list = R<u64>(node + offsetof(SceneNode, children));
            if (const u64 child = R<u64>(list + 8ull * i); child != 0) {
                below += Bounds(child, original, frame);
            }
        }
    }
    if (R<u64>(node + offsetof(SceneNode, box_maker)) != 0 || (R<u32>(node + offsetof(SceneNode, dirty_bits)) & 6) != 0) {
        // Its bounds are old: the game's code for this node alone (1). What it does again before that gives the same as above
        bool whole = true;
        const u64 list = R<u64>(node + offsetof(SceneNode, children));
        for (u32 i = 0; i < R<u32>(node + offsetof(SceneNode, children) + offsetof(GameArray, count)) && whole; ++i) {
            whole = R<u64>(list + 8ull * i) != 0; // (alone, it does not expect an empty place)
        }
        game(node, whole ? 1 : 0);
    }
    if (R<u32>(node + offsetof(SceneNode, node_count)) != below) {
        W<u32>(node + offsetof(SceneNode, node_count), below);
    }
    return below;
}

/// Refresh (node)
u64 PS4_SYSV_ABI Places(u64 node, u64, u64, u64, u64, u64, u64, u64) {
    if (!Has(Part::Places) || node == 0) {
        return 0;
    }
    Positions::Touched(node); // (our own walk of a step does not come through here)
    return 1ull << 63 | Transforms(node);
}
/// RefreshNodeTree (node, alone)
u64 PS4_SYSV_ABI Boxes(u64 node, u64 alone, u64, u64, u64, u64, u64, u64) {
    static const u64 original = GuestHooks::OriginalEntry("NodeBounds");
    thread_local bool inside = false; // (the game's own code for one node may come back here for its children)
    if (!Has(Part::Places) || node == 0 || inside) {
        return 0;
    }
    Positions::Touched(node);
    if (static_cast<u32>(alone) != 0 || original == 0) {
        return 0;
    }
    inside = true;
    const u32 below = Bounds(node, original, R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number)));
    inside = false;
    return 1ull << 63 | below;
}
} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    return n == "new_engine_node_places" ? reinterpret_cast<u64>(&Places) : n == "new_engine_node_boxes" ? reinterpret_cast<u64>(&Boxes) : 0;
}

} // namespace Core::NewEngine::NodeWalks
