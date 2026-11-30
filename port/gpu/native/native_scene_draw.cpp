// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A1: the scene-to-frame snapshot (SceneDraw) done by our code. Written from the engine's code read in Ghidra (asm
// and decompile side by side, float order traced from the asm; no decompiler output copied). Off with TLG_LEGACY_SCENE_DRAW=1, per part
// with TLG_SCENE_DRAW_OFF=task,body.

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <immintrin.h>
#include <string_view>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/native_guest.h"
#include "native/native_scene_draw.h"

namespace Core::NativeSceneDraw {
using namespace Core::NativeGuest;
namespace {
bool Off(const char* part) {
    static const char* legacy = std::getenv("TLG_LEGACY_SCENE_DRAW");
    static const char* parts = std::getenv("TLG_SCENE_DRAW_OFF");
    return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, part) != nullptr);
}
std::atomic<u64> task_runs{0}, body_runs{0}, views{0}, main_views{0}, extra_views{0}, spawners_stepped{0}, wind_sources{0};
float Neg(float x) {
    return -x;
}
u64 AlignUp16(u64 x) {
    return (x + 15) & ~u64{15};
}
void AddLight(u64 v, u64 l);
/// One light into a view record: ours (level 2), or the engine's 0x01e01fe0 with TLG_SCENE_DRAW_OFF=lights.
void LightCall(u64 v, u64 l) {
    if (Off("lights")) {
        CallA(0x01e01fe0, v, l);
    } else {
        AddLight(v, l);
    }
}
} // namespace

// ===== part 1: head, skin records, extra views (01e15db0 .. 1e16844) =====
namespace {
constexpr u64 ViewStride = 0xa60, ViewBase = 0x5d0;
using BatchFn = void(PS4_SYSV_ABI*)(u64, u64, u64, u64, float);
/// FrameData_BuildBatches 0x01e05330 for each 16-byte entry of a draw list (count read once): (fd, 0, object, 0, xmm0 = 0).
void AddBatches(u64 fd, u64 list, u32 n) {
    for (u32 i = 0; i < n; ++i) {
        reinterpret_cast<BatchFn>(Global(0x01e05330))(fd, 0, R<u64>(list + 16ull * i), 0, 0.f);
    }
}
/// The 64 bytes at 0x069b1700 (a default 4x4 matrix) into a view record field.
void DefaultMatrix(u64 at) {
    std::memcpy(reinterpret_cast<void*>(at), reinterpret_cast<const void*>(Global(0x069b1700)), 64);
}
/// The scene's spin lock (scene + 0): 0 -> 1; the engine waits 100 us PS4 timer steps between tries, ours backs off.
void SceneLock(u64 scene) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(scene));
    u32 tries = 0;
    for (u32 free = 0; !lock.compare_exchange_strong(free, 1u); free = 0) {
        Backoff(tries);
    }
}
/// A view's extra record (view + 0x5b0, e.g. a reflection or second eye): a copy of the current record's head, default matrices, its
/// own lights and batches; the current record pointer comes back after it.
void ExtraView(u64 fd, u64 view, u64 extra) {
    const u64 cur = R<u64>(fd + 0x31e20);
    W<u64>(fd + 0x31e28, cur);
    const u32 n = R<u32>(fd + 0x29dd0);
    W<u32>(fd + 0x29dd0, n + 1);
    const u64 rec = fd + ViewBase + ViewStride * n;
    std::memcpy(reinterpret_cast<void*>(rec), reinterpret_cast<const void*>(cur), 0xc0);
    std::memcpy(reinterpret_cast<void*>(rec + 0x140), reinterpret_cast<const void*>(R<u64>(fd + 0x31e28) + 0x140), 16);
    DefaultMatrix(rec + 0xc0);
    const u64 src = R<u64>(fd + 0x31e28);
    std::memcpy(reinterpret_cast<void*>(rec + 0x2a0), reinterpret_cast<const void*>(src + 0x2a0), 16);
    W<u64>(rec + 0x290, R<u64>(src + 0x290));
    SwapRef(rec + 0x298, R<u64>(src + 0x298));
    W<u64>(rec + 0x410, 0);
    W<u32>(rec + 0xa40, 0x504);
    DefaultMatrix(rec + 0x150);
    W<u64>(R<u64>(fd + 0x31e28) + 0x7a0, rec);
    W<u64>(fd + 0x31e20, rec);
    W<u8>(rec + 0xa50, R<u8>(extra + 0x5c0));
    LightCall(R<u64>(fd + 0x31e20), R<u64>(R<u64>(extra + 0x198)));
    AddBatches(fd, R<u64>(extra + 0x1b0), R<u32>(extra + 0x1b8));
    W<u64>(fd + 0x31e20, R<u64>(fd + 0x31e28));
    W<u64>(fd + 0x31e28, 0);
}
} // namespace

