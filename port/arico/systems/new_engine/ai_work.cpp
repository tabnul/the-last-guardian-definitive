// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Ai": the AI task (Ai2Tick), the names and the scripts' clean-up. Every function here gives the same result as the game's, for less work;
// with the check on, both run on the same input and the results are compared. One bit each (/new_engine?ai_work=bits):
//   1  a name asked for before is found again without its list (0x01e45240). The game takes a lock and walks a chain of names with a text compare at each; we keep
//      hash -> id, take a reference only on a name that is alive, and then compare hash, length and every byte. Anything else goes the game's way.
//   2  the scripts' garbage collector (0x01d12950) rests after a whole round until the heap is a quarter (at least 4 MB) larger or 5 s have passed. The game goes round without end.
//      Nothing to compare: what is freed is freed later.
//   4  "the nearest polygon of the path mesh to this point" (0x019a1e20) asked again with the same point, box, smallest area and filter on an unchanged mesh is
//      answered from the last time (most questions are repeats). Unchanged = the tiles of the box's grid cells (and one cell around) are the same
//      ones: address, salt (Detour raises it whenever a tile is removed, and a rebuilt tile is a remove and an add), header and data; the area byte of every polygon
//      of the cells the box covers is the same (what the filter reads; the only writer found in the game is the tile's build, before the tile is added); and no
//      navigation mesh was set up since (0x01bdcd40: a new mesh counts its salts from 1 again, at addresses it may share with the old one).
//   16 a script string that exists already is found with one memory compare instead of the game's byte-by-byte loop (0x01e72ae0, about 1,200 calls a frame).
//      A string that is not there yet goes the game's way.
//   32 (off by default) a script table's node for an engine object's address (0x01e75b50, key tag 2) is found where it was last time. The script system keeps one table from
//      object address to the script's handle for it and asks it every time a function returns an object; its hash is (address >> 3) * golden, and addresses
//      are multiples of 16 or more, so few buckets are used and the chains are long. We remember the node, and trust it only if it lies in the table's node
//      array of now and holds that key: a key is in a table at most once, so that node is the answer. Nothing else can go stale.
//   64 an object search of the scripts (MS.CallSearchObjectCpp) answered from the last time. The game keeps each search as an object with a list of the objects found,
//      and runs the query again only when the list is empty, an object of it fails its test, or the script forces it; yet the script builds its Lua list from it
//      again at every call, mostly on one search after the other with the same result. The game's own function still runs and decides;
//      we tell the script (patch of ASC_utility.lua, lua_patches.json) a number that changes when the query ran again, the list holds other names or objects, or a
//      listed object is marked deleted, and it
//      hands out the list it built under that number. With the check on it builds the list anyway and compares. Also the search's name is printed without the C library.
//   128 the camera's choice of parameters (GameCamera.UpdateActiveParam, patch of gamecamera.lua): the script walks every parameter set in priority order at every
//      step, reading its timer and looking its conditions up. While no timer runs (they are set by one function of the script only), only the sets that have conditions
//      are walked, from a list made once; the conditions are asked as before, in the same order. With the check on both walks run and the two choices are compared.

#include "arico/systems/new_engine/ai_work.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <nlohmann/json.hpp>

#include "arico/binding/class_registry.h"
#include "arico/binding/counted_object.h"
#include "arico/binding/game_functions.h"
#include "arico/binding/game_variables.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/navigation.h"
#include "arico/binding/script.h"

