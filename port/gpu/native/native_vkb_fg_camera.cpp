// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "native/native_vkb_fg_camera.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>
#include <nlohmann/json.hpp>

#include "native/native_vkb_aa.h"
#include "native/native_vkb_dlss_glue.h"

namespace Core::Vkb::FgCamera {
namespace {

using M4 = std::array<float, 16>; ///< row-major, row vectors: v' = v * M

M4 Load(u64 address) {
    M4 m;
    std::memcpy(m.data(), reinterpret_cast<const void*>(address), sizeof(m));
    return m;
}

M4 Mul(const M4& a, const M4& b) {
    M4 r{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            double s = 0.0;
            for (int k = 0; k < 4; ++k) {
                s += static_cast<double>(a[i * 4 + k]) * b[k * 4 + j];
            }
            r[i * 4 + j] = static_cast<float>(s);
        }
    }
    return r;
}

/// Gauss-Jordan with partial pivoting in double; false when singular
bool Inverse(const M4& m, M4& out) {
    double a[4][8];
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            a[i][j] = m[i * 4 + j];
            a[i][j + 4] = i == j ? 1.0 : 0.0;
        }
    }
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int r = c + 1; r < 4; ++r) {
            if (std::fabs(a[r][c]) > std::fabs(a[p][c])) {
                p = r;
            }
        }
        if (std::fabs(a[p][c]) < 1e-12) {
            return false;
        }
        if (p != c) {
            for (int j = 0; j < 8; ++j) {
                std::swap(a[p][j], a[c][j]);
            }
        }
        const double d = a[c][c];
        for (int j = 0; j < 8; ++j) {
            a[c][j] /= d;
        }
        for (int r = 0; r < 4; ++r) {
            if (r != c && a[r][c] != 0.0) {
                const double f = a[r][c];
                for (int j = 0; j < 8; ++j) {
                    a[r][j] -= f * a[c][j];
                }
            }
        }
    }
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            out[i * 4 + j] = static_cast<float>(a[i][j + 4]);
        }
    }
    return true;
}

void Put(float (&to)[4][4], const M4& m) {
    std::memcpy(to, m.data(), sizeof(to));
}

bool Unit3(const float* in, float (&out)[3]) {
    const float l = std::sqrt(in[0] * in[0] + in[1] * in[1] + in[2] * in[2]);
    if (!(l > 1e-6f)) {
        return false;
    }
    out[0] = in[0] / l, out[1] = in[1] / l, out[2] = in[2] / l;
    return true;
}

// render thread only
struct Noted {
    M4 view{}, proj{}, view_proj{}, world{};
    M4 proj_jittered{}, view_proj_jittered{}; // + 0x40 / + 0x80, for the dump only
    u64 record = 0;
    bool valid = false;
};
Noted noted;
// the dump of the last refused and the last taken camera (report only)
std::mutex dump_mutex;
Noted dump_refused, dump_taken;
const char* dump_refused_why = "";
void Dump(const Noted& n, bool refused, const char* why) {
    std::scoped_lock lock{dump_mutex};
    (refused ? dump_refused : dump_taken) = n;
    if (refused) {
        dump_refused_why = why;
    }
}
M4 prev_view_proj{};
bool have_prev = false;

std::atomic<u64> c_noted{0}, c_other_views{0}, c_taken{0}, c_none{0}, c_check_failed{0}, c_singular{0}, c_projection_unknown{0}, c_cuts{0},
    c_far_infinite{0}, c_forward_flipped{0};
// the last frame's values (relaxed: read by the report)
std::atomic<float> last_near{0.f}, last_far{0.f}, last_fov_deg{0.f}, last_aspect{0.f}, last_vp_error{0.f}, worst_vp_error{0.f}, last_vp_error_rows012{0.f};
std::atomic<bool> last_inverted{false};

/// The camera is read for DLSS or FSR frame generation and for the AAs (FSR 3.1 / FSR 4 take its near, far and field of view)
bool Wanted() {
    return Core::Vkb::DlssGlue::AnyFgWanted() || Core::Vkb::Aa::On();
}
} // namespace

