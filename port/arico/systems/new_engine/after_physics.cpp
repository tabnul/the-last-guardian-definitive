// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "AfterPhysics": a character's step after the physics (0x015a3130). For Trico it is the longest job of AnimPostPhysics. Same results as
// the game's code.
//
// Bit 1 (/new_engine?after=bits, live): the skins. At the end of the step every skinned mesh of the character has a callback (0x01729750): walk the character's whole tree and place
//   what moved (0x01d1c3b0), then make the mesh's bone matrices (0x01e2c040). Every mesh walks the same tree again, and only the first finds something to do. Here: one walk, then the
//   meshes on several threads (each writes its own matrices only; the game's jobs for different characters do the same at once).
//   A node that hangs on another one by name marks itself again each time it is placed: those are placed a second time, as the second mesh's walk would. When nothing
//   changes there any more, no later walk changes anything (same input), and the rest goes to the threads. Else mesh after mesh, as the game does.
//
// Bit 2: the ragdoll's answer mixed into the pose (0x01622420), only the joints that are asked for: ragdoll_blend.cpp.

#include "arico/systems/new_engine/after_physics.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "arico/binding/animation.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_app.h"
#include "arico/binding/gpu_buffers.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/skeleton.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/world.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/positions.h"
#include "arico/systems/new_engine/ragdoll_blend.h"
#include "arico/systems/new_engine/workers.h"

namespace Core::NewEngine::AfterPhysics {
namespace {
using namespace Core::NativeGuest;
using namespace Core::Binding;

enum Bit : u32 { SkinsBit = 1, RagdollBit = 2, AllBits = 3 };
struct alignas(64) Switches {
    std::atomic<bool> on{false}, check{false};
    std::atomic<u32> bits{AllBits};
} switches;
bool Wanted(Bit bit) {
    return switches.on.load(std::memory_order_relaxed) && (switches.bits.load(std::memory_order_relaxed) & bit) != 0;
}

enum Counter : u32 { Checked, Different, Characters, Meshes, MeshesShared, MeshesAlone, Nodes, NodesPlaced, HangByName, PlacedAgain, StillMoving, OtherClass, NotOurs, WalkNs, AgainNs, MeshNs, Blends, BlendsLeft, MovedByOthers, Counters };
constexpr std::array<const char*, Counters> CounterNames{"checked", "different", "characters", "meshes", "meshes_shared", "meshes_first_alone", "nodes_walked", "nodes_placed", "nodes_hanging_by_name",
                                                         "nodes_placed_again", "characters_mesh_by_mesh", "characters_with_a_node_of_another_class", "lists_left_to_the_game", "walk_ns", "again_ns", "meshes_ns", "ragdoll_blends", "ragdoll_blends_left_to_the_game",
                                                         "moved_by_somebody_else"};
struct alignas(64) Counts {
    std::array<std::atomic<u64>, Counters> n{};
};
std::array<Counts, 128> counts{}; ///< (the last one is shared by whoever comes after 127 threads)
std::atomic<u32> n_counts{0};
thread_local Counts* t_counts = nullptr;
void Count(Counter what, u64 more = 1) {
    if (t_counts == nullptr) {
        t_counts = &counts[std::min<u32>(n_counts.fetch_add(1), counts.size() - 1)];
    }
    auto& n = t_counts->n[what];
    n.store(n.load(std::memory_order_relaxed) + more, std::memory_order_relaxed);
}
u64 Sum(Counter what) {
    u64 sum = 0;
    for (const Counts& c : counts) {
        sum += c.n[what].load(std::memory_order_relaxed);
    }
    return sum;
}
std::array<std::atomic<u64>, 4> first_different{}; ///< what (1: the second walk (theirs: nodes it placed, ours: nodes left out), 2: a matrix, 3: the place of the root bone, 4: a joint of the blended pose), object, theirs, ours

// ---- the walk ----
constexpr u64 PlacePlain = At::RefreshDirtyTransforms, PlaceBone = At::RefreshBoneNode, Refresh = At::Refresh, MarkSkin = At::MarkSkin;
constexpr u32 NodeFlags = u32{offsetof(SceneNode, dirty_bits)}, NodeLock = u32{offsetof(SceneNode, place_lock)}, NodeChildren = u32{offsetof(SceneNode, children.data)},
              NodeCount = u32{offsetof(SceneNode, children.count)}, NodePlace = u32{offsetof(SceneNode, local_to_world)},
              PlaceBytes = u32{offsetof(SceneNode, rotation) + sizeof(SceneNode::rotation) - offsetof(SceneNode, local_to_world)};

struct Walk {
    std::vector<u64> marked; ///< the uppermost nodes that are marked again right after they were placed
    std::vector<u64> done;   ///< (for the check) every node this walk placed
    bool write_down = false;
    u32 nodes = 0, placed = 0;
    bool other_class = false;
};
/// 0x01d1c3b0: a node, then all below it
void Place(u64 node, Walk& walk, bool below_marked) {
    static const u64 plain = Global(PlacePlain), bone = Global(PlaceBone);
    ++walk.nodes;
    const u64 place = R<u64>(R<u64>(node) + offsetof(SceneNodeFunctions, placement_changed));
    const bool known = place == plain || place == bone;
    // (both take the node's lock, look at the mark and leave when it is not there: see node_walks.cpp)
    const auto marked = [node] { return (std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + NodeFlags)).load(std::memory_order_acquire) & 1) != 0; };
    if (!known || marked() || std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + NodeLock)).load(std::memory_order_acquire) != 0) {
        const u32 placed = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(place)(node));
        walk.placed += placed;
        if (walk.write_down && placed != 0) {
            walk.done.push_back(node);
        }
        walk.other_class = walk.other_class || !known;
        if (!below_marked && marked()) {
            walk.marked.push_back(node), below_marked = true;
        }
    }
    const u32 n = R<u32>(node + NodeCount);
    if (n == 0) {
        return;
    }
    const u64 list = R<u64>(node + NodeChildren);
    for (u32 i = 0; i < n; ++i) {
        Place(R<u64>(list + 8ull * i), walk, below_marked);
    }
}
/// The world's reader count around f, unless this thread is the one that writes
template <class F>
void Reading(F&& f) {
    const u64 world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    const bool writer = CallA(At::ThreadSelf) == R<u64>(world + offsetof(World, writer_thread));
    if (!writer) {
        CallA(At::ReaderLock, world + offsetof(World, readers));
    }
    f();
    if (!writer) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(world + offsetof(World, readers))).fetch_sub(1);
    }
}
struct Before {
    u64 node;
    std::array<u8, PlaceBytes> place;
};
bool Remember(u64 node, std::vector<Before>& all) {
    if (all.size() >= 1024) {
        return false;
    }
    std::memcpy(all.emplace_back(Before{node, {}}).place.data(), reinterpret_cast<const void*>(node + NodePlace), PlaceBytes);
    const u32 n = R<u32>(node + NodeCount);
    const u64 list = R<u64>(node + NodeChildren);
    for (u32 i = 0; i < n; ++i) {
        if (!Remember(R<u64>(list + 8ull * i), all)) {
            return false;
        }
    }
    return true;
}
/// The marked ones once more, as the next walk would; true: nothing changed, so no further walk changes anything
bool PlaceAgain(const Walk& first) {
    thread_local std::vector<Before> before;
    before.clear();
    bool same = true;
    for (const u64 node : first.marked) {
        same = Remember(node, before) && same;
    }
    Walk walk;
    for (const u64 node : first.marked) {
        Place(node, walk, true);
    }
    Count(PlacedAgain, walk.placed);
    for (const Before& b : before) {
        same = same && std::memcmp(b.place.data(), reinterpret_cast<const void*>(b.node + NodePlace), PlaceBytes) == 0;
    }
    return same;
}

