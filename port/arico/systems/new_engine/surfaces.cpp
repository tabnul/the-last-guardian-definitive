// SPDX-License-Identifier: GPL-2.0-or-later
// The triangles of the world around a place: Trico's walls (0x02335c20, the errand his animation job waits for), the bird head, foot probes.
//
// The game asks Havok for every solid thing in the box one after another. For each triangle that comes out it goes through five virtual calls to learn its material and whether it counts,
// builds a full collision shape from it (normals too) to read its three corners back, and copies the record three times, each time with the owner's counter up and down.
// Ours reads the same data straight: the tree of a mesh (the same nodes in the same order, so the list has the same order), the triangle's material line, its corners. The things are
// looked through by several threads; then the list's place is made once and filled, again by several, and the owner's counter goes up once by the number of records.
// Whatever is not a mesh in a fixed compound goes the game's way, in its place in the list (the report says why).
//
// A list ("ask"): + 0 which layers, + 4 which things (~0: all), + 8 records (0x60 bytes; + 0x10 count, + 0x14 room, + 0x18 heap), + 0x20 the things in the box (+ 0x28 count),
//   + 0x3c boxes made, + 0x40 middle, + 0x50 half size, + 0x60 the records' boxes (0x20 bytes; + 0x68 count, + 0x6c room, + 0x70 heap)
// A record: + 0, + 0x10, + 0x20 corners (w = 1), + 0x30 a fourth one when + 0x40 is 1 (else the game leaves there what lay on its stack; ours: zeros), + 0x44 the triangle's number,
//   + 0x48 its layers and whom it meets, + 0x50 its flags, + 0x54 its material, + 0x58 its owner (counted)

#include "arico/systems/new_engine/surfaces.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <vector>

#include <nlohmann/json.hpp>

#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"
#include "arico/systems/new_engine/workers.h"

#pragma clang fp contract(off) // (the game multiplies and adds in two steps)

namespace Core::NewEngine::Surfaces {
namespace {
using namespace Core::NativeGuest;

struct alignas(64) Switches {
    std::atomic<bool> on{false}, check{false};
} switches;
struct alignas(64) Counters {
    std::atomic<u64> lists{0}, shared{0}, things{0}, left{0}, seen{0}, records{0}, ns{0}, checked{0}, boxes_checked{0}, different{0};
} counters;
std::array<std::atomic<u64>, 4> first_different{};
/// Why a thing went the game's way
enum Why : u32 { Ours, NoCompound, PartBits, PartNumber, NoMesh, NotComposite, NoGeometry, MeshBits, WideTree, DeepTree, TriangleNumber, Whys };
constexpr std::array<const char*, Whys> WhyNames{"", "no_compound", "part_bits", "part_number", "no_mesh", "not_composite", "no_geometry", "mesh_bits", "wide_tree", "deep_tree", "triangle_number"};
std::array<std::atomic<u64>, Whys> whys{};
std::array<std::atomic<u64>, Whys> why_value{}; ///< the last one's class or number
void Add(std::atomic<u64>& counter, u64 more) {
    counter.fetch_add(more, std::memory_order_relaxed);
}
void Different(u64 what, u64 where, u64 theirs, u64 ours) {
    if (counters.different.fetch_add(1) == 0) {
        first_different[0] = what, first_different[1] = where, first_different[2] = theirs, first_different[3] = ours;
    }
}

constexpr u64 Compound = 0x026bbf50, MeshShape = 0x026cd190, GameMesh = 0x026f3be8, ///< (the game's own mesh class: Havok's with another end, made by 0x01f90440 and 0x01f90e20)
               MeshData = 0x026f3b90, Codec = 0x026f3860, Filter = 0x026f38a8; ///< classes (their tables of functions)
constexpr u64 KeyMasks = 0x024d7720, NodeScale = 0x024bf8f0, NodeMask = 0x067f1340, Half = 0x024bf860;
constexpr u32 RecordSize = 0x60, BoxSize = 0x20, Dead = 0xdeadc0deu;
constexpr u32 Helpers = 4, WorthSharing = 1500, Portion = 384;

__m128 Load(u64 at) {
    return _mm_loadu_ps(reinterpret_cast<const float*>(at));
}
template <int I>
__m128 Splat(__m128 v) {
    return _mm_shuffle_ps(v, v, _MM_SHUFFLE(I, I, I, I));
}
bool Overlap(__m128 lo, __m128 hi, __m128 box_lo, __m128 box_hi) {
    return (_mm_movemask_ps(_mm_and_ps(_mm_cmple_ps(lo, box_hi), _mm_cmple_ps(box_lo, hi))) & 7) == 7;
}
/// vdpps with its result in every lane: (x + y) + (z + 0)
float Dot(__m128 a, __m128 b) {
    alignas(16) float p[4];
    _mm_store_ps(p, _mm_mul_ps(a, b));
    const float low = p[0] + p[1], high = p[2] + 0.f;
    return low + high;
}
struct Box {
    __m128 lo, hi;
};

/// The pieces of the list that a job waits for right now: it takes some of them itself instead of standing (Help). One list at a time, the errand's; the others are only shared with the
/// workers. `word`: which round | next piece | how many
struct Round {
    alignas(64) std::atomic<u64> word{0};
    std::atomic<void (*)(void*, u32)> run{nullptr};
    std::atomic<void*> with{nullptr};
    alignas(64) std::atomic<u32> done{0};

