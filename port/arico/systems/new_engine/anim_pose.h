// SPDX-License-Identifier: GPL-2.0-or-later
// The loops of two pose operators (additive blend 0x01caba40, additive difference 0x0160e7f0), a joint or two joints at a time in vector registers. Written from the game's instructions:
// the same operations in the same order on each lane, no fused multiply-add, the same approximate square root (its table is the same in every width). A pose is a count and, from + 0x10,
// 0x40 bytes a joint: translation + 0, rotation + 0x10, scale + 0x20, flags + 0x30 (bit 0 translation, 1 rotation, 2 scale).

#pragma once

#include <immintrin.h>
#include "arico/binding/animation.h"
#include "base/types.h"

namespace Core::NewEngine::AnimWork::Pose {

#define ANIM_INLINE __attribute__((always_inline, target("avx2"))) inline

/// One joint (four lanes) or two (eight); every operation works inside its own four lanes
struct One {
    using V = __m128;
    static constexpr u32 Joints = 1;
    static ANIM_INLINE V load(const float* const* p, u32 at) {
        return _mm_loadu_ps(p[0] + at);
    }
    static ANIM_INLINE void store(float* const* p, u32 at, V v) {
        _mm_storeu_ps(p[0] + at, v);
    }
    static ANIM_INLINE V set(float a, float b, float c, float d) {
        return _mm_setr_ps(a, b, c, d);
    }
    static ANIM_INLINE V all(float a) {
        return _mm_set1_ps(a);
    }
    static ANIM_INLINE V each(const float* w) { ///< one number a joint
        return _mm_set1_ps(w[0]);
    }
    static ANIM_INLINE V add(V a, V b) {
        return _mm_add_ps(a, b);
    }
    static ANIM_INLINE V sub(V a, V b) {
        return _mm_sub_ps(a, b);
    }
    static ANIM_INLINE V mul(V a, V b) {
        return _mm_mul_ps(a, b);
    }
    static ANIM_INLINE V div(V a, V b) {
        return _mm_div_ps(a, b);
    }
    static ANIM_INLINE V bits_xor(V a, V b) {
        return _mm_xor_ps(a, b);
    }
    static ANIM_INLINE V rsqrt(V a) {
        return _mm_rsqrt_ps(a);
    }
    /// b where `mask` is set, a elsewhere
    static ANIM_INLINE V pick(V a, V b, V mask) {
        return _mm_blendv_ps(a, b, mask);
    }
    static ANIM_INLINE V not_at_least(V a, V b) { ///< !(a >= b), true also when unordered
        return _mm_cmpnge_ps(a, b);
    }
    static ANIM_INLINE V greater(V a, V b) {
        return _mm_cmpgt_ps(a, b);
    }
    template <int S>
    static ANIM_INLINE V shuffle(V a) {
        return _mm_shuffle_ps(a, a, S);
    }
    template <int M>
    static ANIM_INLINE V blend(V a, V b) {
        return _mm_blend_ps(a, b, M);
    }
};
struct Two {
    using V = __m256;
    static constexpr u32 Joints = 2;
    static ANIM_INLINE V load(const float* const* p, u32 at) {
        return _mm256_loadu2_m128(p[1] + at, p[0] + at);
    }
    static ANIM_INLINE void store(float* const* p, u32 at, V v) {
        _mm256_storeu2_m128(p[1] + at, p[0] + at, v);
    }
    static ANIM_INLINE V set(float a, float b, float c, float d) {
        return _mm256_setr_ps(a, b, c, d, a, b, c, d);
    }
    static ANIM_INLINE V all(float a) {
        return _mm256_set1_ps(a);
    }
    static ANIM_INLINE V each(const float* w) { ///< one number a joint
        return _mm256_set_m128(_mm_set1_ps(w[1]), _mm_set1_ps(w[0]));
    }
    static ANIM_INLINE V add(V a, V b) {
        return _mm256_add_ps(a, b);
    }
    static ANIM_INLINE V sub(V a, V b) {
        return _mm256_sub_ps(a, b);
    }
    static ANIM_INLINE V mul(V a, V b) {
        return _mm256_mul_ps(a, b);
    }
    static ANIM_INLINE V div(V a, V b) {
        return _mm256_div_ps(a, b);
    }
    static ANIM_INLINE V bits_xor(V a, V b) {
        return _mm256_xor_ps(a, b);
    }
    static ANIM_INLINE V rsqrt(V a) {
        return _mm256_rsqrt_ps(a);
    }
    static ANIM_INLINE V pick(V a, V b, V mask) {
        return _mm256_blendv_ps(a, b, mask);
    }
    static ANIM_INLINE V not_at_least(V a, V b) {
        return _mm256_cmp_ps(a, b, _CMP_NGE_UQ);
    }
    static ANIM_INLINE V greater(V a, V b) {
        return _mm256_cmp_ps(a, b, _CMP_GT_OQ);
    }
    template <int S>
    static ANIM_INLINE V shuffle(V a) {
        return _mm256_shuffle_ps(a, a, S);
    }
    template <int M>
    static ANIM_INLINE V blend(V a, V b) {
        return _mm256_blend_ps(a, b, M | (M << 4));
    }
};

/// The quaternion product a * b as 0x01270d70 forms it: x = ((bx*aw + bw*ax) - by*az) + bz*ay and so on, w = (aw*bw - bx*ax) - (bz*az + ay*by)
template <class O>
ANIM_INLINE typename O::V QuatMultiply(typename O::V a, typename O::V b) {
    using V = typename O::V;
    const V v1 = O::mul(O::template shuffle<_MM_SHUFFLE(3, 1, 1, 0)>(b), O::template shuffle<_MM_SHUFFLE(3, 0, 3, 3)>(a));
    const V v2 = O::bits_xor(O::mul(O::template shuffle<_MM_SHUFFLE(0, 3, 0, 3)>(b), O::template shuffle<_MM_SHUFFLE(0, 2, 2, 0)>(a)), O::set(0.0f, 0.0f, 0.0f, -0.0f));
    const V m3 = O::mul(O::template shuffle<_MM_SHUFFLE(1, 0, 3, 1)>(b), O::template shuffle<_MM_SHUFFLE(1, 1, 1, 2)>(a));
    const V m4 = O::mul(O::template shuffle<_MM_SHUFFLE(2, 2, 2, 2)>(b), O::template shuffle<_MM_SHUFFLE(2, 3, 0, 1)>(a));
    const V v3 = O::bits_xor(O::template blend<8>(m3, O::add(m3, m4)), O::set(-0.0f, 0.0f, -0.0f, -0.0f));
    const V v4 = O::bits_xor(O::template blend<8>(m4, O::all(0.0f)), O::set(0.0f, -0.0f, 0.0f, -0.0f)); // (w: adds -0, which changes nothing)
    return O::add(O::add(O::add(v1, v2), v3), v4);
}
/// From no rotation towards q by w, normalised with one step of Newton; (0, 0, 0, 1) when too short
template <class O>
ANIM_INLINE typename O::V Weaken(typename O::V q, typename O::V w) {
    using V = typename O::V;
    const V t = O::mul(O::template blend<8>(q, O::add(q, O::all(-1.0f))), w);
    const V to_w = O::template blend<8>(t, O::add(t, O::all(1.0f)));
    const V sq = O::mul(to_w, to_w);
    V len = O::add(sq, O::template shuffle<_MM_SHUFFLE(1, 1, 1, 1)>(sq));
    len = O::add(len, O::template shuffle<_MM_SHUFFLE(2, 2, 2, 2)>(sq));
    len = O::add(len, O::template shuffle<_MM_SHUFFLE(3, 3, 3, 3)>(sq));
    len = O::template shuffle<0>(len);
    const V r = O::rsqrt(len);
    const V half = O::mul(r, O::all(-0.5f));
    const V e = O::add(O::mul(O::mul(r, r), len), O::all(-3.0f));
    const V unit = O::mul(O::mul(e, half), to_w);
    return O::pick(O::set(0.0f, 0.0f, 0.0f, 1.0f), unit, O::greater(len, O::all(1e-10f)));
}
template <class O>
ANIM_INLINE typename O::V NegateIfBelow(typename O::V q) { ///< all four negated unless q.w >= 0
    using V = typename O::V;
    const V mask = O::not_at_least(O::template shuffle<_MM_SHUFFLE(3, 3, 3, 3)>(q), O::all(0.0f));
    return O::pick(q, O::bits_xor(q, O::all(-0.0f)), mask);
}

struct Joint {
    const float* a;
    const float* b;
    const float* from_a; ///< a, or the reference's joint when a lacks the channel
    const float* from_b;
    float* out;
};
ANIM_INLINE u32 Flags(const float* element) {
    return *reinterpret_cast<const u32*>(element + offsetof(Binding::PoseBone, state) / sizeof(float));
}
ANIM_INLINE float* Element(u64 pose, u32 i) {
    return reinterpret_cast<float*>(pose + offsetof(Binding::Pose, bones) + sizeof(Binding::PoseBone) * i);
}

/// 0x01caba40 for joint(s) i: out = a + b * w. Returns false (nothing done) when two joints do not have the same channels
template <class O>
ANIM_INLINE bool Additive(u64 out_pose, u64 a_pose, u64 b_pose, u64 ref_pose, float weight, u32 i) {
    using V = typename O::V;
    float *out[2], *ref[2];
    const float *a[2], *b[2];
    u32 fa[2], fb[2];
    for (u32 k = 0; k < O::Joints; ++k) {
        out[k] = Element(out_pose, i + k), ref[k] = Element(ref_pose, i + k);
        a[k] = Element(a_pose, i + k), b[k] = Element(b_pose, i + k);
        fa[k] = Flags(a[k]), fb[k] = Flags(b[k]);
    }
    const u32 channels = fa[0] | fb[0];
    if constexpr (O::Joints == 2) {
        if ((channels & 7) != ((fa[1] | fb[1]) & 7)) {
            return false;
        }
    }
    const float *pa[2], *pb[2];
    const V w = O::all(weight);
    if (channels & 1) {
        for (u32 k = 0; k < O::Joints; ++k) {
            pa[k] = fa[k] & 1 ? a[k] : ref[k], pb[k] = fb[k] & 1 ? b[k] : ref[k];
        }
        const V ta = O::load(pa, 0);
        O::store(out, 0, O::template blend<8>(O::add(O::mul(w, O::load(pb, 0)), ta), ta));
    }
    if (channels & 2) {
        for (u32 k = 0; k < O::Joints; ++k) {
            pa[k] = fa[k] & 2 ? a[k] : ref[k], pb[k] = fb[k] & 2 ? b[k] : ref[k];
        }
        const V qa = O::load(pa, 4);
        const V d = Weaken<O>(NegateIfBelow<O>(O::load(pb, 4)), w);
        O::store(out, 4, QuatMultiply<O>(qa, d));
    }
    if (channels & 4) {
        for (u32 k = 0; k < O::Joints; ++k) {
            pa[k] = fa[k] & 4 ? a[k] : ref[k], pb[k] = fb[k] & 4 ? b[k] : ref[k];
        }
        const V sa = O::load(pa, 8);
        const V s = O::add(O::mul(O::add(O::load(pb, 8), O::all(-1.0f)), w), O::all(1.0f));
        O::store(out, 8, O::template blend<8>(O::mul(s, sa), sa));
    }
    for (u32 k = 0; k < O::Joints; ++k) {
        *reinterpret_cast<u32*>(out[k] + offsetof(Binding::PoseBone, state) / sizeof(float)) = fa[k] | fb[k];
    }
    return true;
}

/// 0x0160e7f0's loop for joint(s) i: out = (v - base) * w where base is b's joint, or the reference's when b lacks the channel; channels v lacks stay as they are
template <class O>
ANIM_INLINE bool Difference(u64 out_pose, u64 v_pose, u64 b_pose, u64 ref_pose, float weight, u32 i) {
    using V = typename O::V;
    float* out[2];
    const float *v[2], *b[2], *ref[2];
    u32 fv[2], fb[2];
    for (u32 k = 0; k < O::Joints; ++k) {
        out[k] = Element(out_pose, i + k), ref[k] = Element(ref_pose, i + k);
        v[k] = Element(v_pose, i + k), b[k] = Element(b_pose, i + k);
        fv[k] = Flags(v[k]), fb[k] = Flags(b[k]);
    }
    const u32 channels = fv[0];
    if constexpr (O::Joints == 2) {
        if ((channels & 7) != (fv[1] & 7)) {
            return false;
        }
    }
    const float* base[2];
    const V w = O::all(weight), one = O::all(1.0f);
    if (channels & 1) {
        for (u32 k = 0; k < O::Joints; ++k) {
            base[k] = fb[k] & 1 ? b[k] : ref[k];
        }
        O::store(out, 0, O::template blend<8>(O::mul(O::sub(O::load(v, 0), O::load(base, 0)), w), one));
    }
    if (channels & 2) {
        for (u32 k = 0; k < O::Joints; ++k) {
            base[k] = fb[k] & 2 ? b[k] : ref[k];
        }
        const V conj = O::bits_xor(O::load(base, 4), O::set(-0.0f, -0.0f, -0.0f, 0.0f));
        const V q = NegateIfBelow<O>(QuatMultiply<O>(conj, O::load(v, 4)));
        O::store(out, 4, Weaken<O>(q, w));
    }
    if (channels & 4) {
        for (u32 k = 0; k < O::Joints; ++k) {
            base[k] = fb[k] & 4 ? b[k] : ref[k];
        }
        const V s = O::add(O::mul(O::add(O::div(O::load(v, 8), O::load(base, 8)), O::all(-1.0f)), w), one);
        O::store(out, 8, O::template blend<8>(s, one));
    }
    for (u32 k = 0; k < O::Joints; ++k) {
        *reinterpret_cast<u32*>(out[k] + offsetof(Binding::PoseBone, state) / sizeof(float)) = fv[k];
    }
    return true;
}

/// x + y + z + w of a * b in every lane, added as the game adds them: (x + y) + (z + w)
template <class O>
ANIM_INLINE typename O::V Dot(typename O::V a, typename O::V b) {
    using V = typename O::V;
    const V m = O::mul(a, b);
    const V pairs = O::add(m, O::template shuffle<_MM_SHUFFLE(2, 3, 0, 1)>(m));
    return O::template shuffle<0>(O::add(pairs, O::template shuffle<_MM_SHUFFLE(1, 0, 3, 2)>(pairs)));
}
/// The mix of two poses (0x01cab800, and the loop with a weight for each joint in 0x01cc8510) for joint(s) i: out = (b - a) * w + a, the rotation the short way round and normalised with one
/// step of Newton. A channel that a or b lacks is taken from the reference; one that both lack stays as it is. False (nothing done): two joints do not have the same channels
template <class O>
ANIM_INLINE bool Mix(u64 out_pose, u64 a_pose, u64 b_pose, u64 ref_pose, const float* weights, u32 i) {
    using V = typename O::V;
    float *out[2], *ref[2];
    const float *a[2], *b[2];
    u32 fa[2], fb[2];
    for (u32 k = 0; k < O::Joints; ++k) {
        out[k] = Element(out_pose, i + k), ref[k] = Element(ref_pose, i + k);
        a[k] = Element(a_pose, i + k), b[k] = Element(b_pose, i + k);
        fa[k] = Flags(a[k]), fb[k] = Flags(b[k]);
    }
    const u32 channels = fa[0] | fb[0];
    if constexpr (O::Joints == 2) {
        if ((channels & 7) != ((fa[1] | fb[1]) & 7)) {
            return false;
        }
    }
    const float *pa[2], *pb[2];
    const V w = O::each(weights);
    const auto lerp = [w](V from, V to) __attribute__((target("avx2"))) { return O::add(O::mul(O::sub(to, from), w), from); };
    const auto take = [&](u32 bit) {
        for (u32 k = 0; k < O::Joints; ++k) {
            pa[k] = fa[k] & bit ? a[k] : ref[k], pb[k] = fb[k] & bit ? b[k] : ref[k];
        }
    };
    if (channels & 1) {
        take(1);
        const V from = O::load(pa, 0);
        O::store(out, 0, O::template blend<8>(lerp(from, O::load(pb, 0)), from));
    }
    if (channels & 2) {
        take(2);
        const V from = O::load(pa, 4);
        V to = O::load(pb, 4);
        to = O::pick(to, O::bits_xor(to, O::all(-0.0f)), O::not_at_least(Dot<O>(to, from), O::all(0.0f)));
        const V q = lerp(from, to);
        const V len = Dot<O>(q, q);
        const V r = O::rsqrt(len);
        const V half = O::mul(r, O::all(-0.5f));
        const V e = O::add(O::mul(O::mul(r, r), len), O::all(-3.0f));
        O::store(out, 4, O::pick(O::set(0.0f, 0.0f, 0.0f, 1.0f), O::mul(O::mul(e, half), q), O::greater(len, O::all(1e-10f))));
    }
    if (channels & 4) {
        take(4);
        const V from = O::load(pa, 8);
        O::store(out, 8, O::template blend<8>(lerp(from, O::load(pb, 8)), from));
    }
    for (u32 k = 0; k < O::Joints; ++k) {
        *reinterpret_cast<u32*>(out[k] + offsetof(Binding::PoseBone, state) / sizeof(float)) = fa[k] | fb[k];
    }
    return true;
}

/// The weight as both functions clamp it: the smaller of it and 1, 0 when it is below 0
ANIM_INLINE float Weight(float weight) {
    return weight < 0.0f ? 0.0f : _mm_cvtss_f32(_mm_min_ss(_mm_set_ss(weight), _mm_set_ss(1.0f)));
}
__attribute__((target("avx2"))) inline void AdditiveAll(u64 out, u64 a, u64 b, u64 ref, float weight, u32 count) {
    const float w = Weight(weight);
    u32 i = 0;
    while (i + 2 <= count) {
        if (!Additive<Two>(out, a, b, ref, w, i)) {
            Additive<One>(out, a, b, ref, w, i), Additive<One>(out, a, b, ref, w, i + 1);
        }
        i += 2;
    }
    if (i < count) {
        Additive<One>(out, a, b, ref, w, i);
    }
    _mm256_zeroupper(); // (the game never clears the upper halves itself, and old SSE code pays for them)
}
__attribute__((target("avx2"))) inline void DifferenceAll(u64 out, u64 v, u64 b, u64 ref, float weight, u32 count) {
    const float w = Weight(weight);
    u32 i = 0;
    while (i + 2 <= count) {
        if (!Difference<Two>(out, v, b, ref, w, i)) {
            Difference<One>(out, v, b, ref, w, i), Difference<One>(out, v, b, ref, w, i + 1);
        }
        i += 2;
    }
    if (i < count) {
        Difference<One>(out, v, b, ref, w, i);
    }
    _mm256_zeroupper(); // (the game never clears the upper halves itself, and old SSE code pays for them)
}

/// 0x01cab800's loop: one weight for all joints (no number gives 1)
__attribute__((target("avx2"))) inline void MixAll(u64 out, u64 a, u64 b, u64 ref, float weight, u32 count) {
    const float one = Weight(weight);
    const float w[2] = {one, one};
    u32 i = 0;
    while (i + 2 <= count) {
        if (!Mix<Two>(out, a, b, ref, w, i)) {
            Mix<One>(out, a, b, ref, w, i), Mix<One>(out, a, b, ref, w, i + 1);
        }
        i += 2;
    }
    if (i < count) {
        Mix<One>(out, a, b, ref, w, i);
    }
    _mm256_zeroupper();
}
/// 0x01cc8510's loop: each joint its own weight, below 0 is 0, 1 and more is 1 (no number stays none)
__attribute__((target("avx2"))) inline void MixEach(u64 out, u64 a, u64 b, u64 ref, const float* weights, u32 count) {
    const auto clamp = [](float v) { return 0.0f > v ? 0.0f : v >= 1.0f ? 1.0f : v; };
    u32 i = 0;
    while (i + 2 <= count) {
        const float w[2] = {clamp(weights[i]), clamp(weights[i + 1])};
        if (!Mix<Two>(out, a, b, ref, w, i)) {
            Mix<One>(out, a, b, ref, w, i), Mix<One>(out, a, b, ref, w + 1, i + 1);
        }
        i += 2;
    }
    if (i < count) {
        const float w = clamp(weights[i]);
        Mix<One>(out, a, b, ref, &w, i);
    }
    _mm256_zeroupper();
}

#undef ANIM_INLINE
} // namespace Core::NewEngine::AnimWork::Pose