// ---- the meshes ----
constexpr u64 HolderTable = At::NodeCallbackFunctions, RefreshAndMark = At::BoundCallFunctions; ///< a NodeCallback, and what its target is when it calls 0x01729750
constexpr u32 MostMeshes = 64, MeshHelpers = 4;

void Mark(u64 mesh) {
    if (R<u64>(mesh + offsetof(SkinnedObject, skin)) != 0) {
        W<u32>(mesh + offsetof(SkinnedObject, skin_word), 0);
        CallA(MarkSkin, mesh, u64{1});
    }
}
/// Slot `n` of a mesh's list of further buffers holds something of its own
bool HasStream(u64 primitive, u32 n) {
    if (R<u32>(primitive + offsetof(MeshBuffer, entry_count)) <= n) {
        return false;
    }
    const u64 buffer = R<u64>(R<u64>(primitive + offsetof(MeshBuffer, entry_list)) + 8ull * n);
    return buffer != 0 && buffer != R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, default_object));
}
/// Nothing to be made for this mesh, only matrices to be written: what 0x01e2c040 asks before it makes a buffer, its bones' bounds or takes a place at the device
bool OnlyMatrices(u64 mesh) {
    const u64 skin = R<u64>(mesh + offsetof(SkinnedObject, skin));
    if (skin == 0) {
        return true;
    }
    if (R<u32>(mesh + offsetof(SkinnedObject, bounds_ready)) == 0 || R<u32>(mesh + offsetof(SkinnedObject, matrix_count)) < R<u32>(skin + offsetof(MeshSkin, bone_count)) ||
        (R<u64>(mesh + offsetof(SkinnedObject, skin_buffers)) == 0 && R<u32>(mesh + offsetof(SkinnedObject, skin_ready)) == 0) ||
        ((R<u32>(mesh + offsetof(SkinnedObject, skin_bits)) & 4) != 0 && R<s32>(mesh + offsetof(SkinnedObject, device_slot)) < 0)) {
        return false;
    }
    if (const u64 p = R<u64>(mesh + offsetof(SkinnedObject, primitive)); p != 0) {
        return HasStream(p, 2) == (R<u32>(mesh + offsetof(SkinnedObject, blur_wanted)) != 0) &&
               HasStream(p, 8) == (R<u32>(mesh + offsetof(SkinnedObject, animated_wanted)) != 0 && R<u32>(mesh + offsetof(SkinnedObject, animated_data)) != 0);
    }
    return true;
}
void MarkAll(const u64* meshes, u32 n) {
    std::array<u64, MostMeshes> shared;
    u32 n_shared = 0;
    for (u32 i = 0; i < n; ++i) {
        if (OnlyMatrices(meshes[i])) {
            if (R<u64>(meshes[i] + offsetof(SkinnedObject, skin)) != 0) {
                shared[n_shared++] = meshes[i];
            }
        } else {
            Mark(meshes[i]);
            Count(MeshesAlone);
        }
    }
    const auto bones = [](u64 mesh) { return R<u32>(R<u64>(mesh + offsetof(SkinnedObject, skin)) + offsetof(MeshSkin, bone_count)); };
    std::stable_sort(shared.begin(), shared.begin() + n_shared, [&](u64 a, u64 b) { return bones(a) > bones(b); }); // (the longest first)
    const u64 heap = R<u64>(ThreadAllocatorPlace()), world = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    const bool writer = CallA(At::ThreadSelf) == R<u64>(world + offsetof(World, writer_thread)); // (a helper would wait for this very thread)
    Count(MeshesShared, n_shared);
    Workers::Each(
        n_shared,
        [&](u32 i) {
            const u64 tcb = GuestTcb(), own = R<u64>(ThreadAllocatorPlace(tcb));
            W<u64>(ThreadAllocatorPlace(tcb), heap);
            Mark(shared[i]);
            W<u64>(ThreadAllocatorPlace(tcb), own);
        },
        writer ? 0 : MeshHelpers);
}