    /// One piece, if there is one left
    bool Take() {
        u64 w = word.load(std::memory_order_acquire);
        for (;;) {
            const u32 next = static_cast<u32>(w >> 16 & 0xffff);
            if (next >= (w & 0xffff)) {
                return false;
            }
            auto* const what = run.load(std::memory_order_relaxed);
            void* const context = with.load(std::memory_order_relaxed);
            if (word.compare_exchange_weak(w, w + 0x10000, std::memory_order_acq_rel, std::memory_order_acquire)) {
                what(context, next); // (still the same round: what we read belongs to it, and it does not end before we are done)
                done.fetch_add(1, std::memory_order_release);
                return true;
            }
        }
    }
} errands_round;
std::atomic<u64> helped{0};
thread_local bool t_errand = false; ///< this thread does the errand now

/// f(0) to f(count - 1) by this thread, up to Helpers workers and, for the errand, the job that waits for it
template <class F>
void Share(u32 count, F&& f, bool shared) {
    if (!shared || count < 2 || count > 0xffff || !t_errand) {
        Workers::Each(count, f, shared ? Helpers : 0);
        return;
    }
    Round& round = errands_round;
    round.done.store(0, std::memory_order_relaxed);
    round.run.store([](void* with, u32 i) { (*static_cast<std::remove_reference_t<F>*>(with))(i); }, std::memory_order_relaxed);
    round.with.store(const_cast<void*>(static_cast<const void*>(&f)), std::memory_order_relaxed);
    const u64 number = (round.word.load(std::memory_order_relaxed) >> 32) + 1;
    round.word.store(number << 32 | count, std::memory_order_release);
    Workers::Each(Helpers + 1, [&round](u32) {
        while (round.Take()) {
        }
    }, Helpers);
    for (u32 tries = 0; round.done.load(std::memory_order_acquire) != count; ++tries) { // (the job may still be in the middle of one)
        if (tries < 4000) {
            _mm_pause();
        } else {
            Workers::Yield();
        }
    }
}

/// The triangles of one mesh that a thing gave
struct Piece {
    u64 mesh, thing_matrix, owner;
    __m128 scale;
    bool mirrored;
    u32 first, count; ///< in Thing::triangles
};
struct Thing {
    std::vector<u32> triangles;
    std::vector<Piece> pieces;
    u64 left_records = 0; ///< the game's way: its own list
    u32 left_count = 0;
    bool left = false;
    u32 seen = 0; ///< triangles asked whether they count
};
struct Ask {
    u64 physics, world, filter;
    Box box;
    u32 layers;
};

/// A box seen from a turned and moved space: `matrix` its three columns and its place. The game has it twice, adding up in a different order (0x01f8b226: `Body`, 0x010d6eb9)
template <bool Body>
Box Into(const Box& box, u64 matrix) {
    const __m128 x = Load(matrix), y = Load(matrix + 0x10), z = Load(matrix + 0x20), half = Load(Global(Half));
    const __m128 size = _mm_mul_ps(half, _mm_sub_ps(box.hi, box.lo)), middle = _mm_sub_ps(_mm_mul_ps(half, _mm_add_ps(box.hi, box.lo)), Load(matrix + 0x30));
    const __m128 no_sign = _mm_castsi128_ps(_mm_set1_epi32(0x7fffffff));
    __m128 row0 = x, row1 = y, row2 = z, row3 = _mm_setzero_ps();
    _MM_TRANSPOSE4_PS(row0, row1, row2, row3);
    row0 = _mm_and_ps(_mm_mul_ps(row0, Splat<0>(size)), no_sign), row1 = _mm_and_ps(_mm_mul_ps(row1, Splat<1>(size)), no_sign), row2 = _mm_and_ps(_mm_mul_ps(row2, Splat<2>(size)), no_sign);
    const __m128 reach = Body ? _mm_add_ps(_mm_add_ps(row2, row0), row1) : _mm_add_ps(row2, _mm_add_ps(row0, row1));
    const __m128 there = _mm_setr_ps(Dot(x, middle), Dot(y, middle), Dot(z, middle), 0.f);
    return {_mm_add_ps(_mm_xor_ps(reach, _mm_set1_ps(-0.f)), there), _mm_add_ps(reach, there)};
}

/// Havok's tree of 6-byte nodes (+ 0x10 nodes, + 0x18 count, + 0x20 and + 0x30 its box): each node's box as two steps of 0 to 15 on each axis inside its parent's. The first child lies
/// behind its parent, the second `data` pairs further. leaf(data) for every leaf whose box meets ours, in the tree's order. False: deeper than we have room for
template <class F>
bool Tree(u64 tree, const Box& box, F&& leaf) {
    if (R<s32>(tree + 0x18) == 0) {
        return true;
    }
    __m128 lo = Load(tree + 0x20), hi = Load(tree + 0x30);
    if (!Overlap(lo, hi, box.lo, box.hi)) {
        return true;
    }
    const u64 nodes = R<u64>(tree + 0x10);
    const __m128 step = Load(Global(NodeScale));
    const __m128i low_half = _mm_loadu_si128(reinterpret_cast<const __m128i*>(Global(NodeMask))), zero = _mm_setzero_si128();
    struct Later {
        __m128 lo, hi;
        s32 node;
    };
    std::array<Later, 128> stack;
    u32 depth = 0;
    s32 node = 0;
    const auto child = [&](s32 at, __m128 size, __m128& child_lo, __m128& child_hi) {
        const __m128i v = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(R<s32>(nodes + 6ll * at)), zero), zero);
        const __m128 above = _mm_cvtepi32_ps(_mm_srli_epi32(v, 4)), below = _mm_cvtepi32_ps(_mm_and_si128(v, low_half));
        child_lo = _mm_add_ps(lo, _mm_mul_ps(size, _mm_mul_ps(above, above)));
        child_hi = _mm_sub_ps(hi, _mm_mul_ps(size, _mm_mul_ps(below, below)));
        return Overlap(child_lo, child_hi, box.lo, box.hi);
    };
    for (;;) {
        const u32 flags = R<u8>(nodes + 6ll * node + 3), data = R<u16>(nodes + 6ll * node + 4);
        if ((flags & 0x80) != 0) {
            const s32 first = node + 1, second = node + static_cast<s32>(((flags & 0x7f) << 16 | data) * 2);
            const __m128 size = _mm_mul_ps(step, _mm_sub_ps(hi, lo));
            __m128 lo1, hi1, lo2, hi2;
            const bool one = child(first, size, lo1, hi1), two = child(second, size, lo2, hi2);
            if (one) {
                if (two) {
                    if (depth == stack.size()) {
                        return false;
                    }
                    stack[depth++] = {lo2, hi2, second};
                }
                lo = lo1, hi = hi1, node = first;
                continue;
            }
            if (two) {
                lo = lo2, hi = hi2, node = second;
                continue;
            }
        } else {
            leaf(flags << 16 | data);
        }
        if (depth == 0) {
            return true;
        }
        const Later& next = stack[--depth];
        lo = next.lo, hi = next.hi, node = next.node;
    }
}