// ===== part 2: main view loop (1e16890 .. 1e195a6) =====
namespace {
struct M4 {
    float m[4][4];
};
M4 LoadM4(u64 at) {
    M4 r;
    std::memcpy(&r, reinterpret_cast<const void*>(at), 64);
    return r;
}
void StoreM4(u64 at, const M4& v) {
    std::memcpy(reinterpret_cast<void*>(at), &v, 64);
}
/// The engine's row-times-matrix sum: (a1 b1 + a0 b0) + (a2 b2 + a3 b3) per column (the order of its inlined 4x4 product).
float RowP(const float* a, const M4& b, int k) {
    return (a[1] * b.m[1][k] + a[0] * b.m[0][k]) + (a[2] * b.m[2][k] + a[3] * b.m[3][k]);
}
/// The other order seen for some rows: (a0 b0 + a3 b3) + (a1 b1 + a2 b2).
float RowQ(const float* a, const M4& b, int k) {
    return (a[0] * b.m[0][k] + a[3] * b.m[3][k]) + (a[1] * b.m[1][k] + a[2] * b.m[2][k]);
}
M4 MulP(const M4& a, const M4& b) {
    M4 r;
    for (int i = 0; i < 4; ++i) {
        for (int k = 0; k < 4; ++k) {
            r.m[i][k] = RowP(a.m[i], b, k);
        }
    }
    return r;
}
/// sqrt as the engine writes it (rsqrtss + one Newton step), 0 for 0.
float EngLen(float sq) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
    const float v = (((y * y) * sq) + -3.0f) * ((y * -0.5f) * sq);
    return sq == 0.f ? 0.f : v;
}
float LenRow3(u64 at) {
    const float x = R<float>(at), y = R<float>(at + 4), z = R<float>(at + 8);
    return EngLen((y * y + x * x) + z * z);
}
/// The engine's 4x4 inverse by cofactors (|det| <= 1e-5 or NaN: the default matrix 0x069b1700). Rows a, b, c, d of `e`.
M4 Inverse4(const M4& e) {
    const float *a = e.m[0], *b = e.m[1], *c = e.m[2], *d = e.m[3];
    const float t389 = b[3] * a[2] - b[2] * a[3];
    const float t392 = c[3] * a[2] - c[2] * a[3];
    const float t395 = a[2] * d[3] - d[2] * a[3];
    const float t398 = c[3] * b[2] - c[2] * b[3];
    const float t401 = b[2] * d[3] - d[2] * b[3];
    const float t404 = c[2] * d[3] - d[2] * c[3];
    const float t421 = ((b[1] * t404) - (c[1] * t401)) + (d[1] * t398);
    const float t422 = ((d[1] * t392) - (c[1] * t395)) + (a[1] * t404);
    const float t423 = ((d[1] * t389) - (b[1] * t395)) + (a[1] * t401);
    const float t424 = ((c[1] * t389) - (b[1] * t392)) + (a[1] * t398);
    const float p = (t423 * c[0]) + (t421 * a[0]);
    const float q = (t424 * d[0]) + (t422 * b[0]);
    const float det = p - q;
    const float absdet = 0.f < det ? det : (q - p);
    if (!(absdet > 1e-5f)) {
        return LoadM4(Global(0x069b1700));
    }
    const float t441 = b[1] * a[0] - a[1] * b[0];
    const float t445 = c[1] * a[0] - c[0] * a[1];
    const float t447 = d[1] * a[0] - d[0] * a[1];
    const float t450 = b[0] * c[1] - c[0] * b[1];
    const float t453 = b[0] * d[1] - d[0] * b[1];
    const float t456 = c[0] * d[1] - d[0] * c[1];
    const float inv = 1.0f / det, ninv = -inv;
    M4 r;
    r.m[0][0] = inv * t421;
    r.m[0][1] = ninv * t422;
    r.m[0][2] = inv * t423;
    r.m[0][3] = ninv * t424;
    r.m[1][0] = (((b[0] * t404) - (c[0] * t401)) + (d[0] * t398)) * ninv;
    r.m[1][1] = (((a[0] * t404) - (c[0] * t395)) + (d[0] * t392)) * inv;
    r.m[1][2] = (((a[0] * t401) - (b[0] * t395)) + (d[0] * t389)) * ninv;
    r.m[1][3] = (((a[0] * t398) - (b[0] * t392)) + (c[0] * t389)) * inv;
    r.m[2][0] = inv * (((t456 * b[3]) + (t450 * d[3])) - (t453 * c[3]));
    r.m[2][1] = (((t456 * a[3]) + (t445 * d[3])) - (t447 * c[3])) * ninv;
    r.m[2][2] = inv * (((t453 * a[3]) + (t441 * d[3])) - (t447 * b[3]));
    r.m[2][3] = (((t450 * a[3]) + (t441 * c[3])) - (t445 * b[3])) * ninv;
    r.m[3][0] = (((t456 * b[2]) + (t450 * d[2])) - (t453 * c[2])) * ninv;
    r.m[3][1] = inv * (((t456 * a[2]) + (t445 * d[2])) - (t447 * c[2]));
    r.m[3][2] = (((t453 * a[2]) + (t441 * d[2])) - (t447 * b[2])) * ninv;
    r.m[3][3] = inv * (((t450 * a[2]) + (t441 * c[2])) - (t445 * b[2]));
    return r;
}
/// One cascade-split record (main view node `n`, 0x50..0xd0 two matrices): view = node matrix A (0x50) times B (0x90) into + 0x40, the
/// camera position from A's last row, default matrices, the slot under the parent record (+ 0x7a8, count + 0xa49).
void SplitView(u64 fd, u64 n, u32 flags, u32 mask) {
    const u64 cur = R<u64>(fd + 0x31e20);
    W<u64>(fd + 0x31e28, cur);
    const u32 idx = R<u32>(fd + 0x29dd0);
    W<u32>(fd + 0x29dd0, idx + 1);
    const u64 rec = fd + ViewBase + ViewStride * idx;
    std::memcpy(reinterpret_cast<void*>(rec), reinterpret_cast<const void*>(n + 0x50), 0x40);
    std::memcpy(reinterpret_cast<void*>(rec + 0x80), reinterpret_cast<const void*>(n + 0x90), 0x40);
    const float a = R<float>(n + 0x80), b = Neg(R<float>(n + 0x84)), c = R<float>(n + 0x88);
    W<float>(rec + 0x140, ((b * R<float>(n + 0x54)) - a * R<float>(n + 0x50)) - c * R<float>(n + 0x58));
    W<float>(rec + 0x144, ((b * R<float>(n + 0x64)) - a * R<float>(n + 0x60)) - c * R<float>(n + 0x68));
    W<float>(rec + 0x148, ((b * R<float>(n + 0x74)) - a * R<float>(n + 0x70)) - c * R<float>(n + 0x78));
    W<u32>(rec + 0x14c, 0x3f800000u);
    DefaultMatrix(rec + 0xc0);
    SwapRef(rec + 0x298, 0); // exchange with 0, the old one released
    W<u64>(rec + 0x290, 0);
    W<u64>(rec + 0x410, 0);
    W<u32>(rec + 0xa40, flags);
    DefaultMatrix(rec + 0x150);
    StoreM4(rec + 0x40, MulP(LoadM4(n + 0x50), LoadM4(n + 0x90)));
    const u64 parent = R<u64>(fd + 0x31e28);
    W<u32>(rec + 0x794, R<u8>(parent + 0xa49));
    W<u64>(rec + 0x798, parent);
    W<u64>(parent + 0x7a8 + 8ull * R<u8>(parent + 0xa49), rec);
    W<u8>(parent + 0xa49, R<u8>(parent + 0xa49) + 1);
    W<u64>(fd + 0x31e20, rec);
    const u64 list = R<u64>(n + 0x1b0);
    const u32 count = R<u32>(n + 0x1b8);
    for (u32 i = 0; i < count; ++i) {
        reinterpret_cast<BatchFn>(Global(0x01e05330))(fd, 0, R<u64>(list + 16ull * i), mask, 0.f);
    }
    W<u64>(fd + 0x31e20, R<u64>(fd + 0x31e28));
    W<u64>(fd + 0x31e28, 0);
}
/// Triangle corners of a mesh piece (`o`: matrix rows + 0x190..0x1c0, vertices + 0x248 (16 B), triangles + 0x278 (16 B: 3 indices),
/// count + 0x280) into `out` (3 x 16 B per triangle); returns the next free byte.
u64 TransformTriangles(u64 o, u64 out) {
    const u32 tris = R<u32>(o + 0x280);
    const u64 idx = R<u64>(o + 0x278);
    float r0[4], r1[4], r2[4], r3[4];
    for (u32 t = 0; t < tris; ++t) {
        for (u32 j = 0; j < 3; ++j) {
            const u64 vtx = R<u64>(o + 0x248) + 16ull * static_cast<u64>(static_cast<s64>(R<s32>(idx + 16ull * t + 4 * j)));
            std::memcpy(r0, reinterpret_cast<const void*>(o + 0x190), 16);
            std::memcpy(r1, reinterpret_cast<const void*>(o + 0x1a0), 16);
            std::memcpy(r2, reinterpret_cast<const void*>(o + 0x1b0), 16);
            std::memcpy(r3, reinterpret_cast<const void*>(o + 0x1c0), 16);
            const float x = R<float>(vtx), y = R<float>(vtx + 4), z = R<float>(vtx + 8), w = R<float>(vtx + 12);
            for (u32 k = 0; k < 4; ++k) {
                W<float>(out + 4 * k, (y * r1[k] + x * r0[k]) + (z * r2[k] + w * r3[k]));
            }
            out += 16;
        }
    }
    return out;
}
/// A decal of a decal group (`e`): its 0x140-byte frame record (material id, cos of the fade angle, look values, colour, the world matrix
/// O * S * G, its product with the view and the inverse, the projector axes) appended to the view's decal list (+ 0x6a0).
void DecalRecord(u64 fd, u64 g, u64 e) {
    const u64 d = AlignUp16(R<u64>(fd + 0x5b8));
    W<u64>(fd + 0x5b8, d + 0x140);
    W<u32>(fd + 0x29ddc, R<u32>(fd + 0x29ddc) + 1);
    W<u32>(d, R<u64>(e + 0x28) != 0 ? R<u32>(R<u64>(e + 0x28) + 0x16c) : 0u);
    alignas(16) float rot[16], o[16], pos[4] = {R<float>(e + 0x34), R<float>(e + 0x38), R<float>(e + 0x3c), 1.0f};
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(0x01275af0))(reinterpret_cast<u64>(rot), R<float>(e + 0x40),
                                                                                       R<float>(e + 0x44), R<float>(e + 0x48));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float, float, float)>(Global(0x012703c0))(
        reinterpret_cast<u64>(o), reinterpret_cast<u64>(rot), reinterpret_cast<u64>(pos), R<float>(e + 0x4c), R<float>(e + 0x50),
        R<float>(e + 0x54));
    // S: the group's inverse scale (row lengths), or the default matrix when the volume is ~0
    const float la = LenRow3(g + 0x70), lb = LenRow3(g + 0x80), lc = LenRow3(g + 0x90);
    const float lcb = lc * lb;
    const float vol = lcb * la;
    M4 s;
    if (std::fabs(vol) > 1e-5f) {
        const float inv = 1.0f / vol;
        const float lba = lb * la;
        s = M4{};
        s.m[0][0] = inv * lcb;
        s.m[1][1] = (lc * la) * inv;
        s.m[2][2] = inv * lba;
        s.m[3][3] = (lc * lba) * inv;
    } else {
        s = LoadM4(Global(0x069b1700));
    }
    M4 om;
    std::memcpy(&om, o, 64);
    const M4 w = MulP(om, MulP(s, LoadM4(g + 0x70)));
    StoreM4(d + 0x40, w);
    const M4 c = LoadM4(R<u64>(fd + 0x31e20) + 0x40);
    M4 ev;
    for (int i = 0; i < 4; ++i) {
        for (int k = 0; k < 4; ++k) {
            ev.m[i][k] = i < 3 ? RowP(w.m[i], c, k) : RowQ(w.m[i], c, k);
        }
    }
    StoreM4(d + 0xc0, ev);
    StoreM4(d + 0x80, Inverse4(ev));
    std::memcpy(reinterpret_cast<void*>(d + 0x100), &w.m[0], 16);
    for (int k = 0; k < 4; ++k) {
        W<float>(d + 0x110 + 4 * k, -w.m[2][k]);
    }
    std::memcpy(reinterpret_cast<void*>(d + 0x120), &w.m[1], 16);
    std::memset(reinterpret_cast<void*>(d + 0x130), 0, 16);
    const u32 flags = R<u32>(e + 0x30);
    const u64 m = R<u64>(e + 0x28);
    W<float>(d + 0x10, reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(0x024bda08))(0.01745329238f * R<float>(e + 0x58), 1, 0));
    W<u32>(d + 0x14, R<u32>((flags & 5) != 0 ? e + 0x60 : m + 0xa0));
    W<u32>(d + 0x18, R<u32>((flags & 6) != 0 ? e + 0x64 : m + 0xa4));
    W<u32>(d + 0x1c, R<u32>((flags & 7) != 0 ? e + 0x68 : m + 0xa8));
    W<u32>(d + 0x20, R<u32>((flags & 8) != 0 ? e + 0x6c : m + 0xac));
    W<u32>(d + 0x24, R<u32>((flags & 9) != 0 ? e + 0x70 : m + 0xb0));
    W<u64>(d + 0x28, 0);
    if ((flags & 0xa) != 0) {
        std::memcpy(reinterpret_cast<void*>(d + 0x30), reinterpret_cast<const void*>(e + 0x80), 16);
    } else {
        const float k = 0.003921568859f; // 1 / 255
        const float ka = k * R<float>(m + 0x9c);
        W<float>(d + 0x30, ka * static_cast<float>(R<u8>(m + 0x9a)));
        W<float>(d + 0x34, static_cast<float>(R<u8>(m + 0x99)) * ka);
        W<float>(d + 0x38, static_cast<float>(R<u8>(m + 0x98)) * ka);
        W<float>(d + 0x3c, static_cast<float>(R<u8>(m + 0x9b)) * k);
    }
    ArrayPush8(R<u64>(fd + 0x31e20) + 0x6a0, d);
}
/// The "Condor" (Trico) body's pin points for the view record: four bones named in the camera's pin table (camera + 0x50 ids, + 0x60
/// values) looked up in Trico's skeleton; a missing one gets (0, 0, 0, -1e9).
void CondorPins(u64 fd) {
    const u64 pins = R<u64>(R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2e0) + 0x2c8);
    for (u32 i = 0; i < 4; ++i) {
        const u32 id = static_cast<u32>(CallA(0x01e45240, Global(0x025a5c7b), CallA(0x01e45080, Global(0x025a5c7b)) & 0xffffffffu, u64{6}, u64{1}));
        const u64 condor = NamedOfClass(id, 0x069ae2e0);
        NameUnref(id);
        u64 bone = 0;
        if (condor != 0) {
            const u64 x = CallA(0x01d73040, condor);
            const u32 key = R<u32>(pins + 0x50 + 4ull * i);
            u32 slot = 0xffff;
            bool found = false;
            if (R<u32>(x + 0x478) != 0) {
                for (u64 node = R<u64>(x + 0x260 + 8ull * (key & 0x3f)); node != 0; node = R<u64>(node + 0x10)) {
                    const u64 q = R<u64>(node);
                    if (static_cast<u32>(q) == key && static_cast<u32>(q >> 32) == key) {
                        slot = R<u16>(node + 8);
                        found = true;
                        break;
                    }
                }
            } else {
                const u32 n = R<u32>(x + 0x240);
                for (u32 k = 0; k < n; ++k) {
                    if (R<u32>(R<u64>(R<u64>(x + 0x238) + 8ull * k) + 0x210) == key) {
                        slot = k & 0xffff;
                        found = true;
                        break;
                    }
                }
            }
            if (found && slot != 0xffff) {
                bone = R<u64>(R<u64>(x + 0x238) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s16>(slot))));
            }
        }
        const u64 at = R<u64>(fd + 0x31e20) + 0x370 + 16ull * i;
        if (bone != 0) {
            W<u64>(at, R<u64>(bone + 0x120));
            W<u32>(at + 8, R<u32>(bone + 0x128));
            W<u32>(at + 12, R<u32>(pins + 0x60 + 4ull * i));
        } else {
            W<u32>(at, 0);
            W<u64>(at + 4, 0);
            W<u32>(at + 12, 0xce6e6b28u);
        }
    }
}
} // namespace
namespace {
/// One main-chain view `p` (scene + 0x1bb28 list): its record (0x01dff9a0), the shadow caster's split records, look values, lights,
/// scene object lists, instanced groups, the 13 batch lists, triangle pieces, decal groups; the first (main) view also gets the scene
/// bounds, the pins on Trico, the debug batches and the probe count.
void MainView(u64 fd, u64 scene, u64 p, u64 main) {
    if (R<u64>(p + 0x138) != 0) {
        CallA(0x01dff9a0, fd, R<u64>(p + 0x138), R<u64>(p + 0x140), u64{R<u32>(p + 0x5b8)});
        W<u32>(R<u64>(fd + 0x31e20) + 0xa4c, R<u32>(p + 0x5bc));
        if (const u64 sh = R<u64>(p + 0x2e8); sh != 0) {
            CallA(0x01e03d00, R<u64>(fd + 0x31e20) + 0x330, sh);
            std::memcpy(reinterpret_cast<void*>(R<u64>(fd + 0x31e20) + 0x7d0), reinterpret_cast<const void*>(p + 0x340), 0x268);
            const u64 sh2 = R<u64>(p + 0x2e8);
            const u32 bits = R<u32>(sh2 + 0x3ac);
            const u32 mask = bits != 0 ? (1u << (bits & 31)) : 0u;
            if (u64 n = R<u64>(p + 0x328); n != 0) {
                const u32 flags = (R<u32>(sh2 + 0x238) & 0x400) * 8 + 0xc;
                for (; n != 0; n = R<u64>(n)) {
                    SplitView(fd, n, flags, mask);
                }
            }
        }
        const u64 cur = R<u64>(fd + 0x31e20);
        const u32 looks = R<u32>(p + 0x320);
        W<u8>(cur + 0xa48, static_cast<u8>(looks));
        for (u32 i = 0; i < looks; ++i) {
            W<u8>(R<u64>(fd + 0x31e20) + 0xa44 + i, R<u8>(p + 0x310 + 4ull * i));
        }
        for (u32 i = 0, n = R<u32>(p + 0x1a0); i < n; ++i) {
            LightCall(R<u64>(fd + 0x31e20), R<u64>(R<u64>(p + 0x198) + 8ull * i));
        }
        for (u32 i = 0, n = R<u32>(scene + 0x258); i < n; ++i) {
            ArrayPush8(R<u64>(fd + 0x31e20) + 0x3b0, R<u64>(R<u64>(scene + 0x250) + 8ull * i));
        }
        for (u32 i = 0, n = R<u32>(scene + 0x2f0); i < n; ++i) {
            ArrayPush8(R<u64>(fd + 0x31e20) + 0x430, R<u64>(R<u64>(scene + 0x2e8) + 8ull * i));
        }
        // instanced groups (scene + 0x1c0): per group its instance records (0x38 B) and one 0x80-byte batch head (0x01e03e40)
        for (u32 i = 0, n = R<u32>(scene + 0x1c8); i < n; ++i) {
            const u64 g = R<u64>(R<u64>(scene + 0x1c0) + 8ull * i);
            const u64 source = R<u64>(R<u64>(g + 0x88) != 0 ? g + 0x88 : g + 0x80);
            const u32 count = R<u32>(g + 0x70);
            const u32 kind = R<u32>(g + 0x50);
            const u64 recs = AlignUp16(R<u64>(fd + 0x5b8));
            W<u64>(fd + 0x5b8, recs + static_cast<u32>(count * 0x38));
            if (count != 0) {
                for (u32 k = 0; k < count; ++k) {
                    W<u64>(recs + 0x38ull * k, 0x3f800000ffffffffull);
                }
                W<u32>(fd + 0x29de4, R<u32>(fd + 0x29de4) + count);
                for (u32 k = 0; k < count; ++k) {
                    const u64 inst = R<u64>(R<u64>(g + 0x68) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k))));
                    const u64 r = recs + 0x38ull * k;
                    const u64 src = R<u64>(inst + 0x50);
                    W<u8>(r + 0x20, R<u8>(inst + 0x58));
                    W<u8>(r + 0x21, R<u8>(src + 0x78));
                    W<u64>(r + 0x18, R<u64>(R<u64>(inst + 0x38) != 0 ? inst + 0x38 : inst + 0x28));
                    W<u64>(r, R<u64>(src + 0x70));
                    W<u64>(r + 8, R<u64>(src + 0x40));
                    W<u32>(r + 0x10, R<u32>(inst + 0x5c));
                    W<u32>(r + 0x14, R<u32>(inst + 0x60));
                    W<u32>(r + 0x24, 0xffffffffu);
                    W<u64>(r + 0x28, 0);
                }
            }
            const u64 head = AlignUp16(R<u64>(fd + 0x5b8));
            W<u64>(fd + 0x5b8, head + 0x80);
            std::memcpy(reinterpret_cast<void*>(head), reinterpret_cast<const void*>(Global(0x025002a0)), 32);
            W<u32>(fd + 0x29dd4, R<u32>(fd + 0x29dd4) + 1);
            ArrayPush8(R<u64>(fd + 0x31e20) + 0x418, head);
            CallA(0x01e03e40, fd, g, R<u64>(fd + 0x31e20), head, u64{0});
            W<u64>(head + 0x20, source);
            W<u64>(head + 0x30, R<u64>(g + 0x90));
            W<u64>(head + 0x38, 0);
            std::memset(reinterpret_cast<void*>(head + 0x48), 0, 16);
            W<u64>(head + 0x58, recs);
            W<u16>(head + 0x64, static_cast<u16>(count));
            W<u32>(head + 0x60, kind);
            W<u16>(head + 0x66, 0);
            W<u64>(head + 0x70, g);
            AddRef(g);
        }
        // the 13 batch lists of the view (p + 0x1b0, 0x18 apart): (fd, list index, object, 0, xmm0 = entry + 8)
        for (u32 l = 0; l < 13; ++l) {
            const u64 list = R<u64>(p + 0x1b0 + 0x18ull * l);
            const u32 n = R<u32>(p + 0x1b8 + 0x18ull * l);
            for (u32 k = 0; k < n; ++k) {
                reinterpret_cast<BatchFn>(Global(0x01e05330))(fd, l, R<u64>(list + 16ull * k), 0, R<float>(list + 16ull * k + 8));
            }
        }
        if (R<u32>(scene + 0x290) != 0) {
            W<u64>(R<u64>(fd + 0x31e20) + 0x458, R<u64>(R<u64>(scene + 0x288)));
        }
        // triangle pieces (p + 0x160, 0x38 B each): a header (main and sub-piece corner counts, corner buffer) and the corners
        for (u32 i = 0, n = R<u32>(p + 0x190); i < n; ++i) {
            const u64 piece = R<u64>(p + 0x160) + 0x38ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)));
            u32 subs = 0;
            for (u32 k = 0, m = R<u32>(piece + 0x20); k < m; ++k) {
                subs += R<u32>(R<u64>(R<u64>(piece + 0x18) + 0x20ull * k + 0x18) + 0x280);
            }
            subs = subs * 3;
            const u64 mainpiece = R<u64>(piece + 0x30);
            const u64 hdr = AlignUp16(R<u64>(fd + 0x5b8));
            W<u64>(fd + 0x5b8, hdr + 0x10);
            const u32 mc = R<u32>(mainpiece + 0x280) * 3;
            W<u32>(hdr, mc);
            W<u32>(hdr + 4, subs);
            const u64 corners = AlignUp16(R<u64>(fd + 0x5b8));
            W<u64>(fd + 0x5b8, corners + static_cast<u32>((mc + subs) << 4));
            W<u64>(hdr + 8, corners);
            u64 out = TransformTriangles(mainpiece, corners);
            const u64 piece2 = R<u64>(p + 0x160) + 0x38ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)));
            for (u32 k = 0, m = R<u32>(piece2 + 0x20); k < m; ++k) {
                out = TransformTriangles(R<u64>(R<u64>(piece2 + 0x18) + 0x20ull * k + 0x18), out);
            }
            ArrayPush8(R<u64>(fd + 0x31e20) + 0x3f8, hdr);
        }
        for (u32 i = 0, n = R<u32>(scene + 0x2c0); i < n; ++i) {
            const u64 o = R<u64>(R<u64>(scene + 0x2b8) + 8ull * i);
            if ((R<u8>(o + 0x2a0) & 8) == 0 && R<u32>(o + 0x21c) != 0) {
                ArrayPush8(R<u64>(fd + 0x31e20) + 0x3c8, o);
            }
        }
        // decal groups (scene + 0x270): under the group lock (0x018721e0, released + 0x24c), one record per decal
        for (u32 i = 0, n = R<u32>(scene + 0x278); i < n; ++i) {
            const u64 g = R<u64>(R<u64>(scene + 0x270) + 8ull * i);
            CallA(0x018721e0, g + 0x238);
            for (u32 k = 0, m = R<u32>(g + 0x240); k < m; ++k) {
                const u64 e = R<u64>(R<u64>(g + 0x238) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k))));
                if (e == 0) {
                    continue;
                }
                AddRef(e);
                DecalRecord(fd, g, e);
                Release(e);
            }
            u32 held = 1;
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(g + 0x24c)).compare_exchange_strong(held, 0u);
        }
    }
    if (p == main) {
        CallA(0x01d306a0, R<u64>(R<u64>(Global(App)) + 0x78 + 8ull * R<u32>(R<u64>(Global(App)) + 0x90)), fd);
        const u64 v = R<u64>(R<u64>(fd + 0x31e20) + 0x298);
        const float r = R<float>(v + 0x1fc);
        alignas(16) float box[8];
        for (int k = 0; k < 3; ++k) {
            const float c = R<float>(v + 0x40 + 4 * k);
            const float lo = c - r, hi = c + r;
            box[k] = lo < hi ? lo : hi;
            box[4 + k] = lo > hi ? lo : hi;
        }
        std::memcpy(&box[3], reinterpret_cast<const void*>(v + 0x4c), 4);
        std::memcpy(&box[7], reinterpret_cast<const void*>(v + 0x4c), 4);
        std::memcpy(reinterpret_cast<void*>(fd + 0x31eb0), box, 16);
        std::memcpy(reinterpret_cast<void*>(fd + 0x31ec0), box + 4, 16);
        CallA(0x01e563f0, reinterpret_cast<u64>(box), R<u64>(fd + 0x31ed0));
        CondorPins(fd);
        if (R<u32>(R<u64>(Global(App)) + 0x1f4) != 0) {
            for (u32 i = 0, n = R<u32>(scene + 0x1e0); i < n; ++i) {
                const u64 item = R<u64>(R<u64>(scene + 0x1d8) + 8ull * i);
                reinterpret_cast<BatchFn>(Global(0x01e05330))(fd, R<u32>(item + 0x48), item, 0, 0.f);
            }
        }
        const u64 t = R<u64>(fd + 0x31ef0);
        alignas(16) u32 probe_block[8] = {}; // the engine's slot (rsp + 0x340) has room after the count
        u32& probes = probe_block[0];
        for (u32 i = 0, n = R<u32>(scene + 0x308); i < n; ++i) {
            const u64 o = R<u64>(R<u64>(scene + 0x300) + 8ull * i);
            if (o != 0) {
                AddRef(o);
                CallA(0x01e42b60, o, t, reinterpret_cast<u64>(&probes), scene + 0x300);
                Release(o);
            } else {
                CallA(0x01e42b60, u64{0}, t, reinterpret_cast<u64>(&probes), scene + 0x300);
            }
        }
        W<u32>(t + 0xa8, probes);
        W<float>(t + 0x9c, static_cast<float>(static_cast<u64>(probes)));
    }
    // ("Cascade%u" debug names: a local buffer only)
    W<u64>(fd + 0x31e20, 0);
    W<u64>(fd + 0x31e28, 0);
}
} // namespace