void NoteView(u64 view) {
    if (!Wanted() || view == 0) {
        return;
    }
    const u64 object = *reinterpret_cast<const u64*>(view + 0x290);
    if (object == 0 || *reinterpret_cast<const u32*>(object + 0x40) != 0) {
        c_other_views.fetch_add(1, std::memory_order_relaxed);
        return; // not the main view (kind 0): shadow, reflection or secondary views
    }
    noted.view = Load(view + 0x00);       // world -> view
    // + 0x190 is the view-projection and + 0x1d0 the projection (both without the TAA jitter; + 0x40 / + 0x80 the same pair with it): the dump of
    // 2026-12-08 showed + 0x190 = + 0x00 x + 0x1d0, and + 0x1d0 a plain perspective. The earlier reading (the other way round) passed only on frames
    // whose view is the identity, where the two are equal.
    noted.proj = Load(view + 0x1d0);      // view -> clip, without the TAA jitter
    noted.view_proj = Load(view + 0x190); // world -> clip, without the TAA jitter
    noted.world = Load(view + 0x210);     // the camera's world matrix: rows right, up, back, position
    noted.proj_jittered = Load(view + 0x80);
    noted.view_proj_jittered = Load(view + 0x40);
    noted.record = view;
    noted.valid = true;
    c_noted.fetch_add(1, std::memory_order_relaxed);
}