/// A mesh: + 0x12 bits of a triangle's number, + 0x60 its geometry (+ 0x18 corners, 12 bytes each, + 0x20 triangles), + 0x68 trees, + 0x70 the game's data (+ 0x20 the same triangles,
/// + 0x2c count). A triangle: three u16 corners, + 6 material (-1: none), + 8 flags, + 0xc layers, + 0x10 whom it meets
struct Mesh {
    u64 corners, triangles, lines;
    u32 count;
    explicit Mesh(u64 mesh) {
        const u64 geometry = R<u64>(mesh + 0x60), data = R<u64>(mesh + 0x70);
        corners = R<u64>(geometry + 0x18), triangles = R<u64>(geometry + 0x20), lines = R<u64>(data + 0x20), count = R<u32>(data + 0x2c);
    }
};
/// The corners where they are in the world
struct Corners {
    __m128 a, b, c;
};
struct Mover {
    __m128 x, y, z, place, scale;
    Mover(u64 matrix, __m128 s) : x{Load(matrix)}, y{Load(matrix + 0x10)}, z{Load(matrix + 0x20)}, place{Load(matrix + 0x30)}, scale{s} {}
    __m128 operator()(u64 corner) const {
        const __m128 v = _mm_mul_ps(scale, _mm_movelh_ps(_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(corner))), _mm_load_ss(reinterpret_cast<const float*>(corner + 8))));
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(Splat<0>(v), x), place), _mm_add_ps(_mm_mul_ps(Splat<1>(v), y), _mm_mul_ps(Splat<2>(v), z)));
    }
};
/// 0x01f9cbe0 (the corners in reverse), 0x011663e0 (a mirrored mesh: the last two change places), 0x01f87a10 (into the world)
Corners CornersOf(const Mesh& mesh, const Mover& move, bool mirrored, u32 triangle) {
    const u64 t = mesh.triangles + 0x14ull * triangle;
    const __m128 a = move(mesh.corners + 12ull * R<u16>(t + 4)), b = move(mesh.corners + 12ull * R<u16>(t + 2)), c = move(mesh.corners + 12ull * R<u16>(t));
    return mirrored ? Corners{a, c, b} : Corners{a, b, c};
}

/// What the tag of a triangle or of a part makes of the filter word (0x01f96c10)
u32 Decoded(u16 tag, u32 filter) {
    return static_cast<u16>(tag + 1) < 2 ? filter : 0x5c0a0000u | (static_cast<u32>(tag) - 1);
}
/// Does it count (0x01f97050, a question for a box)? By the thing's layers, or by the triangle's own when the filter word says that it has a material
struct Rule {
    u32 asked, is, meets;
    bool operator()(u32 filter, const Mesh& mesh, u32 triangle) const {
        if ((filter & 0xffff0000u) == 0x5c0a0000u && static_cast<s32>(triangle) >= 0 && triangle < mesh.count) {
            const u64 line = mesh.lines + 0x14ull * triangle;
            return (asked & R<u32>(line + 0xc)) != 0 && (8 & R<u32>(line + 0x10)) != 0;
        }
        return (asked & is) != 0 && (8 & meets) != 0;
    }
};