void Differs(u64 what, u64 object, u64 theirs, u64 ours) {
    if (Count(Different); first_different[0].load() == 0) {
        first_different[0] = what, first_different[1] = object, first_different[2] = theirs, first_different[3] = ours;
    }
}
struct Seen {
    u64 node, parent;
    bool marked;
};
/// The whole tree with its marks, in the order of the walk
void Look(u64 node, u64 parent, std::vector<Seen>& all) {
    all.push_back({node, parent, (std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + NodeFlags)).load(std::memory_order_acquire) & 1) != 0});
    const u32 n = R<u32>(node + NodeCount);
    const u64 list = R<u64>(node + NodeChildren);
    for (u32 i = 0; i < n; ++i) {
        Look(R<u64>(list + 8ull * i), node, all);
    }
}
/// Nodes marked right after our walk that our walk should have placed: marked before it began, or children of a node it placed (placing marks them; not those with bit 1 of state_flags set, they do not
/// hang on their parent). Every other mark came from another thread: placing a node of these two classes marks its children only (0x01d1a360, 0x01e23df0), and they are looked at after it.
u32 Missed(u64 root, const Walk& first, const std::vector<Seen>& before) {
    thread_local std::vector<Seen> after;
    after.clear();
    Look(root, 0, after);
    const auto in = [](const std::vector<u64>& list, u64 node) { return std::find(list.begin(), list.end(), node) != list.end(); };
    u32 missed = 0;
    for (const Seen& a : after) {
        if (!a.marked || in(first.marked, a.node) || in(first.done, a.node)) { // (placed, and marked once more since)
            continue;
        }
        const auto was = std::find_if(before.begin(), before.end(), [&](const Seen& b) { return b.node == a.node; });
        missed += was != before.end() && (was->marked || (in(first.done, a.parent) && (R<u8>(a.node + offsetof(SceneNode, state_flags)) & 2) == 0)) ? 1 : 0;
    }
    return missed;
}
/// The game's walk finds nothing left to place but the marked nodes, and nothing moves. If it does find something: ours has left it out, or another thread has moved the character meanwhile (it can
/// between the game's own walks as well: the scripts and other tasks run beside this one)
void CheckWalk(u64 root, const Walk& first, const std::vector<Seen>& before_walk) {
    const u32 missed = Missed(root, first, before_walk);
    thread_local std::vector<Before> before;
    before.clear();
    for (const u64 node : first.marked) {
        (void)Remember(node, before);
    }
    u32 theirs = 0;
    Walk marked;
    Reading([&] {
        for (const u64 node : first.marked) {
            Place(node, marked, true);
        }
        theirs = static_cast<u32>(CallA(Refresh, root));
    });
    Count(Checked);
    if (missed != 0) {
        Differs(1, root, theirs, missed);
    } else if (theirs != marked.placed) {
        Count(MovedByOthers);
        return;
    }
    for (const Before& b : before) {
        if (std::memcmp(b.place.data(), reinterpret_cast<const void*>(b.node + NodePlace), PlaceBytes) != 0) {
            Differs(1, b.node, 0, 0);
            return;
        }
    }
}
/// The meshes once more, one after the other, after the game's own walk. (What a call changes besides the matrices is put back: which of the two places of the root bone is written)
void CheckMeshes(const u64* meshes, u32 n) {
    thread_local std::vector<u8> ours;
    for (u32 i = 0; i < n; ++i) {
        const u64 m = meshes[i];
        if (R<u64>(m + offsetof(SkinnedObject, skin)) == 0 || !OnlyMatrices(m)) {
            continue;
        }
        const u32 bytes = R<u32>(m + offsetof(SkinnedObject, matrix_count)) * 0x40;
        ours.assign(reinterpret_cast<const u8*>(R<u64>(m + offsetof(SkinnedObject, bone_matrices))), reinterpret_cast<const u8*>(R<u64>(m + offsetof(SkinnedObject, bone_matrices))) + bytes);
        std::array<u8, sizeof(SkinnedObject::root_place)> root;
        std::array<u8, sizeof(SkinnedObject::root_places)> two;
        std::memcpy(root.data(), reinterpret_cast<const void*>(m + offsetof(SkinnedObject, root_place)), root.size()), std::memcpy(two.data(), reinterpret_cast<const void*>(m + offsetof(SkinnedObject, root_places)), two.size());
        const u32 which = R<u32>(m + offsetof(SkinnedObject, root_place_in_use));
        Mark(m);
        Count(Checked);
        if (std::memcmp(ours.data(), reinterpret_cast<const void*>(R<u64>(m + offsetof(SkinnedObject, bone_matrices))), bytes) != 0) {
            Differs(2, m, 0, 0);
        } else if (std::memcmp(root.data(), reinterpret_cast<const void*>(m + offsetof(SkinnedObject, root_place)), root.size()) != 0) {
            Differs(3, m, R<u64>(m + offsetof(SkinnedObject, root_place)), 0);
        }
        std::memcpy(reinterpret_cast<void*>(m + offsetof(SkinnedObject, root_place)), root.data(), root.size()), std::memcpy(reinterpret_cast<void*>(m + offsetof(SkinnedObject, root_places)), two.data(), two.size());
        W<u32>(m + offsetof(SkinnedObject, root_place_in_use), which);
    }
}