// ===== level 2: lights (0x01e01fe0 and its records 0x01e02680 / 0x01e03d00) =====
namespace {
std::atomic<u64> light_runs{0}, light_spots{0}, light_verify_runs{0}, light_verify_diffs{0};
std::atomic<u32> light_diff_at[0x1f0 / 4];
bool LightVerify() {
    static const char* v = std::getenv("TLG_SCENE_DRAW_VERIFY");
    return v != nullptr && std::strstr(v, "lights") != nullptr;
}
/// One more element in an engine array (data + 0, count + 8, capacity + 0xc, allocator + 0x10; blocks aligned 16): grown by
/// (count / 2 + 1, at most `step_max`) when full, the block's allocator from its header word (- 0xe). Returns the data; `index` = old count.
u64 GrowSlot(u64 array_at, u32 elem, u32 step_max, u32& index) {
    const u32 old = R<u32>(array_at + 8);
    const u32 n = old + 1;
    W<u32>(array_at + 8, n);
    index = old;
    u64 data = R<u64>(array_at);
    if (n > R<u32>(array_at + 0xc)) {
        const u32 half = (n >> 1) + 1;
        const u32 step = half < step_max ? half : step_max;
        const u32 want = step + n;
        const u32 cap = want < 0x1fffffffu ? want : 0x1fffffffu;
        W<u32>(array_at + 0xc, cap);
        const u64 bytes = u64{static_cast<u32>(cap * elem)};
        if (data == 0) {
            const u64 a = AllocatorAt(R<u32>(array_at + 0x10));
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, 0x10, 1);
        } else {
            const u64 a = AllocatorAt(R<u16>(data - 0xe));
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, data, bytes, 0x10, 1);
        }
        W<u64>(array_at, data);
    }
    return data;
}
/// The light's distance fade at `p` (+ 0x370 fade distance, + 0x374 fade length): 1 unless + 0x370 > 0, then (dist - len) clamped 0..1.
float LightFade(u64 l, u64 p) {
    if (0.f >= R<float>(l + 0x370)) {
        return 1.0f;
    }
    const float dx = R<float>(p) - R<float>(l + 0x1c0), dy = R<float>(p + 4) - R<float>(l + 0x1c4), dz = R<float>(p + 8) - R<float>(l + 0x1c8);
    const float t = (R<float>(l + 0x370) - EngLen(((dy * dy) + (dx * dx)) + (dz * dz))) / R<float>(l + 0x374);
    const float m = t < 1.0f ? t : 1.0f;
    return t < 0.f ? 0.f : m;
}
/// The engine's cos (_FSin with the cos flag).
float EngCos(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(0x024bda08))(x, 1, 0);
}
/// 0x01e02680: a spot light's 0x1f0-byte record: flags, colour (plain and faded), a column of the caster object's inverse matrix, the cone
/// (two cosines), parameters, the light matrix L and its projection P (x and y by 1 / aspect), the inverse of L * P (clip to world: the
/// inverse of L, then the product and its inverse; these float kernels are generated from our asm trace so every sum keeps the engine's
/// order), the caster's two extra matrices, shadow colour and two counted pointers (mask object, named projector texture).
void SpotRecord(u64 out, u64 l, u64 p) {
    const u64 o = R<u64>(l + 0x398);
    W<u32>(out, R<u32>(l + 0x238));
    const float k = R<float>(l + 0x24c) * 0.003921568859f;
    const float c0 = k * static_cast<float>(R<u8>(l + 0x24a)), c1 = static_cast<float>(R<u8>(l + 0x249)) * k,
                c2 = static_cast<float>(R<u8>(l + 0x248)) * k;
    W<float>(out + 0x20, c0);
    W<float>(out + 0x24, c1);
    W<float>(out + 0x28, c2);
    W<u32>(out + 0x2c, R<u32>(l + 0x24c));
    const float fade = LightFade(l, p);
    W<float>(out + 0x30, c0 * fade);
    W<float>(out + 0x34, c1 * fade);
    W<float>(out + 0x38, c2 * fade);
    W<u32>(out + 0x3c, R<u32>(l + 0x24c));
    W<u32>(out + 0x4c, 0x3f800000u);
    const float outer = EngCos((0.008726646192f * R<float>(l + 0x270)) * R<float>(l + 0x274));
    const float inner = EngCos(0.008726646192f * R<float>(l + 0x270));
    const float span = outer - inner;
    W<float>(out + 0x50, inner);
    W<float>(out + 0x54, (span == 0.f || span != span) ? 100000000.0f : 1.0f / span);
    W<u32>(out + 0x58, R<u32>(o + 0x41c));
    W<float>(out + 0x5c, R<float>(l + 0x260) == 0.f ? 9.99999975e-06f : R<float>(l + 0x260));
    W<u32>(out + 0x60, R<u32>(l + 0x25c));
    W<u32>(out + 0x64, R<u32>(l + 0x258));
    W<u32>(out + 0x68, R<u32>(o + 0x424));
    W<u32>(out + 0x6c, R<u32>(o + 0x41c));
    std::memcpy(reinterpret_cast<void*>(out + 0x90), reinterpret_cast<const void*>(l + 0x190), 0x40);
    {
        const float f = 1.0f / R<float>(l + 0x3b0);
        for (u32 r = 0; r < 4; ++r) {
            W<float>(out + 0xd0 + 16 * r, f * R<float>(o + 0x240 + 16 * r));
            W<float>(out + 0xd4 + 16 * r, f * R<float>(o + 0x244 + 16 * r));
            W<u64>(out + 0xd8 + 16 * r, R<u64>(o + 0x248 + 16 * r));
        }
    }
    {
        // generated from one asm trace with both arms of each matrix check (the engine's default matrix 0x069b1700 when singular)
        const float t10 = (R<float>(o + 0x1ac) * R<float>(o + 0x198)) - (R<float>(o + 0x1a8) * R<float>(o + 0x19c));
        const float t11 = (R<float>(o + 0x1bc) * R<float>(o + 0x198)) - (R<float>(o + 0x1b8) * R<float>(o + 0x19c));
        const float t15 = (R<float>(o + 0x1cc) * R<float>(o + 0x198)) - (R<float>(o + 0x1c8) * R<float>(o + 0x19c));
        const float t18 = (R<float>(o + 0x1bc) * R<float>(o + 0x1a8)) - (R<float>(o + 0x1b8) * R<float>(o + 0x1ac));
        const float t27 = (R<float>(o + 0x1cc) * R<float>(o + 0x1a8)) - (R<float>(o + 0x1c8) * R<float>(o + 0x1ac));
        const float t28 = (R<float>(o + 0x1cc) * R<float>(o + 0x1b8)) - (R<float>(o + 0x1c8) * R<float>(o + 0x1bc));
        const float t47 = (R<float>(o + 0x194) * t27) + ((R<float>(o + 0x1c4) * t10) - (t15 * R<float>(o + 0x1a4)));
        const float t79 = (t47 * R<float>(o + 0x1b0)) + ((((R<float>(o + 0x1a4) * t28) - (R<float>(o + 0x1b4) * t27)) + (R<float>(o + 0x1c4) * t18)) * R<float>(o + 0x190));
        const float t80 = (((R<float>(o + 0x194) * t28) + ((R<float>(o + 0x1c4) * t11) - (t15 * R<float>(o + 0x1b4)))) * R<float>(o + 0x1a0)) + ((((R<float>(o + 0x1b4) * t10) - (R<float>(o + 0x1a4) * t11)) + (R<float>(o + 0x194) * t18)) * R<float>(o + 0x1c0));
        const float t83 = t79 - t80;
        const float t84 = t80 - t79;
        const float t96 = R<float>(o + 0x1a0) * t15;
        const float t97 = ((R<float>(o + 0x1a4) * R<float>(o + 0x190)) - (R<float>(o + 0x194) * R<float>(o + 0x1a0))) * R<float>(o + 0x1cc);
        const float t99 = ((R<float>(o + 0x1c0) * R<float>(o + 0x194)) - (R<float>(o + 0x1c4) * R<float>(o + 0x190))) * R<float>(o + 0x1ac);
        const float t100 = 1.0f / t83;
        const float t102 = (t27 * R<float>(o + 0x190)) - t96;
        const float t105 = (t102 + (R<float>(o + 0x1c0) * t10)) * t100;
        const float t106 = t100 * t47;
        const float t107 = t100 * (((((R<float>(o + 0x1a0) * R<float>(o + 0x1c4)) - (R<float>(o + 0x1c0) * R<float>(o + 0x1a4))) * R<float>(o + 0x19c)) + t97) + t99);
        const float t126 = (((0.f < t83 ? t83 : t84) > 9.999999747378752e-06f) ? t106 : R<float>(Global(0x69b1708)));
        const float t127 = (((0.f < t83 ? t83 : t84) > 9.999999747378752e-06f) ? t107 : R<float>(Global(0x69b1728)));
        const float t128 = (((0.f < t83 ? t83 : t84) > 9.999999747378752e-06f) ? (-t105) : R<float>(Global(0x69b1718)));
        const float t129 = 1.0f / R<float>(l + 0x3b0);
        const float t160 = t129 * R<float>(o + 0x264);
        const float t161 = t129 * R<float>(o + 0x240);
        const float t162 = t129 * R<float>(o + 0x244);
        const float t163 = t129 * R<float>(o + 0x250);
        const float t164 = t129 * R<float>(o + 0x254);
        const float t165 = t129 * R<float>(o + 0x260);
        const float t166 = t129 * R<float>(o + 0x270);
        const float t167 = t129 * R<float>(o + 0x274);
        const float t170 = (R<float>(l + 0x1ac) * R<float>(l + 0x198)) - (R<float>(l + 0x1a8) * R<float>(l + 0x19c));
        const float t173 = (R<float>(l + 0x1bc) * R<float>(l + 0x198)) - (R<float>(l + 0x1b8) * R<float>(l + 0x19c));
        const float t176 = (R<float>(l + 0x1cc) * R<float>(l + 0x198)) - (R<float>(l + 0x1c8) * R<float>(l + 0x19c));
        const float t179 = (R<float>(l + 0x1bc) * R<float>(l + 0x1a8)) - (R<float>(l + 0x1b8) * R<float>(l + 0x1ac));
        const float t182 = (R<float>(l + 0x1cc) * R<float>(l + 0x1a8)) - (R<float>(l + 0x1c8) * R<float>(l + 0x1ac));
        const float t185 = (R<float>(l + 0x1cc) * R<float>(l + 0x1b8)) - (R<float>(l + 0x1c8) * R<float>(l + 0x1bc));
        const float t202 = ((R<float>(l + 0x1b4) * t170) - (t173 * R<float>(l + 0x1a4))) + (R<float>(l + 0x194) * t179);
        const float t203 = ((R<float>(l + 0x1c4) * t170) - (t176 * R<float>(l + 0x1a4))) + (R<float>(l + 0x194) * t182);
        const float t204 = ((R<float>(l + 0x1c4) * t173) - (t176 * R<float>(l + 0x1b4))) + (R<float>(l + 0x194) * t185);
        const float t205 = ((R<float>(l + 0x1a4) * t185) - (t182 * R<float>(l + 0x1b4))) + (R<float>(l + 0x1c4) * t179);
        const float t214 = (t203 * R<float>(l + 0x1b0)) + (t205 * R<float>(l + 0x190));
        const float t215 = (t202 * R<float>(l + 0x1c0)) + (t204 * R<float>(l + 0x1a0));
        const float t218 = t214 - t215;
        const float t219 = t215 - t214;
        const float t222 = (R<float>(l + 0x1a4) * R<float>(l + 0x190)) - (R<float>(l + 0x194) * R<float>(l + 0x1a0));
        const float t225 = (R<float>(l + 0x1b4) * R<float>(l + 0x190)) - (R<float>(l + 0x1b0) * R<float>(l + 0x194));
        const float t228 = (R<float>(l + 0x1c4) * R<float>(l + 0x190)) - (R<float>(l + 0x1c0) * R<float>(l + 0x194));
        const float t231 = (R<float>(l + 0x1a0) * R<float>(l + 0x1b4)) - (R<float>(l + 0x1b0) * R<float>(l + 0x1a4));
        const float t234 = (R<float>(l + 0x1a0) * R<float>(l + 0x1c4)) - (R<float>(l + 0x1c0) * R<float>(l + 0x1a4));
        const float t237 = (R<float>(l + 0x1b0) * R<float>(l + 0x1c4)) - (R<float>(l + 0x1c0) * R<float>(l + 0x1b4));
        const float t238 = 1.0f / t218;
        const float t243 = -0.0f - t238;
        const float t244 = ((t237 * R<float>(l + 0x1ac)) + (t231 * R<float>(l + 0x1cc))) - (t234 * R<float>(l + 0x1bc));
        const float t280 = ((t234 * R<float>(l + 0x19c)) + (t222 * R<float>(l + 0x1cc))) - (t228 * R<float>(l + 0x1ac));
        const float t289 = ((t231 * R<float>(l + 0x19c)) + (t222 * R<float>(l + 0x1bc))) - (t225 * R<float>(l + 0x1ac));
        const float t293 = ((t237 * R<float>(l + 0x1a8)) + (t231 * R<float>(l + 0x1c8))) - (t234 * R<float>(l + 0x1b8));
        const float t310 = t238 * (((t237 * R<float>(l + 0x198)) + (t225 * R<float>(l + 0x1c8))) - (t228 * R<float>(l + 0x1b8)));
        const float t311 = t243 * (((t237 * R<float>(l + 0x19c)) + (t225 * R<float>(l + 0x1cc))) - (t228 * R<float>(l + 0x1bc)));
        const float t319 = t222 * R<float>(l + 0x1b8);
        const float t320 = (((t234 * R<float>(l + 0x198)) + (t222 * R<float>(l + 0x1c8))) - (t228 * R<float>(l + 0x1a8))) * t243;
        const float t321 = t238 * t280;
        const float t328 = t293 * t243;
        const float t329 = t238 * t244;
        const float t336 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t238 * (((R<float>(l + 0x198) * t231) + t319) - (t225 * R<float>(l + 0x1a8)))) : R<float>(Global(0x69b173c)));
        const float t337 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t289 * t243) : R<float>(Global(0x69b172c)));
        const float t357 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t202 * t243) : R<float>(Global(0x69b170c)));
        const float t358 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t203 * t238) : R<float>(Global(0x69b1708)));
        const float t359 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t204 * t243) : R<float>(Global(0x69b1704)));
        const float t360 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t205 * t238) : R<float>(Global(0x69b1700)));
        const float t371 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t238 * (((R<float>(l + 0x190) * t179) - (R<float>(l + 0x1a0) * t173)) + (R<float>(l + 0x1b0) * t170))) : R<float>(Global(0x69b171c)));
        const float t372 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t243 * (((R<float>(l + 0x190) * t182) - (R<float>(l + 0x1a0) * t176)) + (R<float>(l + 0x1c0) * t170))) : R<float>(Global(0x69b1718)));
        const float t373 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t238 * (((R<float>(l + 0x190) * t185) - (R<float>(l + 0x1b0) * t176)) + (R<float>(l + 0x1c0) * t173))) : R<float>(Global(0x69b1714)));
        const float t374 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? (t243 * (((R<float>(l + 0x1a0) * t185) - (R<float>(l + 0x1b0) * t182)) + (R<float>(l + 0x1c0) * t179))) : R<float>(Global(0x69b1710)));
        const float t392 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t320 : R<float>(Global(0x69b1738)));
        const float t394 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t328 : R<float>(Global(0x69b1730)));
        const float t398 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t310 : R<float>(Global(0x69b1734)));
        const float t401 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t329 : R<float>(Global(0x69b1720)));
        const float t404 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t311 : R<float>(Global(0x69b1724)));
        const float t407 = (((0.f < t218 ? t218 : t219) > 9.999999747378752e-06f) ? t321 : R<float>(Global(0x69b1728)));
        const float t419 = ((R<float>(o + 0x258) * t359) + (R<float>(o + 0x248) * t360)) + ((R<float>(o + 0x268) * t358) + (t357 * R<float>(o + 0x278)));
        const float t426 = ((R<float>(o + 0x25c) * t359) + (R<float>(o + 0x24c) * t360)) + ((t358 * R<float>(o + 0x26c)) + (R<float>(o + 0x27c) * t357));
        const float t447 = ((t161 * t360) + ((t163 * t359) + (t165 * t358))) + (t166 * t357);
        const float t448 = ((t161 * t374) + ((t163 * t373) + (t165 * t372))) + (t166 * t371);
        const float t475 = (((t164 * t373) + (t162 * t374)) + (t160 * t372)) + (t167 * t371);
        const float t476 = (((t164 * t359) + (t162 * t360)) + (t160 * t358)) + (t167 * t357);
        const float t485 = ((R<float>(o + 0x258) * t373) + (R<float>(o + 0x248) * t374)) + ((R<float>(o + 0x268) * t372) + (R<float>(o + 0x278) * t371));
        const float t492 = ((R<float>(o + 0x25c) * t373) + (R<float>(o + 0x24c) * t374)) + ((R<float>(o + 0x26c) * t372) + (t371 * R<float>(o + 0x27c)));
        const float t517 = (((t404 * t163) + (t161 * t401)) + (t165 * t407)) + (t337 * t166);
        const float t518 = (((t398 * t163) + (t161 * t394)) + (t165 * t392)) + (t336 * t166);
        const float t545 = (((t164 * t398) + (t394 * t162)) + (t160 * t392)) + (t167 * t336);
        const float t546 = (((t164 * t404) + (t401 * t162)) + (t160 * t407)) + (t167 * t337);
        const float t573 = ((R<float>(o + 0x258) * t398) + (R<float>(o + 0x248) * t394)) + ((R<float>(o + 0x268) * t392) + (R<float>(o + 0x278) * t336));
        const float t574 = ((R<float>(o + 0x258) * t404) + (R<float>(o + 0x248) * t401)) + ((R<float>(o + 0x268) * t407) + (R<float>(o + 0x278) * t337));
        const float t602 = ((R<float>(o + 0x25c) * t398) + (R<float>(o + 0x24c) * t394)) + ((R<float>(o + 0x26c) * t392) + (R<float>(o + 0x27c) * t336));
        const float t603 = ((R<float>(o + 0x25c) * t404) + (R<float>(o + 0x24c) * t401)) + ((R<float>(o + 0x26c) * t407) + (R<float>(o + 0x27c) * t337));
        const float t607 = (t492 * t419) - (t426 * t485);
        const float t616 = (t602 * t419) - (t426 * t573);
        const float t617 = (t603 * t419) - (t426 * t574);
        const float t628 = (t602 * t485) - (t492 * t573);
        const float t629 = (t603 * t485) - (t492 * t574);
        const float t634 = (t602 * t574) - (t603 * t573);
        const float t643 = (t634 * t475) - (t628 * t546);
        const float t644 = (t634 * t476) + (t617 * t545);
        const float t647 = t629 * t545;
        const float t648 = t616 * t546;
        const float t651 = t643 + t647;
        const float t656 = t644 - t648;
        const float t675 = ((t628 * t476) + (t607 * t545)) - (t475 * t616);
        const float t676 = ((t629 * t476) + (t607 * t546)) - (t475 * t617);
        const float t687 = (t675 * t517) + (t651 * t447);
        const float t688 = (t676 * t518) + (t656 * t448);
        const float t691 = t687 - t688;
        const float t692 = t688 - t687;
        const float t695 = (t475 * t447) - (t476 * t448);
        const float t698 = (t546 * t447) - (t476 * t517);
        const float t701 = (t545 * t447) - (t476 * t518);
        const float t705 = (t546 * t448) - (t475 * t517);
        const float t708 = (t545 * t448) - (t475 * t518);
        const float t710 = (t545 * t517) - (t546 * t518);
        const float t712 = 1.0f / t691;
        const float t713 = -t712;
        const float t717 = t712 * t651;
        const float t718 = t656 * t713;
        const float t719 = t712 * t675;
        const float t720 = t676 * t713;
        const float t740 = (((t629 * t518) + (t634 * t448)) - (t628 * t517)) * t713;
        const float t741 = t712 * (((t617 * t518) + (t634 * t447)) - (t616 * t517));
        const float t742 = (((t607 * t518) + (t628 * t447)) - (t616 * t448)) * t713;
        const float t743 = t712 * (((t607 * t517) + (t629 * t447)) - (t617 * t448));
        const float t748 = ((t602 * t705) + (t492 * t710)) - (t603 * t708);
        const float t773 = ((t573 * t705) + (t485 * t710)) - (t574 * t708);
        const float t775 = t419 * t705;
        const float t779 = ((t573 * t698) + (t419 * t710)) - (t574 * t701);
        const float t783 = t485 * t701;
        const float t785 = t485 * t698;
        const float t786 = ((t573 * t695) + (t419 * t708)) - t783;
        const float t792 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t773 * t713) : R<float>(Global(0x69b1730)));
        const float t793 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t712 * t779) : R<float>(Global(0x69b1734)));
        const float t794 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t786 * t713) : R<float>(Global(0x69b1738)));
        const float t795 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t712 * (((t574 * t695) + t775) - t785)) : R<float>(Global(0x69b173c)));
        const float t796 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t740 : R<float>(Global(0x69b1710)));
        const float t797 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t741 : R<float>(Global(0x69b1714)));
        const float t798 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t742 : R<float>(Global(0x69b1718)));
        const float t799 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t743 : R<float>(Global(0x69b171c)));
        const float t800 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t717 : R<float>(Global(0x69b1700)));
        const float t801 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t718 : R<float>(Global(0x69b1704)));
        const float t802 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t719 : R<float>(Global(0x69b1708)));
        const float t803 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? t720 : R<float>(Global(0x69b170c)));
        const float t841 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t712 * t748) : R<float>(Global(0x69b1720)));
        const float t842 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? ((((t602 * t698) + (t426 * t710)) - (t603 * t701)) * t713) : R<float>(Global(0x69b1724)));
        const float t843 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? (t712 * (((t602 * t695) + (t426 * t708)) - (t492 * t701))) : R<float>(Global(0x69b1728)));
        const float t844 = (((0.f < t691 ? t691 : t692) > 9.999999747378752e-06f) ? ((((t603 * t695) + (t426 * t705)) - (t492 * t698)) * t713) : R<float>(Global(0x69b172c)));
        W<float>(out + 0x40, t126);
        W<float>(out + 0x44, t128);
        W<float>(out + 0x48, t127);
        W<float>(out + 0x110, t800);
        W<float>(out + 0x114, t801);
        W<float>(out + 0x118, t802);
        W<float>(out + 0x11c, t803);
        W<float>(out + 0x120, t796);
        W<float>(out + 0x124, t797);
        W<float>(out + 0x128, t798);
        W<float>(out + 0x12c, t799);
        W<float>(out + 0x130, t841);
        W<float>(out + 0x134, t842);
        W<float>(out + 0x138, t843);
        W<float>(out + 0x13c, t844);
        W<float>(out + 0x140, t792);
        W<float>(out + 0x144, t793);
        W<float>(out + 0x148, t794);
        W<float>(out + 0x14c, t795);
    }
    std::memcpy(reinterpret_cast<void*>(out + 0x150), reinterpret_cast<const void*>(o + 0x280), 0x80);
    W<u32>(out + 4, R<u32>(l + 0x264));
    W<u32>(out + 8, R<u32>(l + 0x268));
    W<u32>(out + 0xc, R<u32>(l + 0x3b0));
    W<u32>(out + 0x10, R<u32>(l + 0x270));
    SwapRef(out + 0x1d0, (R<u8>(l + 0x240) & 0x20) != 0 ? R<u64>(l + 0x300) : 0);
    W<u32>(out + 0x70, R<u32>(l + 0x2e4));
    W<u32>(out + 0x74, R<u32>(l + 0x2f0));
    W<u32>(out + 0x78, R<u32>(l + 0x2ec));
    W<u32>(out + 0x7c, R<u32>(l + 0x2e8));
    W<float>(out + 0x80, static_cast<float>(R<u8>(l + 0x2f6)) * 0.003921568859f);
    W<float>(out + 0x84, static_cast<float>(R<u8>(l + 0x2f5)) * 0.003921568859f);
    W<float>(out + 0x88, static_cast<float>(R<u8>(l + 0x2f4)) * 0.003921568859f);
    W<float>(out + 0x8c, (R<float>(l + 0x3b4) + 1.0f) * R<float>(l + 0x2f8));
    W<u32>(out + 0x14, R<u32>(l + 0x2f0));
    W<u32>(out + 0x18, R<u32>(l + 0x254));
    W<u32>(out + 0x1c, R<u32>(l + 0x250));
    W<u64>(out + 0x1d8, l);
    const u32 tex = R<u32>(l + 0x360);
    SwapRef(out + 0x1e0, tex != 0 ? NamedOfClass(tex, 0x069ae320) : 0);
}
/// 0x01e03d00: the view's sun block (+ 0x330): name, on, the cast flag, shadow index, colour, the negated direction, two parameters.
void SunBlock(u64 b, u64 l) {
    NameSet(b, R<u32>(l + 0xc));
    W<u32>(b + 4, 1);
    W<u32>(b + 8, (R<u32>(l + 0x238) >> 1) & 1);
    W<u32>(b + 0xc, R<u32>(l + 0x3ac));
    const float k = R<float>(l + 0x24c) * 0.003921568859f;
    W<float>(b + 0x10, k * static_cast<float>(R<u8>(l + 0x24a)));
    W<float>(b + 0x14, static_cast<float>(R<u8>(l + 0x249)) * k);
    W<float>(b + 0x18, static_cast<float>(R<u8>(l + 0x248)) * k);
    W<u32>(b + 0x1c, R<u32>(l + 0x24c));
    W<float>(b + 0x20, -R<float>(l + 0xb8));
    W<float>(b + 0x24, -R<float>(l + 0xc8));
    W<float>(b + 0x28, -R<float>(l + 0xd8));
    W<u32>(b + 0x2c, 0);
    W<u32>(b + 0x30, R<u32>(l + 0x264));
    W<u32>(b + 0x34, R<u32>(l + 0x268));
}
/// The spot record, checked against the engine's when TLG_SCENE_DRAW_VERIFY=lights (the engine's into a scratch copy, compared bytewise).
void SpotRecordChecked(u64 rec, u64 l, u64 p) {
    SpotRecord(rec, l, p);
    if (!LightVerify()) {
        return;
    }
    alignas(16) u8 scratch[0x1f0] = {};
    CallA(0x01e02680, reinterpret_cast<u64>(scratch), l, p);
    light_verify_runs.fetch_add(1, std::memory_order_relaxed);
    // + 0x1e8..0x1ef: never written by the engine (left from the record's earlier use)
    if (std::memcmp(scratch, reinterpret_cast<const void*>(rec), 0x1e8) != 0) {
        const bool print = light_verify_diffs.fetch_add(1, std::memory_order_relaxed) < 4;
        for (u32 i = 0; i < 0x1e8; i += 4) {
            if (std::memcmp(scratch + i, reinterpret_cast<const void*>(rec + i), 4) != 0) {
                light_diff_at[i / 4].fetch_add(1, std::memory_order_relaxed);
                if (print) {
                    LOG_WARNING(Core, "scene_draw verify: spot record +0x{:x} ours {:08x} engine {:08x}", i, R<u32>(rec + i),
                                *reinterpret_cast<u32*>(scratch + i));
                }
            }
        }
    }
    SwapRef(reinterpret_cast<u64>(scratch) + 0x1d0, 0);
    SwapRef(reinterpret_cast<u64>(scratch) + 0x1e0, 0);
}
/// 0x01e01fe0: one light into the view record `v`: kind 0 point light (0x60-byte record, at most 256), kind 1 spot (shadowed into one of
/// two cast lists of 64, else the plain list of 256; 0x1f0-byte record), kind 2 ambient (+ 0x310..0x32c), kind 3 sun (+ 0x330).
void AddLight(u64 v, u64 l) {
    light_runs.fetch_add(1, std::memory_order_relaxed);
    switch (R<u32>(l + 0x23c)) {
    case 0: {
        if (R<u32>(v + 0x2b8) >= 0x100) {
            return;
        }
        W<u32>(l + 0x3a8, R<u32>(v + 0x2b8));
        u32 i = 0;
        const u64 data = GrowSlot(v + 0x2b0, 0x60, 0xaaaa, i);
        const float k = R<float>(l + 0x24c) * 0.003921568859f;
        const float c0 = k * static_cast<float>(R<u8>(l + 0x24a)), c1 = static_cast<float>(R<u8>(l + 0x249)) * k,
                    c2 = static_cast<float>(R<u8>(l + 0x248)) * k;
        const float fade = LightFade(l, v + 0x140);
        const u64 r = data + 0x60ull * i;
        W<float>(r, c0 * fade);
        W<float>(r + 4, c1 * fade);
        W<float>(r + 8, c2 * fade);
        W<u32>(r + 0xc, R<u32>(l + 0x25c));
        W<u64>(r + 0x10, R<u64>(l + 0x1c0));
        W<u32>(r + 0x18, R<u32>(l + 0x1c8));
        W<u32>(r + 0x1c, R<u32>(l + 0x258));
        W<u64>(r + 0x20, R<u64>(l + 0x250));
        W<u32>(r + 0x28, R<u32>(l + 0x260));
        W<u32>(r + 0x2c, 0);
        for (u32 s = 0; s < 2; ++s) {
            const u32 base = s == 0 ? 0x290 : 0x2c0;
            float x = 0.f, y = 0.f, z = 0.f, w = 9.99999972e-10f;
            if (R<s32>(l + 0x278) > static_cast<s32>(s)) {
                const float lim = R<float>(l + base + 0x14);
                w = lim > 9.99999975e-06f ? lim : 9.99999975e-06f;
                if (!(0.f > R<float>(l + base + 0x10))) {
                    const float inv = 1.0f / R<float>(l + base + 0x10);
                    const float sc = inv * R<float>(l + 0x258);
                    w = w * inv;
                    x = sc * R<float>(l + base);
                    y = sc * R<float>(l + base + 4);
                    z = sc * R<float>(l + base + 8);
                }
            }
            W<float>(r + 0x30 + 0x10 * s, x);
            W<float>(r + 0x34 + 0x10 * s, y);
            W<float>(r + 0x38 + 0x10 * s, z);
            W<float>(r + 0x3c + 0x10 * s, w);
        }
        W<u32>(r + 0x50, R<u32>(l + 0x2e0));
        W<float>(r + 0x54, static_cast<float>(R<s32>(l + 0x27c)));
        W<u64>(r + 0x58, 0);
        return;
    }
    case 1: {
        light_spots.fetch_add(1, std::memory_order_relaxed);
        const u64 flags = R<u64>(l + 0x238);
        const bool cast = (flags >> 32) == 1 && R<u64>(R<u64>(R<u64>(Global(App)) + 0x38) + 0x30) != R<u64>(l + 0x378) &&
                          (flags & 2) == 0 && (R<u8>(v + 0xa40) & 4) == 0;
        u64 data = 0;
        u32 i = 0;
        if (cast) {
            const u64 list = v + 0x2e0 + 0x18ull * ((flags >> 9) & 1);
            if (R<u32>(list + 8) >= 0x40) {
                return;
            }
            data = GrowSlot(list, 0x1f0, 0x2108, i);
        } else {
            if (R<u32>(v + 0x2d0) >= 0x100) {
                return;
            }
            W<u32>(l + 0x3a8, R<u32>(v + 0x2d0));
            data = GrowSlot(v + 0x2c8, 0x1f0, 0x2108, i);
        }
        const u64 rec = data + 0x1f0ull * i;
        W<u64>(rec + 0x1d0, 0);
        W<u64>(rec + 0x1e0, 0);
        SpotRecordChecked(rec, l, v + 0x140);
        return;
    }
    case 2: {
        W<u32>(v + 0x310, 1);
        const float k = R<float>(l + 0x24c) * 0.003921568859f;
        W<float>(v + 0x320, k * static_cast<float>(R<u8>(l + 0x24a)));
        W<float>(v + 0x324, static_cast<float>(R<u8>(l + 0x249)) * k);
        W<float>(v + 0x328, static_cast<float>(R<u8>(l + 0x248)) * k);
        W<u32>(v + 0x32c, R<u32>(l + 0x24c));
        return;
    }
    case 3:
        SunBlock(v + 0x330, l);
        return;
    default:
        return;
    }
}
} // namespace