/// 0x01f8a770 up to the list of triangles, for one thing. Not Ours: the game does it
Why Look(const Ask& ask, u64 object, Thing& out) {
    out.triangles.clear(), out.pieces.clear(), out.seen = 0;
    const u64 body = R<u64>(ask.world + 0x20) + static_cast<s64>(R<s32>(R<u64>(object + 0x48) + 0x34)) * 0x90;
    const u64 description = R<u64>(body + 0x88), owner = description != 0 ? R<u64>(description + 0x20) : 0;
    if (owner == 0) {
        return Ours;
    }
    const Rule rule{ask.layers, R<u32>(owner + 0x5c), R<u32>(owner + 0x60)};
    if ((rule.is & ask.layers) == 0) { // (0x01f96fd0)
        return Ours;
    }
    const u64 shape = R<u64>(body + 0x48);
    if (R<u64>(shape) != Global(Compound)) {
        why_value[NoCompound].store(R<u64>(shape) - Global(0x1000000) + 0x1000000, std::memory_order_relaxed);
        return NoCompound;
    }
    const Box in_body = Into<true>(ask.box, body);
    const u32 body_filter = R<u32>(body + 0x44), part_bits = R<u8>(shape + 0x12);
    const u64 parts = R<u64>(shape + 0x60);
    if (part_bits == 0 || part_bits > 15) {
        return PartBits;
    }
    Why why = Ours;
    const auto give_up = [&](Why reason, u64 value) { why = reason, why_value[reason].store(value, std::memory_order_relaxed); };
    const bool all_parts = Tree(R<u64>(shape + 0xb8), in_body, [&](u32 leaf) { // 0x010d3c40
        const s64 number = static_cast<s16>(leaf);
        const u64 part = parts + number * 0x80;
        const u32 flags = R<u32>(part + 0xc);
        if (why != Ours || (flags & 0x40) == 0) {
            return;
        }
        const u64 mesh_shape = R<u64>(part + 0x50), table = R<u64>(mesh_shape);
        if (leaf >> part_bits != 0) {
            return give_up(PartNumber, leaf);
        }
        if (table != Global(GameMesh) && table != Global(MeshShape)) {
            return give_up(NoMesh, table - Global(0x1000000) + 0x1000000);
        }
        if (R<u8>(mesh_shape + 0x13) != 2) {
            return give_up(NotComposite, R<u8>(mesh_shape + 0x13));
        }
        if (const u64 geometry = R<u64>(R<u64>(mesh_shape + 0x60)); geometry != Global(MeshData)) {
            return give_up(NoGeometry, geometry - Global(0x1000000) + 0x1000000);
        }
        const u32 bits = R<u8>(mesh_shape + 0x12);
        const u64 trees = R<u64>(mesh_shape + 0x68), wide = R<u64>(trees + 0x48);
        if (bits == 0 || bits + part_bits > 32) {
            return give_up(MeshBits, bits);
        }
        if (_mm_movemask_ps(_mm_cmple_ps(Load(wide + 0x70), Load(wide + 0x80))) != 0) { // (a mesh may have a second kind of tree, 0x010e16a0)
            return give_up(WideTree, R<u32>(trees + 0x18));
        }
        const Mesh mesh{mesh_shape};
        const u32 part_key = ((leaf + 1) << (32 - part_bits)) - 1, filter = Decoded(R<u16>(part + 0x58), body_filter);
        if (!rule(filter, mesh, (part_key << part_bits) >> (32 - bits))) {
            return;
        }
        // the box in the part's space
        Box in_part;
        if ((flags & 8) != 0) { // (a size too)
            alignas(16) std::array<float, 16> back{};
            alignas(16) std::array<float, 8> from, to;
            alignas(16) std::array<float, 4> margin{};
            _mm_store_ps(from.data(), in_body.lo), _mm_store_ps(from.data() + 4, in_body.hi);
            CallA(0x0103ead0, part, reinterpret_cast<u64>(back.data()));
            CallA(0x01093fa0, reinterpret_cast<u64>(back.data()), reinterpret_cast<u64>(from.data()), reinterpret_cast<u64>(margin.data()), reinterpret_cast<u64>(to.data()));
            in_part = {_mm_load_ps(to.data()), _mm_load_ps(to.data() + 4)};
        } else if ((flags & 4) != 0) {
            in_part = Into<false>(in_body, part);
        } else {
            const __m128 place = Load(part + 0x30);
            in_part = {_mm_sub_ps(in_body.lo, place), _mm_sub_ps(in_body.hi, place)};
        }
        const __m128 ones = _mm_set1_ps(1.f), scale = _mm_mul_ps(ones, Load(part + 0x40));
        Piece piece{.mesh = mesh_shape, .thing_matrix = body, .owner = owner, .scale = scale, .mirrored = false, .first = static_cast<u32>(out.triangles.size()), .count = 0};
        piece.mirrored = (_mm_movemask_ps(_mm_cmpneq_ps(scale, ones)) & 7) != 0 && _mm_movemask_ps(_mm_mul_ps(_mm_mul_ps(Splat<2>(scale), Splat<0>(scale)), Splat<1>(scale))) != 0;
        const Mover move{body, scale}; // (the game leaves the part's own place and turn out here)
        const u32 prefix = R<u32>(Global(KeyMasks) + 4ull * part_bits) & part_key;
        const bool whole = Tree(trees, in_part, [&](u32 triangle) { // 0x010ebf60
            ++out.seen;
            if (triangle >> bits != 0) {
                return give_up(TriangleNumber, triangle);
            }
            if ((((triangle + 1) << (32 - bits - part_bits)) - 1 | prefix) == ~0u || !rule(Decoded(static_cast<u16>(R<u16>(mesh.triangles + 0x14ull * triangle + 6) + 1), filter), mesh, triangle)) {
                return;
            }
            const Corners t = CornersOf(mesh, move, piece.mirrored, triangle);
            if (Overlap(_mm_min_ps(_mm_min_ps(t.a, t.b), t.c), _mm_max_ps(_mm_max_ps(t.a, t.b), t.c), ask.box.lo, ask.box.hi)) {
                out.triangles.push_back(triangle);
            }
        });
        if (!whole) {
            give_up(DeepTree, 1);
        }
        piece.count = static_cast<u32>(out.triangles.size()) - piece.first;
        if (piece.count != 0) {
            out.pieces.push_back(piece);
        }
    });
    if (!all_parts) {
        give_up(DeepTree, 2);
    }
    return why;
}

