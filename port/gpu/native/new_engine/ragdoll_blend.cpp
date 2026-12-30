// SPDX-License-Identifier: GPL-2.0-or-later
// The ragdoll's answer mixed into a character's pose (0x01622420). Trico, after the physics: 42 us in spears, 34 in heaviest.
//
// The game: the ragdoll's bones as joints beside the character's place (0x01de6b60), a second copy of the pose, from both the whole skeleton as the ragdoll holds it (0x01e27080), then
// only the joints of a list are mixed into the pose, each with its weight (0x01cabd60). 0x01e27080 makes every joint of the skeleton twice:
//   1. every joint's place in the model from the pose;
//   2. the joints a bone belongs to take the bone's (setup + 0x38); chains between two bones are turned so that their end meets the next bone (+ 0x50); joints further out follow (+ 0x68);
//   3. from the places in the model every joint's place beside its parent again; flag 2: only its turn and scale, the place stays the pose's.
// Here a joint is only made when a joint of the list needs it: itself, its parent, and what those come from. Same operations in the same order, so the same bits.

#include "native/new_engine/ragdoll_blend.h"

#include <atomic>
#include <cstring>
#include <vector>

#include "native/native_guest.h"
#include "native/new_engine/turn.h"

namespace Core::NewEngine::RagdollBlend {
namespace {
using namespace Core::NativeGuest;
using namespace Core::NewEngine::Turns;

constexpr u64 ModelType = 0x069ae2e0, RagdollPartType = 0x069b0418, SkeletonOf = 0x01d73040, RagdollOf = 0x01d73160, ReadLock = 0x0120d030, MixListed = 0x01cabd60, BetweenTwo = 0x01272270;
constexpr u32 None = 0xffffffffu, MapStride = 0x50, ChainStride = 0x90;

enum State : u8 { FromPose, FromBone, Made }; ///< where a joint's place in the model comes from

struct Work {
    std::vector<Joint> pose_model, model;
    std::vector<u8> pose_known, state, needed, chain_needed;
    std::vector<u32> bone, chain;
    u64 pose = 0, nodes = 0;
    const u32* parents = nullptr;
    u32 n = 0, n_nodes = 0;
    bool missing = false;
    V place, back; ///< the character's place, its turn the other way round
    Turn turn_back;