// ===== part 3: tail, the swaying-spawner system (1e195a6 .. 1e1a628) =====
namespace {
/// A local engine array (data, count, capacity, allocator from the thread's allocator + 0x18).
struct LocalArray {
    u64 data = 0;
    u32 count = 0, capacity = 0;
    u32 allocator = 0, pad = 0;
};
LocalArray NewLocalArray() {
    LocalArray a;
    a.allocator = ThreadAllocatorIndex();
    return a;
}
/// The registry's live objects gathered into `a` (0x01d897c0); the count (eax).
u32 Collect(u64 registry, LocalArray& a) {
    return static_cast<u32>(CallA(0x01d897c0, registry, reinterpret_cast<u64>(&a)));
}
void FreeLocalArray(LocalArray& a) {
    if (a.data != 0) {
        FreeBlock(a.data);
    }
}
/// The engine's angle wrap into (-pi, pi]: -2 pi when above pi, + 2 pi added back when below -pi (in that order).
float WrapAngle(float a) {
    float adj = 3.14159274f < a ? -6.28318548f : 0.f;
    if (a < -3.14159274f) {
        adj = adj + 6.28318548f;
    }
    return adj + a;
}
float RandUnitAngle() {
    const s32 r = static_cast<s32>(CallA(0x024bda48));
    return 3.14159274f - static_cast<float>(r) * 5.85167248e-09f;
}
using QuatFn = void(PS4_SYSV_ABI*)(u64, float, float, float, float, float, float);
/// The spawner's child (0..1) velocity in world units: 0.1 * dir * speed.
void ChildVelocity(u64 child, float& vx, float& vy, float& vz) {
    const float w = R<float>(child + 0x7c);
    vx = (0.1f * R<float>(child + 0x70)) * w;
    vy = (0.1f * R<float>(child + 0x74)) * w;
    vz = (0.1f * R<float>(child + 0x78)) * w;
}
/// One child of a spawner fires: its timer gets a new random wait, a new object (class [0x069f2f80]) is placed on the spawner's box face
/// the child's direction points to, with random spin phases, oriented along the direction, and kept in the spawner's list (+ 0x268).
void SpawnChild(u64 o, u32 i, float dt) {
    u64 child = R<u64>(R<u64>(o + 0x250) + 8ull * i);
    {
        const float lo = R<float>(child + 0x28), span = R<float>(child + 0x24) - lo;
        const s32 r = static_cast<s32>(CallA(0x024bda48));
        W<float>(child + 0x80, (lo + R<float>(child + 0x80)) + ((span * 9.31322575e-10f) * static_cast<float>(r)));
    }
    child = R<u64>(R<u64>(o + 0x250) + 8ull * i);
    const float bx = R<float>(o + 0x130), by = R<float>(o + 0x134), bz = R<float>(o + 0x138);
    float vx, vy, vz;
    ChildVelocity(child, vx, vy, vz);
    // the direction in the spawner's frame (rows + 0xb0 / 0xc0 / 0xd0)
    const float a = (vy * R<float>(o + 0xc0) + vx * R<float>(o + 0xb0)) + vz * R<float>(o + 0xd0);
    const float b = (vy * R<float>(o + 0xc4) + vx * R<float>(o + 0xb4)) + vz * R<float>(o + 0xd4);
    const float c = (vy * R<float>(o + 0xc8) + vx * R<float>(o + 0xb8)) + vz * R<float>(o + 0xd8);
    const float sa = 0.f < a ? -1.0f : 1.0f, sb = 0.f < b ? -1.0f : 1.0f, sc = 0.f < c ? -1.0f : 1.0f;
    // the nearest box face along the direction (scale of 1e5 when none)
    float best = 100000.0f;
    if (const float da = sa * (a * bx); !(da == 0.f || da != da)) {
        const float q = bx / da;
        if (!(std::fabs(q) >= 100000.0f)) {
            best = q;
        }
    }
    if (const float db = (sb * b) * by; !(db == 0.f || db != db)) {
        const float q = by / db;
        if (std::fabs(best) > std::fabs(q)) {
            best = q;
        }
    }
    if (const float dc = (bz * c) * sc; !(dc == 0.f || dc != dc)) {
        const float q = bz / dc;
        if (std::fabs(best) > std::fabs(q)) {
            best = q;
        }
    }
    const float ax = (a * 0.5f) * best, ay = (b * 0.5f) * best, az = (c * 0.5f) * best;
    alignas(16) float pos[4] = {(((ay * R<float>(o + 0x80)) + (ax * R<float>(o + 0x70))) + (az * R<float>(o + 0x90))) + R<float>(o + 0xa0),
                                (((ay * R<float>(o + 0x84)) + (ax * R<float>(o + 0x74))) + (az * R<float>(o + 0x94))) + R<float>(o + 0xa4),
                                (((ay * R<float>(o + 0x88)) + (ax * R<float>(o + 0x78))) + (az * R<float>(o + 0x98))) + R<float>(o + 0xa8), 1.0f};
    u32 key = 0;
    const u64 obj = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(0x069f2f80)), reinterpret_cast<u64>(&key), u64{0});
    W<u64>(obj + 0x248, o);
    W<u32>(obj + 0x250, i);
    const float p0 = RandUnitAngle();
    const float p1 = RandUnitAngle();
    W<float>(obj + 0x238, p0);
    W<float>(obj + 0x23c, p1);
    const float p2 = RandUnitAngle();
    const float p3 = RandUnitAngle();
    W<float>(obj + 0x240, p2);
    W<float>(obj + 0x244, p3);
    const u64 ch = R<u64>(R<u64>(o + 0x250) + 8ull * static_cast<u64>(static_cast<s64>(R<s32>(obj + 0x250))));
    ChildVelocity(ch, vx, vy, vz);
    alignas(16) float q[4];
    reinterpret_cast<QuatFn>(Global(0x01272270))(reinterpret_cast<u64>(q), R<float>(Global(0x069f3050)), R<float>(Global(0x069f3054)),
                                                 R<float>(Global(0x069f3058)), vx, vy, vz);
    alignas(16) float rot[4];
    std::memcpy(rot, q, 16);
    CallA(0x01d1d830, obj, reinterpret_cast<u64>(pos));
    CallA(0x01d1dc90, obj, reinterpret_cast<u64>(rot));
    W<u8>(obj + 0x24, R<u8>(obj + 0x24) | 2);
    VcallVoid(obj, 0x38);
    u64 holder = obj;
    if (obj != 0) {
        AddRef(obj);
        CallA(0x01e5db20, o + 0x268, reinterpret_cast<u64>(&holder));
        holder = 0;
        Release(obj);
    } else {
        CallA(0x01e5db20, o + 0x268, reinterpret_cast<u64>(&holder));
    }
    (void)dt;
}
/// One swaying spawner (`o`, from registry 0x069f2fa8): its age, its box, its phase wrap, its two children firing, and the spawned objects
/// drifting along their child direction; one that left the box fades out (+ 0x254) and is dropped (swap with the last).
void SpawnerStep(u64 o, float frame_dt) {
    const u32 bits = R<u32>(o + 0x238);
    if ((bits & 1) != 0) {
        return;
    }
    const float dt = (bits & 2) != 0 ? 0.f : frame_dt;
    W<float>(o + 0x240, dt + R<float>(o + 0x240));
    const u32 w = R<u32>(o + 0x13c);
    for (int k = 0; k < 3; ++k) {
        const float h = 0.5f * R<float>(o + 0x130 + 4 * k);
        const float nh = -h;
        W<float>(o + 0x150 + 4 * k, nh < h ? nh : h);
        W<float>(o + 0x160 + 4 * k, nh > h ? nh : h);
    }
    W<u32>(o + 0x15c, w);
    W<u32>(o + 0x16c, w);
    if (const u64 ph = R<u64>(o + 0x248); ph != 0) {
        float x = (dt * R<float>(ph + 0x34)) + R<float>(ph + 0x44);
        W<float>(ph + 0x44, x);
        float y = (dt * R<float>(ph + 0x38)) + R<float>(ph + 0x48);
        W<float>(ph + 0x48, y);
        if (x > 1e9f) {
            x = x + -2e9f;
            W<float>(ph + 0x44, x);
        }
        if (!(x >= -1e9f)) {
            W<float>(ph + 0x44, x + 2e9f);
        }
        if (y > 1e9f) {
            y = y + -2e9f;
            W<float>(ph + 0x48, y);
        }
        if (!(y >= -1e9f)) {
            W<float>(ph + 0x48, y + 2e9f);
        }
    }
    for (u32 i = 0; i < 2; ++i) {
        const u64 child = R<u64>(R<u64>(o + 0x250) + 8ull * i);
        const float t = R<float>(child + 0x80) - dt;
        W<float>(child + 0x80, t);
        if (!(t >= 0.f)) {
            SpawnChild(o, i, dt);
        }
    }
    s64 n = static_cast<s64>(R<s32>(o + 0x270));
    if (n <= 0) {
        return;
    }
    const float move = dt * 10.0f;
    float spin = dt < 3.14159274f ? dt : 3.14159274f;
    spin = spin > -3.14159274f ? spin : -3.14159274f;
    for (; n > 0; --n) {
        const u64 s = R<u64>(R<u64>(o + 0x268) + 8ull * static_cast<u64>(n - 1));
        const u64 child = R<u64>(R<u64>(R<u64>(s + 0x248) + 0x250) + 8ull * static_cast<u64>(static_cast<s64>(R<s32>(s + 0x250))));
        float vx, vy, vz;
        ChildVelocity(child, vx, vy, vz);
        alignas(16) float pos[4] = {(move * vx) + R<float>(s + 0x120), (move * vy) + R<float>(s + 0x124), (move * vz) + R<float>(s + 0x128), 0.f};
        std::memcpy(&pos[3], reinterpret_cast<const void*>(s + 0x12c), 4);
        alignas(16) float q[4];
        reinterpret_cast<QuatFn>(Global(0x01272270))(reinterpret_cast<u64>(q), R<float>(Global(0x069f3050)), R<float>(Global(0x069f3054)),
                                                     R<float>(Global(0x069f3058)), vx, vy, vz);
        alignas(16) float rot[4];
        std::memcpy(rot, q, 16);
        CallA(0x01d1d830, s, reinterpret_cast<u64>(pos));
        CallA(0x01d1dc90, s, reinterpret_cast<u64>(rot));
        VcallVoid(s, 0x38);
        const u64 sp = R<u64>(s + 0x248);
        const float p0 = R<float>(s + 0x120), p1 = R<float>(s + 0x124), p2 = R<float>(s + 0x128);
        const auto local = [&](u32 k) {
            return (((p1 * R<float>(sp + 0xc0 + k)) + (p0 * R<float>(sp + 0xb0 + k))) + (p2 * R<float>(sp + 0xd0 + k))) + R<float>(sp + 0xe0 + k);
        };
        float fade = R<float>(s + 0x254);
        bool alive = true;
        if (std::fabs(local(0)) > 0.5f || std::fabs(local(4)) > 0.5f || std::fabs(local(8)) > 0.5f) {
            fade = fade - dt;
            W<float>(s + 0x254, fade);
            alive = fade >= 0.f;
        } else if (!(fade >= R<float>(child + 0x3c))) {
            W<float>(s + 0x254, fade + dt);
        }
        if (alive) {
            const float a0 = (spin * R<float>(child + 0x4c)) + R<float>(s + 0x238);
            const float a1 = (spin * R<float>(child + 0x50)) + R<float>(s + 0x23c);
            W<float>(s + 0x238, WrapAngle(a0));
            W<float>(s + 0x23c, WrapAngle(a1));
            const float a2 = (spin * R<float>(child + 0x60)) + R<float>(s + 0x240);
            const float a3 = (spin * R<float>(child + 0x64)) + R<float>(s + 0x244);
            W<float>(s + 0x240, WrapAngle(a2));
            W<float>(s + 0x244, WrapAngle(a3));
            continue;
        }
        const u32 last = R<u32>(o + 0x270) - 1;
        const u32 idx = static_cast<u32>(n - 1);
        if (last > idx) {
            const u64 arr = R<u64>(o + 0x268);
            SwapRef(arr + 8ull * idx, R<u64>(arr + 8ull * last));
        }
        {
            const u32 l2 = R<u32>(o + 0x270) - 1;
            const u64 slot = R<u64>(o + 0x268) + 8ull * l2;
            if (const u64 x = R<u64>(slot); x != 0) {
                W<u64>(slot, 0);
                Release(x);
            }
            W<u32>(o + 0x270, R<u32>(o + 0x270) - 1);
        }
    }
}
} // namespace