/// Records first to first + count of a piece (and their boxes, 0x01a1d090)
void Write(const Thing& thing, const Piece& piece, u32 first, u32 count, u64 record, u64 box) {
    const Mesh mesh{piece.mesh};
    const Mover move{piece.thing_matrix, piece.scale};
    const u64 own_layers = R<u64>(piece.owner + 0x5c), kind_at = R<u64>(piece.owner + 0x68);
    u64 own_flags = 0xffffffff00000000ull;
    if (kind_at != 0) {
        switch (R<u32>(kind_at + 0x80)) {
        case 5: own_flags |= 0x40; break;
        case 6: own_flags |= 0x800; break;
        case 7: own_flags |= 0x200; break;
        case 8: own_flags |= 0x1000; break;
        case 500: own_flags |= 0xc0; break;
        default: break;
        }
    }
    const __m128 xyz = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0)), one = _mm_setr_ps(0.f, 0.f, 0.f, 1.f);
    const auto store = [&](u64 at, __m128 v) { _mm_storeu_ps(reinterpret_cast<float*>(at), _mm_or_ps(_mm_and_ps(v, xyz), one)); };
    for (u32 i = 0; i < count; ++i, record += RecordSize) {
        const u32 triangle = thing.triangles[piece.first + first + i];
        const Corners t = CornersOf(mesh, move, piece.mirrored, triangle);
        store(record, t.a), store(record + 0x10, t.b), store(record + 0x20, t.c);
        _mm_storeu_ps(reinterpret_cast<float*>(record + 0x30), _mm_setzero_ps());
        u64 layers = own_layers, flags = own_flags;
        if (triangle < mesh.count) { // 0x01f96350
            const u64 line = mesh.lines + 0x14ull * triangle;
            const s16 material = R<s16>(line + 6);
            if (material >= 0) {
                layers = R<u64>(line + 0xc);
            }
            flags = R<u32>(line + 8) | static_cast<u64>(static_cast<u32>(s32{material})) << 32;
        }
        W<u32>(record + 0x40, 0), W<u32>(record + 0x44, triangle);
        W<u64>(record + 0x48, layers), W<u64>(record + 0x50, flags), W<u64>(record + 0x58, piece.owner);
        if (box != 0) {
            store(box, _mm_min_ps(_mm_min_ps(t.a, t.b), t.c)), store(box + 0x10, _mm_max_ps(_mm_max_ps(t.a, t.b), t.c));
            box += BoxSize;
        }
    }
}

/// An array of the engine (data, , room, heap) with room for exactly `room`: as the game grows it
void Room(u64 data_at, u64 room_at, u64 heap_at, u32 room, u32 size) {
    W<u32>(room_at, room);
    const u64 old = R<u64>(data_at);
    u64 now;
    if (old == 0) {
        const u64 heap = AllocatorAt(R<u32>(heap_at));
        now = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(heap, 0x20))(heap, room * size, 0x10, 1);
    } else {
        const u64 heap = AllocatorAt(R<u16>(old - 0xe));
        now = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(heap, 0x28))(heap, old, room * size, 0x10, 1);
    }
    W<u64>(data_at, now);
}
void Free(u64 data) {
    if (data == 0) {
        return;
    }
    const u32 head = R<u32>(data - 0x10);
    if (const u64 heap = (head & 0xff) == 10 ? AllocatorAt(head >> 16) : 0; heap != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(heap, 0x30))(heap, data, 1);
    } else {
        W<u8>(data - 0x10, static_cast<u8>(head | 0x80));
        CallA(0x024bdc08, data - 0x10);
    }
}
void Hold(u64 owner, u32 times) {
    if (R<u32>(owner + 8) != Dead) {
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(owner + 8)).fetch_add(times);
    }
}
/// The records' owners let go, neighbours of one owner together
void LetGo(u64 records, u32 count) {
    for (u32 i = 0; i < count;) {
        const u64 owner = R<u64>(records + u64{i} * RecordSize + 0x58);
        const u32 from = i;
        do {
            W<u64>(records + u64{i} * RecordSize + 0x58, 0);
        } while (++i < count && R<u64>(records + u64{i} * RecordSize + 0x58) == owner);
        if (owner == 0 || R<u32>(owner + 8) == Dead) {
            continue;
        }
        if (i - from > 1) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(owner + 8)).fetch_sub(i - from - 1); // (the last one is still held)
        }
        Release(owner);
    }
}

/// The box of an ask (the first lines of 0x01a1c9b0): the middle and the half size, held within a thousand million
bool BoxOf(u64 q, Box& box) {
    alignas(16) std::array<float, 4> lo, hi;
    const float most = R<float>(Global(0x024f00bc)), least = R<float>(Global(0x024f00c0));
    const auto min = [](float a, float b) { return a < b ? a : b; };
    const auto max = [](float a, float b) { return a > b ? a : b; };
    bool finite = true;
    for (u32 i = 0; i < 3; ++i) {
        const float middle = R<float>(q + 0x40 + 4ull * i), half = std::bit_cast<float>(R<u32>(q + 0x50 + 4ull * i) & 0x7fffffffu);
        const float top = max(least, middle), low = min(most, middle), far_end = half + top, a = min(low, far_end), b = max(top, far_end), near_end = a - half;
        lo[i] = min(a, near_end), hi[i] = max(b, near_end);
        finite = finite && (std::bit_cast<u32>(lo[i]) & 0x7f800000u) != 0x7f800000u && (std::bit_cast<u32>(hi[i]) & 0x7f800000u) != 0x7f800000u;
    }
    lo[3] = hi[3] = 0.f;
    box = {_mm_load_ps(lo.data()), _mm_load_ps(hi.data())};
    return finite;
}
bool Wanted(u64 q, u64 object) {
    const u32 which = R<u32>(q + 4);
    if (which != ~0u && (R<u32>(object + 0xa8) & which) == 0) {
        return false;
    }
    const u64 shape = R<u64>(object + 0x68);
    return shape != 0 && R<u32>(shape + 0xb0) - 5u < 2;
}
/// The game's own question for one thing (0x01f8a770): + 0 box, + 0x20 layers, + 0x28 the thing, + 0x30 the answer (data, count, room, heap, lock)
struct alignas(16) Question {
    __m128 lo, hi;
    u32 layers = 0, pad = 0;
    u64 object = 0, records = 0;
    u32 count = 0, room = 0, heap = 0, lock = 0;
};
void AskTheGame(const Ask& ask, u64 object, Thing& thing) {
    Question question{.lo = _mm_or_ps(ask.box.lo, _mm_setr_ps(0.f, 0.f, 0.f, 1.f)), .hi = _mm_or_ps(ask.box.hi, _mm_setr_ps(0.f, 0.f, 0.f, 1.f)), .layers = ask.layers, .object = object};
    if (const u64 heap = R<u64>(GuestTcb() - 0x40); heap != 0) {
        question.heap = R<u32>(heap + 0x18);
    }
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(ask.physics, 0x98))(ask.physics, reinterpret_cast<u64>(&question));
    thing.left_records = question.records, thing.left_count = question.count;
}

