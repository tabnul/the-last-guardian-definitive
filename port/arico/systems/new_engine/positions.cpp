// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's positions: see positions.h. Written from Refresh, RefreshNodeTree, RefreshDirtyTransforms, RefreshBoneNode (the walks and an object's update) and 0x01d1b720, 0x01d1d0b0, 0x01d19650 (new parent,
// parent lost, links put in order: the only functions that change a list of children).
//
// An object of the tree is a SceneNode (its functions' placement_changed is its update). In dirty_bits: 1 its place is old, 2 its own box is, 4 the box in the world is. In state_flags: 2 its place
// does not hang on the parent's, 8 its last matrix is always this one, 0x40 / 0x80 it is to go, 0x600 "shown" given. node_count is the number below it; local_to_world is its matrix,
// world_matrix the one handed to the picture and previous_world_matrix the one before; region is its number among the children, shown_region the one child that is shown (-1: all).

#include "arico/systems/new_engine/positions.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <emmintrin.h>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "arico/binding/game_app.h"
#include "arico/binding/game_functions.h"
#include "arico/binding/game_variables.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/system_functions.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/systems/new_engine/workers.h"

namespace Core::NewEngine::Positions {
namespace {
using namespace Core::NativeGuest;
namespace At = Binding::At;
using Binding::GameApp, Binding::GameArray, Binding::SceneNode, Binding::SceneNodeFunctions;

constexpr u32 CutAt = 400;    ///< an object with more below it than this is not one list: its children are lists of their own (and it is done apart, before them)
constexpr u32 Portion = 500;  ///< objects a thread takes at a time
constexpr u32 AtRest = 1, Plain = 2, Holes = 4; // Place::state

struct Place {
    u64 node = 0, update = 0; ///< the object; its update function (placement_changed of its functions)
    u64 shown = 0;            ///< its shown and shown_region at the last walk
    u32 parent = 0, next = 0; ///< in this list: its parent, and the first behind everything below it
    u32 flags = 0, state = 0; ///< its state_flags at the last walk. AtRest: the last walk changed nothing here. Plain: its update leaves at once without mark 1. Holes: an empty place among its children
};
struct Tree {
    std::vector<Place> places; ///< the root first, everybody behind its parent
    u32 awake = 2;             ///< so many walks look at every object
    bool old = true;           ///< to be written down again
    bool there = false;        ///< (while the trees are listed)
};
struct Spot {
    Tree* tree = nullptr;
    u32 at = 0;
};
struct Forest {
    absl::flat_hash_map<u64, std::unique_ptr<Tree>> trees; ///< by root
    absl::flat_hash_map<u64, Spot> where;                  ///< every object -> its tree (0: one of the big ones above the trees) and its place there
    std::vector<Tree*> list;
    std::vector<std::pair<u32, u32>> portions;             ///< of `list`
    std::vector<u64> big;                                  ///< the objects above the trees, parents first
    u64 world = 0;
    bool old = true;                                       ///< the world or one of the big ones got or lost a child
    std::size_t look = 0;                                  ///< the tree whose shape is checked next
};
std::mutex forest_lock; ///< the two walks may not meet (they never do: one task waits for the other)
Forest forest;

std::mutex news_lock;
std::vector<u64> changed, touched; ///< (lock) parents whose children changed; roots of walks others made. Only names: never read through, they may be gone
bool overflow = false;             ///< (lock) more than we want to keep (the part is off, or an area is being loaded): everything is written down again
std::atomic<bool> has_news{false};

std::atomic<u64> c_place_walks{0}, c_box_walks{0}, c_seen{0}, c_updated{0}, c_boxes{0}, c_slept{0}, c_listed{0}, c_listings{0}, c_forests{0}, c_changed{0}, c_touched{0}, c_touched_objects{0}, c_missed{0};

std::atomic_ref<u32> Marks(u64 node) {
    return std::atomic_ref<u32>(*reinterpret_cast<u32*>(node + offsetof(SceneNode, dirty_bits)));
}
void Fetch(u64 address) {
    _mm_prefetch(reinterpret_cast<const char*>(address), _MM_HINT_T0);
}
bool ToGo(u32 flags, u32 children) {
    return (children == 0 && (flags & 0x40) != 0) || ((flags & 0x80) != 0 && (flags & 0x2000) == 0);
}

// ---- the lists ----
void Add(std::vector<Place>& places, u64 node, u32 parent) {
    static const u64 plain = Global(At::RefreshDirtyTransforms), bone = Global(At::RefreshBoneNode);
    const u32 me = static_cast<u32>(places.size());
    const u64 update = Vcall(node, offsetof(SceneNodeFunctions, placement_changed));
    places.push_back({.node = node, .update = update, .parent = parent, .state = update == plain || update == bone ? Plain : 0});
    const u64 list = R<u64>(node + offsetof(SceneNode, children));
    for (u32 i = 0, n = R<u32>(node + offsetof(SceneNode, children) + offsetof(GameArray, count)); i < n; ++i) {
        if (const u64 child = R<u64>(list + 8ull * i); child != 0) {
            Add(places, child, me);
        } else {
            places[me].state |= Holes;
        }
    }
    places[me].next = static_cast<u32>(places.size());
}
/// The trees of the world listed again: which there are, who stands above them
void ListForest(Forest& f, u64 world) {
    c_forests.fetch_add(1, std::memory_order_relaxed);
    for (auto& [root, tree] : f.trees) {
        tree->there = false;
    }
    for (const u64 node : f.big) {
        f.where.erase(node);
    }
    f.world = world, f.old = false;
    f.big.clear(), f.list.clear(), f.portions.clear();
    std::vector<u64> open;
    const auto children = [&](u64 node) {
        const u64 list = R<u64>(node + offsetof(SceneNode, children));
        for (u32 i = R<u32>(node + offsetof(SceneNode, children) + offsetof(GameArray, count)); i-- > 0;) {
            if (const u64 child = R<u64>(list + 8ull * i); child != 0) {
                open.push_back(child);
            }
        }
    };
    children(world);
    while (!open.empty()) {
        const u64 node = open.back();
        open.pop_back();
        const u32 n = R<u32>(node + offsetof(SceneNode, children) + offsetof(GameArray, count));
        if (R<u32>(node + offsetof(SceneNode, node_count)) > CutAt && n != 0 && !ToGo(R<u32>(node + offsetof(SceneNode, state_flags)), n)) {
            f.big.push_back(node);
            children(node);
            continue;
        }
        auto& tree = f.trees[node];
        if (tree == nullptr) {
            tree = std::make_unique<Tree>();
        }
        tree->there = true;
        f.list.push_back(tree.get());
    }
    for (auto it = f.trees.begin(); it != f.trees.end();) {
        if (it->second->there) {
            ++it;
            continue;
        }
        for (const Place& p : it->second->places) {
            if (const auto at = f.where.find(p.node); at != f.where.end() && at->second.tree == it->second.get()) {
                f.where.erase(at);
            }
        }
        f.trees.erase(it++);
    }
    for (const u64 node : f.big) {
        f.where[node] = {};
    }
}
/// The news since the last walk taken in: afterwards every list is as the tree is now. Under the world's read lock (whoever changes the tree holds its write lock)
void Settle(Forest& f, u64 world) {
    if (has_news.exchange(false, std::memory_order_acq_rel)) {
        std::vector<u64> shape, walked;
        bool whole = false;
        {
            const std::scoped_lock lock{news_lock};
            shape.swap(changed), walked.swap(touched);
            whole = std::exchange(overflow, false);
        }
        if (whole) {
            f.old = true;
            for (auto& [root, tree] : f.trees) {
                tree->old = true;
            }
        }
        for (const u64 node : shape) {
            if (node == world) {
                f.old = true;
            } else if (const auto it = f.where.find(node); it != f.where.end()) {
                if (it->second.tree == nullptr) {
                    f.old = true;
                } else {
                    it->second.tree->old = true;
                }
            }
        }
        std::sort(walked.begin(), walked.end());
        walked.erase(std::unique(walked.begin(), walked.end()), walked.end());
        for (const u64 node : walked) { // somebody else walked here: what we know of these objects is old, for this walk and (their last matrix) for the next one with a new step
            if (const auto it = f.where.find(node); it != f.where.end() && it->second.tree != nullptr && !it->second.tree->old) {
                std::vector<Place>& places = it->second.tree->places;
                for (u32 k = it->second.at, end = places[k].next; k < end; ++k) {
                    places[k].state &= ~AtRest;
                }
                c_touched_objects.fetch_add(places[it->second.at].next - it->second.at, std::memory_order_relaxed);
            }
        }
        c_changed.fetch_add(shape.size(), std::memory_order_relaxed), c_touched.fetch_add(walked.size(), std::memory_order_relaxed);
    }
    const bool all = f.old || f.world != world;
    if (all) {
        ListForest(f, world);
    }
    std::vector<std::pair<u64, Tree*>> again;
    for (auto& [root, tree] : f.trees) {
        if (tree->old) {
            again.emplace_back(root, tree.get());
        }
    }
    for (const auto& [root, tree] : again) { // (first all leave, then all come: an object may have moved from one of these trees to another)
        for (const Place& p : tree->places) {
            if (const auto at = f.where.find(p.node); at != f.where.end() && at->second.tree == tree) {
                f.where.erase(at);
            }
        }
        tree->places.clear();
    }
    for (const auto& [root, tree] : again) {
        Add(tree->places, root, 0);
        for (u32 k = 0; k < tree->places.size(); ++k) {
            f.where[tree->places[k].node] = {tree, k};
        }
        tree->old = false, tree->awake = 2;
        c_listed.fetch_add(tree->places.size(), std::memory_order_relaxed);
        if (tree->places.size() > 2 * CutAt) { // (it grew: cut into its children next time. The number below it is what the box walk would write)
            W<u32>(root + offsetof(SceneNode, node_count), static_cast<u32>(tree->places.size()));
            f.old = true;
        }
    }
    c_listings.fetch_add(again.size(), std::memory_order_relaxed);
    if (all || !again.empty()) {
        std::stable_sort(f.list.begin(), f.list.end(), [](const Tree* a, const Tree* b) { return a->places.size() > b->places.size(); });
        f.portions.clear();
        for (u32 i = 0, from = 0, held = 0; i < f.list.size(); ++i) {
            held += static_cast<u32>(f.list[i]->places.size());
            if (held >= Portion || i + 1 == f.list.size()) {
                f.portions.emplace_back(from, i + 1);
                from = i + 1, held = 0;
            }
        }
    }
}
/// One tree a walk compared with the game's: a change our hooks did not see is counted, and the tree written down again
void CheckOne(Forest& f) {
    if (f.list.empty()) {
        return;
    }
    Tree& t = *f.list[f.look++ % f.list.size()];
    if (t.places.empty()) {
        return;
    }
    std::vector<Place> now;
    now.reserve(t.places.size());
    Add(now, t.places[0].node, 0);
    const bool same = now.size() == t.places.size() && std::equal(now.begin(), now.end(), t.places.begin(), [](const Place& a, const Place& b) { return a.node == b.node && a.parent == b.parent; });
    if (!same) {
        c_missed.fetch_add(1, std::memory_order_relaxed);
        t.old = true;
        has_news.store(true, std::memory_order_release);
    }
}

// ---- the two walks ----
u32 Update(u64 node, u64 update) {
    return static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(update)(node));
}
u32 PlacesOf(const Tree& t) {
    u32 made = 0;
    const std::size_t n = t.places.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (i + 10 < n) {
            Fetch(t.places[i + 10].node);
        }
        const Place& p = t.places[i];
        // Both plain updates take the object's lock, look at mark 1 and leave when it is clear. Whoever moves the object takes the lock before the mark goes: mark clear, then lock free = done
        if ((p.state & Plain) != 0 && (Marks(p.node).load(std::memory_order_acquire) & 1) == 0 && std::atomic_ref<u32>(*reinterpret_cast<u32*>(p.node + offsetof(SceneNode, place_lock))).load(std::memory_order_acquire) == 0) {
            continue;
        }
        made += Update(p.node, p.update);
    }
    return made;
}
/// 64 bytes, written only when they differ. Did they?
bool Copy64(u64 to, u64 from) {
    __m128i v[4], differ = _mm_setzero_si128();
    for (u32 i = 0; i < 4; ++i) {
        v[i] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(from + sizeof(__m128i) * i));
        differ = _mm_or_si128(differ, _mm_xor_si128(v[i], _mm_loadu_si128(reinterpret_cast<const __m128i*>(to + sizeof(__m128i) * i))));
    }
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(differ, _mm_setzero_si128())) == 0xffff) {
        return false;
    }
    for (u32 i = 0; i < 4; ++i) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(to + sizeof(__m128i) * i), v[i]);
    }
    return true;
}
/// The matrix handed to the picture, the one before it, "shown". True: something changed. `flags`: its state_flags
bool HandOver(u64 node, u32 flags, u32 frame) {
    bool news = false;
    if ((flags & 8) != 0) {
        news |= Copy64(node + offsetof(SceneNode, previous_world_matrix), node + offsetof(SceneNode, local_to_world));
    } else if (R<u32>(node + offsetof(SceneNode, handed_step)) != frame) {
        news |= Copy64(node + offsetof(SceneNode, previous_world_matrix), node + offsetof(SceneNode, world_matrix));
        W<u32>(node + offsetof(SceneNode, handed_step), frame);
    }
    news |= Copy64(node + offsetof(SceneNode, world_matrix), node + offsetof(SceneNode, local_to_world));
    u32 shown = R<u32>(node + offsetof(SceneNode, shown));
    if ((flags & 0x600) != 0) {
        shown = ~(flags >> 9) & 1;
    } else if (const u64 parent = R<u64>(node + offsetof(SceneNode, parent)); parent != 0) {
        const u32 one = R<u32>(parent + offsetof(SceneNode, shown_region));
        shown = one == 0xffffffffu ? R<u32>(parent + offsetof(SceneNode, shown)) : R<u32>(node + offsetof(SceneNode, region)) == one ? 1 : 0;
    }
    if (R<u32>(node + offsetof(SceneNode, shown)) != shown) {
        W<u32>(node + offsetof(SceneNode, shown), shown);
        news = true;
    }
    return news;
}
/// Check (/new_engine?check=1): an object left at rest, is it as the full walk would leave it? 0: yes; 1 its place is newer than the one handed over, 2 the one before is not the same, 3 "shown"
u32 RestIsWrong(u64 node, u32 flags) {
    const auto differ = [](u64 a, u64 b) { return std::memcmp(reinterpret_cast<const void*>(a), reinterpret_cast<const void*>(b), 64) != 0; };
    if (differ(node + offsetof(SceneNode, world_matrix), node + offsetof(SceneNode, local_to_world))) {
        return 1;
    }
    if (differ(node + offsetof(SceneNode, previous_world_matrix), node + offsetof(SceneNode, world_matrix))) {
        return 2;
    }
    u32 shown = R<u32>(node + offsetof(SceneNode, shown));
    if ((flags & 0x600) != 0) {
        shown = ~(flags >> 9) & 1;
    } else if (const u64 parent = R<u64>(node + offsetof(SceneNode, parent)); parent != 0) {
        const u32 one = R<u32>(parent + offsetof(SceneNode, shown_region));
        shown = one == 0xffffffffu ? R<u32>(parent + offsetof(SceneNode, shown)) : R<u32>(node + offsetof(SceneNode, region)) == one ? 1 : 0;
    }
    return R<u32>(node + offsetof(SceneNode, shown)) != shown ? 3 : 0;
}
std::atomic<bool> check{false};
std::atomic<u64> c_rest_checked{0}, c_rest_wrong[4]{};
std::mutex wrong_lock;
std::vector<std::string> wrong_names; ///< (lock) the first ones
void NoteWrong(u64 node, u32 what) {
    c_rest_wrong[what].fetch_add(1, std::memory_order_relaxed);
    const std::scoped_lock lock{wrong_lock};
    if (wrong_names.size() < 24) {
        std::string path;
        for (u64 n = node, k = 0; n != 0 && k < 7; n = R<u64>(n + offsetof(SceneNode, parent)), ++k) {
            const u32 id = R<u32>(n + offsetof(SceneNode, name));
            const char* name = id != 0 && id < 4000000 ? NameTextOf(id) : nullptr;
            path += fmt::format("{}{}", k == 0 ? "" : " < ", name != nullptr ? name : "?");
        }
        wrong_names.push_back(fmt::format("{} {:x} vtable {:x} marks {:x} flags {:x}: {}", what, node, R<u64>(node) - NativeDraw::ImageBase() + 0x1000000, R<u32>(node + offsetof(SceneNode, dirty_bits)), R<u32>(node + offsetof(SceneNode, state_flags)), path));
    }
}
/// The game's code for this one object (RefreshNodeTree with 1: its children are not gone into). It does the hand-over again, which gives the same
void BoxByGame(u64 node, bool holes) {
    static const u64 original = GuestHooks::OriginalEntry("NodeBounds");
    const u64 walk = original != 0 ? original : Global(At::RefreshNodeTree);
    reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(walk)(node, holes ? 0 : 1);
}
struct BoxCount {
    u32 objects = 0, made = 0, slept = 0;
};
BoxCount BoxesOf(Tree& t, u32 frame) {
    BoxCount c;
    const bool whole = t.awake != 0, checks = check.load(std::memory_order_relaxed);
    const std::size_t n = t.places.size();
    thread_local std::vector<u8> switched; // this object's "shown" or "the one child shown" changed: those below look again
    switched.assign(n, 0);
    for (u32 i = 0; i < n;) {
        if (i + 10 < n) {
            const Place& far = t.places[i + 10];
            Fetch(far.node);
            if (whole || (far.state & AtRest) == 0) {
                Fetch(Binding::ItemAt<float[4]>(far.node + offsetof(SceneNode, local_to_world), 1)), Fetch(far.node + offsetof(SceneNode, world_matrix)), Fetch(far.node + offsetof(SceneNode, previous_world_matrix)), Fetch(far.node + offsetof(SceneNode, part_name));
            } else if (far.next != i + 11) {
                Fetch(far.node + offsetof(SceneNode, shown));
            }
        }
        Place& p = t.places[i];
        const u64 head = R<u64>(p.node + offsetof(SceneNode, dirty_bits));
        const u32 marks = static_cast<u32>(head), flags = static_cast<u32>(head >> 32);
        ++c.objects;
        if (!whole && i != 0 && (p.state & AtRest) != 0 && (marks & 6) == 0 && flags == p.flags && switched[p.parent] == 0) {
            if (p.next == i + 1 || R<u64>(p.node + offsetof(SceneNode, shown)) == p.shown) {
                ++c.slept, ++i;
                if (checks) {
                    c_rest_checked.fetch_add(1, std::memory_order_relaxed);
                    if (const u32 what = RestIsWrong(p.node, flags); what != 0) {
                        NoteWrong(p.node, what);
                    }
                }
                continue;
            }
        }
        const u32 children = R<u32>(p.node + offsetof(SceneNode, children) + offsetof(GameArray, count));
        if (ToGo(flags, children)) { // the game's code puts it on the list of removals; nobody goes below it
            BoxByGame(p.node, true);
            p.state &= ~AtRest;
            c.objects += p.next - i - 1;
            i = p.next;
            continue;
        }
        bool news = HandOver(p.node, flags, frame);
        if (R<u64>(p.node + offsetof(SceneNode, box_maker)) != 0 || (Marks(p.node).load(std::memory_order_acquire) & 6) != 0) {
            BoxByGame(p.node, (p.state & Holes) != 0);
            ++c.made;
            news = true;
        }
        if (R<u32>(p.node + offsetof(SceneNode, node_count)) != p.next - i) {
            W<u32>(p.node + offsetof(SceneNode, node_count), p.next - i);
        }
        const u64 shown = R<u64>(p.node + offsetof(SceneNode, shown));
        switched[i] = shown != p.shown;
        p.shown = shown, p.flags = flags;
        p.state = news ? p.state & ~AtRest : p.state | AtRest;
        ++i;
    }
    if (t.awake != 0) {
        --t.awake;
    }
    return c;
}