// ===== part 4: tail, registries, camera box, wind field, epilogue (1e1a605 .. 1e1bb73) =====
namespace {
/// The world position of an object's local point (`at`: x, y, z) by its matrix (rows + 0x70 / 0x80 / 0x90, translation + 0xa0).
void WorldPoint(u64 o, u64 at, float* out) {
    const float l0 = R<float>(at), l1 = R<float>(at + 4), l2 = R<float>(at + 8);
    for (u32 k = 0; k < 3; ++k) {
        out[k] = (((l1 * R<float>(o + 0x80 + 4 * k)) + (l0 * R<float>(o + 0x70 + 4 * k))) + (l2 * R<float>(o + 0x90 + 4 * k))) +
                 R<float>(o + 0xa0 + 4 * k);
    }
}
/// The engine's reciprocal: rcpps with one Newton step, r + r (1 - v r).
void RcpNewton(const float* v, float* out) {
    const __m128 x = _mm_loadu_ps(v);
    const __m128 r = _mm_rcp_ps(x);
    const __m128 e = _mm_sub_ps(_mm_set1_ps(1.0f), _mm_mul_ps(x, r));
    _mm_storeu_ps(out, _mm_add_ps(r, _mm_mul_ps(r, e)));
}
/// The gust table step (0x069f2fc0 floors, thresholds 0x069f2ff0..0x069f2ffc): each axis of `acc` below its threshold becomes 0, the
/// others are divided by the magnitude `m` (the floor when below it) by the engine reciprocal.
void GustClamp(float* acc, float m) {
    const u64 t = Global(0x069f2fc0);
    const float t0 = R<float>(Global(0x069f2ff0)), t1 = R<float>(Global(0x069f2ff4)), t2 = R<float>(Global(0x069f2ff8)),
                t3 = R<float>(Global(0x069f2ffc));
    alignas(16) float lane[4] = {m < t0 ? R<float>(t) : m, m < t1 ? R<float>(t + 4) : m, m < t2 ? R<float>(t + 8) : m,
                                 m < t3 ? R<float>(t + 12) : m};
    alignas(16) float r[4];
    RcpNewton(lane, r);
    const float o0 = acc[0] * r[0], o1 = acc[1] * r[1], o2 = acc[2] * r[2];
    acc[0] = m < t0 ? 0.f : o0;
    acc[1] = m < t1 ? 0.f : o1;
    acc[2] = m < t2 ? 0.f : o2;
}
float InvLenGuarded(float sq) {
    // 0 unless sq - 1e-10 > 0, else ((y y) sq - 3) (y -0.5) with y = rsqrtss(sq)
    if (!(sq + -9.99999944e-11f > 0.f)) {
        return 0.f;
    }
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
    return (((y * y) * sq) + -3.0f) * (y * -0.5f);
}
/// The wind field (registry 0x069f2f38 sources, 0x069f2f40 receivers): each active source sums the pushes of the receivers near it
/// (distance falloff over their radius, a direction or a radial one), optionally a gust table step and its own motion, hands the sum to
/// the swaying spawners, and keeps the result (+ 0x60 force, + 0x70 direction, + 0x80 strength).
void WindField(u64 frame_app) {
    LocalArray sources = NewLocalArray();
    W<u32>(Global(0x067d62b8), 0);
    const u32 ns = Collect(R<u64>(Global(0x069f2f38)), sources);
    if (ns != 0) {
        LocalArray recv = NewLocalArray();
        Collect(R<u64>(Global(0x069f2f40)), recv);
        for (u32 si = 0; si < ns; ++si) {
            if (R<float>(frame_app + 0x19c) == 0.f || R<float>(frame_app + 0x19c) != R<float>(frame_app + 0x19c)) {
                continue;
            }
            const u64 s = R<u64>(sources.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(si))));
            const u32 bits0 = R<u32>(s + 0x34);
            if ((bits0 & 0x48000) == 0) {
                continue;
            }
            W<u32>(s + 0x34, bits0 & 0xfffbffffu);
            if ((bits0 & 0x2000) != 0 || R<u32>(s + 0x30) == 0) {
                W<u32>(s + 0x80, 0);
                continue;
            }
            W<u32>(Global(0x067d62b8), R<u32>(Global(0x067d62b8)) + 1);
            wind_sources.fetch_add(1, std::memory_order_relaxed);
            // the source's sum block as the engine keeps it (force + 0, direction + 0x10, flags + 0x20): 0x01e52ca0 below takes the block
            struct alignas(32) WindSum {
                float acc[4];
                float dir[4];
                u32 flags;
                u32 pad[7];
            } sum{};
            float* const acc = sum.acc;
            float* const dir = sum.dir;
            u32& have_dir = sum.flags;
            alignas(16) float pos[4];
            WorldPoint(R<u64>(s + 0x28), s + 0x40, pos);
            pos[3] = 1.0f;
            u32 bits = R<u32>(s + 0x34);
            if ((bits & 0x7ff) != 0) {
                u32 seen = 0;
                if (recv.count != 0) {
                    const float radius = R<float>(s + 0x50);
                    const u32 any = bits & 0x7f, kinds = bits & 0x780;
                    float sx = 0.f, sy = 0.f, sz = 0.f;
                    for (u32 ri = 0; ri < recv.count; ++ri) {
                        const u64 r = R<u64>(recv.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(ri))));
                        if (R<u32>(r + 0x30) == 0) {
                            continue;
                        }
                        const u32 rb = R<u32>(r + 0x40);
                        if ((kinds & rb) == 0 || (rb & 0x800) != 0 || (any != 0 && (rb & any) == 0)) {
                            continue;
                        }
                        bool excluded = false;
                        for (s64 k = R<s32>(s + 0xc0); k > 0; --k) {
                            if (R<u32>(r + 0xc) == R<u32>(R<u64>(s + 0xb8) + 4ull * static_cast<u64>(k - 1))) {
                                excluded = true;
                                break;
                            }
                        }
                        const u64 ro = R<u64>(r + 0x28);
                        if (excluded || ro == 0) {
                            continue;
                        }
                        float rp[3];
                        const float rl0 = R<float>(r + 0x50), rl1 = R<float>(r + 0x54), rl2 = R<float>(r + 0x58);
                        for (u32 k = 0; k < 3; ++k) {
                            rp[k] = (pos[k] - R<float>(ro + 0xa0 + 4 * k)) -
                                    (((rl1 * R<float>(ro + 0x80 + 4 * k)) + (rl0 * R<float>(ro + 0x70 + 4 * k))) + (rl2 * R<float>(ro + 0x90 + 4 * k)));
                        }
                        const float len = EngLen((rp[1] * rp[1] + rp[0] * rp[0]) + rp[2] * rp[2]);
                        float nx = 0.f, ny = 1.0f, nz = 0.f;
                        u32 nw = 0;
                        if (len > 0.f) {
                            nw = 0x3f800000u;
                            const float inv = 1.0f / len;
                            nx = inv * rp[0];
                            ny = inv * rp[1];
                            nz = inv * rp[2];
                        }
                        const float sc = R<float>(ro + 0x130);
                        const float v0 = sc * R<float>(r + 0x70), v1 = sc * R<float>(r + 0x74);
                        const float m = v0 == v1 ? v0 + -9.99999975e-06f : v1;
                        const float da = len - radius, db = v0;
                        const float a = 0.f > (da - m) ? 0.f : (da - m);
                        const float b = 0.f > (db - m) ? 0.f : (db - m);
                        if (a >= b) {
                            continue;
                        }
                        const float rz = R<float>(r + 0x78);
                        float f = 0.f;
                        if (b > 0.f) {
                            f = a / b;
                        }
                        const float one_f = 1.0f - f;
                        const float w = 1.0f < one_f ? 1.0f : one_f;
                        float cx, cy, cz;
                        if ((rb & 2) == 0) {
                            float ox = nx, oy = ny, oz = nz;
                            if ((have_dir & 1) != 0) {
                                const float x = nx + dir[0], z = nz + dir[2], y = ny + dir[1];
                                const float inv = InvLenGuarded(((x * x) + (z * z)) + (y * y));
                                ox = inv * x;
                                oz = inv * z;
                                oy = inv * y;
                            }
                            have_dir |= 1;
                            dir[0] = ox;
                            dir[1] = oy;
                            dir[2] = oz;
                            std::memcpy(&dir[3], &nw, 4);
                            cx = nx;
                            cy = ny;
                            cz = nz;
                        } else {
                            if ((have_dir & 1) == 0) {
                                std::memcpy(dir, reinterpret_cast<const void*>(r + 0x60), 16);
                            } else {
                                const float x = dir[0] + R<float>(r + 0x60), y = dir[1] + R<float>(r + 0x64), z = R<float>(r + 0x68) + dir[2];
                                const u32 rw = R<u32>(r + 0x6c);
                                const float inv = InvLenGuarded((y * y + x * x) + z * z);
                                dir[0] = inv * x;
                                dir[1] = inv * y;
                                dir[2] = inv * z;
                                std::memcpy(&dir[3], &rw, 4);
                            }
                            have_dir |= 1;
                            cx = R<float>(r + 0x60);
                            cy = R<float>(r + 0x64);
                            cz = R<float>(r + 0x68);
                        }
                        seen |= rb;
                        sx = ((w * cx) * rz) + sx;
                        sz = ((w * cz) * rz) + sz;
                        sy = ((w * cy) * rz) + sy;
                    }
                    acc[0] = sx;
                    acc[1] = sy;
                    acc[2] = sz;
                }
                W<u32>(s + 0x9c, seen);
                if ((bits & 0x10000) != 0) {
                    const float m = EngLen((acc[1] * acc[1] + acc[0] * acc[0]) + acc[2] * acc[2]);
                    GustClamp(acc, m);
                    const float q0 = m * R<float>(s + 0x94);
                    const float q = q0 < R<float>(s + 0x98) ? q0 : R<float>(s + 0x98);
                    const float cur = R<float>(s + 0x88);
                    const float rate = q > cur ? R<float>(s + 0x8c) : R<float>(s + 0x90);
                    const float level = ((q - cur) * rate) + cur;
                    W<float>(s + 0x88, level);
                    acc[0] = acc[0] * level;
                    acc[1] = acc[1] * level;
                    acc[2] = acc[2] * level;
                }
            }
            if ((bits & 0x800) != 0) {
                const u32 flags = bits;
                CallA(0x01e52b70);
                const u32 n = R<u32>(Global(0x069f2f28));
                const u64 base = R<u64>(Global(0x069f2f20));
                for (u32 k = 0; k < n; ++k) {
                    const u64 x = R<u64>(base + 8ull * k);
                    const u64 local = (flags & 0x4000) == 0 ? 1 : 0;
                    if (x != 0) {
                        AddRef(x);
                        CallA(0x01e52ca0, x, reinterpret_cast<u64>(acc), reinterpret_cast<u64>(pos), local);
                        Release(x);
                    } else {
                        CallA(0x01e52ca0, u64{0}, reinterpret_cast<u64>(acc), reinterpret_cast<u64>(pos), local);
                    }
                }
                u32 held = 1;
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(0x069f2f34))).compare_exchange_strong(held, 0u);
                bits = R<u32>(s + 0x34);
            }
            if ((bits & 0x1000) != 0) {
                const float k = R<float>(s + 0xb0);
                const float d0 = k * (pos[0] - R<float>(s + 0xa0)), d1 = k * (pos[1] - R<float>(s + 0xa4)), d2 = k * (pos[2] - R<float>(s + 0xa8));
                if ((have_dir & 1) == 0) {
                    dir[0] = -d0;
                    dir[1] = -d1;
                    dir[2] = -d2;
                } else {
                    const float x = dir[0] - d0, z = dir[2] - d2, y = dir[1] - d1;
                    const float inv = InvLenGuarded(((x * x) + (z * z)) + (y * y));
                    dir[0] = inv * x;
                    dir[1] = inv * y;
                    dir[2] = inv * z;
                }
                have_dir |= 1;
                std::memcpy(&dir[3], &pos[3], 4);
                acc[1] = acc[1] - d1;
                acc[0] = acc[0] - d0;
                acc[2] = acc[2] - d2;
            }
            std::memcpy(reinterpret_cast<void*>(s + 0xa0), pos, 16);
            const float m2 = EngLen((acc[1] * acc[1] + acc[0] * acc[0]) + acc[2] * acc[2]);
            GustClamp(acc, m2);
            const float cap = R<float>(s + 0x84);
            const float mn = cap < m2 ? cap : m2;
            const float strength = 0.f < cap ? mn : m2;
            W<float>(s + 0x80, strength);
            if (strength > 0.f) {
                std::memcpy(reinterpret_cast<void*>(s + 0x60), acc, 16);
                std::memcpy(reinterpret_cast<void*>(s + 0x70), dir, 16);
            }
        }
        FreeLocalArray(recv);
    }
    FreeLocalArray(sources);
}
} // namespace