struct List {
    std::vector<Thing> things; ///< (only the first `count` are this list's; the others keep their memory)
    std::vector<u64> objects;
    u32 count = 0, seen = 0;
    bool shared = false;
};
/// How many triangles a list looked at the last time: the big ones are shared from the start
struct Weights {
    struct One {
        std::atomic<u64> ask{0};
        std::atomic<u32> seen{0};
    };
    std::array<One, 64> all{};
    One& Of(u64 q) {
        return all[(q >> 4 ^ q >> 11) % all.size()];
    }
} weights;

/// Every thing of the ask looked through. False: not possible now, the game does the list
bool LookAll(u64 q, Ask& ask, List& list) {
    ask.physics = R<u64>(R<u64>(Global(Binding::At::App)) + 0xb0);
    if (Vcall(ask.physics, 0x98) != Global(0x01f8a770)) {
        return false;
    }
    list.objects.clear(), list.seen = 0;
    const u64 objects = R<u64>(q + 0x20);
    for (u32 i = 0; i < R<u32>(q + 0x28); ++i) {
        if (const u64 object = R<u64>(objects + 8ull * i); Wanted(q, object)) {
            list.objects.push_back(object);
        }
    }
    list.count = static_cast<u32>(list.objects.size());
    if (list.things.size() < list.count) {
        list.things.resize(list.count);
    }
    ask.layers = R<u32>(q);
    const u64 manager = R<u64>(ask.physics + 0x268);
    ask.world = manager != 0 ? R<u64>(manager + 0x38) : 0;
    if (list.count == 0 || !BoxOf(q, ask.box) || ask.layers == 0 || ask.world == 0) {
        list.count = 0;
        return true;
    }
    ask.filter = R<u64>(R<u64>(ask.world + 0x1b8) + 0x568);
    const u64 codec = R<u64>(ask.world + 0x6b8);
    if (ask.filter == 0 || codec == 0 || R<u64>(ask.filter) != Global(Filter) || R<u64>(codec) != Global(Codec)) {
        return false;
    }
    Weights::One& weight = weights.Of(q);
    list.shared = weight.ask.load(std::memory_order_relaxed) == q && weight.seen.load(std::memory_order_relaxed) >= WorthSharing;
    const auto look = [&](u32 i) {
        Thing& t = list.things[i];
        const Why why = Look(ask, list.objects[i], t);
        t.left = why != Ours;
        if (t.left) {
            Add(whys[why], 1);
            t.triangles.clear(), t.pieces.clear(); // (it may have stopped in the middle)
        }
    };
    Share(list.count, look, list.shared);
    for (u32 i = 0; i < list.count; ++i) {
        list.seen += list.things[i].seen;
    }
    weight.ask.store(q, std::memory_order_relaxed), weight.seen.store(list.seen, std::memory_order_relaxed);
    return true;
}
u32 Total(const List& list) {
    u32 total = 0;
    for (u32 i = 0; i < list.count; ++i) {
        const Thing& t = list.things[i];
        total += t.left ? t.left_count : static_cast<u32>(t.triangles.size());
    }
    return total;
}
/// The list written: records from `record` on, boxes from `box` on (0: none)
void Fill(const List& list, u64 record, u64 box) {
    struct Job {
        const Thing* thing;
        const Piece* piece;
        u32 first, count, at;
    };
    static thread_local std::vector<Job> jobs;
    jobs.clear();
    u32 at = 0;
    for (u32 i = 0; i < list.count; ++i) {
        const Thing& t = list.things[i];
        if (t.left) {
            std::memcpy(reinterpret_cast<void*>(record + u64{at} * RecordSize), reinterpret_cast<const void*>(t.left_records), u64{t.left_count} * RecordSize);
            at += t.left_count;
            continue;
        }
        for (const Piece& p : t.pieces) {
            for (u32 first = 0; first < p.count; first += Portion) {
                const u32 count = std::min(Portion, p.count - first);
                jobs.push_back({&t, &p, first, count, at});
                at += count;
            }
        }
    }
    const Job* const all = jobs.data(); // (not the vector's name: each thread has its own)
    const auto write = [&](u32 i) {
        const Job& j = all[i];
        Write(*j.thing, *j.piece, j.first, j.count, record + u64{j.at} * RecordSize, box != 0 ? box + u64{j.at} * BoxSize : 0);
    };
    Share(static_cast<u32>(jobs.size()), write, list.shared);
}

using CollectFn = void(PS4_SYSV_ABI*)(u64, u64);
using BoxesFn = void(PS4_SYSV_ABI*)(u64);
template <class Fn>
Fn Original(const char* name) {
    return reinterpret_cast<Fn>(GuestHooks::OriginalEntry(name));
}
u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
thread_local List t_list;

