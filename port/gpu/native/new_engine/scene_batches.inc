// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine, part "scene" (128): the draw batches of SceneDraw, made by all free threads. Included by native_scene_draw.cpp, behind BuildBatches (0x01e05330), whose helpers it uses.
//
// In the game SceneDraw goes through some 2,100 objects of all views one after another; that was 1.3 of its 1.9 ms in the heaviest save, on the longest row of the step (issue 86). Here the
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
    if (R<u64>(obj + 0x28) == 0) {
        return;
    }
    c.src = R<u64>(obj + 0x98), c.flags = R<u32>(obj + 0x38), c.shared = R<u64>(obj + 0xa0), c.skinned = R<u32>(obj + 0x34) == 1;
    if (c.src != 0 && R<u64>(c.src + 0x38) == obj) {
        c.state = State::Alone; // (three virtual calls of the game: on its own thread)
        return;
    }
    if (const u32 odd = c.flags & 0x10109e; odd != 0 && (odd & 0x101010) == 0) {
        c.state = State::Alone; // (constants only the game's function makes)
        return;
    }
    u64 entries = R<u64>(obj + 0x68);
    u32 n = R<u32>(obj + 0x70);
    if (const u32 objmask = R<u32>(obj + 0xb0); (objmask & c.mask) >= 2 && R<u32>(obj + 0xe8) != 0) {
        const u32 pick = static_cast<u32>(std::popcount(objmask & (c.mask - 1)));
        if (R<u32>(obj + 0xe8) > pick) {
            const u64 list = R<u64>(R<u64>(obj + 0xe0) + 8ull * pick);
            entries = R<u64>(list + 0x28), n = R<u32>(list + 0x30);
        }
    }
    if (n == 0) {
        return;
    }
    c.model = R<u64>(R<u64>(obj + 0x88) != 0 ? obj + 0x88 : obj + 0x80), c.model_kind = R<u32>(obj + 0x50), c.mat = 0;
    if ((c.flags & 0x40) == 0) {
        if (const u64 p = R<u64>(obj + 0xa8); p != 0 && R<u32>(p + 0x48) == R<u32>(R<u64>(c.model + 0x48) + 0x48)) {
            c.mat = p;
        }
    }
    std::memset(c.counts, 0, sizeof(c.counts));
    c.parts_all = n, c.first_part = static_cast<u32>(out.size());
    const bool drops = (R<u8>(c.v + 0xa40) & 0xc) != 0;
    for (u32 i = 0; i < n; ++i) {
        PartOf p;
        p.entry = R<u64>(entries + 8ull * i), p.sub = R<u64>(p.entry + 0x50);
        p.mesh = R<u64>(R<u64>(p.entry + 0x38) != 0 ? p.entry + 0x38 : p.entry + 0x28);
        if (p.mesh == 0 && p.sub != 0) {
            p.mesh = R<u64>(p.sub + 0x50);
        }
        if (p.mesh == 0 || R<u64>(p.mesh + 0x38) == 0 || n > 0xffff) { // (the game's stand-in mesh; a render object still to be made)
            out.resize(c.first_part);
            c.state = State::Alone;
            return;
        }
        switch (R<u32>(p.mesh + 0x15c)) {
        case 1: p.kind = 3; break;
        case 2: p.kind = R<u32>(p.mesh + 0x158) != 0 ? 2 : 1; break;
        case 3: p.kind = 4; break;
        case 4: p.kind = 5; break;
        default: p.kind = 0; break;
        }
        const u32 mf = R<u32>(p.mesh + 0xd4);
        if ((mf & 0x200) != 0 || ((mf & 0x800) != 0 && drops)) {
            continue;
        }
        p.key = p.kind == 2 || p.kind == 4 ? R<u32>(p.mesh + 0x160) : 0;
        ++c.counts[p.kind];
        out.push_back(p);
    }
    c.parts = static_cast<u32>(out.size()) - c.first_part;
    c.state = State::Ready;
}
u64 Room(u64 fd, u64 bytes) {
    const u64 at = AlignUp16(R<u64>(fd + 0x5b8));
    W<u64>(fd + 0x5b8, at + static_cast<u32>(bytes));
    return at;
}
/// The node of a shared block in the frame's chain (one for all batches of the frame that use it), its last batch written into it
u64 NodeOf(u64 fd, u64 shared, u64 head) {
    u64 node = R<u64>(fd + 0x29e10);
    while (node != 0 && R<u64>(node + 8) != shared) {
        node = R<u64>(node);
    }
    if (node == 0) {
        node = Room(fd, 0x18);
        if (R<u64>(fd + 0x29e10) == 0) {
            W<u64>(fd + 0x29e10, node);
        }
        if (const u64 tail = R<u64>(fd + 0x29e18); tail != 0) {
            W<u64>(tail, node);
        }
        W<u64>(node, 0);
        W<u64>(node + 8, shared);
        W<u64>(fd + 0x29e18, node);
    }
    W<u64>(node + 0x10, head);
    return node;
}
/// Second round, one call after another: everything where the order counts
void Place(u64 fd, Call& c, const std::vector<PartOf>& parts) {
    if (c.state == State::Alone) {
        c_alone.fetch_add(1, std::memory_order_relaxed);
        const u64 view = R<u64>(fd + 0x31e20);
        W<u64>(fd + 0x31e20, c.v);
        BatchArgs a{fd, c.obj, c.list, c.mask, c.dist};
        Core::NativeDraw::SlotRingAround(fd, &BatchBody, &a);
        W<u64>(fd + 0x31e20, view);
        return;
    }
    static const bool own_key = tlg_game_fix_on("layer-order") != 0;
    c.sort = Room(fd, u64{c.parts_all} * 0x18); // (ours are sorted already; the room stays so that everything lies where the game puts it)
    u32 records = 0;
    for (u32 k = 0; k < Kinds; ++k) {
        c.groups[k] = c.counts[k] != 0 ? Room(fd, u64{c.counts[k]} * 0x38) : 0;
        records += c.counts[k];
    }
    W<u32>(fd + 0x29de4, R<u32>(fd + 0x29de4) + records);
    c.first_head = static_cast<u32>(now.heads.size());
    const bool special = c.mat != 0 && c.list == 0, listed = (c.flags & 0x101020) == 0;
    const u64 v = c.v, vo = listed ? R<u64>(v + 0x290) : 0;
    const bool one_list = listed && (vo == 0 || R<s32>(vo + 0x40) > 1);
    for (u32 k = 0; k < Kinds; ++k) {
        if (c.counts[k] == 0) {
            continue;
        }
        const bool each = listed && !one_list && (k == 2 || k == 4); // a batch for every part, sorted by the mesh's key
        const u32 keys_first = c.first_part;
        u32 nth = 0;
        do {
            Head h{Room(fd, 0x80), 0, c.groups[k] + (each ? 0x38ull * nth : 0), 0, static_cast<u16>(each ? 1 : c.counts[k])};
            W<u32>(fd + 0x29dd4, R<u32>(fd + 0x29dd4) + 1);
            h.slot = NextSlot(fd);
            if (one_list) {
                PushPtr(v + 0x478 + 0x18ull * c.list, h.at);
            } else if (each) {
                const u32 sorted = k == 4 ? 1 : 0, want = own_key ? nth : 0;
                u32 key = 0;
                for (u32 i = 0, seen = 0; i < c.parts; ++i) {
                    if (const PartOf& p = parts[keys_first + i]; p.kind == k && seen++ == want) {
                        key = p.key;
                        break;
                    }
                }
                const u64 keys = v + 0x730 + 0x18ull * sorted;
                const u32 kn = R<u32>(keys + 8);
                u32 pos = 0;
                while (pos < kn && key > R<u32>(R<u64>(keys) + 4ull * pos)) {
                    ++pos;
                }
                InsertAt(v + 0x760 + 0x18ull * sorted, 8, 0x80000, pos, h.at);
                InsertAt(keys, 4, 0x100000, pos, key);
            } else if (listed) {
                PushPtr(k == 0   ? (special ? v + 0x6b8 : v + 0x478 + 0x18ull * c.list)
                        : k == 1 ? v + 0x700
                        : k == 3 ? v + 0x718
                                 : (special ? v + 0x6b8 : (c.dist >= 200.0f ? v + 0x6e8 : v + 0x6d0)),
                        h.at);
            }
            for (const auto [flag, at] : {std::pair<u32, u32>{0x20, 0x640}, {0x1000, 0x610}, {0x100000, 0x628}}) {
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
        const u64 g = c.groups[p.kind] + 0x38ull * fill[p.kind]++;
        W<u64>(g, 0x3f800000ffffffffull);
        W<u8>(g + 0x20, R<u8>(p.entry + 0x58));
        W<u32>(g + 0x10, R<u32>(p.entry + 0x5c));
        W<u32>(g + 0x14, R<u32>(p.entry + 0x60));
        W<u64>(g + 0x18, p.mesh);
        if (p.sub != 0) {
            W<u8>(g + 0x21, R<u8>(p.sub + 0x78));
            W<u64>(g, R<u64>(p.sub + 0x70));
            W<u64>(g + 8, R<u64>(p.sub + 0x40));
        }
        W<u32>(g + 0x24, 0xffffffffu);
        W<u64>(g + 0x28, p.entry);
        W<u32>(g + 0x30, R<u32>(R<u64>(p.mesh + 0x38) + 0x448) == 0 ? 0u : 1u);
    }
    const u64 obj = c.obj;
    u32 shade = 0;
    u64 skin = 0;
    if (c.skinned) {
        skin = R<u64>(obj + 0x1e0 + 8ull * (R<u32>(obj + 0x1f0) ^ 1)), shade = R<u32>(obj + 0x160);
    }
    u16 bits = !(0.f >= R<float>(obj + 0x64)) ? 0x10 : 0;
    bits |= (c.flags & 0x101020) != 0 ? 1 : 0;
    bits |= ((0xcull >> (R<u8>(obj + 0x40) & 63)) & 1) != 0 ? 4 : 0;
    bits |= (R<u8>(obj + 0x3a) & 1) != 0 ? 8 : 0;
    bits |= c.skinned || c.shared != 0 ? 2 : 0;
    for (u32 i = 0; i < c.heads; ++i) {
        const Head& h = now.heads[c.first_head + i];
        std::memcpy(reinterpret_cast<void*>(h.at), reinterpret_cast<const void*>(Global(0x02500220)), 32);
        W<u64>(h.at + 0x68, h.slot);
        const u64 cb = R<u64>(R<u64>(h.slot + 0x130) + 0x30);
        W<u32>(cb + 0xd0, c.model_kind);
        BatchConstants(fd, obj, c.v, h.at, static_cast<s32>(c.list) < 0xd);
        W<u64>(h.at + 0x20, c.model);
        W<u64>(h.at + 0x28, skin);
        W<u32>(cb + 0xd4, shade);
        W<u32>(cb + 0xd8, R<u32>(obj + 0x64));
        W<u64>(h.at + 0x30, R<u64>(obj + 0x90));
        W<u64>(h.at + 0x38, h.node);
        W<u64>(h.at + 0x40, c.mat);
        W<u64>(h.at + 0x48, c.src);
        W<u64>(h.at + 0x50, 0);
        W<u64>(h.at + 0x58, h.records);
        W<u32>(h.at + 0x60, c.model_kind);
        W<u16>(h.at + 0x64, h.count);
        W<u16>(h.at + 0x66, bits);
        W<u64>(h.at + 0x70, obj);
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
        const u32 before = R<u32>(fd + 0x31ea4);
        Place(fd, c, now.parts[i / Portion]);
        if (c.state == State::Ready) {
            slots_of[i] = {before, R<u32>(fd + 0x31ea4)};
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
    const u64 view = R<u64>(fd + 0x31e20);
    for (const Call& c : now.calls) {
        W<u64>(fd + 0x31e20, c.v);
        BatchArgs a{fd, c.obj, c.list, c.mask, c.dist};
        Core::NativeDraw::SlotRingAround(fd, &BatchBody, &a);
    }
    W<u64>(fd + 0x31e20, view);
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
        std::vector<u32> offs{0x610, 0x628, 0x640, 0x6b8, 0x6d0, 0x6e8, 0x700, 0x718, 0x730, 0x748, 0x760, 0x778};
        for (u32 l = 0; l < 13; ++l) {
            offs.push_back(0x478 + 0x18 * l);
        }
        for (const u32 off : offs) {
            List a{c.v + off, off == 0x730 || off == 0x748 ? 4u : 8u, R<u32>(c.v + off + 8), {}};
            a.bytes.resize(u64{a.count} * a.elem);
            if (!a.bytes.empty()) {
                std::memcpy(a.bytes.data(), reinterpret_cast<const void*>(R<u64>(a.at)), a.bytes.size());
            }
            lists.push_back(std::move(a));
        }
    }
    const u64 from = R<u64>(fd + 0x5b8), chain = R<u64>(fd + 0x29e10), tail = R<u64>(fd + 0x29e18), tail_next = tail != 0 ? R<u64>(tail) : 0;
    const u32 records = R<u32>(fd + 0x29de4), heads = R<u32>(fd + 0x29dd4), slot = R<u32>(fd + 0x31ea4);
    std::unordered_map<u64, u64> last_of; // (the chain's nodes from before: their last batch)
    for (u64 node = chain; node != 0; node = R<u64>(node)) {
        last_of[node] = R<u64>(node + 0x10);
    }
    struct Result {
        u64 upto, chain, tail;
        u32 records, heads, slot;
        std::vector<u8> room, constants, entries;
    };
    const auto result = [&] {
        Result r{R<u64>(fd + 0x5b8), R<u64>(fd + 0x29e10), R<u64>(fd + 0x29e18), R<u32>(fd + 0x29de4), R<u32>(fd + 0x29dd4), R<u32>(fd + 0x31ea4), {}, {}, {}};
        // the room where the game sorts the parts holds nothing anybody reads later
        for (const Call& c : now.calls) {
            if (c.state == State::Ready) {
                std::memset(reinterpret_cast<void*>(c.sort), 0xcd, u64{c.parts_all} * 0x18);
            }
        }
        r.room.assign(reinterpret_cast<const u8*>(from), reinterpret_cast<const u8*>(r.upto));
        const u32 group = R<u32>(Global(0x069b1678));
        for (u32 i = slot; i < r.slot; ++i) {
            const u64 cb = R<u64>(R<u64>(R<u64>(R<u64>(Global(0x069b1630) + 0x18ull * group) + 8ull * i) + 0x130) + 0x30);
            r.constants.insert(r.constants.end(), reinterpret_cast<const u8*>(cb), reinterpret_cast<const u8*>(cb) + 0x130);
        }
        for (const List& a : lists) {
            const u32 n = R<u32>(a.at + 8);
            const u8* d = reinterpret_cast<const u8*>(R<u64>(a.at));
            r.entries.insert(r.entries.end(), reinterpret_cast<const u8*>(&n), reinterpret_cast<const u8*>(&n) + 4);
            r.entries.insert(r.entries.end(), d, d + u64{n} * a.elem);
        }
        return r;
    };
    const auto clear = [&](u64 upto, u32 slot_upto) {
        std::memset(reinterpret_cast<void*>(from), 0xcd, upto - from);
        const u32 group = R<u32>(Global(0x069b1678));
        for (u32 i = slot; i < slot_upto; ++i) {
            std::memset(reinterpret_cast<void*>(R<u64>(R<u64>(R<u64>(R<u64>(Global(0x069b1630) + 0x18ull * group) + 8ull * i) + 0x130) + 0x30)), 0xcd, 0x130);
        }
    };
    const auto back = [&] {
        W<u64>(fd + 0x5b8, from), W<u64>(fd + 0x29e10, chain), W<u64>(fd + 0x29e18, tail);
        W<u32>(fd + 0x29de4, records), W<u32>(fd + 0x29dd4, heads), W<u32>(fd + 0x31ea4, slot);
        if (tail != 0) {
            W<u64>(tail, tail_next);
        }
        for (const auto& [node, last] : last_of) {
            W<u64>(node + 0x10, last);
        }
        for (const List& a : lists) {
            W<u32>(a.at + 8, a.count);
            if (!a.bytes.empty()) {
                std::memcpy(reinterpret_cast<void*>(R<u64>(a.at)), a.bytes.data(), a.bytes.size());
            }
        }
    };
    Rounds(fd); // once to learn how much room and how many slots it takes
    const u64 upto = R<u64>(fd + 0x5b8);
    const u32 slot_upto = R<u32>(fd + 0x31ea4);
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
    Core::NativeDraw::SlotRingNextCall();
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
    now.collecting = Core::NewEngine::Has(Core::NewEngine::Part::Scene) && !Off("batches") && !BatchVerify() && !ObjectLogOn();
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
    c.obj = obj, c.v = R<u64>(fd + 0x31e20), c.list = list, c.mask = mask, c.dist = dist;
    return true;
}
nlohmann::json Report() {
    return {{"flushes", c_flushes.load()}, {"calls", c_calls.load()}, {"alone", c_alone.load()}, {"checked_flushes", c_checks.load()}, {"checked_bytes", c_check_bytes.load()}, {"wrong", c_check_wrong.load()}};
}
} // namespace SceneBatches
