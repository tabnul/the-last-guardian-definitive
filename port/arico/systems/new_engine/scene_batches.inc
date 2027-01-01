// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine, part "scene" (128): the draw batches of SceneDraw, made by all free threads. Included by native_scene_draw.cpp, behind BuildBatches (0x01e05330), whose helpers it uses.
//
// In the game SceneDraw goes through the objects of all views one after another, thousands of them. Here the
// calls are only collected (Collect) and made together (Flush), in three rounds:
//   look    all threads: which parts of the object count, of which kind, and everything the second round has to know
//   places  one thread, in the game's order: room in the frame data, the slots for the constants, the entries in the views' lists. Short, and the only round where order matters
//   do      all threads: fills the instance records, the batch heads and the constants, and copies the slots into the ring
// The result is the same as BuildBatches one call after another, byte for byte, in the same places (checked by Check, /new_engine?scene_check=1). A call that needs more (a mesh without a
// render object, a constant block only the game's function makes) goes through BuildBatches itself in the second round, at its place in the row.

namespace SceneBatches {
constexpr u32 Portion = 48;
constexpr u32 Kinds = 6;

struct PartOf { ///< one part (instance) of an object that counts
    u64 entry, sub, mesh;
    u32 kind, key;
};
enum class State : u8 { Nothing, Ready, Alone };
struct Call {
    u64 obj, v;
    u32 list, mask;
    float dist;
    // from the first round
    State state;
    bool skinned;
    u16 counts[Kinds];
    u32 parts_all;      ///< the parts of the object, also those that do not count (the game takes room for all of them)
    u32 first_part, parts; ///< in the portion's list
    u32 flags, model_kind;
    u64 model, mat, src, shared;
    // from the second round
    u64 sort; ///< the room where the game sorts the parts
    u64 groups[Kinds];
    u32 first_head, heads;
};
struct Head {
    u64 at, slot, records, node;
    u16 count;
};
struct Places {
    std::vector<Call> calls;
    std::vector<std::vector<PartOf>> parts; ///< by portion
    std::vector<Head> heads;
    bool collecting = false;
} now; // (SceneDraw's thread; during the rounds only its own entries belong to a helper)

std::atomic<u64> c_flushes{0}, c_calls{0}, c_heads{0}, c_alone{0}, c_checks{0}, c_check_wrong{0}, c_check_bytes{0};
std::atomic<bool> check{false};

/// First round: reads only
void Look(Call& c, std::vector<PartOf>& out) {
    c.state = State::Nothing, c.heads = 0;
    const u64 obj = c.obj;
    if (R<u64>(obj + offsetof(DrawItem, node)) == 0) {
        return;
    }
    c.src = R<u64>(obj + offsetof(DrawItem, instance_source)), c.flags = R<u32>(obj + offsetof(DrawItem, draw_flags)), c.shared = R<u64>(obj + offsetof(DrawItem, shared_object)), c.skinned = R<u32>(obj + offsetof(DrawItem, draw_kind)) == 1;
    if (c.src != 0 && R<u64>(c.src + offsetof(InstanceSource, first_object)) == obj) {
        c.state = State::Alone; // (three virtual calls of the game: on its own thread)
        return;
    }
    if (const u32 odd = c.flags & 0x10109e; odd != 0 && (odd & 0x101010) == 0) {
        c.state = State::Alone; // (constants only the game's function makes)
        return;
    }
    u64 entries = R<u64>(obj + offsetof(DrawItem, parts.data));
    u32 n = R<u32>(obj + offsetof(DrawItem, parts.count));
    if (const u32 objmask = R<u32>(obj + offsetof(DrawItem, lod_mask)); (objmask & c.mask) >= 2 && R<u32>(obj + offsetof(DrawItem, lod_lists.count)) != 0) {
        const u32 pick = static_cast<u32>(std::popcount(objmask & (c.mask - 1)));
        if (R<u32>(obj + offsetof(DrawItem, lod_lists.count)) > pick) {
            const u64 list = R<u64>(R<u64>(obj + offsetof(DrawItem, lod_lists.data)) + 8ull * pick);
            entries = R<u64>(list + offsetof(LodPartList, parts.data)), n = R<u32>(list + offsetof(LodPartList, parts.count));
        }
    }
    if (n == 0) {
        return;
    }
    c.model = R<u64>(R<u64>(obj + offsetof(DrawItem, preferred_model)) != 0 ? obj + offsetof(DrawItem, preferred_model) : obj + offsetof(DrawItem, model)), c.model_kind = R<u32>(obj + offsetof(DrawItem, first_vertex)), c.mat = 0;
    if ((c.flags & 0x40) == 0) {
        if (const u64 p = R<u64>(obj + offsetof(DrawItem, extra_vertex_buffer)); p != 0 && R<u32>(p + offsetof(VertexBuffer, vertex_count)) == R<u32>(R<u64>(c.model + offsetof(MeshBuffer, vertex_buffer)) + offsetof(VertexBuffer, vertex_count))) {
            c.mat = p;
        }
    }
    std::memset(c.counts, 0, sizeof(c.counts));
    c.parts_all = n, c.first_part = static_cast<u32>(out.size());
    const bool drops = (R<u8>(c.v + offsetof(RenderView, view_flags)) & 0xc) != 0;
    for (u32 i = 0; i < n; ++i) {
        PartOf p;
        p.entry = R<u64>(entries + 8ull * i), p.sub = R<u64>(p.entry + offsetof(MeshPart, material_source));
        p.mesh = R<u64>(R<u64>(p.entry + offsetof(MeshPart, override_material)) != 0 ? p.entry + offsetof(MeshPart, override_material) : p.entry + offsetof(MeshPart, material));
        if (p.mesh == 0 && p.sub != 0) {
            p.mesh = R<u64>(p.sub + offsetof(PartGeometry, fallback_material));
        }
        if (p.mesh == 0 || R<u64>(p.mesh + offsetof(Material, render_object)) == 0 || n > 0xffff) { // (the game's stand-in mesh; a render object still to be made)
            out.resize(c.first_part);
            c.state = State::Alone;
            return;
        }
        switch (R<u32>(p.mesh + offsetof(Material, material_kind))) {
        case 1: p.kind = 3; break;
        case 2: p.kind = R<u32>(p.mesh + offsetof(Material, blend_kind)) != 0 ? 2 : 1; break;
        case 3: p.kind = 4; break;
        case 4: p.kind = 5; break;
        default: p.kind = 0; break;
        }
        const u32 mf = R<u32>(p.mesh + offsetof(Material, material_flags));
        if ((mf & 0x200) != 0 || ((mf & 0x800) != 0 && drops)) {
            continue;
        }
        p.key = p.kind == 2 || p.kind == 4 ? R<u32>(p.mesh + offsetof(Material, sort_key)) : 0;
        ++c.counts[p.kind];
        out.push_back(p);
    }
    c.parts = static_cast<u32>(out.size()) - c.first_part;
    c.state = State::Ready;
}
u64 Room(u64 fd, u64 bytes) {
    const u64 at = AlignUp16(R<u64>(fd + offsetof(FrameData, next_free)));
    W<u64>(fd + offsetof(FrameData, next_free), at + static_cast<u32>(bytes));
    return at;
}
/// The node of a shared block in the frame's chain (one for all batches of the frame that use it), its last batch written into it
u64 NodeOf(u64 fd, u64 shared, u64 head) {
    u64 node = R<u64>(fd + offsetof(FrameData, first_shared_node));
    while (node != 0 && R<u64>(node + offsetof(SharedObjectNode, shared_object)) != shared) {
        node = R<u64>(node);
    }
    if (node == 0) {
        node = Room(fd, sizeof(SharedObjectNode));
        if (R<u64>(fd + offsetof(FrameData, first_shared_node)) == 0) {
            W<u64>(fd + offsetof(FrameData, first_shared_node), node);
        }
        if (const u64 tail = R<u64>(fd + offsetof(FrameData, last_shared_node)); tail != 0) {
            W<u64>(tail, node);
        }
        W<u64>(node, 0);
        W<u64>(node + offsetof(SharedObjectNode, shared_object), shared);
        W<u64>(fd + offsetof(FrameData, last_shared_node), node);
    }
    W<u64>(node + offsetof(SharedObjectNode, last_batch), head);
    return node;
}
/// Second round, one call after another: everything where the order counts
void Place(u64 fd, Call& c, const std::vector<PartOf>& parts) {
    if (c.state == State::Alone) {
        c_alone.fetch_add(1, std::memory_order_relaxed);
        const u64 view = R<u64>(fd + offsetof(FrameData, current_view));
        W<u64>(fd + offsetof(FrameData, current_view), c.v);
        BatchArgs a{fd, c.obj, c.list, c.mask, c.dist};
        Core::NativeDraw::SlotRingAround(fd, &BatchBody, &a);
        W<u64>(fd + offsetof(FrameData, current_view), view);
        return;
    }
    c.sort = Room(fd, u64{c.parts_all} * sizeof(PartSortKey)); // (ours are sorted already; the room stays so that everything lies where the game puts it)
    u32 records = 0;
    for (u32 k = 0; k < Kinds; ++k) {
        c.groups[k] = c.counts[k] != 0 ? Room(fd, u64{c.counts[k]} * sizeof(InstanceRecord)) : 0;
        records += c.counts[k];
    }
    W<u32>(fd + offsetof(FrameData, instance_count), R<u32>(fd + offsetof(FrameData, instance_count)) + records);
    c.first_head = static_cast<u32>(now.heads.size());
    const bool special = c.mat != 0 && c.list == 0, listed = (c.flags & 0x101020) == 0;
    const u64 v = c.v, vo = listed ? R<u64>(v + offsetof(RenderView, output)) : 0;
    const bool one_list = listed && (vo == 0 || R<s32>(vo + offsetof(ViewOutput, view_kind)) > 1);
    for (u32 k = 0; k < Kinds; ++k) {
        if (c.counts[k] == 0) {
            continue;
        }
        const bool each = listed && !one_list && (k == 2 || k == 4); // a batch for every part, sorted by the mesh's key
        const u32 keys_first = c.first_part;
        u32 nth = 0;
        do {
            Head h{Room(fd, sizeof(BatchHead)), 0, c.groups[k] + (each ? sizeof(InstanceRecord) * nth : 0), 0, static_cast<u16>(each ? 1 : c.counts[k])};
            W<u32>(fd + offsetof(FrameData, batch_count), R<u32>(fd + offsetof(FrameData, batch_count)) + 1);
            h.slot = NextSlot(fd);
            if (one_list) {
                PushPtr(v + offsetof(RenderView, draw_lists) + sizeof(GameArray) * c.list, h.at);
            } else if (each) {
                const u32 sorted = k == 4 ? 1 : 0, want = 0; // (the first part's key for every part, as the game)
                u32 key = 0;
                for (u32 i = 0, seen = 0; i < c.parts; ++i) {
                    if (const PartOf& p = parts[keys_first + i]; p.kind == k && seen++ == want) {
                        key = p.key;
                        break;
                    }
                }
                const u64 keys = v + offsetof(RenderView, sort_keys) + sizeof(GameArray) * sorted;
                const u32 kn = R<u32>(keys + offsetof(GameArray, count));
                u32 pos = 0;
                while (pos < kn && key > R<u32>(R<u64>(keys) + 4ull * pos)) {
                    ++pos;
                }
                InsertAt(v + offsetof(RenderView, sorted_batches) + sizeof(GameArray) * sorted, 8, 0x80000, pos, h.at);
                InsertAt(keys, 4, 0x100000, pos, key);
            } else if (listed) {
                PushPtr(k == 0   ? (special ? v + offsetof(RenderView, extra_vertex_batches) : v + offsetof(RenderView, draw_lists) + sizeof(GameArray) * c.list)
                        : k == 1 ? v + offsetof(RenderView, prepass_draws)
                        : k == 3 ? v + offsetof(RenderView, late_draws)
                                 : (special ? v + offsetof(RenderView, extra_vertex_batches) : (c.dist >= 200.0f ? v + offsetof(RenderView, far_batches) : v + offsetof(RenderView, near_batches))),
                        h.at);
            }
            for (const auto [flag, at] : {std::pair<u32, u32>{0x20, u32{offsetof(RenderView, flagged_batches[2])}}, {0x1000, u32{offsetof(RenderView, flagged_batches[0])}}, {0x100000, u32{offsetof(RenderView, flagged_batches[1])}}}) {
                if ((c.flags & flag) != 0) {
                    PushPtr(v + at, h.at);
                }
            }
            h.node = c.shared != 0 ? NodeOf(fd, c.shared, h.at) : 0;
            now.heads.push_back(h);
        } while (each && ++nth < c.counts[k]);
    }
    c.heads = static_cast<u32>(now.heads.size()) - c.first_head;
}
/// Third round: writes only what the second one gave to this call
void Fill(u64 fd, const Call& c, const std::vector<PartOf>& parts) {
    if (c.state != State::Ready) {
        return;
    }
    u32 fill[Kinds] = {};
    for (u32 i = 0; i < c.parts; ++i) {
        const PartOf& p = parts[c.first_part + i];
        const u64 g = c.groups[p.kind] + sizeof(InstanceRecord) * fill[p.kind]++;
        W<u64>(g, 0x3f800000ffffffffull);
        W<u8>(g + offsetof(InstanceRecord, primitive_kind), R<u8>(p.entry + offsetof(MeshPart, primitive_kind)));
        W<u32>(g + offsetof(InstanceRecord, first_index), R<u32>(p.entry + offsetof(MeshPart, first_index)));
        W<u32>(g + offsetof(InstanceRecord, primitive_count), R<u32>(p.entry + offsetof(MeshPart, triangle_count)));
        W<u64>(g + offsetof(InstanceRecord, material), p.mesh);
        if (p.sub != 0) {
            W<u8>(g + offsetof(InstanceRecord, blend_bits), R<u8>(p.sub + offsetof(PartGeometry, blend_bits)));
            W<u64>(g, R<u64>(p.sub + offsetof(PartGeometry, blend_values)));
            W<u64>(g + offsetof(InstanceRecord, texture), R<u64>(p.sub + offsetof(PartGeometry, texture)));
        }
        W<u32>(g + offsetof(InstanceRecord, stored_variant), 0xffffffffu);
        W<u64>(g + offsetof(InstanceRecord, part_data), p.entry);
        W<u32>(g + offsetof(InstanceRecord, not_ready), R<u32>(R<u64>(p.mesh + offsetof(Material, render_object)) + offsetof(RenderObject, not_ready)) == 0 ? 0u : 1u);
    }
    const u64 obj = c.obj;
    u32 shade = 0;
    u64 skin = 0;
    if (c.skinned) {
        skin = R<u64>(obj + offsetof(DrawItem, skinned_buffers) + 8ull * (R<u32>(obj + offsetof(DrawItem, skinned_buffer_index)) ^ 1)), shade = R<u32>(obj + offsetof(DrawItem, shade_word));
    }
    u16 bits = !(0.f >= R<float>(obj + offsetof(DrawItem, constant_word))) ? 0x10 : 0;
    bits |= (c.flags & 0x101020) != 0 ? 1 : 0;
    bits |= ((0xcull >> (R<u8>(obj + offsetof(DrawItem, pass_kind)) & 63)) & 1) != 0 ? 4 : 0;
    bits |= (R<u8>(obj + offsetof(DrawItem, draw_flags) + sizeof(u16)) & 1) != 0 ? 8 : 0; // (draw_flags 0x10000, read as a byte)
    bits |= c.skinned || c.shared != 0 ? 2 : 0;
    for (u32 i = 0; i < c.heads; ++i) {
        const Head& h = now.heads[c.first_head + i];
        std::memcpy(reinterpret_cast<void*>(h.at), reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN_3)), sizeof(BatchHead::bounds));
        W<u64>(h.at + offsetof(BatchHead, scene_slot), h.slot);
        const u64 cb = R<u64>(R<u64>(h.slot + offsetof(SceneSlot, buffer)) + offsetof(MappedBuffer, data));
        W<u32>(cb + offsetof(ObjectValues, first_vertex), c.model_kind);
        BatchConstants(fd, obj, c.v, h.at, static_cast<s32>(c.list) < 0xd);
        W<u64>(h.at + offsetof(BatchHead, mesh_buffer), c.model);
        W<u64>(h.at + offsetof(BatchHead, skinned_source), skin);
        W<u32>(cb + offsetof(ObjectValues, shade_word), shade);
        W<u32>(cb + offsetof(ObjectValues, item_word), R<u32>(obj + offsetof(DrawItem, constant_word)));
        W<u64>(h.at + offsetof(BatchHead, carried_from_item), R<u64>(obj + offsetof(DrawItem, carried_to_batch)));
        W<u64>(h.at + offsetof(BatchHead, shared_node), h.node);
        W<u64>(h.at + offsetof(BatchHead, extra_vertex_buffer), c.mat);
        W<u64>(h.at + offsetof(BatchHead, instance_source), c.src);
        W<u64>(h.at + offsetof(BatchHead, decal_source), 0);
        W<u64>(h.at + offsetof(BatchHead, parts), h.records);
        W<u32>(h.at + offsetof(BatchHead, base_vertex), c.model_kind);
        W<u16>(h.at + offsetof(BatchHead, part_count), h.count);
        W<u16>(h.at + offsetof(BatchHead, batch_flags), bits);
        W<u64>(h.at + offsetof(BatchHead, object), obj);
    }
}
/// The slots a call took, for the ring copy: the second round gives them out one after another, so a portion's are one range but for the calls in it that went alone
struct SlotRange {
    u32 first, upto;
};
std::vector<SlotRange> slots_of; ///< by call