// ===== part 5: the tail driver (1e195a6 .. 1e1bb73) =====
namespace {
/// Everything after the views: the swaying spawners (registry 0x069f2fa8, kept sorted in the list 0x069f2f20 under lock 0x069f2f34), the
/// three ticked registries, the wind receivers near the camera and their motion, the wind field, then the cascades (0x01cecd60), the
/// shadow setup (0x01ceb1c0), the frame's job list (0x01e44190) and the scene's added / removed lists; the scene lock is released last.
void SceneTail(u64 fd, u64 scene, u64 main) {
    const float dt = R<float>(R<u64>(Global(App)) + 0x19c);
    LocalArray spawners = NewLocalArray(), ticked = NewLocalArray(), gathered = NewLocalArray();
    CallA(0x01e52b70);
    ReleaseAllAndShrink(Global(0x069f2f20));
    if (Collect(R<u64>(Global(0x069f2fa8)), gathered) != 0) {
        for (u32 i = 0; i < gathered.count; ++i) {
            const u64 o = R<u64>(gathered.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if ((R<u8>(o + 0x24) & 1) == 0 || (R<u8>(o + 0x238) & 1) != 0) {
                continue;
            }
            AddRef(o);
            ArrayPush8(Global(0x069f2f20), o);
            AddRef(o);
            Release(o);
            spawners_stepped.fetch_add(1, std::memory_order_relaxed);
            SpawnerStep(o, dt);
        }
    }
    if (const u32 n = R<u32>(Global(0x069f2f28)); n != 0) {
        CallA(0x024bd948, R<u64>(Global(0x069f2f20)), u64{n}, u64{8}, Global(0x01e5dbf0));
    }
    {
        u32 held = 1;
        std::atomic_ref<u32>(*reinterpret_cast<u32*>(Global(0x069f2f34))).compare_exchange_strong(held, 0u);
    }
    FreeLocalArray(gathered);
    Collect(R<u64>(Global(0x069f2fa8)), spawners);
    if (const u32 n = Collect(R<u64>(Global(0x069f3528)), ticked); n != 0) {
        for (u32 i = 0; i < n; ++i) {
            const u64 o = R<u64>(ticked.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if ((R<u8>(o + 0x16) & 2) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(0x01e663c0))(o, dt);
            }
        }
    }
    ShrinkToNothing(reinterpret_cast<u64>(&ticked));
    if (Collect(R<u64>(Global(0x069f34b0)), ticked) != 0) {
        for (u32 i = 0; i < ticked.count; ++i) {
            const u64 o = R<u64>(ticked.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if ((R<u8>(o + 0x16) & 2) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Vcall(o, 0x48))(o, reinterpret_cast<u64>(&spawners), dt);
            }
        }
    }
    ShrinkToNothing(reinterpret_cast<u64>(&ticked));
    if (Collect(R<u64>(Global(0x069b1e28)), ticked) != 0) {
        for (u32 i = 0; i < ticked.count; ++i) {
            const u64 o = R<u64>(ticked.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if ((R<u8>(o + 0x16) & 2) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(0x01e2ce60))(o, dt);
            }
        }
    }
    // the wind receivers within 40 units of the camera (0x01e563f0 into the list at 0x069f2f48)
    {
        const u64 cam = R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2c8);
        alignas(16) float box[8];
        for (u32 k = 0; k < 3; ++k) {
            const float c = R<float>(cam + 0x120 + 4 * k);
            const float lo = c + -40.0f, hi = c + 40.0f;
            box[k] = lo < hi ? lo : hi;
            box[4 + k] = lo > hi ? lo : hi;
        }
        std::memcpy(&box[3], reinterpret_cast<const void*>(cam + 0x12c), 4);
        std::memcpy(&box[7], reinterpret_cast<const void*>(cam + 0x12c), 4);
        CallA(0x01e563f0, reinterpret_cast<u64>(box), R<u64>(Global(0x069f2f48)));
        W<u32>(Global(0x069f2f60), R<u32>(R<u64>(Global(0x069f2f48)) + 0x48));
    }
    // receiver motion: once per frame (+ 0xb0) the world position (+ 0xa0) and its change (+ 0x60); bit 0x1000 clears + 0x80
    {
        const u32 frame = R<u32>(R<u64>(Global(App)) + 0x1a8);
        LocalArray recv = NewLocalArray();
        const u32 n = Collect(R<u64>(Global(0x069f2f40)), recv);
        for (u32 i = 0; i < n; ++i) {
            const u64 r = R<u64>(recv.data + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
            if (R<u32>(r + 0x30) == 0) {
                continue;
            }
            const u32 rb = R<u32>(r + 0x40);
            const u64 o = R<u64>(r + 0x28);
            if ((rb & 0x800) != 0 || o == 0) {
                continue;
            }
            if (R<u32>(r + 0xb0) != frame) {
                float w[3];
                WorldPoint(o, r + 0x50, w);
                W<float>(r + 0x60, w[0] - R<float>(r + 0xa0));
                W<float>(r + 0x64, w[1] - R<float>(r + 0xa4));
                W<float>(r + 0x68, w[2] - R<float>(r + 0xa8));
                W<u32>(r + 0x6c, 0x3f800000u);
                W<float>(r + 0xa0, w[0]);
                W<float>(r + 0xa4, w[1]);
                W<float>(r + 0xa8, w[2]);
                W<u32>(r + 0xac, 0x3f800000u);
                W<u32>(r + 0xb0, frame);
            }
            if ((rb & 0x1000) != 0) {
                std::memset(reinterpret_cast<void*>(r + 0x80), 0, 0x14);
            }
        }
        FreeLocalArray(recv);
    }
    if (dt > 0.f) {
        WindField(R<u64>(Global(App)));
    }
    FreeLocalArray(ticked);
    FreeLocalArray(spawners);
    CallA(0x01cecd60, R<u64>(Global(0x069a1608)), fd, R<u64>(main + 0x140));
    CallA(0x01ceb1c0, R<u64>(Global(0x069a1608)));
    CallA(0x01e44190, fd + 0x31ed8);
    for (u32 i = 0, n = R<u32>(scene + 0x48); i < n; ++i) {
        CallA(0x01ce5a10, fd + 0x31e30, R<u64>(R<u64>(scene + 0x40) + 8ull * i));
    }
    for (u32 i = 0, n = R<u32>(scene + 0x60); i < n; ++i) {
        CallA(0x01ce5bd0, fd + 0x31e30, R<u64>(R<u64>(scene + 0x58) + 8ull * i));
    }
    W<u32>(scene + 0x48, 0);
    W<u32>(scene + 0x60, 0);
    u32 held = 1;
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(scene)).compare_exchange_strong(held, 0u);
}
} // namespace