/// Ours beside the game's: the game fills the list, ours goes to memory of our own; every record compared (not the fourth corner of a triangle)
void CompareLists(u64 q, u64 no_use) {
    static const CollectFn game = Original<CollectFn>("SurfaceRecords");
    List& list = t_list;
    Ask ask;
    const u32 before = R<u32>(q + 0x10);
    const u64 physics = R<u64>(R<u64>(Global(Binding::At::App)) + 0xb0);
    CallA(0x0120d030, physics + 0x360);
    const bool ours = LookAll(q, ask, list);
    std::vector<u8> records;
    if (ours) {
        records.resize(u64{Total(list)} * RecordSize); // (those left to the game count as nothing here: skipped below)
        for (u32 i = 0; i < list.count; ++i) {
            if (list.things[i].left) {
                list.things[i].left_count = 0;
            }
        }
        Fill(list, reinterpret_cast<u64>(records.data()), 0);
    }
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(physics + 0x360)).fetch_sub(1);
    game(q, no_use);
    if (!ours) {
        return;
    }
    Add(counters.checked, 1);
    const u64 theirs = R<u64>(q + 8) + u64{before} * RecordSize, mine = reinterpret_cast<u64>(records.data());
    const u32 their_count = R<u32>(q + 0x10) - before;
    u32 at = 0, seen = 0;
    for (u32 i = 0; i < list.count; ++i) {
        const Thing& t = list.things[i];
        if (t.left) { // (the game's: all records of this owner)
            const u64 body = R<u64>(ask.world + 0x20) + static_cast<s64>(R<s32>(R<u64>(list.objects[i] + 0x48) + 0x34)) * 0x90, owner = R<u64>(R<u64>(body + 0x88) + 0x20);
            while (at < their_count && R<u64>(theirs + u64{at} * RecordSize + 0x58) == owner) {
                ++at;
            }
            continue;
        }
        for (u32 k = 0; k < t.triangles.size(); ++k, ++at, ++seen) {
            if (at >= their_count) {
                Different(1, at, their_count, seen);
                return;
            }
            const u64 a = theirs + u64{at} * RecordSize, b = mine + u64{seen} * RecordSize;
            for (u32 o = 0; o < RecordSize; o += 4) {
                if (o >= 0x30 && o < 0x40 && R<u32>(a + 0x40) == 0) {
                    continue;
                }
                if (R<u32>(a + o) != R<u32>(b + o)) {
                    Different(2, u64{at} << 32 | o, R<u32>(a + o), R<u32>(b + o));
                    return;
                }
            }
        }
    }
    if (at != their_count) {
        Different(3, at, their_count, seen);
    }
}

/// 0x01a1c9b0, with the boxes of 0x01a1d090 at once when they are wanted
void CollectAll(u64 q, u64 no_use, bool boxes) {
    static const CollectFn game = Original<CollectFn>("SurfaceRecords");
    const u64 from = NowNs(), physics = R<u64>(R<u64>(Global(Binding::At::App)) + 0xb0);
    List& list = t_list;
    Ask ask;
    CallA(0x0120d030, physics + 0x360); // (once for the whole list; the game: once for each thing)
    const bool ours = LookAll(q, ask, list);
    u64 left = 0;
    if (ours) {
        for (u32 i = 0; i < list.count; ++i) {
            if (list.things[i].left) {
                AskTheGame(ask, list.objects[i], list.things[i]), ++left;
            }
        }
        const u32 before = R<u32>(q + 0x10), total = Total(list), now = before + total;
        if (R<u32>(q + 0x14) < now) {
            Room(q + 8, q + 0x14, q + 0x18, now, RecordSize);
        }
        boxes = boxes && before == 0 && total != 0;
        if (boxes && R<u32>(q + 0x6c) != total) {
            Room(q + 0x60, q + 0x6c, q + 0x70, total, BoxSize);
        }
        Fill(list, R<u64>(q + 8) + u64{before} * RecordSize, boxes && left == 0 ? R<u64>(q + 0x60) : 0);
        for (u32 i = 0; i < list.count; ++i) {
            Thing& t = list.things[i];
            for (const Piece& p : t.pieces) {
                Hold(p.owner, p.count);
            }
            if (t.left) { // (their counted owners moved into the list)
                Free(t.left_records), t.left_records = 0, t.left_count = 0;
            }
        }
        W<u32>(q + 0x10, now);
        W<u32>(q + 0x3c, 0), W<u32>(q + 0x68, 0);
        if (boxes && left == 0) {
            W<u32>(q + 0x68, total), W<u32>(q + 0x3c, 1);
        }
        Add(counters.lists, 1), Add(counters.shared, list.shared), Add(counters.things, list.count), Add(counters.left, left), Add(counters.seen, list.seen), Add(counters.records, total);
    }
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(physics + 0x360)).fetch_sub(1);
    if (!ours) {
        game(q, no_use);
        return;
    }
    Add(counters.ns, NowNs() - from);
}
void PS4_SYSV_ABI Records(u64 q, u64 no_use) {
    static const CollectFn game = Original<CollectFn>("SurfaceRecords");
    if (!switches.on.load(std::memory_order_acquire)) {
        return game(q, no_use);
    }
    if (switches.check.load(std::memory_order_relaxed)) {
        return CompareLists(q, no_use);
    }
    CollectAll(q, no_use, false);
}