void Rounds(u64 fd) {
    const u32 n = static_cast<u32>(now.calls.size()), portions = (n + Portion - 1) / Portion;
    if (now.parts.size() < portions) {
        now.parts.resize(portions);
    }
    now.heads.clear();
    slots_of.resize(n);
    const auto each = [&](auto&& f) {
        Core::NewEngine::Workers::Each(portions, [&](u32 p) {
            for (u32 i = p * Portion, end = std::min(n, i + Portion); i < end; ++i) {
                f(p, i);
            }
        });
    };
    Core::NewEngine::Workers::Each(portions, [&](u32 p) {
        now.parts[p].clear();
        for (u32 i = p * Portion, end = std::min(n, i + Portion); i < end; ++i) {
            Look(now.calls[i], now.parts[p]);
        }
    });
    for (u32 i = 0; i < n; ++i) {
        Call& c = now.calls[i];
        slots_of[i] = {0, 0};
        if (c.state == State::Nothing) {
            continue;
        }
        const u32 before = R<u32>(fd + offsetof(FrameData, used_slot_count));
        Place(fd, c, now.parts[i / Portion]);
        if (c.state == State::Ready) {
            slots_of[i] = {before, R<u32>(fd + offsetof(FrameData, used_slot_count))};
        }
    }
    batch_heads.fetch_add(now.heads.size(), std::memory_order_relaxed);
    each([&](u32 p, u32 i) {
        Fill(fd, now.calls[i], now.parts[p]);
        // the copies at the end of the portion, as few ranges as there are
        if (i + 1 == n || (i + 1) % Portion == 0) {
            SlotRange r{0, 0};
            for (u32 k = p * Portion; k <= i; ++k) {
                if (const SlotRange s = slots_of[k]; s.upto > s.first) {
                    if (s.first != r.upto) {
                        Core::NativeDraw::SlotRingRange(fd, r.first, r.upto);
                        r.first = s.first;
                    }
                    r.upto = s.upto;
                }
            }
            Core::NativeDraw::SlotRingRange(fd, r.first, r.upto);
        }
    });
}
/// The game's way for the same calls, one after another
void OneByOne(u64 fd) {
    const u64 view = R<u64>(fd + offsetof(FrameData, current_view));
    for (const Call& c : now.calls) {
        W<u64>(fd + offsetof(FrameData, current_view), c.v);
        BatchArgs a{fd, c.obj, c.list, c.mask, c.dist};
        Core::NativeDraw::SlotRingAround(fd, &BatchBody, &a);
    }
    W<u64>(fd + offsetof(FrameData, current_view), view);
}
/// Ours, everything put back, the game's way, compared: the room taken, the constants, the views' lists, the counters. The game's result stays
void Check(u64 fd) {
    struct List {
        u64 at;
        u32 elem, count;
        std::vector<u8> bytes;
    };
    std::vector<u64> seen;
    std::vector<List> lists;
    for (const Call& c : now.calls) {
        if (std::find(seen.begin(), seen.end(), c.v) != seen.end()) {
            continue;
        }
        seen.push_back(c.v);
        std::vector<u32> offs{u32{offsetof(RenderView, flagged_batches[0])}, u32{offsetof(RenderView, flagged_batches[1])}, u32{offsetof(RenderView, flagged_batches[2])}, u32{offsetof(RenderView, extra_vertex_batches)}, u32{offsetof(RenderView, near_batches)}, u32{offsetof(RenderView, far_batches)}, u32{offsetof(RenderView, prepass_draws)}, u32{offsetof(RenderView, late_draws)}, u32{offsetof(RenderView, sort_keys[0])}, u32{offsetof(RenderView, sort_keys[1])}, u32{offsetof(RenderView, sorted_batches[0])}, u32{offsetof(RenderView, sorted_batches[1])}};
        for (u32 l = 0; l < 13; ++l) {
            offs.push_back(u32{offsetof(RenderView, draw_lists)} + u32{sizeof(GameArray)} * l);
        }
        for (const u32 off : offs) {
            List a{c.v + off, off == offsetof(RenderView, sort_keys[0]) || off == offsetof(RenderView, sort_keys[1]) ? 4u : 8u, R<u32>(c.v + off + offsetof(GameArray, count)), {}};
            a.bytes.resize(u64{a.count} * a.elem);
            if (!a.bytes.empty()) {
                std::memcpy(a.bytes.data(), reinterpret_cast<const void*>(R<u64>(a.at)), a.bytes.size());
            }
            lists.push_back(std::move(a));
        }
    }
    const u64 from = R<u64>(fd + offsetof(FrameData, next_free)), chain = R<u64>(fd + offsetof(FrameData, first_shared_node)), tail = R<u64>(fd + offsetof(FrameData, last_shared_node)), tail_next = tail != 0 ? R<u64>(tail) : 0;
    const u32 records = R<u32>(fd + offsetof(FrameData, instance_count)), heads = R<u32>(fd + offsetof(FrameData, batch_count)), slot = R<u32>(fd + offsetof(FrameData, used_slot_count));
    std::unordered_map<u64, u64> last_of; // (the chain's nodes from before: their last batch)
    for (u64 node = chain; node != 0; node = R<u64>(node)) {
        last_of[node] = R<u64>(node + offsetof(SharedObjectNode, last_batch));
    }
    struct Result {
        u64 upto, chain, tail;
        u32 records, heads, slot;
        std::vector<u8> room, constants, entries;
    };
    const auto result = [&] {
        Result r{R<u64>(fd + offsetof(FrameData, next_free)), R<u64>(fd + offsetof(FrameData, first_shared_node)), R<u64>(fd + offsetof(FrameData, last_shared_node)), R<u32>(fd + offsetof(FrameData, instance_count)), R<u32>(fd + offsetof(FrameData, batch_count)), R<u32>(fd + offsetof(FrameData, used_slot_count)), {}, {}, {}};
        // the room where the game sorts the parts holds nothing anybody reads later
        for (const Call& c : now.calls) {
            if (c.state == State::Ready) {
                std::memset(reinterpret_cast<void*>(c.sort), 0xcd, u64{c.parts_all} * sizeof(PartSortKey));
            }
        }
        r.room.assign(reinterpret_cast<const u8*>(from), reinterpret_cast<const u8*>(r.upto));
        const u32 group = R<u32>(Global(At::SceneSlotGroup));
        for (u32 i = slot; i < r.slot; ++i) {
            const u64 cb = R<u64>(R<u64>(R<u64>(R<u64>(Global(At::SceneSlotRing) + sizeof(GameArray) * group) + 8ull * i) + offsetof(SceneSlot, buffer)) + offsetof(MappedBuffer, data));
            r.constants.insert(r.constants.end(), reinterpret_cast<const u8*>(cb), reinterpret_cast<const u8*>(cb) + sizeof(ObjectValues));
        }
        for (const List& a : lists) {
            const u32 n = R<u32>(a.at + offsetof(GameArray, count));
            const u8* d = reinterpret_cast<const u8*>(R<u64>(a.at));
            r.entries.insert(r.entries.end(), reinterpret_cast<const u8*>(&n), reinterpret_cast<const u8*>(&n) + 4);
            r.entries.insert(r.entries.end(), d, d + u64{n} * a.elem);
        }
        return r;
    };
    const auto clear = [&](u64 upto, u32 slot_upto) {
        std::memset(reinterpret_cast<void*>(from), 0xcd, upto - from);
        const u32 group = R<u32>(Global(At::SceneSlotGroup));
        for (u32 i = slot; i < slot_upto; ++i) {
            std::memset(reinterpret_cast<void*>(R<u64>(R<u64>(R<u64>(R<u64>(Global(At::SceneSlotRing) + sizeof(GameArray) * group) + 8ull * i) + offsetof(SceneSlot, buffer)) + offsetof(MappedBuffer, data))), 0xcd, sizeof(ObjectValues));
        }
    };
    const auto back = [&] {
        W<u64>(fd + offsetof(FrameData, next_free), from), W<u64>(fd + offsetof(FrameData, first_shared_node), chain), W<u64>(fd + offsetof(FrameData, last_shared_node), tail);
        W<u32>(fd + offsetof(FrameData, instance_count), records), W<u32>(fd + offsetof(FrameData, batch_count), heads), W<u32>(fd + offsetof(FrameData, used_slot_count), slot);
        if (tail != 0) {
            W<u64>(tail, tail_next);
        }
        for (const auto& [node, last] : last_of) {
            W<u64>(node + offsetof(SharedObjectNode, last_batch), last);
        }
        for (const List& a : lists) {
            W<u32>(a.at + offsetof(GameArray, count), a.count);
            if (!a.bytes.empty()) {
                std::memcpy(reinterpret_cast<void*>(R<u64>(a.at)), a.bytes.data(), a.bytes.size());
            }
        }
    };
    Rounds(fd); // once to learn how much room and how many slots it takes
    const u64 upto = R<u64>(fd + offsetof(FrameData, next_free));
    const u32 slot_upto = R<u32>(fd + offsetof(FrameData, used_slot_count));
    back(), clear(upto, slot_upto), Rounds(fd);
    const Result ours = result();
    back(), clear(upto, slot_upto), OneByOne(fd);
    const Result game = result();
    c_checks.fetch_add(1, std::memory_order_relaxed);
    c_check_bytes.fetch_add(game.room.size() + game.constants.size() + game.entries.size(), std::memory_order_relaxed);
    const char* what = ours.upto != game.upto || ours.slot != game.slot           ? "room or slots taken"
                       : ours.records != game.records || ours.heads != game.heads ? "counters"
                       : ours.chain != game.chain || ours.tail != game.tail       ? "chain of shared blocks"
                       : ours.room != game.room                                   ? "records and batches"
                       : ours.constants != game.constants                         ? "constants"
                       : ours.entries != game.entries                             ? "lists of the views"
                                                                                  : nullptr;
    if (what != nullptr && c_check_wrong.fetch_add(1, std::memory_order_relaxed) < 8) {
        u64 at = 0;
        const auto& a = ours.room != game.room ? ours.room : ours.constants != game.constants ? ours.constants : ours.entries;
        const auto& b = ours.room != game.room ? game.room : ours.constants != game.constants ? game.constants : game.entries;
        while (at < a.size() && at < b.size() && a[at] == b[at]) {
            ++at;
        }
        LOG_WARNING(Core, "new engine, scene batches: {} differ from the game's way: first at {:#x} of {:#x} / {:#x}; {} calls, room {:#x} / {:#x}, slots {} / {}", what, at, a.size(), b.size(), now.calls.size(),
                    ours.upto - from, game.upto - from, ours.slot - slot, game.slot - slot);
    }
}
/// The calls collected so far are made
void Flush(u64 fd) {
    if (now.calls.empty()) {
        return;
    }
    const Timed timed{Part::Batches};
    c_flushes.fetch_add(1, std::memory_order_relaxed), c_calls.fetch_add(now.calls.size(), std::memory_order_relaxed);
    if (check.load(std::memory_order_relaxed)) [[unlikely]] {
        Check(fd);
    } else if (now.calls.size() < 2 * Portion) {
        OneByOne(fd);
    } else {
        Rounds(fd);
        batch_runs.fetch_add(now.calls.size(), std::memory_order_relaxed);
    }
    now.calls.clear();
}
void Begin() {
    now.collecting = Core::NewEngine::Has(Core::NewEngine::Part::Scene) && !BatchVerify() && !ObjectLogOn();
}
void End(u64 fd) {
    Flush(fd);
    now.collecting = false;
}
bool Collect(u64 fd, u32 list, u64 obj, u32 mask, float dist) {
    if (!now.collecting) {
        return false;
    }
    Call& c = now.calls.emplace_back();
    c.obj = obj, c.v = R<u64>(fd + offsetof(FrameData, current_view)), c.list = list, c.mask = mask, c.dist = dist;
    return true;
}
nlohmann::json Report() {
    return {{"flushes", c_flushes.load()}, {"calls", c_calls.load()}, {"alone", c_alone.load()}, {"checked_flushes", c_checks.load()}, {"checked_bytes", c_check_bytes.load()}, {"wrong", c_check_wrong.load()}};
}
} // namespace SceneBatches