namespace {
/// Scene_SnapshotToFrameData (0x01e15db0): under the scene lock (+ 0), the scene's frame state copied into the frame data `fd`: the head
/// block, the skin slots and jobs, one record per view (+ 0x1bb38 chain) with its lights, batches and extra record, the main view chain
/// (+ 0x1bb28) with everything drawn in it, then the tail (spawners, wind, cascades, the frame's lists) that releases the lock.
void SceneSnapshot(u64 scene, u64 fd) {
    body_runs.fetch_add(1, std::memory_order_relaxed);
    SceneLock(scene);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(0x01e23950))(fd, R<float>(R<u64>(Global(App)) + 0x19c));
    std::memcpy(reinterpret_cast<void*>(fd), reinterpret_cast<const void*>(scene + 0x1bbb0), 0x5b0);
    W<u64>(fd + 0x29de8, R<u64>(Global(0x069aeae8)));
    {
        const u32 k = R<u32>(Global(0x069aeaf8));
        W<u32>(fd + 0x29df8, R<u32>(Global(0x069aeaf0) + 4ull * k));
        W<u64>(fd + 0x29df0, R<u64>(Global(0x069aeb00) + 8ull * k));
    }
    // skin slots: a visible skinned object's 16-byte slot value at its slot index (< 0x800)
    for (u32 i = 0, n = R<u32>(scene + 0x210); i < n; ++i) {
        const u64 e = R<u64>(R<u64>(scene + 0x208) + 8ull * i);
        const u64 v = R<u64>(e + 0x100);
        if ((v & 6) == 0 || (R<u16>(e + 0x38) & 0x101) != 0) {
            continue;
        }
        const u64 m = R<u64>(e + 0x28);
        if (m == 0 || R<u32>(m + 0x21c) == 0 || static_cast<u32>(v >> 32) > 0x7ff) {
            continue;
        }
        std::memcpy(reinterpret_cast<void*>(fd + 0x29e20 + 16ull * static_cast<u64>(static_cast<s64>(v) >> 32)),
                    reinterpret_cast<const void*>(e + 0x110), 16);
    }
    // skin jobs (0x01e08200) for the objects that skin this frame
    for (u32 i = 0, n = R<u32>(scene + 0x228); i < n; ++i) {
        const u64 e = R<u64>(R<u64>(scene + 0x220) + 8ull * i);
        if (R<u32>(e + 0x18c) == 0) {
            continue;
        }
        const u32 flags = R<u32>(e + 0x38);
        bool run = (flags & 0x40000) != 0;
        if (!run && (flags & 0x101) == 0) {
            const u64 m = R<u64>(e + 0x28);
            run = m != 0 && R<u32>(m + 0x21c) != 0;
        }
        if (run) {
            CallA(0x01e08200, fd, e, u64{0});
        }
    }
    const u64 main = R<u64>(scene + 0x1bb28);
    if (main != 0) {
        W<u32>(main + 0x5b8, R<u32>(main + 0x5b8) | 0x1000);
    }
    if (R<u32>(scene + 0x318) != 0) {
        W<u32>(fd + 0x31ea8, 1);
        const u64 t = R<u64>(R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2f0) + 0x2b0);
        W<u32>(t + 0x2e8, R<u32>(t + 0x2e8) | 4);
    }
    W<u32>(fd + 0x31eac, R<u32>(scene + 0x31c));
    // the plain views (+ 0x1bb38 chain)
    for (u64 p = R<u64>(scene + 0x1bb38); p != 0; p = R<u64>(p)) {
        views.fetch_add(1, std::memory_order_relaxed);
        CallA(0x01dff9a0, fd, R<u64>(p + 0x138), R<u64>(p + 0x140), u64{R<u32>(p + 0x5b8) | 4});
        W<u8>(R<u64>(fd + 0x31e20) + 0xa50, R<u8>(p + 0x5c0));
        LightCall(R<u64>(fd + 0x31e20), R<u64>(R<u64>(p + 0x198)));
        NameSet(R<u64>(fd + 0x31e20) + 0x790, R<u32>(R<u64>(R<u64>(p + 0x198)) + 0xc));
        AddBatches(fd, R<u64>(p + 0x1b0), R<u32>(p + 0x1b8));
        if (const u64 extra = R<u64>(p + 0x5b0); extra != 0) {
            extra_views.fetch_add(1, std::memory_order_relaxed);
            ExtraView(fd, p, extra);
        }
        // (with 0x399a+ instances the engine prints "Cascade%u" names into a local buffer: nothing kept)
        W<u64>(fd + 0x31e20, 0);
        W<u64>(fd + 0x31e28, 0);
    }
    for (u64 p = main; p != 0; p = R<u64>(p)) {
        main_views.fetch_add(1, std::memory_order_relaxed);
        MainView(fd, scene, p, main);
    }
    SceneTail(fd, scene, main);
}
} // namespace