// ---- the ragdoll's answer in the pose ----
/// 0x01622420 (record, entry). With the check on: ours, then the game's on the same pose; the game's stays
u64 PS4_SYSV_ABI Blend(u64 record, u64 entry, u64, u64, u64, u64, u64, u64) {
    if (!Wanted(RagdollBit)) {
        return 0;
    }
    thread_local std::vector<u8> before, ours;
    const s32 top = R<s32>(record + offsetof(PoseStageCall, top_pose));
    const u64 pose = top < 0 ? 0 : R<u64>(record + offsetof(PoseStageCall, poses) + 8ll * top);
    const bool check = switches.check.load(std::memory_order_relaxed) && pose != 0;
    const u64 bytes = check ? offsetof(Binding::Pose, bones) + sizeof(PoseBone) * R<u32>(pose) : 0;
    const auto* const now = reinterpret_cast<const u8*>(pose);
    if (check) {
        before.assign(now, now + bytes);
    }
    u64 result = 0;
    if (RagdollBlend::Step(record, entry, result) == RagdollBlend::Did::Left) {
        Count(BlendsLeft);
        return 0;
    }
    Count(Blends);
    if (check) {
        static const u64 original = GuestHooks::OriginalEntry("RagdollBlendPose");
        ours.assign(now, now + bytes);
        std::memcpy(reinterpret_cast<void*>(pose), before.data(), bytes);
        const u64 theirs = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(original)(record, entry));
        Count(Checked);
        bool same = theirs == result && R<s32>(record + offsetof(PoseStageCall, top_pose)) == top;
        for (u64 at = offsetof(Binding::Pose, bones); at < bytes && same; at += sizeof(PoseBone)) { // (the name of a joint is never written)
            same = std::memcmp(ours.data() + at, now + at, offsetof(PoseBone, name)) == 0;
        }
        if (!same) {
            Differs(4, record, theirs, result);
        }
    }
    return 1ull << 63 | result;
}
} // namespace