namespace {
bool Fill(bool cut, Camera& out, bool& depth_inverted) {
    if (!noted.valid) {
        c_none.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    noted.valid = false;
    Noted n = noted;
    const Noted as_read = noted;
    // The view-projection is the view times the unjittered projection (row vectors), made here; the record's own (+ 0x190) is only checked against it
    // (check_failed: a count, ~0 expected since the + 0x190 / + 0x1d0 swap was found)
    const M4 product = Mul(n.view, n.proj);
    float scale = 1.f, error = 0.f, error_rows012 = 0.f;
    for (int i = 0; i < 16; ++i) {
        scale = std::max(scale, std::fabs(n.view_proj[i]));
        error = std::max(error, std::fabs(product[i] - n.view_proj[i]));
        if (i < 12) {
            error_rows012 = std::max(error_rows012, std::fabs(product[i] - n.view_proj[i]));
        }
    }
    error /= scale;
    last_vp_error.store(error, std::memory_order_relaxed);
    last_vp_error_rows012.store(error_rows012 / scale, std::memory_order_relaxed); // ~0 with a large error: + 0x1d0 differs only in translation (camera-relative)
    if (error > worst_vp_error.load(std::memory_order_relaxed)) {
        worst_vp_error.store(error, std::memory_order_relaxed);
    }
    if (!(error < 1e-3f)) {
        c_check_failed.fetch_add(1, std::memory_order_relaxed); // the record's VP differs (a count, no longer a refusal)
    }
    n.view_proj = product;
    // a perspective projection for row vectors: w = s * z (s = +-1, column 3 = 0, 0, s, 0); ndc depth = A + B / d at view distance d = s * z
    const M4& p = n.proj;
    const float s = p[11];
    if (std::fabs(std::fabs(s) - 1.f) > 1e-3f || std::fabs(p[3]) > 1e-4f || std::fabs(p[7]) > 1e-4f || std::fabs(p[15]) > 1e-4f || p[0] == 0.f || p[5] == 0.f) {
        c_projection_unknown.fetch_add(1, std::memory_order_relaxed);
        Dump(as_read, true, "projection shape");
        have_prev = false;
        return false;
    }
    const double A = static_cast<double>(s) * p[10], B = p[14];
    // depth 0 at d0, depth 1 at d1 (no plane: infinite)
    const double d0 = A != 0.0 ? -B / A : INFINITY, d1 = A != 1.0 ? B / (1.0 - A) : INFINITY;
    if (!(d0 > 0.0) || !(d1 > 0.0)) {
        c_projection_unknown.fetch_add(1, std::memory_order_relaxed);
        Dump(as_read, true, "depth planes");
        have_prev = false;
        return false;
    }
    const bool inverted = d1 < d0; // depth 1 is near
    const double near_d = std::min(d0, d1), far_d = std::max(d0, d1);
    if (std::isinf(far_d)) {
        c_far_infinite.fetch_add(1, std::memory_order_relaxed);
    }
    M4 inv_proj, inv_vp;
    if (!Inverse(n.proj, inv_proj) || !Inverse(n.view_proj, inv_vp)) {
        c_singular.fetch_add(1, std::memory_order_relaxed);
        have_prev = false;
        return false;
    }
    if (cut) {
        c_cuts.fetch_add(1, std::memory_order_relaxed);
    }
    const M4 prev = cut || !have_prev ? n.view_proj : prev_view_proj;
    M4 inv_prev;
    if (!Inverse(prev, inv_prev)) {
        inv_prev = inv_vp;
    }
    Put(out.view_to_clip, n.proj);
    Put(out.clip_to_view, inv_proj);
    Put(out.clip_to_prev_clip, Mul(inv_vp, prev));      // clip -> world (this frame) -> clip (the frame before)
    Put(out.prev_clip_to_clip, Mul(inv_prev, n.view_proj));
    const float* w = n.world.data();
    const float back[3] = {w[8], w[9], w[10]};
    float fwd[3];
    if (!Unit3(w, out.right) || !Unit3(w + 4, out.up) || !Unit3(back, fwd)) {
        c_singular.fetch_add(1, std::memory_order_relaxed);
        have_prev = false;
        return false;
    }
    out.forward[0] = -fwd[0], out.forward[1] = -fwd[1], out.forward[2] = -fwd[2]; // the camera looks down minus row 2 (the record's + 0x2a0)
    out.position[0] = w[12], out.position[1] = w[13], out.position[2] = w[14];
    // the check of that reading: a point ahead of the camera has a positive distance (s * view z)
    const float* v = n.view.data();
    const float ahead[3] = {out.position[0] + out.forward[0], out.position[1] + out.forward[1], out.position[2] + out.forward[2]};
    const float vz = ahead[0] * v[2] + ahead[1] * v[6] + ahead[2] * v[10] + v[14];
    if (!(s * vz > 0.f)) {
        c_forward_flipped.fetch_add(1, std::memory_order_relaxed);
        out.forward[0] = -out.forward[0], out.forward[1] = -out.forward[1], out.forward[2] = -out.forward[2];
    }
    out.near_plane = static_cast<float>(near_d);
    out.far_plane = std::isinf(far_d) ? 1.0e7f : static_cast<float>(far_d);
    out.fov = 2.f * std::atan(1.f / std::fabs(p[5]));
    out.aspect = std::fabs(p[5] / p[0]);
    depth_inverted = inverted;
    prev_view_proj = n.view_proj;
    have_prev = true;
    last_near.store(out.near_plane, std::memory_order_relaxed);
    last_far.store(out.far_plane, std::memory_order_relaxed);
    last_fov_deg.store(out.fov * 57.29578f, std::memory_order_relaxed);
    last_aspect.store(out.aspect, std::memory_order_relaxed);
    last_inverted.store(inverted, std::memory_order_relaxed);
    c_taken.fetch_add(1, std::memory_order_relaxed);
    Dump(as_read, false, "");
    return true;
}
} // namespace

std::shared_ptr<const Frame> Take(bool cut) {
    if (!Wanted()) {
        return nullptr;
    }
    auto frame = std::make_shared<Frame>();
    if (!Fill(cut, frame->camera, frame->depth_inverted)) {
        return nullptr;
    }
    return frame;
}

nlohmann::json Report() {
    return {{"noted", c_noted.load()},
            {"other_views", c_other_views.load()},
            {"taken", c_taken.load()},
            {"none", c_none.load()},
            {"check_failed", c_check_failed.load()},
            {"projection_unknown", c_projection_unknown.load()},
            {"singular", c_singular.load()},
            {"cuts", c_cuts.load()},
            {"far_infinite", c_far_infinite.load()},
            {"forward_flipped", c_forward_flipped.load()},
            {"vp_error", last_vp_error.load()},
            {"vp_error_worst", worst_vp_error.load()},
            {"vp_error_rows012", last_vp_error_rows012.load()},
            {"near", last_near.load()},
            {"far", last_far.load()},
            {"fov_deg", last_fov_deg.load()},
            {"aspect", last_aspect.load()},
            {"depth_inverted", last_inverted.load()},
            {"dump", [] {
                 // the matrices as read from the view record (row-major, 16 floats each)
                 const auto one = [](const Noted& n) {
                     return nlohmann::json{{"record", n.record},          {"view_00", n.view},       {"proj_1d0", n.proj},
                                           {"view_proj_190", n.view_proj}, {"world_210", n.world},    {"proj_jit_80", n.proj_jittered},
                                           {"view_proj_jit_40", n.view_proj_jittered}};
                 };
                 std::scoped_lock lock{dump_mutex};
                 return nlohmann::json{{"refused_why", dump_refused_why}, {"refused", one(dump_refused)}, {"taken", one(dump_taken)}};
             }()}};
}

} // namespace Core::Vkb::FgCamera