// ---- the hooks ----
void Changed(u64 a, u64 b) {
    const std::scoped_lock lock{news_lock};
    if (changed.size() > 20000) {
        changed.clear();
        overflow = true;
    }
    if (a != 0) {
        changed.push_back(a);
    }
    if (b != 0) {
        changed.push_back(b);
    }
    has_news.store(true, std::memory_order_release);
}
/// Told before and after: a walk between the two sees the tree either as it was or as it is, and in both cases the list is written again after it
template <class... A>
u64 Around(const char* name, u64 old_parent, u64 new_parent, A... a) {
    const u64 original = GuestHooks::OriginalEntry(name);
    if (original == 0) {
        Changed(old_parent, new_parent);
        return 0;
    }
    Changed(old_parent, new_parent);
    const u64 result = reinterpret_cast<u64(PS4_SYSV_ABI*)(A...)>(original)(a...);
    Changed(old_parent, new_parent);
    return 1ull << 63 | result;
}
/// 0x01d1b720 (object, new parent, flags)
u64 PS4_SYSV_ABI SetParent(u64 node, u64 parent, u64 flags, u64, u64, u64, u64, u64) {
    if (!On() || node == parent || R<u64>(node + offsetof(SceneNode, parent)) == parent) {
        return 0;
    }
    return Around("WorldNodeSetParent", R<u64>(node + offsetof(SceneNode, parent)), parent, node, parent, flags);
}
/// 0x01d1d0b0 (object)
u64 PS4_SYSV_ABI Unparent(u64 node, u64, u64, u64, u64, u64, u64, u64) {
    if (!On() || R<u64>(node + offsetof(SceneNode, parent)) == 0) {
        return 0;
    }
    return Around("WorldNodeUnparent", R<u64>(node + offsetof(SceneNode, parent)), 0, node);
}
/// 0x01d19650 (object): empty and strange entries leave its list of children (only when mark 8 asks for it)
u64 PS4_SYSV_ABI FixLinks(u64 node, u64, u64, u64, u64, u64, u64, u64) {
    if (!On() || (R<u8>(node + offsetof(SceneNode, dirty_bits)) & 8) == 0) {
        return 0;
    }
    return Around("WorldNodeFixLinks", node, 0, node);
}
} // namespace

