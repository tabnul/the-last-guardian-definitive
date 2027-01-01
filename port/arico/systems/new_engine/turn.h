// SPDX-License-Identifier: GPL-2.0-or-later
// A vector turned by a quaternion as the game does it (0x01272150), split in what depends on the quaternion only (with its division) and what a vector costs: whoever turns several vectors by the
// same quaternion pays the first part once. The same operations in the same order on each lane, so the same bits. A joint is 0x40 bytes: place + 0, turn + 0x10, scale + 0x20, flags + 0x30.

#pragma once

#include <bit>

#include "arico/systems/new_engine/anim_pose.h"

namespace Core::NewEngine::Turns {

#define TURN_INLINE __attribute__((always_inline, target("avx2"))) inline

using V = __m128;
using One = AnimWork::Pose::One;

struct Turn {
    V a, b, d, inverse;
};
struct alignas(16) Joint {
    V place, turn, scale;
    u64 flags, pad;
};
static_assert(sizeof(Joint) == 0x40);

template <int X, int Y, int Z>
TURN_INLINE V Lanes(V v) {
    return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, Z, Y, X));
}
TURN_INLINE V Conjugate(V q) {
    return _mm_xor_ps(q, _mm_setr_ps(-0.0f, -0.0f, -0.0f, 0.0f));
}
TURN_INLINE V WithW(V xyz, V w) { ///< x, y, z of the first, w of the second
    return _mm_blend_ps(xyz, w, 8);
}
/// q = (x, y, z, w): out.x = (((w*y + z*x) * vz + (y*x - w*z) * vy) * 2 + ((w*w - z*z) + (x*x - y*y)) * vx) / ((y*y + x*x) + (z*z + w*w)), y and z alike
TURN_INLINE Turn Make(V q) {
    const V sq = _mm_mul_ps(q, q), w = _mm_shuffle_ps(q, q, 0xff);
    const V zx_yx_zx = _mm_mul_ps(Lanes<2, 1, 2>(q), Lanes<0, 0, 0>(q)), wy_wz_wy = _mm_mul_ps(w, Lanes<1, 2, 1>(q));
    const V yx_zy_zy = _mm_mul_ps(Lanes<1, 2, 2>(q), Lanes<0, 1, 1>(q)), wz_wx_wx = _mm_mul_ps(w, Lanes<2, 0, 0>(q));
    const V xx = sq, yy = _mm_movehdup_ps(sq), zz = _mm_movehl_ps(sq, sq), ww = _mm_shuffle_ps(sq, sq, 0xff);
    const V c = _mm_sub_ss(ww, zz), e = _mm_sub_ss(xx, yy), xy = _mm_add_ss(yy, xx), zw = _mm_add_ss(zz, ww);
    Turn t;
    t.a = _mm_add_ps(zx_yx_zx, _mm_xor_ps(wy_wz_wy, _mm_setr_ps(0.0f, 0.0f, -0.0f, 0.0f)));
    t.b = _mm_add_ps(yx_zy_zy, _mm_xor_ps(wz_wx_wx, _mm_setr_ps(-0.0f, -0.0f, 0.0f, 0.0f)));
    t.d = _mm_insert_ps(_mm_insert_ps(_mm_add_ss(c, e), _mm_sub_ss(c, e), 0x10), _mm_sub_ss(zw, xy), 0x20);
    const V inverse = _mm_div_ss(_mm_set_ss(1.0f), _mm_add_ss(xy, zw));
    t.inverse = _mm_shuffle_ps(inverse, inverse, 0);
    return t;
}
TURN_INLINE V Apply(const Turn& t, V v) { ///< (w is the vector's)
    const V s = _mm_add_ps(_mm_mul_ps(t.a, Lanes<2, 0, 0>(v)), _mm_mul_ps(t.b, Lanes<1, 2, 1>(v)));
    return WithW(_mm_mul_ps(_mm_add_ps(_mm_add_ps(s, s), _mm_mul_ps(t.d, v)), t.inverse), v);
}
TURN_INLINE V Multiply(V a, V b) {
    return AnimWork::Pose::QuatMultiply<One>(a, b);
}
TURN_INLINE V Load(u64 at) {
    return _mm_loadu_ps(reinterpret_cast<const float*>(at));
}
/// ((y*y + x*x) + (z*z + w*w)); the quaternion divided by its length with one step of Newton, (0, 0, 0, 1) when it has none
TURN_INLINE V Normal(V q) {
    const V sq = _mm_mul_ps(q, q);
    const V length = _mm_add_ss(_mm_add_ss(_mm_movehdup_ps(sq), sq), _mm_add_ss(_mm_movehl_ps(sq, sq), _mm_shuffle_ps(sq, sq, 0xff)));
    if (!_mm_ucomigt_ss(length, _mm_set_ss(std::bit_cast<float>(0x2edbe6feu)))) { // (1e-10, one bit less than the literal)
        return _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    }
    const V r = _mm_rsqrt_ss(length);
    const V s = _mm_mul_ss(_mm_add_ss(_mm_mul_ss(_mm_mul_ss(r, r), length), _mm_set_ss(-3.0f)), _mm_mul_ss(r, _mm_set_ss(-0.5f)));
    return _mm_mul_ps(_mm_shuffle_ps(s, s, 0), q);
}
/// A joint's place in the model from its parent's and its own beside it (0x01cd4590)
TURN_INLINE Joint Below(const Joint& parent, const Turn& turn, const Joint& beside) {
    Joint j;
    j.place = WithW(_mm_add_ps(parent.place, Apply(turn, beside.place)), parent.place);
    j.turn = Multiply(parent.turn, beside.turn);
    j.scale = WithW(_mm_mul_ps(beside.scale, parent.scale), parent.scale);
    j.flags = 7, j.pad = 0;
    return j;
}

} // namespace Core::NewEngine::Turns