/// 0x01a1d090: the box of every record, once
void WriteBoxes(u64 records, u32 count, u64 to) {
    for (u32 i = 0; i < count; ++i, records += RecordSize, to += BoxSize) {
        const __m128 a = Load(records), b = Load(records + 0x10), c = Load(records + 0x20);
        __m128 lo = _mm_min_ps(_mm_min_ps(a, b), c), hi = _mm_max_ps(_mm_max_ps(a, b), c);
        if (R<u32>(records + 0x40) != 0) {
            const __m128 d = Load(records + 0x30);
            lo = _mm_min_ps(lo, d), hi = _mm_max_ps(hi, d);
        }
        const float w = R<float>(records + 0x2c);
        _mm_storeu_ps(reinterpret_cast<float*>(to), lo), _mm_storeu_ps(reinterpret_cast<float*>(to + 0x10), hi);
        W<float>(to + 0xc, w), W<float>(to + 0x1c, w);
    }
}
void PS4_SYSV_ABI Boxes(u64 q) {
    static const BoxesFn game = Original<BoxesFn>("SurfaceBoxes");
    const bool check = switches.check.load(std::memory_order_relaxed);
    if (!switches.on.load(std::memory_order_acquire) || R<u32>(q + 0x3c) != 0) {
        return game(q); // (made already: it returns at once)
    }
    const u32 count = R<u32>(q + 0x10);
    if (check) {
        std::vector<u8> ours(u64{count} * BoxSize);
        WriteBoxes(R<u64>(q + 8), count, reinterpret_cast<u64>(ours.data()));
        game(q);
        Add(counters.boxes_checked, 1);
        for (u32 i = 0; i < count * BoxSize; i += 4) {
            if (const u32 theirs = R<u32>(R<u64>(q + 0x60) + i), mine = R<u32>(reinterpret_cast<u64>(ours.data()) + i); theirs != mine) {
                Different(4, i, theirs, mine);
                return;
            }
        }
        return;
    }
    if (count != 0) {
        W<u32>(q + 0x68, 0);
        if (R<u32>(q + 0x6c) != count) {
            Room(q + 0x60, q + 0x6c, q + 0x70, count, BoxSize);
        }
        W<u32>(q + 0x68, count);
        WriteBoxes(R<u64>(q + 8), count, R<u64>(q + 0x60));
    }
    W<u32>(q + 0x3c, 1);
}

/// 0x02335c20, the errand: {+ 0x10 middle, + 0x20 half size, + 0x28 the ask}: emptied, asked anew, boxes too
void PS4_SYSV_ABI Around(u64 errand) {
    static const BoxesFn game = Original<BoxesFn>("SurfacesAround");
    if (!switches.on.load(std::memory_order_acquire) || switches.check.load(std::memory_order_relaxed)) {
        return game(errand); // (with the check on: its two steps are compared, each by itself)
    }
    const u64 q = R<u64>(errand + 0x28);
    LetGo(R<u64>(q + 8), R<u32>(q + 0x10));
    W<u32>(q + 0x10, 0);
    std::memcpy(reinterpret_cast<void*>(q + 0x40), reinterpret_cast<const void*>(errand + 0x10), 16);
    _mm_storeu_ps(reinterpret_cast<float*>(q + 0x50), _mm_set1_ps(R<float>(errand + 0x20)));
    W<u32>(q + 0x38, 1);
    ArrayReleaseAll(q + 0x20);
    CallA(0x01a1c340, q, u64{0}); // the things in the box
    static std::atomic<bool> one{false}; // (there is only one errand at a time; if that ever changes, the second one goes without the job's help)
    t_errand = !one.exchange(true, std::memory_order_acquire);
    const bool mine = t_errand;
    CollectAll(q, 0, true);
    t_errand = false;
    if (mine) {
        one.store(false, std::memory_order_release);
    }
    CallA(0x01a1d090, q); // (nothing left to do, but for what went the game's way)
}
} // namespace

bool Help() {
    if (!errands_round.Take()) {
        return false;
    }
    helped.fetch_add(1, std::memory_order_relaxed);
    return true;
}
void Switch(bool on, bool check) {
    if (switches.on.load(std::memory_order_relaxed) != on) { // (no write when nothing changes)
        switches.on.store(on, std::memory_order_release);
    }
    if (switches.check.load(std::memory_order_relaxed) != check) {
        switches.check.store(check, std::memory_order_release);
    }
}
u64 FindHandler(const char* name) {
    const std::string_view n{name};
    return n == "new_engine_surfaces_records"  ? reinterpret_cast<u64>(&Records)
           : n == "new_engine_surfaces_boxes"  ? reinterpret_cast<u64>(&Boxes)
           : n == "new_engine_surfaces_around" ? reinterpret_cast<u64>(&Around)
                                               : 0;
}
nlohmann::json Report() {
    nlohmann::json why = nlohmann::json::object();
    for (u32 i = 1; i < Whys; ++i) {
        if (const u64 n = whys[i].load(); n != 0) {
            char last[24];
            std::snprintf(last, sizeof(last), "%llx", static_cast<unsigned long long>(why_value[i].load()));
            why[WhyNames[i]] = {{"things", n}, {"last", last}};
        }
    }
    const double lists = static_cast<double>(std::max<u64>(1, counters.lists.load()));
    return {{"on", switches.on.load()}, {"lists", counters.lists.load()}, {"shared", counters.shared.load()}, {"pieces_done_by_the_waiting_job", helped.load()}, {"things_each", static_cast<double>(counters.things.load()) / lists},
            {"triangles_asked_each", static_cast<double>(counters.seen.load()) / lists}, {"records_each", static_cast<double>(counters.records.load()) / lists}, {"us_each", static_cast<double>(counters.ns.load()) / 1000. / lists},
            {"left_to_the_game", counters.left.load()}, {"left_why", why}, {"checked", counters.checked.load()}, {"boxes_checked", counters.boxes_checked.load()}, {"different", counters.different.load()},
            {"first_different", {first_different[0].load(), first_different[1].load(), first_different[2].load(), first_different[3].load()}}};
}

} // namespace Core::NewEngine::Surfaces