    void Begin(u32 joints) {
        n = joints, missing = false;
        if (model.size() < n) {
            pose_model.resize(n), model.resize(n), bone.resize(n);
        }
        pose_known.assign(n, 0), state.assign(n, FromPose), needed.assign(n, 0);
    }
};

#define TURNS __attribute__((target("avx2")))

TURNS Joint PoseJoint(const Work& w, u32 i) {
    Joint j;
    std::memcpy(&j, reinterpret_cast<const void*>(w.pose + 0x40ull * i), sizeof(j));
    return j;
}
/// A bone of the ragdoll as a joint beside the character's place (0x01de6b60)
TURNS Joint Bone(Work& w, u32 k) {
    Joint j{};
    const u64 node = k < w.n_nodes ? R<u64>(w.nodes + 8ull * k) : 0;
    if (node == 0 || R<u32>(node + 0x238) == 0) { // (the game would go on with what lay in its memory)
        w.missing = true;
        return j;
    }
    const V at = Load(node + 0x120);
    j.place = Apply(w.turn_back, WithW(_mm_sub_ps(at, w.place), at));
    j.turn = Normal(Multiply(w.back, Load(node + 0x140)));
    j.scale = Load(node + 0x130);
    j.flags = 7;
    return j;
}
/// The pose's own place in the model
TURNS const Joint& PoseModel(Work& w, u32 i) {
    if (w.pose_known[i] == 0) {
        w.pose_known[i] = 1;
        const u32 up = w.parents[i];
        if (up == None) {
            w.pose_model[i] = PoseJoint(w, i);
        } else {
            const Joint& parent = PoseModel(w, up);
            w.pose_model[i] = Below(parent, Make(parent.turn), PoseJoint(w, i));
        }
    }
    return w.pose_model[i];
}
TURNS const Joint& Model(Work& w, u32 i) {
    if (w.state[i] == FromPose) {
        return PoseModel(w, i);
    }
    if (w.state[i] == FromBone) {
        w.model[i] = Bone(w, w.bone[i]), w.state[i] = Made;
    }
    return w.model[i];
}
/// The joints of a chain, from its first (which takes a bone's place) to the one before the next bone
void ChainJoints(Work& w, u64 chain) {
    const u32 first = R<u32>(chain + 8), last = R<u32>(chain + 0xc);
    w.chain.clear();
    for (u32 i = last; i != None && i != first; i = w.parents[i]) {
        w.chain.push_back(i);
    }
    w.chain.push_back(first); // (the game puts each in front: ours is the other way round)
}
TURNS V Unit(V v, V length) { ///< v / its length by one step of Newton; no length: 0
    if (!_mm_ucomigt_ss(_mm_add_ss(length, _mm_set_ss(std::bit_cast<float>(0xaedbe6feu))), _mm_setzero_ps())) {
        return _mm_mul_ps(_mm_setzero_ps(), v);
    }
    const V r = _mm_rsqrt_ss(length);
    const V s = _mm_mul_ss(_mm_add_ss(_mm_mul_ss(_mm_mul_ss(r, r), length), _mm_set_ss(-3.0f)), _mm_mul_ss(r, _mm_set_ss(-0.5f)));
    return _mm_mul_ps(_mm_shuffle_ps(s, s, 0), v);
}
TURNS void MakeChain(Work& w, u64 chain) {
    ChainJoints(w, chain);
    const u32 n = static_cast<u32>(w.chain.size());
    const auto joint = [&w, n](u32 k) { return w.chain[n - 1 - k]; };
    const u32 first = joint(0);
    const Joint bone = Bone(w, R<u32>(chain)), next = Bone(w, R<u32>(chain + 4));
    Joint offset;
    std::memcpy(&offset, reinterpret_cast<const void*>(chain + 0x10), sizeof(offset)); // (its flags are not read)
    Joint top = Below(bone, Make(bone.turn), offset);
    // where the chain would end, laid out from its first joint. (The game looks up the joints between by their number in the chain, not by the chain's list: 0x01e27610)
    V end = PoseJoint(w, R<u32>(chain + 0xc)).place;
    for (u32 k = n - 2; static_cast<s32>(k) > 0; --k) {
        const Joint between = PoseJoint(w, k);
        end = WithW(_mm_add_ps(between.place, Apply(Make(between.turn), end)), between.place);
    }
    const V ends = _mm_add_ps(top.place, Apply(Make(top.turn), end)), meets = Apply(Make(next.turn), Load(chain + 0x50));
    const V is = _mm_sub_ps(ends, top.place);
    const V wanted = _mm_add_ps(_mm_sub_ps(_mm_blend_ps(next.place, meets, 4), top.place), _mm_blend_ps(meets, next.place, 4)); // (z: the game adds the other one last)
    const V is2 = _mm_mul_ps(is, is), wanted2 = _mm_mul_ps(wanted, wanted);
    const V a = Unit(is, _mm_add_ss(_mm_add_ss(_mm_movehdup_ps(is2), is2), _mm_movehl_ps(is2, is2)));
    const V b = Unit(wanted, _mm_add_ss(_mm_movehdup_ps(wanted2), _mm_add_ss(wanted2, _mm_movehl_ps(wanted2, wanted2))));
    alignas(16) float from[4], to[4], turn[4];
    _mm_store_ps(from, a), _mm_store_ps(to, b);
    static const auto between_two = reinterpret_cast<void(PS4_SYSV_ABI*)(float, float, float, float, float, float, float*)>(Global(BetweenTwo));
    between_two(from[0], from[1], from[2], to[0], to[1], to[2], turn);
    top.turn = Multiply(_mm_load_ps(turn), top.turn);
    w.model[first] = top, w.state[first] = Made;
    for (u32 k = 0; k + 2 < n; ++k) {
        const Joint& parent = w.model[joint(k)];
        const u32 i = joint(k + 1);
        w.model[i] = Below(parent, Make(parent.turn), PoseJoint(w, i)), w.state[i] = Made;
    }
}
} // namespace

TURNS bool Joints(u64 ragdoll, const float* place, const float* turn, u32 flags, u64 pose, const u32* list, u32 count, u64 out) {
    thread_local Work w;
    const u64 setup = ragdoll + 0x378;
    const u64 map = R<u64>(setup + 0x38), chains = R<u64>(setup + 0x50), others = R<u64>(setup + 0x68);
    const u32 n = R<u32>(setup + 0x28), n_map = R<u32>(setup + 0x40), n_chains = R<u32>(setup + 0x58), n_others = R<u32>(setup + 0x70);
    if (n == 0 || n != R<u32>(pose) || n_map == 0 || R<u64>(ragdoll + 0x258) == 0) {
        return false;
    }
    w.Begin(n);
    w.pose = pose + 0x10, w.parents = reinterpret_cast<const u32*>(R<u64>(setup + 0x20)), w.nodes = R<u64>(ragdoll + 0x240), w.n_nodes = R<u32>(ragdoll + 0x248);
    w.place = _mm_loadu_ps(place), w.back = Conjugate(_mm_loadu_ps(turn)), w.turn_back = Make(w.back);
    for (u32 k = 0; k < n_map; ++k) {
        const u32 i = R<u32>(map + 4 + static_cast<u64>(k) * MapStride);
        w.state[i] = FromBone, w.bone[i] = R<u32>(map + static_cast<u64>(k) * MapStride);
    }
    // what the list needs, from the end to the beginning
    for (u32 k = 0; k < count; ++k) {
        if (const u32 i = list[k]; i < n) {
            w.needed[i] = 1;
            if (w.parents[i] != None) {
                w.needed[w.parents[i]] = 1;
            }
        }
    }
    for (u32 k = n_others; k-- != 0;) {
        const u32 i = R<u32>(others + 4ull * k);
        if (w.needed[i] != 0 && static_cast<s32>(w.parents[i]) >= 0) {
            w.needed[w.parents[i]] = 1;
        }
    }
    for (u32 k = 0; k < n_chains; ++k) {
        const u64 chain = chains + static_cast<u64>(k) * ChainStride;
        ChainJoints(w, chain);
        bool needed = false;
        for (u32 j = 0; j < w.chain.size(); ++j) {
            needed = needed || w.needed[w.chain[j]] != 0;
        }
        if (needed) {
            MakeChain(w, chain);
        }
    }
    for (u32 k = 0; k < n_others; ++k) {
        const u32 i = R<u32>(others + 4ull * k);
        if (w.needed[i] == 0) {
            continue;
        }
        const u32 up = w.parents[i];
        if (static_cast<s32>(up) < 0) {
            Joint top;
            top.place = top.turn = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f), top.scale = _mm_set1_ps(1.0f);
            w.model[i] = Below(top, Make(top.turn), PoseJoint(w, i));
        } else {
            const Joint& parent = Model(w, up);
            w.model[i] = Below(parent, Make(parent.turn), PoseJoint(w, i));
        }
        w.state[i] = Made;
    }
    // the joints of the list beside their parents again (0x01cd41b0)
    const u32 first = R<u32>(map + 4);
    const u64 keeps = (flags & 4) != 0 ? R<u64>(ragdoll + 0x2a8) : 0;
    u32 last_up = None;
    Turn back{};
    V conjugate{}, parent_place{}, parts{};
    for (u32 k = 0; k < count; ++k) {
        const u32 i = list[k];
        if (i >= n) {
            continue;
        }
        const Joint m = Model(w, i);
        const u32 up = w.parents[i];
        const bool place_stays = (flags & 2) != 0 && i != first && (keeps == 0 || R<u32>(keeps + 4ull * i) != 0);
        Joint j;
        if (up == None) {
            j = m;
        } else {
            const Joint& parent = Model(w, up);
            if (up != last_up) {
                last_up = up, conjugate = Conjugate(parent.turn), back = Make(conjugate), parent_place = Apply(back, parent.place), parts = _mm_div_ps(_mm_set1_ps(1.0f), parent.scale);
            }
            j.place = place_stays ? _mm_setzero_ps() : WithW(_mm_sub_ps(Apply(back, m.place), parent_place), parent.place);
            j.turn = Multiply(conjugate, m.turn);
            j.scale = WithW(_mm_mul_ps(parts, m.scale), parent.scale);
            j.flags = 7, j.pad = 0;
        }
        if (place_stays) {
            j.place = Load(w.pose + 0x40ull * i);
        }
        std::memcpy(reinterpret_cast<void*>(out + 0x10 + 0x40ull * i), &j, sizeof(j));
    }
    return !w.missing;
}