u64 PS4_SYSV_ABI SceneDrawBody(u64 scene, u64 fd, u64, u64, u64, u64, u64, u64) {
    if (Off("body")) {
        return 0;
    }
    SceneSnapshot(scene, fd);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SceneDrawTask(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("task")) {
        return 0;
    }
    task_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(App));
    const u32 side = 1 - R<u32>(app + 0x88);
    W<u32>(app + 0x88, side);
    const u64 fd = R<u64>(app + 0x58 + 8ull * side);
    std::atomic_ref<u32> state(*reinterpret_cast<u32*>(fd + 0x31ef8));
    if (state.load(std::memory_order_acquire) != 0) {
        while (state.load(std::memory_order_acquire) != 3) {
            _mm_pause();
        }
    }
    state.store(1, std::memory_order_release);
    CallA(0x01dfdea0, fd);
    const u64 scene = R<u64>(R<u64>(Global(App)) + 0xa8);
    if (Off("body")) {
        CallA(0x01e15db0, scene, fd);
    } else {
        SceneSnapshot(scene, fd);
    }
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "scene_draw_task") {
        return reinterpret_cast<u64>(&SceneDrawTask);
    }
    if (n == "scene_draw_body") {
        return reinterpret_cast<u64>(&SceneDrawBody);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json diff_at = nlohmann::json::array();
    for (u32 i = 0; i < 0x1f0 / 4; ++i) {
        if (const u32 n = light_diff_at[i].load(); n != 0) {
            diff_at.push_back({fmt::format("{:x}", i * 4), n});
        }
    }
    return {{"lights", {{"runs", light_runs.load()}, {"spots", light_spots.load()}, {"verify_runs", light_verify_runs.load()},
                        {"verify_diffs", light_verify_diffs.load()}, {"diff_at", diff_at}}},
            {"task_runs", task_runs.load()},   {"body_runs", body_runs.load()},     {"views", views.load()},
            {"main_views", main_views.load()}, {"extra_views", extra_views.load()}, {"spawners", spawners_stepped.load()},
            {"wind_sources", wind_sources.load()}};
}

} // namespace Core::NativeSceneDraw