namespace Core::NewEngine::AiWork {
namespace {
using namespace Core::NativeGuest;
namespace At = Binding::At;
using Binding::CountedObject, Binding::GameArray, Binding::NameEntry;
using Binding::NavFilter, Binding::NavGrid, Binding::NavPolygon, Binding::NavTile, Binding::NavTileHeader;
using Binding::ScriptEntry, Binding::ScriptGlobals, Binding::ScriptObjectSearch, Binding::ScriptString, Binding::ScriptStringTable, Binding::ScriptTable, Binding::ScriptValue, Binding::ScriptVm, Binding::ShortText;

enum : u32 { Names = 1, GcRest = 2, Nearest = 4, Strings = 16, ObjectNodes = 32, Searches = 64, Camera = 128, AllWork = 215 }; // (32 is off by default)
std::atomic<bool> on{false}, check{false};
std::atomic<u32> work{AllWork};
std::atomic<u64> c_checked{0}, c_different{0};
[[nodiscard]] bool Active(u32 bit) {
    return on.load(std::memory_order_relaxed) && (work.load(std::memory_order_relaxed) & bit) != 0;
}

// ---- names ----
std::array<std::atomic<u64>, 8192> known_names{}; ///< hash in the upper half, id in the lower
std::atomic<u64> c_name_quick{0}, c_name_game{0}, c_name_undone{0}, c_name_first_different{0};

void NameDrop(u32 id) {
    std::atomic_ref<s32> refs(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, references)));
    if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        CallA(At::NameFree, u64{id});
    }
}
/// The id of the live name `text`, with one more reference (as the game's function gives it), or 0: not known here
u32 QuickName(const char* text, u32 hash, u32 length, u64 known) {
    const u32 id = static_cast<u32>(known);
    if (id == 0 || static_cast<u32>(known >> 32) != hash) {
        return 0;
    }
    const u64 entry = Global(At::NameTable) + sizeof(NameEntry) * id;
    if (R<u32>(entry + offsetof(NameEntry, hash)) != hash) {
        return 0;
    }
    std::atomic_ref<s32> refs(*reinterpret_cast<s32*>(entry + offsetof(NameEntry, references)));
    s32 have = refs.load(std::memory_order_relaxed);
    do {
        if (have <= 0) {
            return 0; // (on its way out: the game's code knows how to bring it back)
        }
    } while (!refs.compare_exchange_weak(have, have + 1, std::memory_order_acq_rel, std::memory_order_relaxed));
    // our reference holds the record: now it can be read
    if (R<u32>(entry + offsetof(NameEntry, hash)) == hash && R<u16>(entry + offsetof(NameEntry, length)) == length && std::memcmp(reinterpret_cast<const void*>(R<u64>(entry)), text, length) == 0) {
        return id;
    }
    c_name_undone.fetch_add(1, std::memory_order_relaxed);
    NameDrop(id);
    return 0;
}

u64 PS4_SYSV_ABI NameIntern(u64 text, u64 hash, u64 length, u64 keep) {
    static const u64 original = GuestHooks::OriginalEntry("NameIntern");
    const auto game = [&] { return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(original)(text, hash, length, keep); };
    if (!Active(Names) || text == 0 || R<u8>(text) == 0) {
        return game();
    }
    const u32 h = static_cast<u32>(hash);
    auto& place = known_names[(h ^ h >> 13) & (known_names.size() - 1)];
    const u32 quick = QuickName(reinterpret_cast<const char*>(text), h, static_cast<u32>(length), place.load(std::memory_order_relaxed));
    const bool checking = check.load(std::memory_order_relaxed);
    if (quick != 0 && !checking) {
        c_name_quick.fetch_add(1, std::memory_order_relaxed);
        return quick;
    }
    const u64 result = game();
    const u32 id = static_cast<u32>(result);
    if (quick != 0) {
        c_checked.fetch_add(1, std::memory_order_relaxed);
        if (quick != id) {
            c_different.fetch_add(1, std::memory_order_relaxed);
            c_name_first_different.store(u64{quick} << 32 | id, std::memory_order_relaxed);
        }
        NameDrop(quick); // (the game's own reference stays)
    } else {
        c_name_game.fetch_add(1, std::memory_order_relaxed);
    }
    if (id != 0) {
        place.store(u64{h} << 32 | id, std::memory_order_relaxed);
    }
    return result;
}