u32 Places(u64 world) {
    const std::scoped_lock lock{forest_lock};
    Forest& f = forest;
    Settle(f, world);
    CheckOne(f);
    std::atomic<u32> made{0};
    for (const u64 node : f.big) {
        made.fetch_add(Update(node, Vcall(node, offsetof(SceneNodeFunctions, placement_changed))), std::memory_order_relaxed);
    }
    Workers::Each(
        static_cast<u32>(f.portions.size()),
        [&](u32 i) {
            u32 mine = 0;
            for (u32 k = f.portions[i].first; k < f.portions[i].second; ++k) {
                mine += PlacesOf(*f.list[k]);
            }
            made.fetch_add(mine, std::memory_order_relaxed);
        },
        4);
    c_place_walks.fetch_add(1, std::memory_order_relaxed), c_updated.fetch_add(made.load(), std::memory_order_relaxed);
    return made.load();
}
u32 Boxes(u64 world) {
    const std::scoped_lock lock{forest_lock};
    Forest& f = forest;
    Settle(f, world);
    const u32 frame = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number));
    for (const u64 node : f.big) { // "shown" of the big ones first, the trees below read it
        HandOver(node, R<u32>(node + offsetof(SceneNode, state_flags)), frame);
    }
    std::atomic<u32> objects{static_cast<u32>(f.big.size())}, made{0}, slept{0};
    Workers::Each(
        static_cast<u32>(f.portions.size()),
        [&](u32 i) {
            BoxCount mine;
            for (u32 k = f.portions[i].first; k < f.portions[i].second; ++k) {
                const BoxCount c = BoxesOf(*f.list[k], frame);
                mine.objects += c.objects, mine.made += c.made, mine.slept += c.slept;
            }
            objects.fetch_add(mine.objects, std::memory_order_relaxed), made.fetch_add(mine.made, std::memory_order_relaxed), slept.fetch_add(mine.slept, std::memory_order_relaxed);
        },
        4);
    for (std::size_t i = f.big.size(); i-- > 0;) { // their own boxes and the number below them, children before parents
        BoxByGame(f.big[i], [&] {
            const u64 list = R<u64>(f.big[i] + offsetof(SceneNode, children));
            for (u32 k = 0, n = R<u32>(f.big[i] + offsetof(SceneNode, children) + offsetof(GameArray, count)); k < n; ++k) {
                if (R<u64>(list + 8ull * k) == 0) {
                    return true;
                }
            }
            return false;
        }());
    }
    c_box_walks.fetch_add(1, std::memory_order_relaxed), c_seen.fetch_add(objects.load(), std::memory_order_relaxed);
    c_boxes.fetch_add(made.load(), std::memory_order_relaxed), c_slept.fetch_add(slept.load(), std::memory_order_relaxed);
    return objects.load();
}
void SetCheck(bool on) {
    check.store(on, std::memory_order_relaxed);
}
void Touched(u64 node) {
    const std::scoped_lock lock{news_lock};
    if (touched.size() >= 4096) {
        touched.clear();
        overflow = true;
    }
    touched.push_back(node);
    has_news.store(true, std::memory_order_release);
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "new_engine_set_parent") {
        return reinterpret_cast<u64>(&SetParent);
    }
    if (n == "new_engine_unparent") {
        return reinterpret_cast<u64>(&Unparent);
    }
    if (n == "new_engine_fix_links") {
        return reinterpret_cast<u64>(&FixLinks);
    }
    return 0;
}
nlohmann::json Report() {
    const double walks = std::max<double>(1.0, static_cast<double>(c_box_walks.load()));
    nlohmann::json j;
    j["place_walks"] = c_place_walks.load(), j["box_walks"] = c_box_walks.load();
    j["a_step"] = {{"objects", c_seen.load() / walks}, {"places_made", c_updated.load() / walks}, {"boxes_made", c_boxes.load() / walks}, {"left_at_rest", c_slept.load() / walks},
                   {"trees_written_again", c_listings.load() / walks}, {"objects_written_again", c_listed.load() / walks}, {"shape_changes", c_changed.load() / walks}, {"walks_of_others", c_touched.load() / walks}, {"objects_in_them", c_touched_objects.load() / walks}};
    if (c_rest_checked.load() != 0) {
        const std::scoped_lock lock{wrong_lock};
        j["check"] = {{"left_at_rest_and_checked", c_rest_checked.load()}, {"place_newer_than_handed_over", c_rest_wrong[1].load()}, {"place_before_not_the_same", c_rest_wrong[2].load()}, {"shown_wrong", c_rest_wrong[3].load()}, {"first", wrong_names}};
    }
    j["whole_forest_listed"] = c_forests.load(), j["changes_our_hooks_missed"] = c_missed.load();
    return j;
}

} // namespace Core::NewEngine::Positions