namespace {
bool IsA(u64 object, u64 type) {
    const u64 wanted = R<u64>(Global(type));
    for (u64 t = R<u64>(object + 0x18); t != 0; t = R<u64>(t)) {
        if (t == wanted) {
            return true;
        }
    }
    return false;
}
} // namespace

TURNS Did Step(u64 record, u64 entry, u64& result) {
    result = 1;
    const u64 model = R<u64>(record + 0x28), context = R<u64>(record + 0x660);
    if (model == 0 || !IsA(model, ModelType)) {
        return Did::Nothing;
    }
    const u64 skeleton = CallA(SkeletonOf, model), ragdoll = CallA(RagdollOf, model);
    if (ragdoll == 0) {
        return Did::Nothing;
    }
    CallA(ReadLock, ragdoll + 0x30);
    u64 part = 0;
    for (u32 i = 0, n = R<u32>(ragdoll + 0x60); i < n && part == 0; ++i) {
        const u64 p = R<u64>(R<u64>(ragdoll + 0x58) + 8ull * i);
        part = p != 0 && IsA(p, RagdollPartType) ? p : 0;
    }
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(ragdoll + 0x30)).fetch_sub(1);
    if (skeleton == 0 || part == 0 || R<u32>(ragdoll + 0x238) == 0) {
        return Did::Nothing;
    }
    result = 0;
    if (R<u32>(part + 0x4c) == 1) {
        return Did::Nothing;
    }
    const s32 top = R<s32>(record + 0x610);
    const u64 pose = top < 0 ? 0 : R<u64>(record + 0x108 + 8ll * top);
    const u32 count = R<u32>(context + 0x3b0);
    if (top < 0 || pose == 0) {
        return Did::Left;
    }
    if (count != 0) { // (the pose is taken from the stack and put back: the stack stays as it is)
        const u64 node = R<u64>(entry), list = R<u64>(context + 0x3a8);
        const V none = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f), turn = Load(record + 0x650), at = Load(record + 0x640);
        const s32 top_turn = R<s32>(record + 0x61c), top_place = R<s32>(record + 0x618);
        alignas(16) float to_place[4], to_turn[4];
        _mm_store_ps(to_place, at), _mm_store_ps(to_turn, turn);
        if ((R<u8>(node + 0x34) & 1) == 0) {
            _mm_store_ps(to_turn, Multiply(turn, top_turn < 0 ? none : Load(record + 0x310 + 0x10ll * top_turn)));
            _mm_store_ps(to_place, WithW(_mm_add_ps(at, Apply(Make(turn), top_place < 0 ? none : Load(record + 0x210 + 0x10ll * top_place))), at));
        }
        thread_local std::vector<Joint> made;
        if (made.size() < R<u32>(pose) + 1ull) {
            made.resize(R<u32>(pose) + 1ull);
        }
        const u64 out = reinterpret_cast<u64>(made.data()) + 0x30; // (joints from + 0x10)
        if (!Joints(ragdoll, to_place, to_turn, R<u32>(node + 0x30), pose, reinterpret_cast<const u32*>(list), count, out)) {
            return Did::Left;
        }
        CallA(MixListed, pose, pose, out, R<u64>(skeleton + 0x250), context + 0x3a8, context + 0x3c0);
    }
    return Did::Mixed;
}

} // namespace Core::NewEngine::RagdollBlend