bool Skins(u64 list, u32 count) {
    if (count == 0 || !Wanted(SkinsBit)) {
        return false;
    }
    static const u64 holder = Global(HolderTable), function = Global(RefreshAndMark);
    std::array<u64, MostMeshes> meshes;
    u64 root = 0;
    bool ours = count <= MostMeshes;
    for (u32 i = 0; i < count && ours; ++i) {
        const u64 callback = R<u64>(list + 8ull * i), f = R<u64>(callback + offsetof(NodeCallback, functions)) == holder ? R<u64>(callback + offsetof(NodeCallback, target)) : 0;
        if (f == 0 || R<u64>(f) != function) {
            ours = false;
            break;
        }
        const u64 with = R<u64>(callback + offsetof(NodeCallback, data));
        meshes[i] = R<u64>(with + offsetof(SkinRefreshData, mesh));
        ours = (i == 0 || R<u64>(with + offsetof(SkinRefreshData, root)) == root) && std::find(meshes.begin(), meshes.begin() + i, meshes[i]) == meshes.begin() + i;
        root = R<u64>(with + offsetof(SkinRefreshData, root));
    }
    if (!ours) {
        Count(NotOurs);
        return false;
    }
    Count(Characters), Count(Meshes, count);
    if (Has(Part::Places)) {
        Positions::Touched(root);
    }
    thread_local Walk walk;
    walk.marked.clear(), walk.done.clear(), walk.nodes = walk.placed = 0, walk.other_class = false;
    thread_local std::vector<Seen> before_walk;
    before_walk.clear();
    walk.write_down = switches.check.load(std::memory_order_relaxed);
    if (walk.write_down) {
        Look(root, 0, before_walk);
    }
    const u64 from = Workers::Clock();
    Reading([&] { Place(root, walk, false); });
    const u64 placed = Workers::Clock();
    Count(Nodes, walk.nodes), Count(NodesPlaced, walk.placed), Count(HangByName, walk.marked.size()), Count(WalkNs, placed - from);
    const bool check = walk.write_down && !walk.other_class;
    u32 done = 0;
    bool settled = !walk.other_class;
    if (settled && !walk.marked.empty() && count > 1) {
        Mark(meshes[0]), done = 1; // (it sees the first walk's places)
        const u64 again = Workers::Clock();
        Reading([&] { settled = PlaceAgain(walk); });
        Count(AgainNs, Workers::Clock() - again);
    }
    if (settled) {
        if (check) {
            CheckWalk(root, walk, before_walk);
        }
        const u64 begun = Workers::Clock();
        MarkAll(meshes.data() + done, count - done);
        Count(MeshNs, Workers::Clock() - begun);
        if (check) {
            CheckMeshes(meshes.data(), count);
        }
        return true;
    }
    Count(walk.other_class ? OtherClass : StillMoving);
    Mark(meshes[done]); // (its walk is done)
    for (++done; done < count; ++done) {
        Reading([&] { CallA(Refresh, root); });
        Mark(meshes[done]);
    }
    return true;
}

void Switch(bool wanted) {
    if (switches.on.load(std::memory_order_relaxed) != wanted) {
        switches.on.store(wanted);
    }
}
void SetBits(u32 bits) {
    switches.bits.store(bits & AllBits);
}
void SetCheck(bool on) {
    switches.check.store(on);
}
u64 FindHandler(const char* name) {
    return std::string_view{name} == "new_engine_ragdoll_blend" ? reinterpret_cast<u64>(&Blend) : 0;
}
nlohmann::json Report() {
    nlohmann::json j;
    j["on"] = switches.on.load(), j["bits"] = switches.bits.load(), j["check"] = switches.check.load();
    for (u32 i = 0; i < Counters; ++i) {
        j[CounterNames[i]] = Sum(static_cast<Counter>(i));
    }
    if (first_different[0].load() != 0) {
        j["first_different"] = {first_different[0].load(), first_different[1].load(), first_different[2].load(), first_different[3].load()};
    }
    return j;
}

} // namespace Core::NewEngine::AfterPhysics