// ---- path mesh: the nearest polygon to a point ----
struct Question { ///< everything the game's function reads of its arguments; the mesh's state is the stamp
    u64 mesh = 0, include = 0, exclude = 0;
    std::array<u32, 7> numbers{}; ///< smallest area, centre, half sizes
    bool operator==(const Question&) const = default;
};
struct Answer {
    Question q;
    u64 stamp = 0;
    u32 ref = 0;
    std::array<u32, 3> point{};
};
std::mutex answers_mutex;
std::array<Answer, 4096> answers{};
std::atomic<u32> nav_setups{0}; ///< navigation meshes set up since the start
std::atomic<u64> c_path_hit{0}, c_path_miss{0}, c_path_changed{0}, c_path_checked{0}, c_path_different{0};

/// The tiles the question can see, as one number; 0 = a box too large to be worth it
u64 TileStamp(u64 mesh, const float* centre, const float* half) {
    const float orig_x = R<float>(mesh + offsetof(NavGrid, origin)), orig_z = R<float>(Binding::ItemAt<float>(mesh + offsetof(NavGrid, origin), 2)),
                width = R<float>(mesh + offsetof(NavGrid, tile_width)), height = R<float>(mesh + offsetof(NavGrid, tile_depth));
    const float fx0 = std::floor((centre[0] - half[0] - orig_x) / width) - 1, fx1 = std::floor((centre[0] + half[0] - orig_x) / width) + 1;
    const float fy0 = std::floor((centre[2] - half[2] - orig_z) / height) - 1, fy1 = std::floor((centre[2] + half[2] - orig_z) / height) + 1;
    if (!(fx1 - fx0 >= 0 && fx1 - fx0 < 8 && fy1 - fy0 >= 0 && fy1 - fy0 < 8 && std::fabs(fx0) < 1e6f && std::fabs(fy0) < 1e6f)) {
        return 0;
    }
    const u32 mask = R<u32>(mesh + offsetof(NavGrid, lookup_mask));
    const u64 lookup = R<u64>(mesh + offsetof(NavGrid, lookup));
    u64 stamp = 0xcbf29ce484222325ull ^ R<u64>(mesh + offsetof(NavGrid, tiles));
    const auto mix = [&stamp](u64 v) { stamp = (stamp ^ v) * 0x100000001b3ull; };
    mix(nav_setups.load(std::memory_order_acquire));
    // the cells the game's query walks (0x019a2230, its own operations): there the polygons' areas are part of the stamp as well
    const float per_x = 1.0f / width, per_z = 1.0f / height;
    const s32 qx0 = static_cast<s32>(std::floor(((centre[0] - half[0]) - orig_x) * per_x)), qx1 = static_cast<s32>(std::floor(((half[0] + centre[0]) - orig_x) * per_x));
    const s32 qy0 = static_cast<s32>(std::floor(((centre[2] - half[2]) - orig_z) * per_z)), qy1 = static_cast<s32>(std::floor(((half[2] + centre[2]) - orig_z) * per_z));
    for (s32 y = static_cast<s32>(fy0); y <= static_cast<s32>(fy1); ++y) {
        for (s32 x = static_cast<s32>(fx0); x <= static_cast<s32>(fx1); ++x) {
            const u32 place = (static_cast<u32>(x) * 0x8da6b343u + static_cast<u32>(y) * 0xd8163841u) & mask;
            for (u64 tile = R<u64>(lookup + 8ull * place); tile != 0; tile = R<u64>(tile + offsetof(NavTile, next))) {
                const u64 header = R<u64>(tile + offsetof(NavTile, header));
                if (header != 0 && R<s32>(header + offsetof(NavTileHeader, cell_x)) == x && R<s32>(header + offsetof(NavTileHeader, cell_y)) == y) {
                    mix(tile);
                    mix(R<u32>(tile));
                    mix(header);
                    mix(R<u64>(tile + offsetof(NavTile, polygons)));
                    if (x >= qx0 && x <= qx1 && y >= qy0 && y <= qy1) { // (of each polygon its area_and_type)
                        const u64 polys = R<u64>(tile + offsetof(NavTile, polygons));
                        const s32 n = std::min(R<s32>(header + offsetof(NavTileHeader, polygon_count)), 0x10000);
                        u64 eight = 0;
                        for (s32 i = 0; i < n; ++i) {
                            eight = eight << 8 | R<u8>(polys + sizeof(NavPolygon) * i + offsetof(NavPolygon, area_and_type));
                            if ((i & 7) == 7 || i == n - 1) {
                                mix(eight);
                                eight = 0;
                            }
                        }
                    }
                }
            }
            mix(0x9e3779b97f4a7c15ull); // (next cell)
        }
    }
    return stamp | 1;
}

void PS4_SYSV_ABI NearestPoly(float min_area, u64 query, u64 centre, u64 half, u64 filter, u64 out_ref, u64 out_point) {
    static const u64 original = GuestHooks::OriginalEntry("NavNearestPoly");
    static const bool setups_seen = GuestHooks::OriginalEntry("NavSetUp") != 0; // (without that hook a new mesh could pass for the old one)
    const auto game = [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(float, u64, u64, u64, u64, u64, u64)>(original)(min_area, query, centre, half, filter, out_ref, out_point); };
    if (!Active(Nearest) || !setups_seen || out_ref == 0 || out_point == 0) {
        game();
        return;
    }
    Question q{R<u64>(query), R<u64>(filter + offsetof(NavFilter, include_flags)), R<u64>(filter + offsetof(NavFilter, exclude_flags)), {}};
    std::memcpy(q.numbers.data(), &min_area, 4);
    std::memcpy(q.numbers.data() + 1, reinterpret_cast<const void*>(centre), sizeof(float[3]));
    std::memcpy(q.numbers.data() + 4, reinterpret_cast<const void*>(half), sizeof(float[3]));
    std::array<float, 6> box;
    std::memcpy(box.data(), q.numbers.data() + 1, 24);
    const u64 stamp = q.mesh != 0 ? TileStamp(q.mesh, box.data(), box.data() + 3) : 0;
    if (stamp == 0) {
        game();
        return;
    }
    u64 h = q.mesh ^ q.include ^ q.exclude * 3;
    for (const u32 n : q.numbers) {
        h = (h ^ n) * 0x9e3779b97f4a7c15ull;
    }
    Answer known;
    {
        const std::scoped_lock lock{answers_mutex};
        known = answers[h >> 52];
    }
    const bool same = known.stamp != 0 && known.q == q;
    const bool hit = same && known.stamp == stamp;
    if (same && !hit) {
        c_path_changed.fetch_add(1, std::memory_order_relaxed);
    }
    const bool checking = check.load(std::memory_order_relaxed);
    if (hit) {
        c_path_hit.fetch_add(1, std::memory_order_relaxed);
        if (!checking) { // (the point is written exactly when a polygon is found, as the game does it)
            W<u32>(out_ref, known.ref);
            if (known.ref != 0) {
                std::memcpy(reinterpret_cast<void*>(out_point), known.point.data(), sizeof(float[3]));
            }
            return;
        }
    } else {
        c_path_miss.fetch_add(1, std::memory_order_relaxed);
    }
    game();
    Answer now{q, stamp, R<u32>(out_ref), {}};
    if (now.ref != 0) {
        std::memcpy(now.point.data(), reinterpret_cast<const void*>(out_point), sizeof(float[3]));
    }
    if (hit) {
        c_path_checked.fetch_add(1, std::memory_order_relaxed);
        if (now.ref != known.ref || now.point != known.point) {
            c_path_different.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const std::scoped_lock lock{answers_mutex};
    answers[h >> 52] = now;
}

/// 0x01bdcd40, a navigation mesh is set up (the game's only dtNavMesh::init)
u64 PS4_SYSV_ABI NavSetUp(u64 self) {
    static const u64 original = GuestHooks::OriginalEntry("NavSetUp");
    nav_setups.fetch_add(1, std::memory_order_acq_rel);
    const u64 result = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(original)(self);
    nav_setups.fetch_add(1, std::memory_order_acq_rel);
    return result;
}

// ---- script strings (under the scripts' lock) ----
std::atomic<u64> c_string_quick{0}, c_string_game{0}, c_string_checked{0}, c_string_different{0};

/// The string's object, or 0: not in the table
u64 FindString(u64 table, u64 bytes, u64 length, u32 hash) {
    const u32 mask = R<u32>(table + offsetof(ScriptStringTable, mask));
    const u64 slots = R<u64>(table);
    for (u32 i = hash;; ++i) {
        const u64 string = R<u64>(slots + 8ull * (i & mask));
        if (string == 0) {
            return 0;
        }
        if (R<u32>(string + offsetof(ScriptString, check_sum)) == hash && (R<u64>(string + offsetof(ScriptString, length_and_mark)) & 0x3fffffffffffffffull) == length &&
            (length == 0 || std::memcmp(reinterpret_cast<const void*>(string + offsetof(ScriptString, text)), reinterpret_cast<const void*>(bytes), length) == 0)) {
            return string;
        }
    }
}

u64 PS4_SYSV_ABI FindOrAddString(u64 table, u64 state, u64 ready, u64 bytes, u64 length, u64 hash) {
    static const u64 original = GuestHooks::OriginalEntry("HksStringFindOrAdd");
    const auto game = [&] { return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64)>(original)(table, state, ready, bytes, length, hash); };
    if (!Active(Strings)) {
        return game();
    }
    const u64 found = FindString(table, bytes, length, static_cast<u32>(hash));
    if (found == 0) {
        c_string_game.fetch_add(1, std::memory_order_relaxed);
        return game();
    }
    if (check.load(std::memory_order_relaxed)) {
        const u64 theirs = game();
        c_string_checked.fetch_add(1, std::memory_order_relaxed);
        if (theirs != found) {
            c_string_different.fetch_add(1, std::memory_order_relaxed);
        }
        return theirs;
    }
    c_string_quick.fetch_add(1, std::memory_order_relaxed);
    // as the game does on a hit: keep the string from a collector that is under way (phases 2 to 4)
    if (static_cast<s64>(R<u64>(found + offsetof(ScriptString, length_and_mark))) >= 0 && R<u32>(R<u64>(state + offsetof(ScriptVm, globals_record)) + offsetof(ScriptGlobals, garbage_state)) - 2u <= 2u) {
        W<u8>(found, R<u8>(found) | 1);
    }
    return found;
}

// ---- a script table's node for an object's address ----
std::array<std::atomic<u64>, 16384> known_nodes{};
std::atomic<u64> c_node_hit{0}, c_node_miss{0}, c_node_checked{0}, c_node_different{0};

u64 PS4_SYSV_ABI FindNode(u64 table, u64 key) {
    static const u64 original = GuestHooks::OriginalEntry("HksTableFindNode");
    const auto game = [&] { return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(original)(table, key); };
    if (!Active(ObjectNodes) || (R<u32>(key) & 15) != 2) {
        return game();
    }
    const u32 mask = R<u32>(table + offsetof(ScriptTable, mask));
    if (mask == 0xffffffffu) {
        return game();
    }
    const u64 object = R<u64>(key + offsetof(ScriptValue, value)), nodes = R<u64>(table + offsetof(ScriptTable, entries));
    auto& place = known_nodes[((object ^ table) * 0x9e3779b97f4a7c15ull) >> 50];
    const u64 node = place.load(std::memory_order_relaxed);
    const u64 offset = node - nodes; // (unsigned: a node below the array is far outside it too)
    if (offset < (u64{mask} + 1) * sizeof(ScriptEntry) && (offset & (sizeof(ScriptEntry) - 1)) == 0 && (R<u32>(node) & 15) == 2 && R<u64>(node + offsetof(ScriptEntry, key) + offsetof(ScriptValue, value)) == object) {
        if (check.load(std::memory_order_relaxed)) {
            const u64 theirs = game();
            c_node_checked.fetch_add(1, std::memory_order_relaxed);
            if (theirs != node) {
                c_node_different.fetch_add(1, std::memory_order_relaxed);
            }
            return theirs;
        }
        c_node_hit.fetch_add(1, std::memory_order_relaxed);
        return node;
    }
    const u64 found = game();
    c_node_miss.fetch_add(1, std::memory_order_relaxed);
    if (found != 0) {
        place.store(found, std::memory_order_relaxed);
    }
    return found;
}

// ---- the scripts' object searches (under the scripts' lock) ----
thread_local u64 search_entry = 0;     ///< the search's object, seen inside the game's function
thread_local bool search_ran = false; ///< the query ran in this call
struct SearchList {
    u32 number = 0;
    u64 content = 0; ///< the listed names and their objects, as one number
};
std::unordered_map<u64, SearchList> search_stamps; ///< search object -> its list as last seen
u32 search_serial = 0;
std::atomic<u64> c_search_moved{0}; ///< a list that changed although no query ran and nothing was marked deleted
std::atomic<u64> c_search_kept{0}, c_search_new{0}, c_search_dead{0}, c_search_checked{0}, c_search_different{0};
std::atomic<u64> c_camera_fast{0}, c_camera_checked{0}, c_camera_different{0};

u64 PS4_SYSV_ABI SearchEntrySeen(GuestHooks::MidContext* context) {
    search_entry = context->r14;
    return 0;
}
u64 PS4_SYSV_ABI SearchRan(GuestHooks::MidContext*) {
    search_ran = true;
    return 0;
}
/// An object found by the search is marked deleted: the scripts' FindObject gives nothing for it, whatever the game's test of the list says. `content`: what is listed
bool SearchListDead(u64 entry, u64& content) {
    const u32 count = R<u32>(entry + offsetof(ScriptObjectSearch, found) + offsetof(GameArray, count));
    const u64 ids = R<u64>(entry + offsetof(ScriptObjectSearch, found));
    if ((R<u8>(entry + offsetof(CountedObject, state_bits)) & 0x20) != 0 || count > 4096) {
        return true;
    }
    content = 0xcbf29ce484222325ull ^ count;
    bool dead = false;
    for (u32 i = 0; i < count; ++i) {
        const u32 id = R<u32>(ids + 4ull * i);
        const u64 object = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * id + offsetof(NameEntry, object));
        content = (content ^ id) * 0x100000001b3ull;
        content = (content ^ object) * 0x100000001b3ull;
        dead = dead || object == 0 || (R<u8>(object + offsetof(CountedObject, state_bits)) & 0x20) != 0;
    }
    return dead;
}
/// 0x01978e40, SearchObjectCpp(search, prefix, force) of the scripts. The script patches also call it in ways the game never does:
/// one boolean: a check of bit 64 (true = compared, false = and they differ); a number: 0 = the camera's shorter walk off, 1 = on, 2 = on and compare;
/// a number and a boolean: the two walks of a check agreed or not
u64 PS4_SYSV_ABI SearchObject(u64 state) {
    static const u64 original = GuestHooks::OriginalEntry("ScriptSearchObject");
    const auto game = [&] { return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(original)(state); };
    const u64 base = R<u64>(state + offsetof(ScriptVm, stack_base)), args = (R<u64>(state + offsetof(ScriptVm, stack_top)) - base) >> 4;
    const u32 first = args != 0 ? R<u32>(base) & 0xf : 0;
    if (args == 1 && first == 1) {
        (R<u32>(base + offsetof(ScriptValue, value)) != 0 ? c_search_checked : c_search_different).fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    if (first == 3) {
        if (args == 2) {
            c_camera_checked.fetch_add(1, std::memory_order_relaxed);
            if (R<u32>(base + sizeof(ScriptValue) + offsetof(ScriptValue, value)) == 0) {
                c_camera_different.fetch_add(1, std::memory_order_relaxed);
            }
            return 0;
        }
        const float mode = !Active(Camera) ? 0.0f : check.load(std::memory_order_relaxed) ? 2.0f : 1.0f;
        if (mode == 1.0f) {
            c_camera_fast.fetch_add(1, std::memory_order_relaxed);
        }
        u32 bits;
        std::memcpy(&bits, &mode, 4);
        const u64 top = R<u64>(state + offsetof(ScriptVm, stack_top));
        W<u64>(top, 3);
        W<u64>(top + offsetof(ScriptValue, value), bits);
        W<u64>(state + offsetof(ScriptVm, stack_top), top + sizeof(ScriptValue));
        return 1;
    }
    search_entry = 0;
    search_ran = false;
    const u64 results = game();
    if (!Active(Searches) || results != 1 || first != 4 || search_entry == 0) {
        return results; // (no number: the script builds the list, as ever)
    }
    const u64 entry = search_entry;
    u64 content = 0;
    const bool dead = SearchListDead(entry, content);
    if (search_stamps.size() > 4096) {
        search_stamps.clear(); // (every number is given out once, so a forgotten list only gets built again)
    }
    SearchList& list = search_stamps[entry];
    const bool moved = list.number != 0 && !search_ran && !dead && list.content != content;
    if (list.number == 0 || search_ran || dead || moved) {
        list.number = ++search_serial;
        (dead ? c_search_dead : c_search_new).fetch_add(1, std::memory_order_relaxed);
        if (moved) {
            c_search_moved.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        c_search_kept.fetch_add(1, std::memory_order_relaxed);
    }
    list.content = content;
    const u64 top = R<u64>(state + offsetof(ScriptVm, stack_top));
    const float number = static_cast<float>(list.number);
    u32 bits;
    std::memcpy(&bits, &number, 4);
    W<u64>(top, 3); // a number
    W<u64>(top + offsetof(ScriptValue, value), bits);
    W<u64>(top + sizeof(ScriptValue), 1); // a boolean: compare
    W<u64>(top + sizeof(ScriptValue) + offsetof(ScriptValue, value), check.load(std::memory_order_relaxed) ? 1 : 0);
    W<u64>(state + offsetof(ScriptVm, stack_top), top + 2 * sizeof(ScriptValue));
    return 3;
}
/// 0x01979840, the game's printf into a 15 letter string; ours only for the searches' names
u64 PS4_SYSV_ABI SearchName(u64 out, u64 format, u64 value, u64, u64, u64, u64) {
    if (!Active(Searches) || std::memcmp(reinterpret_cast<const void*>(format), "Soc_%x", 7) != 0) {
        return 0;
    }
    char* const text = reinterpret_cast<char*>(out);
    text[0xf] = 0;
    W<s32>(out + offsetof(ShortText, length), std::snprintf(text, 0xf, "Soc_%x", static_cast<u32>(value)));
    return 1;
}

// ---- the scripts' clean-up (called under the scripts' lock) ----
s32 rest_until_kb = 0;
std::atomic<s32> gc_rest_kb{0}; ///< (test) /new_engine?gc_rest_kb=; 0: a quarter of the scripts' memory, at least 4 MB
std::chrono::steady_clock::time_point rested_since{};
std::atomic<u64> c_gc_rests{0}, c_gc_rounds{0};
} // namespace

bool GcRests(s32 heap_kb) {
    if (!Active(GcRest) || heap_kb >= rest_until_kb || std::chrono::steady_clock::now() - rested_since >= std::chrono::seconds(5)) {
        return false;
    }
    c_gc_rests.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void GcRan(bool finished, s32 heap_kb) {
    const s32 set = gc_rest_kb.load(std::memory_order_relaxed);
    rest_until_kb = finished ? heap_kb + (set != 0 ? set : std::max(4096, heap_kb / 4)) : 0; // (a quarter more; Lua itself lets the memory double)
    if (finished) {
        rested_since = std::chrono::steady_clock::now();
        c_gc_rounds.fetch_add(1, std::memory_order_relaxed);
    }
}
void SetGcRest(s32 kb) {
    gc_rest_kb.store(kb, std::memory_order_relaxed);
}
void Switch(bool wanted) {
    on.store(wanted, std::memory_order_release);
}
void SetCheck(bool wanted) {
    check.store(wanted);
}
void SetWork(u32 bits) {
    work.store(bits);
}
u64 FindHandler(const char* name) {
    if (std::string_view{name} == "new_engine_ai_name_intern") {
        return reinterpret_cast<u64>(&NameIntern);
    }
    if (std::string_view{name} == "new_engine_ai_find_node") {
        return reinterpret_cast<u64>(&FindNode);
    }
    if (std::string_view{name} == "new_engine_ai_find_string") {
        return reinterpret_cast<u64>(&FindOrAddString);
    }
    if (std::string_view{name} == "new_engine_ai_nearest_poly") {
        return reinterpret_cast<u64>(&NearestPoly);
    }
    const std::string_view n{name};
    if (n == "new_engine_ai_nav_set_up") {
        return reinterpret_cast<u64>(&NavSetUp);
    }
    if (n == "new_engine_ai_search_object") {
        return reinterpret_cast<u64>(&SearchObject);
    }
    if (n == "new_engine_ai_search_entry") {
        return reinterpret_cast<u64>(&SearchEntrySeen);
    }
    if (n == "new_engine_ai_search_ran") {
        return reinterpret_cast<u64>(&SearchRan);
    }
    if (n == "new_engine_ai_search_name") {
        return reinterpret_cast<u64>(&SearchName);
    }
    return 0;
}
nlohmann::json Report() {
    return {{"on", on.load()}, {"work", work.load()}, {"checking", check.load()}, {"checked", c_checked.load()}, {"different", c_different.load()},
            {"nearest_poly", {{"hit", c_path_hit.load()}, {"miss", c_path_miss.load()}, {"mesh_changed", c_path_changed.load()}, {"checked", c_path_checked.load()},
                              {"different", c_path_different.load()}, {"mesh_setups", nav_setups.load() / 2}}},
            {"nodes", {{"hit", c_node_hit.load()}, {"miss", c_node_miss.load()}, {"checked", c_node_checked.load()}, {"different", c_node_different.load()}}},
            {"strings", {{"quick", c_string_quick.load()}, {"game", c_string_game.load()}, {"checked", c_string_checked.load()},
                         {"different", c_string_different.load()}}},
            {"names", {{"quick", c_name_quick.load()}, {"game", c_name_game.load()}, {"undone", c_name_undone.load()}, {"first_different_ours_game", c_name_first_different.load()}}},
            {"searches", {{"kept", c_search_kept.load()}, {"new", c_search_new.load()}, {"dead", c_search_dead.load()}, {"checked", c_search_checked.load()},
                          {"different", c_search_different.load()}, {"changed_without_query", c_search_moved.load()}}},
            {"camera", {{"fast", c_camera_fast.load()}, {"checked", c_camera_checked.load()}, {"different", c_camera_different.load()}}},
            {"gc", {{"rests", c_gc_rests.load()}, {"rounds", c_gc_rounds.load()}}}};
}

} // namespace Core::NewEngine::AiWork
