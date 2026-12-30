// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A1: the scene-to-frame snapshot (SceneDraw) done by our code. Written from the engine's code read in Ghidra (asm
// and decompile side by side, float order traced from the asm; no decompiler output copied). Off with TLG_LEGACY_SCENE_DRAW=1, per part
// with TLG_SCENE_DRAW_OFF=task,body.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include <immintrin.h>
#include <string_view>
#include <utility>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "native/trims.h"
#include "native/native_c_path.h"
#include "native/native_game_fixes.h"
#include "native/native_game_time.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"
#include "native/native_scene_draw.h"
#include "native/vkb_core/vkb_reflex.h"
#include "native/native_render_scene.h"
#include "native/native_test_delay.h"
#include "native/new_engine/engine.h"
#include "native/new_engine/workers.h"
#include "native/vkb_core/vkb_precise_wait.h"

namespace Core::NativeDraw {
void SlotRingAround(u64 frame, void (*body)(void*), void* ctx);
void SlotRingRange(u64 frame, u32 first, u32 upto);
void SlotRingNextCall();
void SetMatrixCallLog(std::vector<std::array<u64, 6>>* log);
}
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
void BatchCall(u64 fd, u64 list, u64 obj, u64 mask, float dist);
void BatchConstants(u64 fd, u64 obj, u64 v, u64 head, bool near);
namespace SceneBatches {
void Begin();
void Flush(u64 fd);
void End(u64 fd);
} // namespace SceneBatches
void AddViewChecked(u64 fd, u64 cam, u64 v, u32 flags);
/// A view record: ours (level 2), or the engine's 0x01dff9a0 with TLG_SCENE_DRAW_OFF=views.
void ViewCall(u64 fd, u64 cam, u64 v, u32 flags) {
    if (Off("views")) {
        CallA(0x01dff9a0, fd, cam, v, u64{flags});
    } else {
        AddViewChecked(fd, cam, v, flags);
    }
}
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
        BatchCall(fd, 0, R<u64>(list + 16ull * i), 0, 0.f);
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
        BatchCall(fd, 0, R<u64>(list + 16ull * i), mask, 0.f);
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
        ViewCall(fd, R<u64>(p + 0x138), R<u64>(p + 0x140), R<u32>(p + 0x5b8));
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
            BatchConstants(fd, g, R<u64>(fd + 0x31e20), head, false);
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
                BatchCall(fd, l, R<u64>(list + 16ull * k), 0, R<float>(list + 16ull * k + 8));
            }
        }
        SceneBatches::Flush(fd); // (what follows adds to the same lists)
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
                BatchCall(fd, R<u32>(item + 0x48), item, 0, 0.f);
            }
            SceneBatches::Flush(fd);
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

// ===== level 2: AddView (0x01dff9a0) =====
namespace {
std::atomic<u64> view_runs{0}, view_found{0}, view_verify_runs{0}, view_verify_diffs{0};
std::atomic<u32> view_diff_at[(0xa60 + 0x1140) / 4];
bool ViewVerify() {
    static const char* v = std::getenv("TLG_SCENE_DRAW_VERIFY");
    return v != nullptr && std::strstr(v, "views") != nullptr;
}
/// The record cells and block cells AddView writes (record offsets from the record start; block offsets from the block start).
constexpr u32 kViewRecordCells[] = {0x0, 0x4, 0x8, 0xc, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x3c, 0x40, 0x44, 0x48, 0x4c, 0x50, 0x54, 0x58, 0x5c, 0x60, 0x64, 0x68, 0x6c, 0x70, 0x74, 0x78, 0x7c, 0x80, 0x84, 0x88, 0x8c, 0x90, 0x94, 0x98, 0x9c, 0xa0, 0xa4, 0xa8, 0xac, 0xb0, 0xb4, 0xb8, 0xbc, 0xc0, 0xc4, 0xc8, 0xcc, 0xd0, 0xd4, 0xd8, 0xdc, 0xe0, 0xe4, 0xe8, 0xec, 0xf0, 0xf4, 0xf8, 0xfc, 0x100, 0x104, 0x108, 0x10c, 0x110, 0x114, 0x118, 0x11c, 0x120, 0x124, 0x128, 0x12c, 0x130, 0x134, 0x138, 0x13c, 0x140, 0x144, 0x148, 0x14c, 0x150, 0x154, 0x158, 0x15c, 0x160, 0x164, 0x168, 0x16c, 0x170, 0x174, 0x178, 0x17c, 0x180, 0x184, 0x188, 0x18c, 0x190, 0x194, 0x198, 0x19c, 0x1a0, 0x1a4, 0x1a8, 0x1ac, 0x1b0, 0x1b4, 0x1b8, 0x1bc, 0x1c0, 0x1c4, 0x1c8, 0x1cc, 0x1d0, 0x1d4, 0x1d8, 0x1dc, 0x1e0, 0x1e4, 0x1e8, 0x1ec, 0x1f0, 0x1f4, 0x1f8, 0x1fc, 0x200, 0x204, 0x208, 0x20c, 0x210, 0x214, 0x218, 0x21c, 0x220, 0x224, 0x228, 0x22c, 0x230, 0x234, 0x238, 0x23c, 0x240, 0x244, 0x248, 0x24c, 0x250, 0x254, 0x258, 0x25c, 0x260, 0x264, 0x268, 0x26c, 0x270, 0x274, 0x278, 0x27c, 0x280, 0x284, 0x288, 0x28c, 0x290, 0x294, 0x2a0, 0x2a4, 0x2a8, 0x2ac, 0x410, 0x414, 0x448, 0x44c, 0x450, 0x454, 0xa40};
constexpr u32 kViewBlockCells[] = {0x0, 0x4, 0x8, 0xc, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x3c, 0x40, 0x44, 0x48, 0x4c, 0x50, 0x54, 0x58, 0x5c, 0x60, 0x64, 0x68, 0x6c, 0x70, 0x74, 0x78, 0x7c, 0x9c, 0xa8, 0x100, 0x104, 0x108, 0x10c, 0x110, 0x114, 0x118, 0x11c, 0x120, 0x124, 0x128, 0x12c, 0x130, 0x134, 0x138, 0x13c};
/// The view's TAA jitter (AddView's): the default matrix's row-3 x / y, plus +-0.5 / width and height on the TAA frames
void ViewJitter(u64 rec, u64 cam, u32 flags, float& JX, float& JY) {
    {
        const float d30 = R<float>(Global(0x069b1730)), d31 = R<float>(Global(0x069b1734));
        if ((flags & 0x71c) != 0) {
            JX = d30;
            JY = d31;
        } else {
            const u64 settings = R<u64>(Global(0x0689eed8));
            const u64 aa = CallA(0x01c58e50, settings, cam);
            const u64 c = R<u64>(R<u64>(rec + 0x448) + 0x2b0);
            float jx = 0.f, jy = 0.f;
            if ((R<u8>(c + 0x2e4) & 4) != 0 && R<u32>(c + 0x230) == 3 && ((R<u32>(c + 0x2e8) & 1) | R<u32>(settings + 0x128)) == 0) {
                const u64 w = R<u64>(aa + 0x48);
                const bool odd = R<u32>(w + 0xa0) != 0;
                const u64 size = R<u64>(w + 0x100);
                jx = (odd ? 0.5f : -0.5f) / static_cast<float>(static_cast<s64>(static_cast<u32>(size)));
                jy = (odd ? -0.5f : 0.5f) / static_cast<float>(static_cast<s64>(size >> 32));
            }
            JX = jx + d30;
            JY = jy + d31;
        }
    }
}
/// AddView's generated matrices (the record's 164 cells and the shader block's 48) from camera `cam` and camera object `v`
void FillViewCells(u64 rec, u64 tb, u64 cam, u64 v, u32 flags, float JX, float JY, u64 vbuf) {
    {
    const float t3 = (R<float>(v + 0x2c) * R<float>(v + 0x18)) - (R<float>(v + 0x28) * R<float>(v + 0x1c));
    const float t6 = (R<float>(v + 0x3c) * R<float>(v + 0x18)) - (R<float>(v + 0x38) * R<float>(v + 0x1c));
    const float t11 = (R<float>(v + 0x4c) * R<float>(v + 0x18)) - (R<float>(v + 0x48) * R<float>(v + 0x1c));
    const float t13 = (R<float>(v + 0x3c) * R<float>(v + 0x28)) - (R<float>(v + 0x38) * R<float>(v + 0x2c));
    const float t16 = (R<float>(v + 0x4c) * R<float>(v + 0x28)) - (R<float>(v + 0x48) * R<float>(v + 0x2c));
    const float t18 = (R<float>(v + 0x4c) * R<float>(v + 0x38)) - (R<float>(v + 0x48) * R<float>(v + 0x3c));
    const float t35 = ((R<float>(v + 0x24) * t18) - (R<float>(v + 0x34) * t16)) + (R<float>(v + 0x44) * t13);
    const float t36 = ((R<float>(v + 0x44) * t6) - (R<float>(v + 0x34) * t11)) + (R<float>(v + 0x14) * t18);
    const float t37 = ((R<float>(v + 0x44) * t3) - (R<float>(v + 0x24) * t11)) + (R<float>(v + 0x14) * t16);
    const float t38 = ((R<float>(v + 0x34) * t3) - (R<float>(v + 0x24) * t6)) + (R<float>(v + 0x14) * t13);
    const float t47 = (t37 * R<float>(v + 0x30)) + (t35 * R<float>(v + 0x10));
    const float t48 = (t36 * R<float>(v + 0x20)) + (t38 * R<float>(v + 0x40));
    const float t51 = t47 - t48;
    const float t52 = t48 - t47;
    const float t55 = (R<float>(v + 0x24) * R<float>(v + 0x10)) - (R<float>(v + 0x14) * R<float>(v + 0x20));
    const float t58 = (R<float>(v + 0x34) * R<float>(v + 0x10)) - (R<float>(v + 0x30) * R<float>(v + 0x14));
    const float t61 = (R<float>(v + 0x44) * R<float>(v + 0x10)) - (R<float>(v + 0x40) * R<float>(v + 0x14));
    const float t64 = (R<float>(v + 0x20) * R<float>(v + 0x34)) - (R<float>(v + 0x30) * R<float>(v + 0x24));
    const float t67 = (R<float>(v + 0x20) * R<float>(v + 0x44)) - (R<float>(v + 0x40) * R<float>(v + 0x24));
    const float t70 = (R<float>(v + 0x30) * R<float>(v + 0x44)) - (R<float>(v + 0x40) * R<float>(v + 0x34));
    const float t71 = 1.0f / t51;
    const float t72 = -t71;
    const float t76 = t71 * t35;
    const float t77 = t72 * t36;
    const float t78 = t71 * t37;
    const float t79 = t72 * t38;
    const float t101 = (((R<float>(v + 0x20) * t18) - (R<float>(v + 0x30) * t16)) + (R<float>(v + 0x40) * t13)) * t72;
    const float t102 = (((R<float>(v + 0x10) * t18) - (R<float>(v + 0x30) * t11)) + (R<float>(v + 0x40) * t6)) * t71;
    const float t103 = (((R<float>(v + 0x10) * t16) - (R<float>(v + 0x20) * t11)) + (R<float>(v + 0x40) * t3)) * t72;
    const float t104 = (((R<float>(v + 0x10) * t13) - (R<float>(v + 0x20) * t6)) + (R<float>(v + 0x30) * t3)) * t71;
    const float t109 = ((t70 * R<float>(v + 0x2c)) + (t64 * R<float>(v + 0x4c))) - (t67 * R<float>(v + 0x3c));
    const float t136 = t58 * R<float>(v + 0x28);
    const float t139 = t55 * R<float>(v + 0x38);
    const float t147 = ((t64 * R<float>(v + 0x18)) + t139) - t136;
    const float t152 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t109) : R<float>(Global(0x69b1720)));
    const float t153 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? ((((t70 * R<float>(v + 0x1c)) + (t58 * R<float>(v + 0x4c))) - (t61 * R<float>(v + 0x3c))) * t72) : R<float>(Global(0x69b1724)));
    const float t154 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * (((t67 * R<float>(v + 0x1c)) + (t55 * R<float>(v + 0x4c))) - (t61 * R<float>(v + 0x2c)))) : R<float>(Global(0x69b1728)));
    const float t155 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? ((((t64 * R<float>(v + 0x1c)) + (t55 * R<float>(v + 0x3c))) - (t58 * R<float>(v + 0x2c))) * t72) : R<float>(Global(0x69b172c)));
    const float t156 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? ((((t70 * R<float>(v + 0x28)) + (t64 * R<float>(v + 0x48))) - (t67 * R<float>(v + 0x38))) * t72) : R<float>(Global(0x69b1730)));
    const float t157 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * (((t70 * R<float>(v + 0x18)) + (t58 * R<float>(v + 0x48))) - (t61 * R<float>(v + 0x38)))) : R<float>(Global(0x69b1734)));
    const float t158 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? ((((t67 * R<float>(v + 0x18)) + (t55 * R<float>(v + 0x48))) - (t61 * R<float>(v + 0x28))) * t72) : R<float>(Global(0x69b1738)));
    const float t159 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? (t71 * t147) : R<float>(Global(0x69b173c)));
    const float t160 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t76 : R<float>(Global(0x69b1700)));
    const float t161 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t77 : R<float>(Global(0x69b1704)));
    const float t162 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t78 : R<float>(Global(0x69b1708)));
    const float t163 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t79 : R<float>(Global(0x69b170c)));
    const float t164 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t101 : R<float>(Global(0x69b1710)));
    const float t165 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t102 : R<float>(Global(0x69b1714)));
    const float t166 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t103 : R<float>(Global(0x69b1718)));
    const float t167 = (((0.f < t51 ? t51 : t52) > 9.999999747378752e-06f) ? t104 : R<float>(Global(0x69b171c)));
    const float t264 = ((R<float>(v + 0x54) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x50) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x58) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x5c) * JX));
    const float t265 = ((R<float>(v + 0x54) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x50) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x58) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x5c) * JY));
    const float t266 = ((R<float>(v + 0x54) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x50) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x58) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x5c) * R<float>(Global(0x69b1738))));
    const float t267 = ((R<float>(v + 0x54) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x50) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x58) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x5c) * R<float>(Global(0x69b173c))));
    const float t268 = ((R<float>(v + 0x64) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x60) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x68) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x6c) * JX));
    const float t269 = ((R<float>(v + 0x64) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x60) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x68) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x6c) * JY));
    const float t270 = ((R<float>(v + 0x64) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x60) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x68) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x6c) * R<float>(Global(0x69b1738))));
    const float t271 = ((R<float>(v + 0x64) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x60) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x68) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x6c) * R<float>(Global(0x69b173c))));
    const float t312 = ((R<float>(v + 0x74) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x70) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x78) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x7c) * JX));
    const float t313 = ((R<float>(v + 0x74) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x70) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x78) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x7c) * JY));
    const float t314 = ((R<float>(v + 0x74) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x70) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x78) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x7c) * R<float>(Global(0x69b1738))));
    const float t315 = ((R<float>(v + 0x74) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x70) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x78) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x7c) * R<float>(Global(0x69b173c))));
    const float t316 = ((R<float>(v + 0x84) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x80) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x88) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x8c) * JX));
    const float t317 = ((R<float>(v + 0x84) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x80) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x88) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x8c) * JY));
    const float t318 = ((R<float>(v + 0x84) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x80) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x88) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x8c) * R<float>(Global(0x69b1738))));
    const float t319 = ((R<float>(v + 0x84) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x80) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x88) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x8c) * R<float>(Global(0x69b173c))));
    const float t368 = ((R<float>(v + 0xd4) * R<float>(Global(0x69b1710))) + (R<float>(v + 0xd0) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0xd8) * R<float>(Global(0x69b1720))) + (R<float>(v + 0xdc) * JX));
    const float t369 = ((R<float>(v + 0xd4) * R<float>(Global(0x69b1714))) + (R<float>(v + 0xd0) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0xd8) * R<float>(Global(0x69b1724))) + (R<float>(v + 0xdc) * JY));
    const float t370 = ((R<float>(v + 0xd4) * R<float>(Global(0x69b1718))) + (R<float>(v + 0xd0) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0xd8) * R<float>(Global(0x69b1728))) + (R<float>(v + 0xdc) * R<float>(Global(0x69b1738))));
    const float t371 = ((R<float>(v + 0xd4) * R<float>(Global(0x69b171c))) + (R<float>(v + 0xd0) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0xd8) * R<float>(Global(0x69b172c))) + (R<float>(v + 0xdc) * R<float>(Global(0x69b173c))));
    const float t372 = ((R<float>(v + 0xe4) * R<float>(Global(0x69b1710))) + (R<float>(v + 0xe0) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0xe8) * R<float>(Global(0x69b1720))) + (R<float>(v + 0xec) * JX));
    const float t373 = ((R<float>(v + 0xe4) * R<float>(Global(0x69b1714))) + (R<float>(v + 0xe0) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0xe8) * R<float>(Global(0x69b1724))) + (R<float>(v + 0xec) * JY));
    const float t374 = ((R<float>(v + 0xe4) * R<float>(Global(0x69b1718))) + (R<float>(v + 0xe0) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0xe8) * R<float>(Global(0x69b1728))) + (R<float>(v + 0xec) * R<float>(Global(0x69b1738))));
    const float t375 = ((R<float>(v + 0xe4) * R<float>(Global(0x69b171c))) + (R<float>(v + 0xe0) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0xe8) * R<float>(Global(0x69b172c))) + (R<float>(v + 0xec) * R<float>(Global(0x69b173c))));
    const float t424 = ((R<float>(v + 0xf4) * R<float>(Global(0x69b1710))) + (R<float>(v + 0xf0) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0xf8) * R<float>(Global(0x69b1720))) + (R<float>(v + 0xfc) * JX));
    const float t425 = ((R<float>(v + 0xf4) * R<float>(Global(0x69b1714))) + (R<float>(v + 0xf0) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0xf8) * R<float>(Global(0x69b1724))) + (R<float>(v + 0xfc) * JY));
    const float t426 = ((R<float>(v + 0xf4) * R<float>(Global(0x69b1718))) + (R<float>(v + 0xf0) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0xf8) * R<float>(Global(0x69b1728))) + (R<float>(v + 0xfc) * R<float>(Global(0x69b1738))));
    const float t427 = ((R<float>(v + 0xf4) * R<float>(Global(0x69b171c))) + (R<float>(v + 0xf0) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0xf8) * R<float>(Global(0x69b172c))) + (R<float>(v + 0xfc) * R<float>(Global(0x69b173c))));
    const float t428 = ((R<float>(v + 0x104) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x100) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x108) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x10c) * JX));
    const float t429 = ((R<float>(v + 0x104) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x100) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x108) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x10c) * JY));
    const float t430 = ((R<float>(v + 0x104) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x100) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x108) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x10c) * R<float>(Global(0x69b1738))));
    const float t431 = ((R<float>(v + 0x104) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x100) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x108) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x10c) * R<float>(Global(0x69b173c))));
    const float t484 = ((R<float>(v + 0x114) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x110) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x118) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x11c) * JX));
    const float t485 = ((R<float>(v + 0x114) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x110) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x118) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x11c) * JY));
    const float t486 = ((R<float>(v + 0x114) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x110) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x118) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x11c) * R<float>(Global(0x69b1738))));
    const float t487 = ((R<float>(v + 0x114) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x110) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x118) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x11c) * R<float>(Global(0x69b173c))));
    const float t488 = ((R<float>(v + 0x124) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x120) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x128) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x12c) * JX));
    const float t489 = ((R<float>(v + 0x124) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x120) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x128) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x12c) * JY));
    const float t490 = ((R<float>(v + 0x124) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x120) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x128) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x12c) * R<float>(Global(0x69b1738))));
    const float t491 = ((R<float>(v + 0x124) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x120) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x128) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x12c) * R<float>(Global(0x69b173c))));
    const float t516 = ((R<float>(v + 0x134) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x130) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x138) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x13c) * JX));
    const float t517 = ((R<float>(v + 0x134) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x130) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x138) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x13c) * JY));
    const float t518 = ((R<float>(v + 0x134) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x130) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x138) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x13c) * R<float>(Global(0x69b1738))));
    const float t519 = ((R<float>(v + 0x134) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x130) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x138) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x13c) * R<float>(Global(0x69b173c))));
    const float t540 = ((R<float>(v + 0x144) * R<float>(Global(0x69b1710))) + (R<float>(v + 0x140) * R<float>(Global(0x69b1700)))) + ((R<float>(v + 0x148) * R<float>(Global(0x69b1720))) + (R<float>(v + 0x14c) * JX));
    const float t541 = ((R<float>(v + 0x144) * R<float>(Global(0x69b1714))) + (R<float>(v + 0x140) * R<float>(Global(0x69b1704)))) + ((R<float>(v + 0x148) * R<float>(Global(0x69b1724))) + (R<float>(v + 0x14c) * JY));
    const float t542 = ((R<float>(v + 0x144) * R<float>(Global(0x69b1718))) + (R<float>(v + 0x140) * R<float>(Global(0x69b1708)))) + ((R<float>(v + 0x148) * R<float>(Global(0x69b1728))) + (R<float>(v + 0x14c) * R<float>(Global(0x69b1738))));
    const float t543 = ((R<float>(v + 0x144) * R<float>(Global(0x69b171c))) + (R<float>(v + 0x140) * R<float>(Global(0x69b170c)))) + ((R<float>(v + 0x148) * R<float>(Global(0x69b172c))) + (R<float>(v + 0x14c) * R<float>(Global(0x69b173c))));
    const float t544 = -R<float>(v + 0x30);
    const float t548 = -R<float>(v + 0x34);
    const float t552 = -R<float>(v + 0x38);
    const float t558 = (t375 * t370) - (t374 * t371);
    const float t561 = (t427 * t370) - (t426 * t371);
    const float t565 = (t431 * t370) - (t430 * t371);
    const float t567 = (t427 * t374) - (t426 * t375);
    const float t570 = (t431 * t374) - (t430 * t375);
    const float t573 = (t431 * t426) - (t430 * t427);
    const float t590 = ((t373 * t573) - (t425 * t570)) + (t429 * t567);
    const float t591 = ((t429 * t561) - (t425 * t565)) + (t369 * t573);
    const float t592 = ((t429 * t558) - (t373 * t565)) + (t369 * t570);
    const float t593 = ((t425 * t558) - (t373 * t561)) + (t369 * t567);
    const float t602 = (t592 * t424) + (t590 * t368);
    const float t603 = (t593 * t428) + (t591 * t372);
    const float t606 = t602 - t603;
    const float t607 = t603 - t602;
    const float t610 = (t373 * t368) - (t369 * t372);
    const float t614 = (t425 * t368) - (t424 * t369);
    const float t616 = (t429 * t368) - (t428 * t369);
    const float t620 = (t372 * t425) - (t424 * t373);
    const float t623 = (t372 * t429) - (t428 * t373);
    const float t625 = (t424 * t429) - (t428 * t425);
    const float t626 = 1.0f / t606;
    const float t627 = -t626;
    const float t631 = t626 * t590;
    const float t632 = t627 * t591;
    const float t633 = t626 * t592;
    const float t634 = t627 * t593;
    const float t656 = (((t372 * t573) - (t424 * t570)) + (t428 * t567)) * t627;
    const float t657 = (((t368 * t573) - (t424 * t565)) + (t428 * t561)) * t626;
    const float t658 = (((t368 * t570) - (t372 * t565)) + (t428 * t558)) * t627;
    const float t659 = (((t368 * t567) - (t372 * t561)) + (t424 * t558)) * t626;
    const float t668 = ((t625 * t371) + (t614 * t431)) - (t616 * t427);
    const float t697 = t614 * t374;
    const float t698 = ((t623 * t370) + (t610 * t430)) - (t616 * t374);
    const float t700 = t610 * t426;
    const float t702 = ((t620 * t370) + t700) - t697;
    const float t707 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t631 : R<float>(Global(0x69b1700)));
    const float t708 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t632 : R<float>(Global(0x69b1704)));
    const float t709 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t633 : R<float>(Global(0x69b1708)));
    const float t710 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t634 : R<float>(Global(0x69b170c)));
    const float t715 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? ((((t625 * t374) + (t620 * t430)) - (t623 * t426)) * t627) : R<float>(Global(0x69b1730)));
    const float t716 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t626 * (((t625 * t370) + (t614 * t430)) - (t616 * t426))) : R<float>(Global(0x69b1734)));
    const float t717 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t698 * t627) : R<float>(Global(0x69b1738)));
    const float t718 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t626 * t702) : R<float>(Global(0x69b173c)));
    const float t719 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t656 : R<float>(Global(0x69b1710)));
    const float t720 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t657 : R<float>(Global(0x69b1714)));
    const float t721 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t658 : R<float>(Global(0x69b1718)));
    const float t722 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? t659 : R<float>(Global(0x69b171c)));
    const float t734 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t626 * (((t625 * t375) + (t620 * t431)) - (t623 * t427))) : R<float>(Global(0x69b1720)));
    const float t735 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t668 * t627) : R<float>(Global(0x69b1724)));
    const float t736 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? (t626 * (((t623 * t371) + (t610 * t431)) - (t616 * t375))) : R<float>(Global(0x69b1728)));
    const float t737 = (((0.f < t606 ? t606 : t607) > 9.999999747378752e-06f) ? ((((t620 * t371) + (t610 * t427)) - (t614 * t375)) * t627) : R<float>(Global(0x69b172c)));
    const float t764 = t271 * R<float>(vbuf + 0x250);
    const float t810 = (((t265 * R<float>(Global(0x69b1710))) + (t264 * R<float>(Global(0x69b1700)))) + (t266 * R<float>(Global(0x69b1720)))) + (t267 * R<float>(vbuf + 0x250));
    const float t811 = (((t265 * R<float>(Global(0x69b1714))) + (t264 * R<float>(Global(0x69b1704)))) + (t266 * R<float>(Global(0x69b1724)))) + (t267 * R<float>(vbuf + 0x254));
    const float t812 = (((t265 * R<float>(Global(0x69b1718))) + (t264 * R<float>(Global(0x69b1708)))) + (t266 * R<float>(Global(0x69b1728)))) + (t267 * R<float>(vbuf + 0x258));
    const float t813 = (((t265 * R<float>(Global(0x69b171c))) + (t264 * R<float>(Global(0x69b170c)))) + (t266 * R<float>(Global(0x69b172c)))) + t267;
    const float t814 = (((t269 * R<float>(Global(0x69b1710))) + (t268 * R<float>(Global(0x69b1700)))) + (t270 * R<float>(Global(0x69b1720)))) + t764;
    const float t815 = (((t269 * R<float>(Global(0x69b1714))) + (t268 * R<float>(Global(0x69b1704)))) + (t270 * R<float>(Global(0x69b1724)))) + (t271 * R<float>(vbuf + 0x254));
    const float t816 = (((t269 * R<float>(Global(0x69b1718))) + (t268 * R<float>(Global(0x69b1708)))) + (t270 * R<float>(Global(0x69b1728)))) + (t271 * R<float>(vbuf + 0x258));
    const float t817 = (((t269 * R<float>(Global(0x69b171c))) + (t268 * R<float>(Global(0x69b170c)))) + (t270 * R<float>(Global(0x69b172c)))) + t271;
    const float t864 = (((t313 * R<float>(Global(0x69b1710))) + (t312 * R<float>(Global(0x69b1700)))) + (t314 * R<float>(Global(0x69b1720)))) + (t315 * R<float>(vbuf + 0x250));
    const float t865 = (((t313 * R<float>(Global(0x69b1714))) + (t312 * R<float>(Global(0x69b1704)))) + (t314 * R<float>(Global(0x69b1724)))) + (t315 * R<float>(vbuf + 0x254));
    const float t866 = (((t313 * R<float>(Global(0x69b1718))) + (t312 * R<float>(Global(0x69b1708)))) + (t314 * R<float>(Global(0x69b1728)))) + (t315 * R<float>(vbuf + 0x258));
    const float t867 = (((t313 * R<float>(Global(0x69b171c))) + (t312 * R<float>(Global(0x69b170c)))) + (t314 * R<float>(Global(0x69b172c)))) + t315;
    const float t868 = (((t317 * R<float>(Global(0x69b1710))) + (t316 * R<float>(Global(0x69b1700)))) + (t318 * R<float>(Global(0x69b1720)))) + (t319 * R<float>(vbuf + 0x250));
    const float t869 = (((t317 * R<float>(Global(0x69b1714))) + (t316 * R<float>(Global(0x69b1704)))) + (t318 * R<float>(Global(0x69b1724)))) + (t319 * R<float>(vbuf + 0x254));
    const float t870 = (((t317 * R<float>(Global(0x69b1718))) + (t316 * R<float>(Global(0x69b1708)))) + (t318 * R<float>(Global(0x69b1728)))) + (t319 * R<float>(vbuf + 0x258));
    const float t871 = (((t317 * R<float>(Global(0x69b171c))) + (t316 * R<float>(Global(0x69b170c)))) + (t318 * R<float>(Global(0x69b172c)))) + t319;
    const float t918 = (((t369 * R<float>(Global(0x69b1710))) + (t368 * R<float>(Global(0x69b1700)))) + (t370 * R<float>(Global(0x69b1720)))) + (t371 * R<float>(vbuf + 0x250));
    const float t919 = (((t369 * R<float>(Global(0x69b1714))) + (t368 * R<float>(Global(0x69b1704)))) + (t370 * R<float>(Global(0x69b1724)))) + (t371 * R<float>(vbuf + 0x254));
    const float t920 = (((t369 * R<float>(Global(0x69b1718))) + (t368 * R<float>(Global(0x69b1708)))) + (t370 * R<float>(Global(0x69b1728)))) + (t371 * R<float>(vbuf + 0x258));
    const float t921 = (((t369 * R<float>(Global(0x69b171c))) + (t368 * R<float>(Global(0x69b170c)))) + (t370 * R<float>(Global(0x69b172c)))) + t371;
    const float t922 = (((t373 * R<float>(Global(0x69b1710))) + (t372 * R<float>(Global(0x69b1700)))) + (t374 * R<float>(Global(0x69b1720)))) + (t375 * R<float>(vbuf + 0x250));
    const float t923 = (((t373 * R<float>(Global(0x69b1714))) + (t372 * R<float>(Global(0x69b1704)))) + (t374 * R<float>(Global(0x69b1724)))) + (t375 * R<float>(vbuf + 0x254));
    const float t924 = (((t373 * R<float>(Global(0x69b1718))) + (t372 * R<float>(Global(0x69b1708)))) + (t374 * R<float>(Global(0x69b1728)))) + (t375 * R<float>(vbuf + 0x258));
    const float t925 = (((t373 * R<float>(Global(0x69b171c))) + (t372 * R<float>(Global(0x69b170c)))) + (t374 * R<float>(Global(0x69b172c)))) + t375;
    const float t958 = ((t425 * R<float>(Global(0x69b1710))) + (t424 * R<float>(Global(0x69b1700)))) + (t426 * R<float>(Global(0x69b1720)));
    const float t959 = ((t425 * R<float>(Global(0x69b1714))) + (t424 * R<float>(Global(0x69b1704)))) + (t426 * R<float>(Global(0x69b1724)));
    const float t960 = ((t425 * R<float>(Global(0x69b1718))) + (t424 * R<float>(Global(0x69b1708)))) + (t426 * R<float>(Global(0x69b1728)));
    const float t961 = ((t425 * R<float>(Global(0x69b171c))) + (t424 * R<float>(Global(0x69b170c)))) + (t426 * R<float>(Global(0x69b172c)));
    const float t962 = ((t429 * R<float>(Global(0x69b1710))) + (t428 * R<float>(Global(0x69b1700)))) + (t430 * R<float>(Global(0x69b1720)));
    const float t963 = ((t429 * R<float>(Global(0x69b1714))) + (t428 * R<float>(Global(0x69b1704)))) + (t430 * R<float>(Global(0x69b1724)));
    const float t964 = ((t429 * R<float>(Global(0x69b1718))) + (t428 * R<float>(Global(0x69b1708)))) + (t430 * R<float>(Global(0x69b1728)));
    const float t965 = ((t429 * R<float>(Global(0x69b171c))) + (t428 * R<float>(Global(0x69b170c)))) + (t430 * R<float>(Global(0x69b172c)));
    const float t966 = t431 * R<float>(vbuf + 0x250);
    const float t967 = t431 * R<float>(vbuf + 0x254);
    const float t968 = t431 * R<float>(vbuf + 0x258);
    const float t969 = t427 * R<float>(vbuf + 0x250);
    const float t970 = t427 * R<float>(vbuf + 0x254);
    const float t972 = t958 + t969;
    const float t973 = t959 + t970;
    const float t974 = t960 + (t427 * R<float>(vbuf + 0x258));
    const float t975 = t961 + t427;
    const float t976 = t962 + t966;
    const float t977 = t963 + t967;
    const float t978 = t964 + t968;
    const float t979 = t965 + t431;
    const float t1064 = (((flags & 0x1000u) != 0.f) ? t922 : t372);
    const float t1065 = (((flags & 0x1000u) != 0.f) ? t973 : t425);
    const float t1066 = (((flags & 0x1000u) != 0.f) ? t923 : t373);
    const float t1067 = (((flags & 0x1000u) != 0.f) ? t919 : t369);
    const float t1068 = (((flags & 0x1000u) != 0.f) ? t869 : t317);
    const float t1069 = (((flags & 0x1000u) != 0.f) ? t924 : t374);
    const float t1070 = (((flags & 0x1000u) != 0.f) ? t920 : t370);
    const float t1071 = (((flags & 0x1000u) != 0.f) ? t870 : t318);
    const float t1072 = (((flags & 0x1000u) != 0.f) ? t866 : t314);
    const float t1073 = (((flags & 0x1000u) != 0.f) ? t921 : t371);
    const float t1074 = (((flags & 0x1000u) != 0.f) ? t871 : t319);
    const float t1075 = (((flags & 0x1000u) != 0.f) ? t867 : t315);
    const float t1076 = (((flags & 0x1000u) != 0.f) ? t817 : t271);
    const float t1077 = (((flags & 0x1000u) != 0.f) ? t918 : t368);
    const float t1078 = (((flags & 0x1000u) != 0.f) ? t868 : t316);
    const float t1079 = (((flags & 0x1000u) != 0.f) ? t864 : t312);
    const float t1080 = (((flags & 0x1000u) != 0.f) ? t814 : t268);
    const float t1081 = (((flags & 0x1000u) != 0.f) ? t865 : t313);
    const float t1082 = (((flags & 0x1000u) != 0.f) ? t815 : t269);
    const float t1083 = (((flags & 0x1000u) != 0.f) ? t811 : t265);
    const float t1084 = (((flags & 0x1000u) != 0.f) ? t977 : t429);
    const float t1085 = (((flags & 0x1000u) != 0.f) ? t816 : t270);
    const float t1086 = (((flags & 0x1000u) != 0.f) ? t812 : t266);
    const float t1087 = (((flags & 0x1000u) != 0.f) ? t978 : t430);
    const float t1088 = (((flags & 0x1000u) != 0.f) ? t974 : t426);
    const float t1089 = (((flags & 0x1000u) != 0.f) ? t813 : t267);
    const float t1090 = (((flags & 0x1000u) != 0.f) ? t979 : t431);
    const float t1091 = (((flags & 0x1000u) != 0.f) ? t975 : t427);
    const float t1092 = (((flags & 0x1000u) != 0.f) ? t925 : t375);
    const float t1093 = (((flags & 0x1000u) != 0.f) ? t810 : t264);
    const float t1094 = (((flags & 0x1000u) != 0.f) ? t976 : t428);
    const float t1095 = (((flags & 0x1000u) != 0.f) ? t972 : t424);
    const float t1096 = 1.0f / static_cast<float>(static_cast<s64>(R<u32>(cam + 0x4c)));
    const float t1101 = 1.0f / (-static_cast<float>(static_cast<s64>(R<u32>(cam + 0x50))));
    const float t1103 = t1096 + t1096;
    const float t1104 = -(static_cast<float>(static_cast<s64>(R<u32>(cam + 0x4c))) * t1096);
    const float t1109 = t1101 + t1101;
    const float t1110 = -(static_cast<float>(static_cast<s64>(R<u32>(cam + 0x50))) * t1101);
    const float t1116 = (t1092 * t1070) - (t1069 * t1073);
    const float t1119 = (t1091 * t1070) - (t1088 * t1073);
    const float t1123 = (t1090 * t1070) - (t1087 * t1073);
    const float t1125 = (t1091 * t1069) - (t1088 * t1092);
    const float t1129 = (t1090 * t1069) - (t1087 * t1092);
    const float t1131 = (t1090 * t1088) - (t1087 * t1091);
    const float t1148 = ((t1066 * t1131) - (t1065 * t1129)) + (t1084 * t1125);
    const float t1149 = ((t1084 * t1119) - (t1065 * t1123)) + (t1067 * t1131);
    const float t1150 = ((t1084 * t1116) - (t1066 * t1123)) + (t1067 * t1129);
    const float t1151 = ((t1065 * t1116) - (t1066 * t1119)) + (t1067 * t1125);
    const float t1160 = (t1150 * t1095) + (t1148 * t1077);
    const float t1161 = (t1151 * t1094) + (t1149 * t1064);
    const float t1164 = t1160 - t1161;
    const float t1165 = t1161 - t1160;
    const float t1168 = (t1066 * t1077) - (t1067 * t1064);
    const float t1171 = (t1065 * t1077) - (t1095 * t1067);
    const float t1174 = (t1084 * t1077) - (t1094 * t1067);
    const float t1178 = (t1064 * t1065) - (t1095 * t1066);
    const float t1181 = (t1064 * t1084) - (t1094 * t1066);
    const float t1183 = (t1095 * t1084) - (t1094 * t1065);
    const float t1184 = 1.0f / t1164;
    const float t1185 = -t1184;
    const float t1189 = t1184 * t1148;
    const float t1190 = t1185 * t1149;
    const float t1191 = t1184 * t1150;
    const float t1192 = t1185 * t1151;
    const float t1214 = (((t1064 * t1131) - (t1095 * t1129)) + (t1094 * t1125)) * t1185;
    const float t1215 = (((t1077 * t1131) - (t1095 * t1123)) + (t1094 * t1119)) * t1184;
    const float t1216 = (((t1077 * t1129) - (t1064 * t1123)) + (t1094 * t1116)) * t1185;
    const float t1217 = (((t1077 * t1125) - (t1064 * t1119)) + (t1095 * t1116)) * t1184;
    const float t1221 = ((t1183 * t1092) + (t1178 * t1090)) - (t1181 * t1091);
    const float t1245 = t1171 * t1069;
    const float t1248 = ((t1183 * t1069) + (t1178 * t1087)) - (t1181 * t1088);
    const float t1250 = t1178 * t1070;
    const float t1253 = ((t1183 * t1070) + (t1171 * t1087)) - (t1174 * t1088);
    const float t1256 = t1174 * t1069;
    const float t1259 = ((t1181 * t1070) + (t1168 * t1087)) - t1256;
    const float t1265 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1189 : R<float>(Global(0x69b1700)));
    const float t1266 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1190 : R<float>(Global(0x69b1704)));
    const float t1267 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1191 : R<float>(Global(0x69b1708)));
    const float t1268 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1192 : R<float>(Global(0x69b170c)));
    const float t1269 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1214 : R<float>(Global(0x69b1710)));
    const float t1270 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1215 : R<float>(Global(0x69b1714)));
    const float t1271 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1216 : R<float>(Global(0x69b1718)));
    const float t1272 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? t1217 : R<float>(Global(0x69b171c)));
    const float t1273 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1248 * t1185) : R<float>(Global(0x69b1730)));
    const float t1274 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1184 * t1253) : R<float>(Global(0x69b1734)));
    const float t1275 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1259 * t1185) : R<float>(Global(0x69b1738)));
    const float t1276 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1184 * ((t1250 + (t1168 * t1088)) - t1245)) : R<float>(Global(0x69b173c)));
    const float t1300 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1184 * t1221) : R<float>(Global(0x69b1720)));
    const float t1301 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? ((((t1183 * t1073) + (t1171 * t1090)) - (t1174 * t1091)) * t1185) : R<float>(Global(0x69b1724)));
    const float t1302 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? (t1184 * (((t1181 * t1073) + (t1168 * t1090)) - (t1174 * t1092))) : R<float>(Global(0x69b1728)));
    const float t1303 = (((0.f < t1164 ? t1164 : t1165) > 9.999999747378752e-06f) ? ((((t1178 * t1073) + (t1168 * t1091)) - (t1171 * t1092)) * t1185) : R<float>(Global(0x69b172c)));
    const float t1324 = (t1076 * t1086) - (t1085 * t1089);
    const float t1327 = (t1075 * t1086) - (t1072 * t1089);
    const float t1331 = (t1074 * t1086) - (t1071 * t1089);
    const float t1333 = (t1075 * t1085) - (t1072 * t1076);
    const float t1337 = (t1074 * t1085) - (t1071 * t1076);
    const float t1339 = (t1074 * t1072) - (t1071 * t1075);
    const float t1356 = ((t1082 * t1339) - (t1081 * t1337)) + (t1068 * t1333);
    const float t1357 = ((t1068 * t1327) - (t1081 * t1331)) + (t1083 * t1339);
    const float t1358 = ((t1068 * t1324) - (t1082 * t1331)) + (t1083 * t1337);
    const float t1359 = ((t1081 * t1324) - (t1082 * t1327)) + (t1083 * t1333);
    const float t1368 = (t1358 * t1079) + (t1356 * t1093);
    const float t1369 = (t1359 * t1078) + (t1357 * t1080);
    const float t1372 = t1368 - t1369;
    const float t1373 = t1369 - t1368;
    const float t1376 = (t1082 * t1093) - (t1083 * t1080);
    const float t1379 = (t1081 * t1093) - (t1079 * t1083);
    const float t1382 = (t1068 * t1093) - (t1078 * t1083);
    const float t1386 = (t1080 * t1081) - (t1079 * t1082);
    const float t1389 = (t1080 * t1068) - (t1078 * t1082);
    const float t1391 = (t1079 * t1068) - (t1078 * t1081);
    const float t1392 = 1.0f / t1372;
    const float t1393 = -t1392;
    const float t1397 = t1392 * t1356;
    const float t1398 = t1393 * t1357;
    const float t1399 = t1392 * t1358;
    const float t1400 = t1393 * t1359;
    const float t1422 = (((t1080 * t1339) - (t1079 * t1337)) + (t1078 * t1333)) * t1393;
    const float t1423 = (((t1093 * t1339) - (t1079 * t1331)) + (t1078 * t1327)) * t1392;
    const float t1424 = (((t1093 * t1337) - (t1080 * t1331)) + (t1078 * t1324)) * t1393;
    const float t1425 = (((t1093 * t1333) - (t1080 * t1327)) + (t1079 * t1324)) * t1392;
    const float t1429 = ((t1391 * t1076) + (t1386 * t1074)) - (t1389 * t1075);
    const float t1453 = t1379 * t1085;
    const float t1456 = ((t1391 * t1085) + (t1386 * t1071)) - (t1389 * t1072);
    const float t1458 = t1386 * t1086;
    const float t1461 = ((t1391 * t1086) + (t1379 * t1071)) - (t1382 * t1072);
    const float t1464 = t1382 * t1085;
    const float t1467 = ((t1389 * t1086) + (t1376 * t1071)) - t1464;
    const float t1473 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1397 : R<float>(Global(0x69b1700)));
    const float t1474 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1398 : R<float>(Global(0x69b1704)));
    const float t1475 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1399 : R<float>(Global(0x69b1708)));
    const float t1476 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1400 : R<float>(Global(0x69b170c)));
    const float t1477 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1422 : R<float>(Global(0x69b1710)));
    const float t1478 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1423 : R<float>(Global(0x69b1714)));
    const float t1479 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1424 : R<float>(Global(0x69b1718)));
    const float t1480 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? t1425 : R<float>(Global(0x69b171c)));
    const float t1481 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1456 * t1393) : R<float>(Global(0x69b1730)));
    const float t1482 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1392 * t1461) : R<float>(Global(0x69b1734)));
    const float t1483 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1467 * t1393) : R<float>(Global(0x69b1738)));
    const float t1484 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1392 * ((t1458 + (t1376 * t1072)) - t1453)) : R<float>(Global(0x69b173c)));
    const float t1508 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1392 * t1429) : R<float>(Global(0x69b1720)));
    const float t1509 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? ((((t1391 * t1089) + (t1379 * t1074)) - (t1382 * t1075)) * t1393) : R<float>(Global(0x69b1724)));
    const float t1510 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? (t1392 * (((t1389 * t1089) + (t1376 * t1074)) - (t1382 * t1076))) : R<float>(Global(0x69b1728)));
    const float t1511 = (((0.f < t1372 ? t1372 : t1373) > 9.999999747378752e-06f) ? ((((t1386 * t1089) + (t1376 * t1075)) - (t1379 * t1076)) * t1393) : R<float>(Global(0x69b172c)));
    W<float>(tb + 0x0, t1265);
    W<float>(tb + 0x4, t1266);
    W<float>(tb + 0x8, t1267);
    W<float>(tb + 0xc, t1268);
    W<float>(tb + 0x10, t1269);
    W<float>(tb + 0x14, t1270);
    W<float>(tb + 0x18, t1271);
    W<float>(tb + 0x1c, t1272);
    W<float>(tb + 0x20, t1300);
    W<float>(tb + 0x24, t1301);
    W<float>(tb + 0x28, t1302);
    W<float>(tb + 0x2c, t1303);
    W<float>(tb + 0x30, t1273);
    W<float>(tb + 0x34, t1274);
    W<float>(tb + 0x38, t1275);
    W<float>(tb + 0x3c, t1276);
    W<float>(tb + 0x40, t160);
    W<float>(tb + 0x44, t161);
    W<float>(tb + 0x48, t162);
    W<float>(tb + 0x4c, t163);
    W<float>(tb + 0x50, t164);
    W<float>(tb + 0x54, t165);
    W<float>(tb + 0x58, t166);
    W<float>(tb + 0x5c, t167);
    W<float>(tb + 0x60, t152);
    W<float>(tb + 0x64, t153);
    W<float>(tb + 0x68, t154);
    W<float>(tb + 0x6c, t155);
    W<float>(tb + 0x70, t156);
    W<float>(tb + 0x74, t157);
    W<float>(tb + 0x78, t158);
    W<float>(tb + 0x7c, t159);
    W<float>(tb + 0x100, t1473);
    W<float>(tb + 0x104, t1474);
    W<float>(tb + 0x108, t1475);
    W<float>(tb + 0x10c, t1476);
    W<float>(tb + 0x110, t1477);
    W<float>(tb + 0x114, t1478);
    W<float>(tb + 0x118, t1479);
    W<float>(tb + 0x11c, t1480);
    W<float>(tb + 0x120, t1508);
    W<float>(tb + 0x124, t1509);
    W<float>(tb + 0x128, t1510);
    W<float>(tb + 0x12c, t1511);
    W<float>(tb + 0x130, t1481);
    W<float>(tb + 0x134, t1482);
    W<float>(tb + 0x138, t1483);
    W<float>(tb + 0x13c, t1484);
    W<float>(rec + 0x0, t160);
    W<float>(rec + 0x4, t161);
    W<float>(rec + 0x8, t162);
    W<float>(rec + 0xc, t163);
    W<float>(rec + 0x10, t164);
    W<float>(rec + 0x14, t165);
    W<float>(rec + 0x18, t166);
    W<float>(rec + 0x1c, t167);
    W<float>(rec + 0x20, t152);
    W<float>(rec + 0x24, t153);
    W<float>(rec + 0x28, t154);
    W<float>(rec + 0x2c, t155);
    W<float>(rec + 0x30, t156);
    W<float>(rec + 0x34, t157);
    W<float>(rec + 0x38, t158);
    W<float>(rec + 0x3c, t159);
    W<float>(rec + 0x40, t1093);
    W<float>(rec + 0x44, t1083);
    W<float>(rec + 0x48, t1086);
    W<float>(rec + 0x4c, t1089);
    W<float>(rec + 0x50, t1080);
    W<float>(rec + 0x54, t1082);
    W<float>(rec + 0x58, t1085);
    W<float>(rec + 0x5c, t1076);
    W<float>(rec + 0x60, t1079);
    W<float>(rec + 0x64, t1081);
    W<float>(rec + 0x68, t1072);
    W<float>(rec + 0x6c, t1075);
    W<float>(rec + 0x70, t1078);
    W<float>(rec + 0x74, t1068);
    W<float>(rec + 0x78, t1071);
    W<float>(rec + 0x7c, t1074);
    W<float>(rec + 0x80, t1077);
    W<float>(rec + 0x84, t1067);
    W<float>(rec + 0x88, t1070);
    W<float>(rec + 0x8c, t1073);
    W<float>(rec + 0x90, t1064);
    W<float>(rec + 0x94, t1066);
    W<float>(rec + 0x98, t1069);
    W<float>(rec + 0x9c, t1092);
    W<float>(rec + 0xa0, t1095);
    W<float>(rec + 0xa4, t1065);
    W<float>(rec + 0xa8, t1088);
    W<float>(rec + 0xac, t1091);
    W<float>(rec + 0xb0, t1094);
    W<float>(rec + 0xb4, t1084);
    W<float>(rec + 0xb8, t1087);
    W<float>(rec + 0xbc, t1090);
    W<float>(rec + 0xc0, t484);
    W<float>(rec + 0xc4, t485);
    W<float>(rec + 0xc8, t486);
    W<float>(rec + 0xcc, t487);
    W<float>(rec + 0xd0, t488);
    W<float>(rec + 0xd4, t489);
    W<float>(rec + 0xd8, t490);
    W<float>(rec + 0xdc, t491);
    W<float>(rec + 0xe0, t516);
    W<float>(rec + 0xe4, t517);
    W<float>(rec + 0xe8, t518);
    W<float>(rec + 0xec, t519);
    W<float>(rec + 0xf0, t540);
    W<float>(rec + 0xf4, t541);
    W<float>(rec + 0xf8, t542);
    W<float>(rec + 0xfc, t543);
    W<float>(rec + 0x100, R<float>(v + 0x150));
    W<float>(rec + 0x104, R<float>(v + 0x154));
    W<float>(rec + 0x108, R<float>(v + 0x158));
    W<float>(rec + 0x10c, R<float>(v + 0x15c));
    W<float>(rec + 0x110, R<float>(v + 0x160));
    W<float>(rec + 0x114, R<float>(v + 0x164));
    W<float>(rec + 0x118, R<float>(v + 0x168));
    W<float>(rec + 0x11c, R<float>(v + 0x16c));
    W<float>(rec + 0x120, R<float>(v + 0x170));
    W<float>(rec + 0x124, R<float>(v + 0x174));
    W<float>(rec + 0x128, R<float>(v + 0x178));
    W<float>(rec + 0x12c, R<float>(v + 0x17c));
    W<float>(rec + 0x130, R<float>(v + 0x180));
    W<float>(rec + 0x134, R<float>(v + 0x184));
    W<float>(rec + 0x138, R<float>(v + 0x188));
    W<float>(rec + 0x13c, R<float>(v + 0x18c));
    W<float>(rec + 0x140, R<float>(v + 0x40));
    W<float>(rec + 0x144, R<float>(v + 0x44));
    W<float>(rec + 0x148, R<float>(v + 0x48));
    W<float>(rec + 0x14c, R<float>(v + 0x4c));
    W<float>(rec + 0x150, t1103);
    W<float>(rec + 0x154, 0.f);
    W<float>(rec + 0x158, 0.f);
    W<float>(rec + 0x15c, 0.f);
    W<float>(rec + 0x160, 0.f);
    W<float>(rec + 0x164, t1109);
    W<float>(rec + 0x168, 0.f);
    W<float>(rec + 0x16c, 0.f);
    W<float>(rec + 0x170, 0.f);
    W<float>(rec + 0x174, 0.f);
    W<float>(rec + 0x180, t1104);
    W<float>(rec + 0x184, t1110);
    W<float>(rec + 0x190, R<float>(v + 0x50));
    W<float>(rec + 0x194, R<float>(v + 0x54));
    W<float>(rec + 0x198, R<float>(v + 0x58));
    W<float>(rec + 0x19c, R<float>(v + 0x5c));
    W<float>(rec + 0x1a0, R<float>(v + 0x60));
    W<float>(rec + 0x1a4, R<float>(v + 0x64));
    W<float>(rec + 0x1a8, R<float>(v + 0x68));
    W<float>(rec + 0x1ac, R<float>(v + 0x6c));
    W<float>(rec + 0x1b0, R<float>(v + 0x70));
    W<float>(rec + 0x1b4, R<float>(v + 0x74));
    W<float>(rec + 0x1b8, R<float>(v + 0x78));
    W<float>(rec + 0x1bc, R<float>(v + 0x7c));
    W<float>(rec + 0x1c0, R<float>(v + 0x80));
    W<float>(rec + 0x1c4, R<float>(v + 0x84));
    W<float>(rec + 0x1c8, R<float>(v + 0x88));
    W<float>(rec + 0x1cc, R<float>(v + 0x8c));
    W<float>(rec + 0x1d0, R<float>(v + 0xd0));
    W<float>(rec + 0x1d4, R<float>(v + 0xd4));
    W<float>(rec + 0x1d8, R<float>(v + 0xd8));
    W<float>(rec + 0x1dc, R<float>(v + 0xdc));
    W<float>(rec + 0x1e0, R<float>(v + 0xe0));
    W<float>(rec + 0x1e4, R<float>(v + 0xe4));
    W<float>(rec + 0x1e8, R<float>(v + 0xe8));
    W<float>(rec + 0x1ec, R<float>(v + 0xec));
    W<float>(rec + 0x1f0, R<float>(v + 0xf0));
    W<float>(rec + 0x1f4, R<float>(v + 0xf4));
    W<float>(rec + 0x1f8, R<float>(v + 0xf8));
    W<float>(rec + 0x1fc, R<float>(v + 0xfc));
    W<float>(rec + 0x200, R<float>(v + 0x100));
    W<float>(rec + 0x204, R<float>(v + 0x104));
    W<float>(rec + 0x208, R<float>(v + 0x108));
    W<float>(rec + 0x20c, R<float>(v + 0x10c));
    W<float>(rec + 0x210, R<float>(v + 0x10));
    W<float>(rec + 0x214, R<float>(v + 0x14));
    W<float>(rec + 0x218, R<float>(v + 0x18));
    W<float>(rec + 0x21c, R<float>(v + 0x1c));
    W<float>(rec + 0x220, R<float>(v + 0x20));
    W<float>(rec + 0x224, R<float>(v + 0x24));
    W<float>(rec + 0x228, R<float>(v + 0x28));
    W<float>(rec + 0x22c, R<float>(v + 0x2c));
    W<float>(rec + 0x230, R<float>(v + 0x30));
    W<float>(rec + 0x234, R<float>(v + 0x34));
    W<float>(rec + 0x238, R<float>(v + 0x38));
    W<float>(rec + 0x23c, R<float>(v + 0x3c));
    W<float>(rec + 0x240, R<float>(v + 0x40));
    W<float>(rec + 0x244, R<float>(v + 0x44));
    W<float>(rec + 0x248, R<float>(v + 0x48));
    W<float>(rec + 0x24c, R<float>(v + 0x4c));
    W<float>(rec + 0x250, t707);
    W<float>(rec + 0x254, t708);
    W<float>(rec + 0x258, t709);
    W<float>(rec + 0x25c, t710);
    W<float>(rec + 0x260, t719);
    W<float>(rec + 0x264, t720);
    W<float>(rec + 0x268, t721);
    W<float>(rec + 0x26c, t722);
    W<float>(rec + 0x270, t734);
    W<float>(rec + 0x274, t735);
    W<float>(rec + 0x278, t736);
    W<float>(rec + 0x27c, t737);
    W<float>(rec + 0x280, t715);
    W<float>(rec + 0x284, t716);
    W<float>(rec + 0x288, t717);
    W<float>(rec + 0x28c, t718);
    W<float>(rec + 0x2a0, t544);
    W<float>(rec + 0x2a4, t548);
    W<float>(rec + 0x2a8, t552);
    W<float>(rec + 0x2ac, R<float>(v + 0x3c));
    }
    W<u32>(tb + 0xa8, 0);
    W<u32>(tb + 0x9c, 0);
}
/// 0x01dff9a0: the view record for camera `cam` and projection object `v` (found if this frame already has it, else made): the camera and
/// two scene pointers, the TAA jitter offset (half a pixel, sign by frame parity, unless flags & 0x71c), the view and projection matrices,
/// their inverses and products (generated from our asm trace: every inverse check keeps both arms, the engine's default matrix when
/// singular), with flags & 0x1000 the main camera's extra matrix (App + 0x48, vtable + 0x68), the viewport scale, and a fresh 0x1140-byte
/// block (fd + 0x31ef0) with the matrices the shaders read. The record becomes current (fd + 0x31e20).
void AddView(u64 fd, u64 cam, u64 v, u32 flags) {
    view_runs.fetch_add(1, std::memory_order_relaxed);
    const u32 n = R<u32>(fd + 0x29dd0);
    for (u32 i = 0; i < n; ++i) {
        const u64 r = fd + 0x5d0 + 0xa60ull * i;
        if (R<u64>(r + 0x290) == cam && R<u64>(r + 0x298) == v) {
            view_found.fetch_add(1, std::memory_order_relaxed);
            W<u64>(fd + 0x31e20, r);
            return;
        }
    }
    W<u32>(fd + 0x29dd0, n + 1);
    const u64 rec = fd + 0x5d0 + 0xa60ull * n;
    W<u64>(rec + 0x290, cam);
    const u64 app = R<u64>(Global(App));
    W<u64>(rec + 0x448, R<u64>(R<u64>(app + 0x108) + 0x2f0));
    W<u64>(rec + 0x450, R<u64>(R<u64>(app + 0x108) + 0x2f8));
    // the jitter: the default matrix's row-3 x / y, plus +-0.5 / width and height on the TAA frames
    float JX, JY;
    ViewJitter(rec, cam, flags, JX, JY);
    alignas(16) u8 vbuf_store[0x300] = {};
    const u64 vbuf = reinterpret_cast<u64>(vbuf_store);
    if ((flags & 0x1000) != 0) {
        const u64 o = R<u64>(app + 0x48);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, 0x68))(vbuf + 0x250, o);
    }
    SwapRef(rec + 0x298, v);
    W<u64>(rec + 0x410, R<u64>(R<u64>(R<u64>(app + 0x108) + 0x2e0) + 0x238));
    W<u32>(rec + 0xa40, flags);
    W<u32>(rec + 0x178, 0xbf800000u);
    W<u32>(rec + 0x17c, 0);
    W<u32>(rec + 0x188, 0x80000000u);
    W<u32>(rec + 0x18c, 0x3f800000u);
    W<u64>(fd + 0x31e20, rec);
    W<u64>(fd + 0x31e28, 0);
    const u64 tb = AlignUp16(R<u64>(fd + 0x5b8));
    W<u64>(fd + 0x5b8, tb + 0x1140);
    W<u64>(fd + 0x31ef0, tb);
    std::memset(reinterpret_cast<void*>(tb), 0, 0x1140);
    FillViewCells(rec, tb, cam, v, flags, JX, JY, vbuf);
}
} // namespace

/// Decoupling prototype (extra frames): the view record `rec` of frame data `fd` rebuilt as AddView builds it, with the camera matrix
/// (v + 0x10, 16 floats) and v + 0x100 (4 floats) replaced; the shader block too when `with_block` (fd + 0x31ef0 is this view's)
bool RefillView(u64 fd, u64 rec, const float* matrix16, const float* p4, bool with_block) {
    const u64 cam = R<u64>(rec + 0x290), v = R<u64>(rec + 0x298);
    if (cam == 0 || v == 0) {
        return false;
    }
    const u32 flags = R<u32>(rec + 0xa40);
    alignas(16) u8 vcopy[0x200];
    std::memcpy(vcopy, reinterpret_cast<const void*>(v), sizeof(vcopy));
    std::memcpy(vcopy + 0x10, matrix16, 64);
    std::memcpy(vcopy + 0x100, p4, 16);
    float JX, JY;
    ViewJitter(rec, cam, flags, JX, JY);
    alignas(16) u8 vbuf_store[0x300] = {};
    const u64 vbuf = reinterpret_cast<u64>(vbuf_store);
    if ((flags & 0x1000) != 0) {
        const u64 o = R<u64>(R<u64>(Global(App)) + 0x48);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, 0x68))(vbuf + 0x250, o);
    }
    alignas(16) static thread_local u8 scratch[0x1140];
    const u64 tb = with_block ? R<u64>(fd + 0x31ef0) : reinterpret_cast<u64>(scratch);
    if (tb == 0) {
        return false;
    }
    // the block's two cells SceneDraw sets after AddView (the probe count: the fog's sample count + 0x9c, + 0xa8) stay the tick's
    const u32 c9c = R<u32>(tb + 0x9c), ca8 = R<u32>(tb + 0xa8);
    FillViewCells(rec, tb, cam, reinterpret_cast<u64>(vcopy), flags, JX, JY, vbuf);
    W<u32>(tb + 0x9c, c9c);
    W<u32>(tb + 0xa8, ca8);
    return true;
}


namespace {
/// AddView, checked against the engine's when TLG_SCENE_DRAW_VERIFY=views: the engine's runs on a scratch frame (count 0, its own block
/// arena) and every cell AddView writes is compared.
void AddViewChecked(u64 fd, u64 cam, u64 v, u32 flags) {
    const u32 before = R<u32>(fd + 0x29dd0);
    AddView(fd, cam, v, flags);
    if (!ViewVerify() || R<u32>(fd + 0x29dd0) == before) {
        return;
    }
    static thread_local std::vector<u8> scratch;
    scratch.assign(0x31f00 + 0x1200, 0);
    const u64 s = (reinterpret_cast<u64>(scratch.data()) + 15) & ~u64{15};
    W<u64>(s + 0x5b8, s + 0x31f00);
    CallA(0x01dff9a0, s, cam, v, u64{flags});
    view_verify_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 ours = R<u64>(fd + 0x31e20), theirs = s + 0x5d0;
    const u64 ours_tb = R<u64>(fd + 0x31ef0), theirs_tb = R<u64>(s + 0x31ef0);
    bool diff = false;
    const auto cmp = [&](u64 a, u64 b, u32 off, u32 slot) {
        if (R<u32>(a + off) != R<u32>(b + off)) {
            view_diff_at[slot].fetch_add(1, std::memory_order_relaxed);
            if (!diff && view_verify_diffs.load() < 4) {
                LOG_WARNING(Core, "scene_draw verify: view {} +0x{:x} ours {:08x} engine {:08x}", slot < 0xa60 / 4 ? "record" : "block", off,
                            R<u32>(a + off), R<u32>(b + off));
            }
            diff = true;
        }
    };
    for (const u32 off : kViewRecordCells) {
        cmp(ours, theirs, off, off / 4);
    }
    for (const u32 off : kViewBlockCells) {
        cmp(ours_tb, theirs_tb, off, 0xa60 / 4 + off / 4);
    }
    if (diff) {
        view_verify_diffs.fetch_add(1, std::memory_order_relaxed);
    }
    SwapRef(theirs + 0x298, 0);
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
// ===== level 2: BuildBatches (0x01e05330) =====
Core::Trims::Tally batch_runs{0}, batch_heads{0}, batch_objects{0};
/// One more element in an engine array (data + 0, count + 8, capacity + 0xc, allocator + 0x10): grown by (count / 2 + 1, at most
/// `step_max`) when full (blocks aligned `align`, the block's allocator from its header word - 0xe). Returns the data; `index` = old count.
u64 GrowN(u64 array_at, u32 elem, u32 align, u32 step_max, u32& index) {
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
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, align, 1);
        } else {
            const u64 a = AllocatorAt(R<u16>(data - 0xe));
            data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, data, bytes, align, 1);
        }
        W<u64>(array_at, data);
    }
    return data;
}
void PushPtr(u64 array_at, u64 value) {
    u32 i = 0;
    const u64 d = GrowN(array_at, 8, 8, 0x80000, i);
    W<u64>(d + 8ull * i, value);
}
/// `value` inserted at `pos` of an engine array (count read before the insert), elements above moved up (the engine's memmove 0x024bf538).
void InsertAt(u64 array_at, u32 elem, u32 step_max, u32 pos, u64 value) {
    const u32 above = R<u32>(array_at + 8) - pos;
    u32 i = 0;
    const u64 d = GrowN(array_at, elem, elem, step_max, i);
    if (above == 0) {
        if (elem == 8) {
            W<u64>(d + 8ull * i, value);
        } else {
            W<u32>(d + 4ull * i, static_cast<u32>(value));
        }
        return;
    }
    std::memmove(reinterpret_cast<void*>(d + elem + u64{elem} * pos), reinterpret_cast<const void*>(d + u64{elem} * pos), u64{above * elem});
    const u64 at = R<u64>(array_at) + u64{elem} * pos;
    if (elem == 8) {
        W<u64>(at, value);
    } else {
        W<u32>(at, static_cast<u32>(value));
    }
}
Core::Trims::Tally constants_ours{0}, constants_engine{0};
float rsqrt(float x) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
}
/// vmaxss a, b: a when a > b, else b (b for NaN).
float maxss(float a, float b) {
    return a > b ? a : b;
}
/// 0x01e03e40: a batch head's per-object constants into its slot buffer (head + 0x68 -> + 0x130 -> + 0x30) and its bounds. The usual
/// object (flags & 0x10109e == 0): the model matrix and its previous frame, the model times the view rows (row 3 from the default matrix,
/// the position made camera-relative), those times the projection (`near`: the near projection v + 0x80, else v + 0x1d0) and the axis
/// scales' reciprocals (generated from our asm trace). Flags 0x101000: the default matrix and the model scaled by two screen constants;
/// flags 0x10: the view's own matrices. The billboard paths (flags 0x80 / 8 / 4 / 2; none seen in the cave or the heaviest save) still run
/// in the engine's function (counted).
/// The usual object's block (flags & 0x10109e == 0): `s` from model / previous model `m` (+ 0x190 .. + 0x20c) and view record `v`
void ObjectConstants(u64 s, u64 m, u64 v, bool near) {
    {
        const u64 pv = v + (near ? 0x80 : 0x1d0);
        const float t53 = ((R<float>(v + 0x10) * R<float>(m + 0x194)) + (R<float>(v) * R<float>(m + 0x190))) + ((R<float>(v + 0x20) * R<float>(m + 0x198)) + (R<float>(Global(0x69b1730)) * R<float>(m + 0x19c)));
        const float t54 = ((R<float>(v + 0x14) * R<float>(m + 0x194)) + (R<float>(v + 0x4) * R<float>(m + 0x190))) + ((R<float>(v + 0x24) * R<float>(m + 0x198)) + (R<float>(Global(0x69b1734)) * R<float>(m + 0x19c)));
        const float t55 = ((R<float>(v + 0x18) * R<float>(m + 0x194)) + (R<float>(v + 0x8) * R<float>(m + 0x190))) + ((R<float>(v + 0x28) * R<float>(m + 0x198)) + (R<float>(Global(0x69b1738)) * R<float>(m + 0x19c)));
        const float t56 = ((R<float>(v + 0x1c) * R<float>(m + 0x194)) + (R<float>(v + 0xc) * R<float>(m + 0x190))) + ((R<float>(v + 0x2c) * R<float>(m + 0x198)) + (R<float>(Global(0x69b173c)) * R<float>(m + 0x19c)));
        const float t57 = ((R<float>(v + 0x10) * R<float>(m + 0x1a4)) + (R<float>(v) * R<float>(m + 0x1a0))) + ((R<float>(v + 0x20) * R<float>(m + 0x1a8)) + (R<float>(Global(0x69b1730)) * R<float>(m + 0x1ac)));
        const float t58 = ((R<float>(v + 0x14) * R<float>(m + 0x1a4)) + (R<float>(v + 0x4) * R<float>(m + 0x1a0))) + ((R<float>(v + 0x24) * R<float>(m + 0x1a8)) + (R<float>(Global(0x69b1734)) * R<float>(m + 0x1ac)));
        const float t59 = ((R<float>(v + 0x18) * R<float>(m + 0x1a4)) + (R<float>(v + 0x8) * R<float>(m + 0x1a0))) + ((R<float>(v + 0x28) * R<float>(m + 0x1a8)) + (R<float>(Global(0x69b1738)) * R<float>(m + 0x1ac)));
        const float t60 = ((R<float>(v + 0x1c) * R<float>(m + 0x1a4)) + (R<float>(v + 0xc) * R<float>(m + 0x1a0))) + ((R<float>(v + 0x2c) * R<float>(m + 0x1a8)) + (R<float>(Global(0x69b173c)) * R<float>(m + 0x1ac)));
        const float t83 = R<float>(m + 0x1c4) - R<float>(v + 0x144);
        const float t84 = ((R<float>(v + 0x10) * R<float>(m + 0x1b4)) + (R<float>(v) * R<float>(m + 0x1b0))) + ((R<float>(v + 0x20) * R<float>(m + 0x1b8)) + (R<float>(Global(0x69b1730)) * R<float>(m + 0x1bc)));
        const float t85 = ((R<float>(v + 0x14) * R<float>(m + 0x1b4)) + (R<float>(v + 0x4) * R<float>(m + 0x1b0))) + ((R<float>(v + 0x24) * R<float>(m + 0x1b8)) + (R<float>(Global(0x69b1734)) * R<float>(m + 0x1bc)));
        const float t86 = ((R<float>(v + 0x18) * R<float>(m + 0x1b4)) + (R<float>(v + 0x8) * R<float>(m + 0x1b0))) + ((R<float>(v + 0x28) * R<float>(m + 0x1b8)) + (R<float>(Global(0x69b1738)) * R<float>(m + 0x1bc)));
        const float t87 = ((R<float>(v + 0x1c) * R<float>(m + 0x1b4)) + (R<float>(v + 0xc) * R<float>(m + 0x1b0))) + ((R<float>(v + 0x2c) * R<float>(m + 0x1b8)) + (R<float>(Global(0x69b173c)) * R<float>(m + 0x1bc)));
        const float t88 = R<float>(m + 0x1c0) - R<float>(v + 0x140);
        const float t101 = R<float>(m + 0x1c8) - R<float>(v + 0x148);
        const float t114 = ((t83 * R<float>(v + 0x10)) + (t88 * R<float>(v))) + ((t101 * R<float>(v + 0x20)) + (R<float>(Global(0x69b1730)) * R<float>(m + 0x1cc)));
        const float t115 = ((t83 * R<float>(v + 0x14)) + (t88 * R<float>(v + 0x4))) + ((t101 * R<float>(v + 0x24)) + (R<float>(Global(0x69b1734)) * R<float>(m + 0x1cc)));
        const float t116 = ((t83 * R<float>(v + 0x18)) + (t88 * R<float>(v + 0x8))) + ((t101 * R<float>(v + 0x28)) + (R<float>(Global(0x69b1738)) * R<float>(m + 0x1cc)));
        const float t117 = ((t83 * R<float>(v + 0x1c)) + (t88 * R<float>(v + 0xc))) + ((t101 * R<float>(v + 0x2c)) + (R<float>(Global(0x69b173c)) * R<float>(m + 0x1cc)));
        const float t128 = ((R<float>(m + 0x1b4) * R<float>(m + 0x1b4)) + (R<float>(m + 0x1b0) * R<float>(m + 0x1b0))) + (R<float>(m + 0x1b8) * R<float>(m + 0x1b8));
        const float t129 = ((R<float>(m + 0x194) * R<float>(m + 0x194)) + (R<float>(m + 0x190) * R<float>(m + 0x190))) + (R<float>(m + 0x198) * R<float>(m + 0x198));
        const float t130 = ((R<float>(m + 0x1a4) * R<float>(m + 0x1a4)) + (R<float>(m + 0x1a0) * R<float>(m + 0x1a0))) + (R<float>(m + 0x1a8) * R<float>(m + 0x1a8));
        const float t131 = rsqrt(t129);
        const float t132 = rsqrt(t130);
        const float t138 = rsqrt(t128);
        W<float>(s + 0x70, R<float>(m + 0x1b0));
        W<float>(s + 0x74, R<float>(m + 0x1b4));
        W<float>(s + 0x78, R<float>(m + 0x1b8));
        W<float>(s + 0x7c, R<float>(m + 0x1bc));
        W<float>(s + 0x80, R<float>(m + 0x1c0));
        W<float>(s + 0x84, R<float>(m + 0x1c4));
        W<float>(s + 0x88, R<float>(m + 0x1c8));
        W<float>(s + 0x8c, R<float>(m + 0x1cc));
        W<float>(s + 0x50, R<float>(m + 0x190));
        W<float>(s + 0x54, R<float>(m + 0x194));
        W<float>(s + 0x58, R<float>(m + 0x198));
        W<float>(s + 0x5c, R<float>(m + 0x19c));
        W<float>(s + 0x60, R<float>(m + 0x1a0));
        W<float>(s + 0x64, R<float>(m + 0x1a4));
        W<float>(s + 0x68, R<float>(m + 0x1a8));
        W<float>(s + 0x6c, R<float>(m + 0x1ac));
        W<float>(s + 0x100, R<float>(m + 0x1f0));
        W<float>(s + 0x104, R<float>(m + 0x1f4));
        W<float>(s + 0x108, R<float>(m + 0x1f8));
        W<float>(s + 0x10c, R<float>(m + 0x1fc));
        W<float>(s + 0x110, R<float>(m + 0x200));
        W<float>(s + 0x114, R<float>(m + 0x204));
        W<float>(s + 0x118, R<float>(m + 0x208));
        W<float>(s + 0x11c, R<float>(m + 0x20c));
        W<float>(s + 0xe0, R<float>(m + 0x1d0));
        W<float>(s + 0xe4, R<float>(m + 0x1d4));
        W<float>(s + 0xe8, R<float>(m + 0x1d8));
        W<float>(s + 0xec, R<float>(m + 0x1dc));
        W<float>(s + 0xf0, R<float>(m + 0x1e0));
        W<float>(s + 0xf4, R<float>(m + 0x1e4));
        W<float>(s + 0xf8, R<float>(m + 0x1e8));
        W<float>(s + 0xfc, R<float>(m + 0x1ec));
        W<float>(s + 0x120, (1.0f / (maxss(9.999999747378752e-06f, (t129 == 0.f ? 0.f : ((((t131 * t131) * t129) + -3.0f) * ((t131 * -0.5f) * t129)))))));
        W<float>(s + 0x124, (1.0f / (maxss(9.999999747378752e-06f, (t130 == 0.f ? 0.f : ((((t132 * t132) * t130) + -3.0f) * ((t132 * -0.5f) * t130)))))));
        W<float>(s + 0x128, (1.0f / (maxss(9.999999747378752e-06f, (t128 == 0.f ? 0.f : ((((t138 * t138) * t128) + -3.0f) * ((t138 * -0.5f) * t128)))))));
        W<u32>(s + 0x12c, 0x3f800000u);
        W<float>(s + 0x90, t53);
        W<float>(s + 0x94, t54);
        W<float>(s + 0x98, t55);
        W<float>(s + 0x9c, t56);
        W<float>(s + 0xa0, t57);
        W<float>(s + 0xa4, t58);
        W<float>(s + 0xa8, t59);
        W<float>(s + 0xac, t60);
        W<float>(s + 0xb0, t84);
        W<float>(s + 0xb4, t85);
        W<float>(s + 0xb8, t86);
        W<float>(s + 0xbc, t87);
        W<float>(s + 0xc0, t114);
        W<float>(s + 0xc4, t115);
        W<float>(s + 0xc8, t116);
        W<float>(s + 0xcc, t117);
        W<float>(s + 0x10, (((R<float>(pv + 0x10) * t54) + (R<float>(pv) * t53)) + ((R<float>(pv + 0x20) * t55) + (R<float>(pv + 0x30) * t56))));
        W<float>(s + 0x14, (((R<float>(pv + 0x14) * t54) + (R<float>(pv + 0x4) * t53)) + ((R<float>(pv + 0x24) * t55) + (R<float>(pv + 0x34) * t56))));
        W<float>(s + 0x18, (((R<float>(pv + 0x18) * t54) + (R<float>(pv + 0x8) * t53)) + ((R<float>(pv + 0x28) * t55) + (R<float>(pv + 0x38) * t56))));
        W<float>(s + 0x1c, (((R<float>(pv + 0x1c) * t54) + (R<float>(pv + 0xc) * t53)) + ((R<float>(pv + 0x2c) * t55) + (R<float>(pv + 0x3c) * t56))));
        W<float>(s + 0x20, (((R<float>(pv + 0x10) * t58) + (R<float>(pv) * t57)) + ((R<float>(pv + 0x20) * t59) + (R<float>(pv + 0x30) * t60))));
        W<float>(s + 0x24, (((R<float>(pv + 0x14) * t58) + (R<float>(pv + 0x4) * t57)) + ((R<float>(pv + 0x24) * t59) + (R<float>(pv + 0x34) * t60))));
        W<float>(s + 0x28, (((R<float>(pv + 0x18) * t58) + (R<float>(pv + 0x8) * t57)) + ((R<float>(pv + 0x28) * t59) + (R<float>(pv + 0x38) * t60))));
        W<float>(s + 0x2c, (((R<float>(pv + 0x1c) * t58) + (R<float>(pv + 0xc) * t57)) + ((R<float>(pv + 0x2c) * t59) + (R<float>(pv + 0x3c) * t60))));
        W<float>(s + 0x30, (((R<float>(pv + 0x10) * t85) + (R<float>(pv) * t84)) + ((R<float>(pv + 0x20) * t86) + (R<float>(pv + 0x30) * t87))));
        W<float>(s + 0x34, (((R<float>(pv + 0x14) * t85) + (R<float>(pv + 0x4) * t84)) + ((R<float>(pv + 0x24) * t86) + (R<float>(pv + 0x34) * t87))));
        W<float>(s + 0x38, (((R<float>(pv + 0x18) * t85) + (R<float>(pv + 0x8) * t84)) + ((R<float>(pv + 0x28) * t86) + (R<float>(pv + 0x38) * t87))));
        W<float>(s + 0x3c, (((R<float>(pv + 0x1c) * t85) + (R<float>(pv + 0xc) * t84)) + ((R<float>(pv + 0x2c) * t86) + (R<float>(pv + 0x3c) * t87))));
        W<float>(s + 0x40, (((R<float>(pv + 0x10) * t115) + (R<float>(pv) * t114)) + ((R<float>(pv + 0x20) * t116) + (R<float>(pv + 0x30) * t117))));
        W<float>(s + 0x44, (((R<float>(pv + 0x14) * t115) + (R<float>(pv + 0x4) * t114)) + ((R<float>(pv + 0x24) * t116) + (R<float>(pv + 0x34) * t117))));
        W<float>(s + 0x48, (((R<float>(pv + 0x18) * t115) + (R<float>(pv + 0x8) * t114)) + ((R<float>(pv + 0x28) * t116) + (R<float>(pv + 0x38) * t117))));
        W<float>(s + 0x4c, (((R<float>(pv + 0x1c) * t115) + (R<float>(pv + 0xc) * t114)) + ((R<float>(pv + 0x2c) * t116) + (R<float>(pv + 0x3c) * t117))));
    }
}

/// Where SceneDraw's time goes, in cycles (TLG_NE_STEP_TIME=1; the task's thread only): scene_draw.split of /stats
enum class Part : u32 { WaitFrame, Reset, Head, PlainViews, MainViews, Tail, Batches, Body, Constants, Count };
constexpr const char* PartNames[] = {"wait_for_the_frame_data", "reset", "head", "plain_views", "main_views", "tail", "batches", "batches_without_ring_copy", "of_it_constants"};
std::array<std::atomic<u64>, static_cast<size_t>(Part::Count)> split{};
struct Timed {
    explicit Timed(Part p) : part(p), from(Core::NewEngine::TimesSteps() ? __rdtsc() : 0) {}
    ~Timed() {
        if (from != 0) {
            auto& c = split[static_cast<size_t>(part)];
            c.store(c.load(std::memory_order_relaxed) + (__rdtsc() - from), std::memory_order_relaxed);
        }
    }
    Part part;
    u64 from;
};
/// Extra frames: the usual-object blocks of a tick (by frame data), for RefillObjects
struct ObjectLog {
    u64 s, v;
    bool near;
    std::array<u8, 0x80> m; ///< the model and the previous model (m + 0x190 .. + 0x20c) as SceneDraw read them
};
std::mutex object_log_mutex;
std::unordered_map<u64, std::vector<ObjectLog>> object_log;
std::atomic<u64> c_obj_logged{0}, c_obj_refilled{0}, c_obj_refill_runs{0};
bool ObjectLogOn() {
    return Core::TestDelay::ExtraFrames() != 0 && Core::TestDelay::ExtraObjects() != 0;
}
void ObjectLogBegin(u64 fd) {
    if (!ObjectLogOn()) {
        return;
    }
    std::scoped_lock lock{object_log_mutex};
    object_log[fd].clear();
}

void BatchConstants(u64 fd, u64 obj, u64 v, u64 head, bool near) {
    const u64 m = R<u64>(obj + 0x28);
    if (m == 0) {
        return;
    }
    const u32 flags = R<u32>(obj + 0x38);
    const u64 s = R<u64>(R<u64>(R<u64>(head + 0x68) + 0x130) + 0x30);
    if ((flags & 0x10109e) == 0) {
        ObjectConstants(s, m, v, near);
        if (ObjectLogOn()) [[unlikely]] {
            ObjectLog e{s, v, near, {}};
            std::memcpy(e.m.data(), reinterpret_cast<const void*>(m + 0x190), 0x80);
            std::scoped_lock lock{object_log_mutex};
            object_log[fd].push_back(e);
            c_obj_logged.fetch_add(1, std::memory_order_relaxed);
        }
    } else if ((flags & 0x10) != 0) {
        std::memcpy(reinterpret_cast<void*>(s + 0xe0), reinterpret_cast<const void*>(m + 0x1d0), 0x40);
        std::memcpy(reinterpret_cast<void*>(s + 0x90), reinterpret_cast<const void*>(v), 0x40);
        std::memcpy(reinterpret_cast<void*>(s + 0x10), reinterpret_cast<const void*>(v + (near ? 0x40 : 0x190)), 0x40);
    } else if ((flags & 0x101000) != 0) {
        std::memcpy(reinterpret_cast<void*>(s + 0xe0), reinterpret_cast<const void*>(m + 0x1d0), 0x40);
        std::memcpy(reinterpret_cast<void*>(s + 0x90), reinterpret_cast<const void*>(Global(0x069b1700)), 0x40);
        const float sx = R<float>(Global(0x024f1af8)), sy = R<float>(Global(0x024f1afc));
        for (u32 r = 0; r < 4; ++r) {
            W<float>(s + 0x10 + 0x10 * r, sx * R<float>(m + 0x190 + 0x10 * r));
            W<float>(s + 0x14 + 0x10 * r, sy * R<float>(m + 0x194 + 0x10 * r));
            W<u32>(s + 0x18 + 0x10 * r, 0);
            W<u32>(s + 0x1c + 0x10 * r, R<u32>(m + 0x19c + 0x10 * r));
        }
    } else {
        constants_engine.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a1_billboard_constants", "billboard batch constants (object flags {:#x}), engine function", flags);
        CallA(0x01e03e40, fd, obj, v, head, u64{near ? 1u : 0u});
        return;
    }
    constants_ours.fetch_add(1, std::memory_order_relaxed);
    if (const u64 shared = R<u64>(obj + 0xa0); shared != 0) {
        std::memcpy(reinterpret_cast<void*>(head), reinterpret_cast<const void*>(shared + 0x50), 0x20);
        W<u32>(head + 0xc, R<u32>(obj + 0xc8));
        W<u32>(head + 0x1c, R<u32>(obj + 0xd8));
    } else {
        std::memcpy(reinterpret_cast<void*>(head), reinterpret_cast<const void*>(obj + 0xc0), 0x20);
    }
}
/// The next scene slot (ring 0x069b1630 + group 0x069b1678, index fd + 0x31ea4): when the ring is used up, 256 more slot objects (0x140
/// bytes each, with a 0x130-byte GPU buffer made by 0x0246ddd0 at + 0x130) are added first.
u64 NextSlot(u64 fd) {
    u32 group = R<u32>(Global(0x069b1678));
    u32 at = R<u32>(fd + 0x31ea4);
    {
        const u64 ring = Global(0x069b1630) + 0x18ull * group;
        if (R<u32>(ring + 8) <= at) {
            const u32 want = R<u32>(ring + 8) + 0x100;
            if (R<u32>(ring + 0xc) < want) {
                W<u32>(ring + 0xc, want);
                const u64 bytes = u64{static_cast<u32>(want << 3)};
                const u64 data = R<u64>(ring);
                u64 fresh;
                if (data == 0) {
                    const u64 a = AllocatorAt(R<u32>(ring + 0x10));
                    fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, 8, 1);
                } else {
                    const u64 a = AllocatorAt(R<u16>(data - 0xe));
                    fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, 0x28))(a, data, bytes, 8, 1);
                }
                W<u64>(ring, fresh);
            }
            for (int k = 0; k < 0x100; ++k) {
                const u64 o = CallA(0x024bd918, u64{0x140});
                std::memset(reinterpret_cast<void*>(o), 0, 0x138);
                struct alignas(16) BufferDesc {
                    u32 size, pad0, kind, pad1;
                    u64 extra;
                } desc{0x130, 0, 4, 0, 0};
                CallA(0x0246ddd0, R<u64>(R<u64>(Global(0x0689eed8)) + 0x2c8), reinterpret_cast<u64>(&desc), u64{0}, o + 0x130);
                PushPtr(Global(0x069b1630) + 0x18ull * R<u32>(Global(0x069b1678)), o);
            }
            group = R<u32>(Global(0x069b1678));
            at = R<u32>(fd + 0x31ea4);
        }
    }
    const u64 slot = R<u64>(R<u64>(Global(0x069b1630) + 0x18ull * group) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(at))));
    W<u32>(fd + 0x31ea4, at + 1);
    return slot;
}
/// A mesh's render object (0x500 bytes, made on first use: constructor 0x01c80b60, vtable 0x026f0170, set up by 0x01eeb440 / 0x01eeb610).
void MakeRenderObject(u64 mesh) {
    batch_objects.fetch_add(1, std::memory_order_relaxed);
    W<u32>(mesh + 0x1e4, 1);
    const u64 o = CallA(0x024bd918, u64{0x500});
    CallA(0x01c80b60, o);
    W<u64>(o, Global(0x026f0170));
    for (const u32 base : {0x20u, 0xd0u, 0x180u, 0x230u, 0x2e0u, 0x390u}) {
        std::memset(reinterpret_cast<void*>(o + base), 0, 0xa0);
        W<u64>(o + base + 0xa0, 0);
    }
    W<u32>(o + 0x440, 0);
    W<u32>(o + 0x444, 0);
    W<u32>(o + 0x448, 1);
    W<u64>(o + 0x4e0, 0);
    W<u32>(o + 0x4e8, 0);
    W<u64>(o + 0x4f0, 0);
    W<u32>(o + 0x4f8, 0);
    CallA(0x01eeb440, o, mesh);
    W<u64>(mesh + 0x38, o);
    CallA(0x01eeb610, o, mesh);
}
/// 0x01e05330: the batches of one scene object `obj` for draw list `list` of the current view (fd + 0x31e20), `mask` the view's LOD bits,
/// `dist` its distance. Its instances (the LOD sub-list when the mask picks one, else the instance source / + 0x68) are sorted into six
/// mesh kinds; each kind gets 0x38-byte instance records and a 0x80-byte batch head (kinds 2 and 4: one head per instance, kept sorted
/// by the mesh key in the view's sorted lists) with a scene slot, pushed to the view's list for its kind and the object's flags; the
/// head's shader data comes from 0x01e03e40.
void BuildBatches(u64 fd, u32 list, u64 obj, u32 mask, float dist) {
    batch_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(obj + 0x28) == 0) {
        return;
    }
    const u64 src = R<u64>(obj + 0x98);
    const u32 flags = R<u32>(obj + 0x38);
    const bool via_src = src != 0 && R<u64>(src + 0x38) == obj;
    u64 inst = via_src ? reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(src, 0x40))(src) : obj + 0x68;
    LocalArray lod = NewLocalArray();
    const u64 lod_at = reinterpret_cast<u64>(&lod);
    const u32 objmask = R<u32>(obj + 0xb0);
    bool proceed = true;
    if ((objmask & mask) >= 2 && R<u32>(obj + 0xe8) != 0) {
        const u32 pick = static_cast<u32>(std::popcount(objmask & (mask - 1)));
        if (R<u32>(obj + 0xe8) > pick) {
            const u64 lists = R<u64>(obj + 0xe0);
            const u32 n0 = R<u32>(R<u64>(lists + 8ull * pick) + 0x30);
            if (n0 == 0) {
                proceed = false;
            } else {
                if (lod.capacity < n0) {
                    lod.capacity = n0;
                    const u64 bytes = u64{static_cast<u32>(n0 << 3)};
                    const u64 a = AllocatorAt(lod.allocator);
                    lod.data = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, bytes, 8, 1);
                }
                for (u32 i = 0; i < R<u32>(R<u64>(lists + 8ull * pick) + 0x30); ++i) {
                    const u64 p = R<u64>(R<u64>(R<u64>(lists + 8ull * pick) + 0x28) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
                    AddRef(p);
                    u32 at = 0;
                    const u64 d = GrowN(lod_at, 8, 8, 0x80000, at);
                    W<u64>(d + 8ull * at, p);
                    AddRef(p);
                    Release(p);
                }
                inst = lod_at;
            }
        }
    }
    if (proceed) {
        u64 model;
        u32 kind;
        if (via_src) {
            model = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(src, 0x30))(src);
            kind = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(src, 0x38))(src));
        } else {
            model = R<u64>(R<u64>(obj + 0x88) != 0 ? obj + 0x88 : obj + 0x80);
            kind = R<u32>(obj + 0x50);
        }
        u64 mat = 0;
        if ((flags & 0x40) == 0) {
            if (const u64 p = R<u64>(obj + 0xa8); p != 0) {
                AddRef(p);
                Release(p);
                mat = R<u32>(p + 0x48) == R<u32>(R<u64>(model + 0x48) + 0x48) ? p : 0;
            }
        }
        const u32 n = R<u32>(inst + 8);
        if (n != 0) {
            u32 counts[6] = {0, 0, 0, 0, 0, 0};
            const u64 recs = AlignUp16(R<u64>(fd + 0x5b8));
            W<u64>(fd + 0x5b8, recs + static_cast<u32>(n * 0x18));
            for (u32 i = 0; i < n; ++i) {
                const u64 e = R<u64>(R<u64>(inst) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
                const u64 sub = R<u64>(e + 0x50);
                u64 mesh = R<u64>(R<u64>(e + 0x38) != 0 ? e + 0x38 : e + 0x28);
                u32 k = 0;
                bool classify = mesh != 0;
                if (mesh == 0 && sub != 0 && (mesh = R<u64>(sub + 0x50)) != 0) {
                    AddRef(mesh);
                    Release(mesh);
                    classify = true;
                }
                if (!classify) {
                    mesh = CallA(0x01d67680, u64{0});
                } else {
                    switch (R<u32>(mesh + 0x15c)) {
                    case 1: k = 3; break;
                    case 2: k = R<u32>(mesh + 0x158) != 0 ? 2 : 1; break;
                    case 3: k = 4; break;
                    case 4: k = 5; break;
                    default: k = 0; break;
                    }
                }
                const u32 mf = R<u32>(mesh + 0xd4);
                const u64 r = recs + 0x18ull * i;
                if ((mf & 0x200) == 0 && ((mf & 0x800) == 0 || (R<u8>(R<u64>(fd + 0x31e20) + 0xa40) & 0xc) == 0)) {
                    ++counts[k];
                    W<u64>(r + 8, sub);
                    W<u64>(r + 0x10, mesh);
                    W<u32>(r, k);
                } else {
                    W<u32>(r, 0xffffffffu);
                }
            }
            u64 groups[6] = {0, 0, 0, 0, 0, 0};
            for (u32 k = 0; k < 6; ++k) {
                if (counts[k] == 0) {
                    continue;
                }
                const u64 g = AlignUp16(R<u64>(fd + 0x5b8));
                W<u64>(fd + 0x5b8, g + static_cast<u32>(counts[k] * 0x38));
                for (u32 j = 0; j < counts[k]; ++j) {
                    W<u64>(g + 0x38ull * j, 0x3f800000ffffffffull);
                }
                W<u32>(fd + 0x29de4, R<u32>(fd + 0x29de4) + counts[k]);
                groups[k] = g;
            }
            u32 fill[6] = {0, 0, 0, 0, 0, 0};
            for (u32 i = 0; i < n; ++i) {
                const u64 r = recs + 0x18ull * i;
                const u32 k = R<u32>(r);
                if (k == 0xffffffffu) {
                    continue;
                }
                const u64 g = groups[k] + 0x38ull * fill[k]++;
                const u64 sub = R<u64>(r + 8), mesh = R<u64>(r + 0x10);
                const u64 e = R<u64>(R<u64>(inst) + 8ull * i);
                W<u8>(g + 0x20, R<u8>(e + 0x58));
                W<u32>(g + 0x10, R<u32>(e + 0x5c));
                W<u32>(g + 0x14, R<u32>(e + 0x60));
                W<u64>(g + 0x18, mesh);
                if (sub != 0) {
                    W<u8>(g + 0x21, R<u8>(sub + 0x78));
                    W<u64>(g, R<u64>(sub + 0x70));
                    W<u64>(g + 8, R<u64>(sub + 0x40));
                }
                W<u32>(g + 0x24, 0xffffffffu);
                W<u64>(g + 0x28, e);
                if (R<u64>(mesh + 0x38) == 0) {
                    MakeRenderObject(mesh);
                    W<u32>(g + 0x30, 1);
                } else {
                    W<u32>(g + 0x30, R<u32>(R<u64>(mesh + 0x38) + 0x448) == 0 ? 0u : 1u);
                }
            }
            const bool special = mat != 0 && list == 0;
            for (u32 k = 0; k < 6; ++k) {
                u32 count = counts[k];
                if (count == 0) {
                    continue;
                }
                u32 nth = 0, sorted = 0;
                bool more = false;
                do {
                    const u64 g0 = groups[k];
                    u64 grec = g0;
                    const u64 head = AlignUp16(R<u64>(fd + 0x5b8));
                    W<u64>(fd + 0x5b8, head + 0x80);
                    std::memcpy(reinterpret_cast<void*>(head), reinterpret_cast<const void*>(Global(0x02500220)), 32);
                    W<u32>(fd + 0x29dd4, R<u32>(fd + 0x29dd4) + 1);
                    batch_heads.fetch_add(1, std::memory_order_relaxed);
                    const u64 slot = NextSlot(fd);
                    W<u64>(head + 0x68, slot);
                    const u64 cb = R<u64>(R<u64>(slot + 0x130) + 0x30);
                    W<u32>(cb + 0xd0, kind);
                    more = false;
                    if ((flags & 0x101020) == 0) {
                        const u64 v = R<u64>(fd + 0x31e20);
                        const u64 vo = R<u64>(v + 0x290);
                        if (vo == 0 || R<s32>(vo + 0x40) > 1) {
                            PushPtr(v + 0x478 + 0x18ull * list, head);
                        } else if (k == 2 || k == 4) {
                            if (k == 4) {
                                sorted = 1;
                            }
                            // the engine reads the first part's key for every part: game fix "layer-order" (issue 70)
                            static const bool own_key = tlg_game_fix_on("layer-order") != 0;
                            grec = g0 + 0x38ull * nth;
                            const u32 key = R<u32>(R<u64>((own_key ? grec : g0) + 0x18) + 0x160);
                            const u64 keys = v + 0x730 + 0x18ull * sorted, heads = v + 0x760 + 0x18ull * sorted;
                            const u32 kn = R<u32>(keys + 8);
                            u32 pos = 0;
                            while (pos < kn && key > R<u32>(R<u64>(keys) + 4ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(pos))))) {
                                ++pos;
                            }
                            InsertAt(heads, 8, 0x80000, pos, head);
                            InsertAt(R<u64>(fd + 0x31e20) + 0x730 + 0x18ull * sorted, 4, 0x100000, pos, key);
                            count = 1;
                            ++nth;
                            more = nth < counts[k];
                        } else if (k == 0) {
                            PushPtr(special ? v + 0x6b8 : v + 0x478 + 0x18ull * list, head);
                        } else if (k == 1) {
                            PushPtr(v + 0x700, head);
                        } else if (k == 3) {
                            PushPtr(v + 0x718, head);
                        } else {
                            PushPtr(special ? v + 0x6b8 : (dist >= 200.0f ? v + 0x6e8 : v + 0x6d0), head);
                        }
                    }
                    {
                        const Timed timed{Part::Constants};
                        BatchConstants(fd, obj, R<u64>(fd + 0x31e20), head, static_cast<s32>(list) < 0xd);
                    }
                    W<u64>(head + 0x20, model);
                    u32 shade = 0;
                    if (R<u32>(obj + 0x34) == 1) {
                        W<u64>(head + 0x28, R<u64>(obj + 0x1e0 + 8ull * (R<u32>(obj + 0x1f0) ^ 1)));
                        shade = R<u32>(obj + 0x160);
                    } else {
                        W<u64>(head + 0x28, 0);
                    }
                    W<u32>(cb + 0xd4, shade);
                    W<u32>(cb + 0xd8, R<u32>(obj + 0x64));
                    W<u64>(head + 0x30, R<u64>(obj + 0x90));
                    W<u64>(head + 0x40, mat);
                    W<u64>(head + 0x38, 0);
                    W<u64>(head + 0x48, src);
                    W<u64>(head + 0x50, 0);
                    W<u64>(head + 0x58, grec);
                    W<u16>(head + 0x64, static_cast<u16>(count));
                    W<u32>(head + 0x60, kind);
                    W<u16>(head + 0x66, 0);
                    W<u64>(head + 0x70, obj);
                    u16 bits = 0;
                    if (!(0.f >= R<float>(obj + 0x64))) {
                        bits = 0x10;
                        W<u16>(head + 0x66, bits);
                    }
                    for (const auto [flag, at] : {std::pair<u32, u32>{0x20, 0x640}, {0x1000, 0x610}, {0x100000, 0x628}}) {
                        if ((flags & flag) != 0) {
                            PushPtr(R<u64>(fd + 0x31e20) + at, head);
                            bits = static_cast<u16>(R<u16>(head + 0x66) | 1);
                            W<u16>(head + 0x66, bits);
                        }
                    }
                    if (((0xcull >> (R<u8>(obj + 0x40) & 63)) & 1) != 0) {
                        bits |= 4;
                        W<u16>(head + 0x66, bits);
                    }
                    if ((R<u8>(obj + 0x3a) & 1) != 0) {
                        bits |= 8;
                        W<u16>(head + 0x66, bits);
                    }
                    const u64 shared = R<u64>(obj + 0xa0);
                    if (shared != 0) {
                        u64 node = R<u64>(fd + 0x29e10);
                        while (node != 0 && R<u64>(node + 8) != shared) {
                            node = R<u64>(node);
                        }
                        if (node == 0) {
                            node = AlignUp16(R<u64>(fd + 0x5b8));
                            W<u64>(fd + 0x5b8, node + 0x18);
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
                        W<u64>(head + 0x38, node);
                    }
                    if (R<u32>(obj + 0x34) == 1) {
                        W<u8>(head + 0x66, R<u8>(head + 0x66) | 2);
                    }
                    if (shared != 0) {
                        W<u8>(head + 0x66, R<u8>(head + 0x66) | 2);
                    }
                } while (more);
            }
        }
    }
    for (u32 i = 0; i < lod.count; ++i) {
        const u64 slot = lod.data + 8ull * i;
        if (const u64 p = R<u64>(slot); p != 0) {
            W<u64>(slot, 0);
            Release(p);
        }
    }
    FreeLocalArray(lod);
}
/// One BuildBatches call: ours inside the same slot ring copy as the engine's hook, or the engine's 0x01e05330 with TLG_SCENE_DRAW_OFF=batches.
struct BatchArgs {
    u64 fd, obj;
    u32 list, mask;
    float dist;
};
std::atomic<u64> batch_verify_runs{0}, batch_verify_diffs{0};
std::atomic<u32> batch_diff_kind[6];
bool BatchVerify() {
    static const char* v = std::getenv("TLG_SCENE_DRAW_VERIFY");
    return v != nullptr && std::strstr(v, "batches") != nullptr;
}
/// BuildBatches checked against the engine's (TLG_SCENE_DRAW_VERIFY=batches): the engine's runs once to learn its arena block and slots, the
/// state it changed is put back (frame counters, arena pointer, slot index, shared-node tail, the view's lists: count and contents), arena
/// block and slot memory filled with 0xcd, the engine's runs again (its result kept), state back and filled again, ours runs; then the frame
/// counters, arena block, slot memory, view lists and node tail are compared. Ours runs last, so its result is the one that stays.
void BuildBatchesChecked(u64 fd, u32 list, u64 obj, u32 mask, float dist) {
    static const u64 engine = [] { const u64 e = Core::GuestHooks::OriginalEntry("SceneSlotWrites"); return e != 0 ? e : Global(0x01e05330); }();
    const auto run_engine = [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, float)>(engine)(fd, list, obj, mask, dist); };
    const u64 v = R<u64>(fd + 0x31e20);
    if (v == 0) {
        BuildBatches(fd, list, obj, mask, dist);
        return;
    }
    const u32 offs[] = {0x478u + 0x18u * list, 0x610, 0x628, 0x640, 0x6b8, 0x6d0, 0x6e8, 0x700, 0x718, 0x730, 0x748, 0x760, 0x778};
    struct Arr {
        u32 off, elem, count;
        std::vector<u8> bytes;
    };
    std::vector<Arr> before;
    for (const u32 off : offs) {
        Arr a{off, off == 0x730 || off == 0x748 ? 4u : 8u, R<u32>(v + off + 8), {}};
        a.bytes.resize(u64{a.count} * a.elem);
        if (!a.bytes.empty()) {
            std::memcpy(a.bytes.data(), reinterpret_cast<const void*>(R<u64>(v + off)), a.bytes.size());
        }
        before.push_back(std::move(a));
    }
    const u64 a0 = R<u64>(fd + 0x5b8);
    const u32 de4 = R<u32>(fd + 0x29de4), dd4 = R<u32>(fd + 0x29dd4), slot0 = R<u32>(fd + 0x31ea4);
    const u64 lhead = R<u64>(fd + 0x29e10), ltail = R<u64>(fd + 0x29e18);
    const u64 tail_next = ltail != 0 ? R<u64>(ltail) : 0;
    const auto rollback = [&] {
        W<u64>(fd + 0x5b8, a0);
        W<u32>(fd + 0x29de4, de4);
        W<u32>(fd + 0x29dd4, dd4);
        W<u32>(fd + 0x31ea4, slot0);
        W<u64>(fd + 0x29e10, lhead);
        W<u64>(fd + 0x29e18, ltail);
        if (ltail != 0) {
            W<u64>(ltail, tail_next);
        }
        for (const Arr& a : before) {
            W<u32>(v + a.off + 8, a.count);
            if (!a.bytes.empty()) {
                std::memcpy(reinterpret_cast<void*>(R<u64>(v + a.off)), a.bytes.data(), a.bytes.size());
            }
        }
    };
    run_engine();
    const u64 a1 = R<u64>(fd + 0x5b8);
    const u32 slot1 = R<u32>(fd + 0x31ea4);
    const u32 group = R<u32>(Global(0x069b1678));
    std::vector<u64> slots;
    for (u32 i = slot0; i < slot1; ++i) {
        const u64 s = R<u64>(R<u64>(Global(0x069b1630) + 0x18ull * group) + 8ull * i);
        slots.push_back(R<u64>(R<u64>(s + 0x130) + 0x30));
    }
    const auto fill = [&] {
        std::memset(reinterpret_cast<void*>(a0), 0xcd, a1 - a0);
        for (const u64 m : slots) {
            std::memset(reinterpret_cast<void*>(m), 0xcd, 0x130);
        }
    };
    struct Out {
        u64 arena_end = 0, lhead = 0, ltail = 0, tail_next = 0;
        u32 de4 = 0, dd4 = 0, slot = 0;
        std::vector<u8> arena, slot_mem;
        std::vector<std::vector<u8>> arrays;
        std::vector<u32> counts;
    };
    const auto take = [&] {
        Out o;
        o.arena_end = R<u64>(fd + 0x5b8);
        o.de4 = R<u32>(fd + 0x29de4);
        o.dd4 = R<u32>(fd + 0x29dd4);
        o.slot = R<u32>(fd + 0x31ea4);
        o.lhead = R<u64>(fd + 0x29e10);
        o.ltail = R<u64>(fd + 0x29e18);
        o.tail_next = ltail != 0 ? R<u64>(ltail) : 0;
        o.arena.assign(reinterpret_cast<const u8*>(a0), reinterpret_cast<const u8*>(a1));
        for (const u64 m : slots) {
            o.slot_mem.insert(o.slot_mem.end(), reinterpret_cast<const u8*>(m), reinterpret_cast<const u8*>(m) + 0x130);
        }
        for (const Arr& a : before) {
            const u32 n = R<u32>(v + a.off + 8);
            o.counts.push_back(n);
            const u8* d = reinterpret_cast<const u8*>(R<u64>(v + a.off));
            o.arrays.emplace_back(d, d + u64{n} * a.elem);
        }
        return o;
    };
    rollback();
    fill();
    run_engine();
    const Out e = take();
    rollback();
    fill();
    BuildBatches(fd, list, obj, mask, dist);
    const Out o = take();
    batch_verify_runs.fetch_add(1, std::memory_order_relaxed);
    int kind = -1;
    u64 at = 0;
    if (o.arena_end != e.arena_end || o.slot != e.slot) {
        kind = 0;
    } else if (o.de4 != e.de4 || o.dd4 != e.dd4 || o.lhead != e.lhead || o.ltail != e.ltail || o.tail_next != e.tail_next) {
        kind = 1;
    } else if (o.arena != e.arena) {
        kind = 2;
        while (o.arena[at] == e.arena[at]) {
            ++at;
        }
    } else if (o.slot_mem != e.slot_mem) {
        kind = 3;
        while (o.slot_mem[at] == e.slot_mem[at]) {
            ++at;
        }
    } else if (o.counts != e.counts || o.arrays != e.arrays) {
        kind = 4;
        while (at < o.counts.size() && o.counts[at] == e.counts[at] && o.arrays[at] == e.arrays[at]) {
            ++at;
        }
        at = at < o.counts.size() ? offs[at] : 0;
    }
    if (kind >= 0) {
        batch_diff_kind[kind].fetch_add(1, std::memory_order_relaxed);
        if (batch_verify_diffs.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Core, "scene_draw verify: batches kind {} at +0x{:x} (list {} obj {:#x} arena {:#x}/{:#x} slots {}/{})", kind, at, list, obj,
                        o.arena_end - a0, e.arena_end - a0, o.slot - slot0, e.slot - slot0);
        }
    }
}
void BatchBody(void* p) {
    const BatchArgs& a = *static_cast<const BatchArgs*>(p);
    const Timed timed{Part::Body};
    if (BatchVerify()) {
        BuildBatchesChecked(a.fd, a.list, a.obj, a.mask, a.dist);
    } else {
        BuildBatches(a.fd, a.list, a.obj, a.mask, a.dist);
    }
}
#include "native/new_engine/scene_batches.inc"
void BatchCall(u64 fd, u64 list, u64 obj, u64 mask, float dist) {
    if (SceneBatches::Collect(fd, static_cast<u32>(list), obj, static_cast<u32>(mask), dist)) {
        return;
    }
    if (Off("batches")) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, float)>(Global(0x01e05330))(fd, list, obj, mask, dist);
        return;
    }
    BatchArgs a{fd, obj, static_cast<u32>(list), static_cast<u32>(mask), dist};
    const Timed timed{Part::Batches};
    Core::NativeDraw::SlotRingAround(fd, &BatchBody, &a);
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
                    const float rate = NativeGameTime::GustShare(q > cur ? R<float>(s + 0x8c) : R<float>(s + 0x90)); // a share per 30 FPS frame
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

// ===== level 2: the immediate-primitive drawer (0x01cecd60) =====
namespace {
std::atomic<u64> prim_runs{0}, prim_engine{0}, prim_quads{0}, prim_verify_runs{0}, prim_verify_diffs{0}, prim_verify_skipped{0};
std::atomic<u32> prim_diff_kind[4];
bool PrimVerify() {
    static const char* v = std::getenv("TLG_SCENE_DRAW_VERIFY");
    return v != nullptr && std::strstr(v, "prims") != nullptr;
}
/// Ours writing into side buffers instead of the engine's rings, the 0x01e07330 calls recorded (the check).
struct PrimShadow {
    std::vector<u8> rects, verts;
    std::vector<std::array<u64, 6>> calls;
    float header[4] = {};
};
/// n more elements from an engine vertex ring (+ 0x38 upload, + 0x40 kind, + 0x44 stride, + 0x48 count, + 0x50 data, + 0x58 bytes): when
/// full, a kind-2 ring grows (0x01cea0e0; the old upload handed to 0x01c45a70), any other kind gives up (`failed`). The first new element.
u64 RingTake(u64 rb, u32 n, bool& failed) {
    failed = false;
    const u32 stride = R<u32>(rb + 0x44);
    const u32 cap = R<u32>(rb + 0x58) / stride;
    u32 want = R<u32>(rb + 0x48) + n;
    u64 dest;
    if (cap < want) {
        if (R<u32>(rb + 0x40) != 2) {
            failed = true;
            return 0;
        }
        CallA(0x01cea0e0, rb + 0x50, u64{static_cast<u32>((cap + n) * stride)});
        if (const u64 old = R<u64>(rb + 0x38); old != 0) {
            if (const u64 o = R<u64>(R<u64>(Global(App)) + 0x48); o != 0) {
                CallA(0x01c45a70, o, old);
            }
        }
        W<u64>(rb + 0x38, 0);
        want = R<u32>(rb + 0x48) + n;
        dest = u64{static_cast<u32>(R<u32>(rb + 0x44) * R<u32>(rb + 0x48))} + R<u64>(rb + 0x50);
    } else {
        dest = u64{static_cast<u32>(R<u32>(rb + 0x48) * stride)} + R<u64>(rb + 0x50);
    }
    W<u32>(rb + 0x48, want);
    return dest;
}
u64 Take(u64 rb, u32 n, bool& failed, PrimShadow* sh, bool rects) {
    if (sh == nullptr) {
        return RingTake(rb, n, failed);
    }
    failed = false;
    std::vector<u8>& b = rects ? sh->rects : sh->verts;
    const u64 at = b.size();
    b.resize(at + u64{n} * R<u32>(rb + 0x44));
    return reinterpret_cast<u64>(b.data()) + at;
}
void PrimDraw(PrimShadow* sh, u64 fd, u32 tris, u64 mat, u64 rings, u32 start) {
    if (sh != nullptr) {
        sh->calls.push_back({fd, 0x14, 0, tris, mat, rings});
    } else {
        CallA(0x01e07330, fd, u64{0x14}, u64{0}, u64{tris}, mat, rings, u64{start});
    }
}
/// One vertex: position x y, depth, colour (bits), texture u v.
void Vert(u64 d, u32 k, float x, float y, float z, u32 col, float u, float v) {
    const u64 a = d + 0x18ull * k;
    W<float>(a, x);
    W<float>(a + 4, y);
    W<float>(a + 8, z);
    W<u32>(a + 0xc, col);
    W<float>(a + 0x10, u);
    W<float>(a + 0x14, v);
}
/// The engine's own function is needed when a debug section (boxes, lines, triangles, custom draws, points) has items or a text item uses
/// the custom font (item + 0x36 bit 0): none seen in the cave or the heaviest save.
bool PrimsSupported(u64 p) {
    for (const u32 off : {0x1a0u, 0x1b8u, 0x1d0u, 0x1e8u, 0x200u}) {
        if (R<u32>(p + off) != 0) {
            return false;
        }
    }
    const u32 n = R<u32>(p + 0x188);
    const u64 items = R<u64>(p + 0x180);
    for (u32 i = 0; i < n; ++i) {
        const u64 it = items + 0x38ull * i;
        if (R<u32>(it + 0x30) != 0 && (R<u8>(it + 0x36) & 1) != 0) {
            return false;
        }
    }
    return true;
}
/// 0x01cecd60 (p = 0x069a1608's object): the screen rect list (entry 0 = the whole screen, from 0x069b1824 / 26) into its ring, the 2D view
/// (AddView with camera App + 0x118), then the 2D items (0x38 bytes each): text in the builtin font (glyphs at p + 0x28, string pool
/// p + 0x228, optional clip rect; 6 vertices per glyph, one draw per item) and textured quads (runs of items with one texture: one draw;
/// item + 0x36 bit 2: a line of thickness + 0x28), each draw with the texture set in the material's slot (p + 0x160 -> + 0x40). Last the
/// current view is cleared. `sh`: the check's side buffers (no rings, no slot, no view, no draws).
void Prims(u64 p, u64 fd, u64 cam, PrimShadow* sh) {
    const u64 app = R<u64>(Global(App));
    const u64 rects = R<u64>(p + 0x210);
    const float hw = static_cast<float>(static_cast<s32>(R<u16>(Global(0x069b1824))));
    const float hh = static_cast<float>(static_cast<s32>(R<u16>(Global(0x069b1826))));
    if (sh == nullptr) {
        W<u32>(rects, 0);
        W<u32>(rects + 4, 0);
        W<float>(rects + 8, static_cast<float>(static_cast<s64>(R<u32>(app + 0x1d8))));
        W<float>(rects + 0xc, static_cast<float>(static_cast<s64>(R<u32>(app + 0x1dc))));
        W<float>(rects + 8, hw);
        W<float>(rects + 0xc, hh);
    } else {
        sh->header[0] = 0.f;
        sh->header[1] = 0.f;
        sh->header[2] = hw;
        sh->header[3] = hh;
    }
    const u32 nr = R<u32>(p + 0x218);
    bool failed = false;
    const u64 rd = Take(R<u64>(R<u64>(p + 0x168) + 0x58), nr, failed, sh, true);
    if (failed || rd == 0) {
        return;
    }
    std::memcpy(reinterpret_cast<void*>(rd), reinterpret_cast<const void*>(rects), static_cast<u32>(nr << 4));
    if (sh == nullptr) {
        ViewCall(fd, R<u64>(app + 0x118), cam, 0);
    }
    const u32 count = R<u32>(p + 0x188);
    if (count != 0) {
        const u64 holder = R<u64>(p + 0x30);
        const u64 img = R<u64>(holder + 0x68);
        const u32 tw = R<u32>(img != 0 ? img + 0x10 : holder + 0x84), th = R<u32>(img != 0 ? img + 0x14 : holder + 0x88);
        const float one = R<float>(Global(0x024f17a4));
        const float inv_w = one / static_cast<float>(static_cast<s64>(tw)), inv_h = one / static_cast<float>(static_cast<s64>(th));
        const float c3 = R<float>(Global(0x024f17a8)), c5 = R<float>(Global(0x024f17ac));
        const u64 slot = R<u64>(p + 0x160) + 0x40;
        u32 i = 0;
        while (i < count) {
            const u64 items = R<u64>(p + 0x180);
            const u64 it = items + 0x38ull * i;
            const u8 bits = R<u8>(it + 0x36);
            u32 clip = 0;
            float x0c = 0.f, y0c = 0.f, x1c = 0.f, y1c = 0.f;
            if ((bits & 2) != 0) {
                clip = R<u16>(it + 0x34);
                const u64 r = R<u64>(p + 0x210) + 16ull * clip;
                x0c = R<float>(r);
                y0c = R<float>(r + 4);
                x1c = x0c + R<float>(r + 8);
                y1c = y0c + R<float>(r + 0xc);
            }
            const u32 str = R<u32>(it + 0x30);
            u32 next = i + 1;
            if (str != 0) {
                const float sy = R<float>(it + 0x14), sx = R<float>(it + 0x10);
                float x = R<float>(it + 8), y = R<float>(it + 0xc);
                const u32 col = R<u32>(it + 0x2c);
                const u64 s = R<u64>(p + 0x228) + str;
                const u32 len = static_cast<u32>(std::strlen(reinterpret_cast<const char*>(s)));
                if (len != 0) {
                    if (sh == nullptr) {
                        SwapRef(slot, R<u64>(p + 0x30));
                    }
                    const float z = static_cast<float>(static_cast<s32>(clip));
                    const u32 start = R<u32>(R<u64>(R<u64>(p + 0x168) + 0x48) + 0x48);
                    u32 tris = 0;
                    for (u32 k = 0; k < len; ++k) {
                        const s8 c = R<s8>(s + k);
                        if (c == 0) {
                            break;
                        }
                        const float p0 = R<float>(p);
                        if (c == 9) {
                            x = (p0 + p0) + x;
                        } else if (c == 10) {
                            y = (sy * p0) + y;
                            x = R<float>(it + 8);
                        } else if (c >= 0x20) {
                            const u64 g = R<u64>(p + 0x28) + static_cast<u64>((static_cast<s64>(c) - 0x1f) * 0x10);
                            const float y1 = (sy * p0) + y;
                            const float gx0 = (static_cast<float>(R<s16>(g + 8)) * sx) + x;
                            const float gx1 = (static_cast<float>(R<s16>(g + 0xa)) * sx) + gx0;
                            x = gx0 + (static_cast<float>(R<s16>(g + 0xc)) * sx);
                            if ((bits & 2) != 0 && !(y1 > y0c && !(y >= y1c) && !(gx0 >= x1c) && gx1 > x0c)) {
                                continue;
                            }
                            const float u0 = static_cast<float>(static_cast<s32>(R<u16>(g))) * inv_w;
                            const float v0 = static_cast<float>(static_cast<s32>(R<u16>(g + 2))) * inv_h;
                            const float u1 = static_cast<float>(static_cast<s32>(R<u16>(g + 4))) * inv_w;
                            const float v1 = static_cast<float>(static_cast<s32>(R<u16>(g + 6))) * inv_h;
                            bool f = false;
                            const u64 d = Take(R<u64>(R<u64>(p + 0x168) + 0x48), 6, f, sh, false);
                            if (f || d == 0) {
                                break;
                            }
                            Vert(d, 0, gx0, y, z, col, u0, v0);
                            Vert(d, 1, gx1, y, z, col, u1, v0);
                            Vert(d, 2, gx1, y1, z, col, u1, v1);
                            Vert(d, 3, gx0, y, z, col, u0, v0);
                            Vert(d, 4, gx1, y1, z, col, u1, v1);
                            Vert(d, 5, gx0, y1, z, col, u0, v1);
                            tris += 2;
                        }
                    }
                    prim_quads.fetch_add(tris / 2, std::memory_order_relaxed);
                    if (tris != 0) {
                        PrimDraw(sh, fd, tris, R<u64>(p + 0x160), R<u64>(p + 0x168), start);
                    }
                    if (sh == nullptr) {
                        SwapRef(slot, 0);
                    }
                }
            } else if (const u64 tex = R<u64>(it); tex != 0) {
                u32 end = i + 1;
                while (end < count && R<u32>(items + 0x38ull * end + 0x30) == 0 && R<u64>(items + 0x38ull * end) == tex) {
                    ++end;
                }
                next = end;
                if (sh == nullptr) {
                    SwapRef(slot, tex);
                }
                const u32 n = end - i;
                const u64 vr = R<u64>(R<u64>(p + 0x168) + 0x48);
                const u32 start = R<u32>(vr + 0x48);
                bool f = false;
                const u64 d = Take(vr, n * 6, f, sh, false);
                if (f || d == 0) {
                    break; // the engine gives up on the rest of the items (the texture stays in the slot)
                }
                for (u32 k = 0; k < n; ++k) {
                    const u64 q = R<u64>(p + 0x180) + 0x38ull * (i + k);
                    const u64 o = d + 0x90ull * k;
                    const u32 col = R<u32>(q + 0x2c);
                    const float u0 = R<float>(q + 0x18), v0 = R<float>(q + 0x1c), u1 = R<float>(q + 0x20), v1 = R<float>(q + 0x24);
                    const float x0 = R<float>(q + 8), y0 = R<float>(q + 0xc), a = R<float>(q + 0x10), b = R<float>(q + 0x14);
                    const float z = static_cast<float>(static_cast<s32>(R<u16>(q + 0x34)));
                    if ((R<u8>(q + 0x36) & 4) == 0) {
                        const float x1 = a + x0, y1 = b + y0;
                        Vert(o, 0, x0, y0, z, col, u0, v0);
                        Vert(o, 1, x1, y0, z, col, u1, v0);
                        Vert(o, 2, x1, y1, z, col, u1, v1);
                        Vert(o, 3, x0, y0, z, col, u0, v0);
                        Vert(o, 4, x1, y1, z, col, u1, v1);
                        Vert(o, 5, x0, y1, z, col, u0, v1);
                    } else {
                        const float dx = a - x0, dy = b - y0;
                        const float sq = (dy * dy) + (dx * dx);
                        const float r = rsqrt(sq);
                        const float sc = ((r * r) * sq + c3) * (r * c5);
                        const float th2 = R<float>(q + 0x28);
                        const float ox = sc * (dx * th2), oy = sc * (dy * th2);
                        Vert(o, 0, x0 - oy, ox + y0, z, col, u0, v0);
                        Vert(o, 1, a - oy, ox + b, z, col, u1, v0);
                        Vert(o, 2, oy + a, b - ox, z, col, u1, v1);
                        Vert(o, 3, x0 - oy, ox + y0, z, col, u0, v0);
                        Vert(o, 4, oy + a, b - ox, z, col, u1, v1);
                        Vert(o, 5, oy + x0, y0 - ox, z, col, u0, v1);
                    }
                }
                prim_quads.fetch_add(n, std::memory_order_relaxed);
                PrimDraw(sh, fd, n * 2, R<u64>(p + 0x160), R<u64>(p + 0x168), start);
                if (sh == nullptr) {
                    SwapRef(slot, 0);
                }
            }
            i = next;
        }
    }
    if (sh == nullptr) {
        W<u64>(fd + 0x31e20, 0);
        W<u64>(fd + 0x31e28, 0);
    }
}
/// The drawer: ours, or the engine's with TLG_SCENE_DRAW_OFF=prims or when a section ours does not cover has items (counted). With
/// TLG_SCENE_DRAW_VERIFY=prims the engine's runs for real (its 0x01e07330 calls logged), ours into side buffers, and the rect and
/// vertex bytes, the screen rect and the draw calls are compared.
void PrimsCall(u64 p, u64 fd, u64 cam) {
    prim_runs.fetch_add(1, std::memory_order_relaxed);
    if (Off("prims") || !PrimsSupported(p)) {
        prim_engine.fetch_add(1, std::memory_order_relaxed);
        if (!Off("prims")) {
            TLG_C_PATH("a1_debug_prims", "debug primitive section or custom-font text, engine function");
        }
        CallA(0x01cecd60, p, fd, cam);
        return;
    }
    if (!PrimVerify()) {
        Prims(p, fd, cam, nullptr);
        return;
    }
    const u64 rings = R<u64>(p + 0x168);
    const u64 vr = R<u64>(rings + 0x48), rr = R<u64>(rings + 0x58);
    const u64 vdata = R<u64>(vr + 0x50), rdata = R<u64>(rr + 0x50);
    const u32 vc0 = R<u32>(vr + 0x48), rc0 = R<u32>(rr + 0x48);
    std::vector<std::array<u64, 6>> log;
    Core::NativeDraw::SetMatrixCallLog(&log);
    CallA(0x01cecd60, p, fd, cam);
    Core::NativeDraw::SetMatrixCallLog(nullptr);
    const u32 vc1 = R<u32>(vr + 0x48), rc1 = R<u32>(rr + 0x48);
    if (R<u64>(vr + 0x50) != vdata || R<u64>(rr + 0x50) != rdata || vc1 < vc0 || rc1 < rc0) {
        prim_verify_skipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    PrimShadow sh;
    Prims(p, fd, cam, &sh);
    prim_verify_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 rects = R<u64>(p + 0x210);
    const u32 vs = R<u32>(vr + 0x44), rs = R<u32>(rr + 0x44);
    int kind = -1;
    u64 at = 0;
    if (std::memcmp(sh.header, reinterpret_cast<const void*>(rects), 16) != 0) {
        kind = 0;
    } else if (sh.rects.size() != u64{rc1 - rc0} * rs ||
               std::memcmp(sh.rects.data(), reinterpret_cast<const void*>(rdata + u64{rc0} * rs), sh.rects.size()) != 0) {
        kind = 1;
    } else if (sh.verts.size() != u64{vc1 - vc0} * vs) {
        kind = 2;
        at = sh.verts.size();
    } else if (!sh.verts.empty() && std::memcmp(sh.verts.data(), reinterpret_cast<const void*>(vdata + u64{vc0} * vs), sh.verts.size()) != 0) {
        kind = 2;
        const u8* e = reinterpret_cast<const u8*>(vdata + u64{vc0} * vs);
        while (sh.verts[at] == e[at]) {
            ++at;
        }
    } else if (sh.calls != log) {
        kind = 3;
        at = log.size() * 1000 + sh.calls.size();
    }
    if (kind >= 0) {
        prim_diff_kind[kind].fetch_add(1, std::memory_order_relaxed);
        if (prim_verify_diffs.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_WARNING(Core, "scene_draw verify: prims kind {} at {:#x} (vertex bytes ours {} engine {})", kind, at, sh.verts.size(),
                        u64{vc1 - vc0} * vs);
        }
    }
}
} // namespace

// ===== part 5: the tail driver (1e195a6 .. 1e1bb73) =====
namespace {
/// Everything after the views: the swaying spawners (registry 0x069f2fa8, kept sorted in the list 0x069f2f20 under lock 0x069f2f34), the
/// three ticked registries, the wind receivers near the camera and their motion, the wind field, then the cascades (0x01cecd60), the
/// shadow setup (0x01ceb1c0), the frame's job list (0x01e44190) and the scene's added / removed lists; the scene lock is released last.
void SceneTail(u64 fd, u64 scene, u64 main) {
    const Timed timed{Part::Tail};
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
    PrimsCall(R<u64>(Global(0x069a1608)), fd, R<u64>(main + 0x140));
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
    SceneBatches::Begin();
    for (u64 p = R<u64>(scene + 0x1bb38); p != 0; p = R<u64>(p)) {
        const Timed timed{Part::PlainViews};
        views.fetch_add(1, std::memory_order_relaxed);
        ViewCall(fd, R<u64>(p + 0x138), R<u64>(p + 0x140), R<u32>(p + 0x5b8) | 4);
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
    {
        const Timed timed{Part::PlainViews};
        SceneBatches::Flush(fd);
    }
    for (u64 p = main; p != 0; p = R<u64>(p)) {
        const Timed timed{Part::MainViews};
        main_views.fetch_add(1, std::memory_order_relaxed);
        MainView(fd, scene, p, main);
    }
    SceneBatches::End(fd);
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

u32 RefillObjects(u64 fd, u64 view, float f, bool move, std::vector<SavedBlock>& saved) {
    std::scoped_lock lock{object_log_mutex};
    const auto it = object_log.find(fd);
    if (it == object_log.end()) {
        return 0;
    }
    alignas(16) std::array<u8, 0x210> mbuf{};
    const u64 m = reinterpret_cast<u64>(mbuf.data()); // read at m + 0x190 .. + 0x20c
    u32 made = 0;
    for (const ObjectLog& e : it->second) {
        if (e.v != view || e.s == 0) {
            continue;
        }
        SavedBlock b{e.s, {}};
        std::memcpy(b.bytes.data(), reinterpret_cast<const void*>(e.s), 0x130);
        saved.push_back(b);
        std::memcpy(mbuf.data() + 0x190, e.m.data(), 0x80);
        if (move) { // model = tick + f (tick - previous); its previous = the tick model (what the last frame shown drew)
            float cur[16], prev[16], out[16];
            std::memcpy(cur, e.m.data(), 64);
            std::memcpy(prev, e.m.data() + 64, 64);
            for (int k = 0; k < 16; ++k) {
                out[k] = cur[k] + f * (cur[k] - prev[k]);
            }
            std::memcpy(mbuf.data() + 0x190, out, 64);
            std::memcpy(mbuf.data() + 0x1d0, cur, 64);
        }
        ObjectConstants(e.s, m, e.v, e.near);
        ++made;
    }
    c_obj_refilled.fetch_add(made, std::memory_order_relaxed);
    c_obj_refill_runs.fetch_add(1, std::memory_order_relaxed);
    return made;
}

void RestoreObjects(std::vector<SavedBlock>& saved) {
    for (auto it = saved.rbegin(); it != saved.rend(); ++it) { // (newest first: a block saved twice gets its oldest bytes back)
        std::memcpy(reinterpret_cast<void*>(it->s), it->bytes.data(), 0x130);
    }
    saved.clear();
}

std::atomic<u64> frame_waits_napped{0}, frame_naps{0};
/// A task's wait for the render thread's word in the frame data (TLG_WAIT_NAP). The word is written by the game's own render thread, with no hook of ours at the store, so nobody can wake
/// a sleeper, and a nap ends up to half a millisecond late: at full speed that cost 3 % of the pictures (RTX 4090, 30 December 2026). So it only naps while the end is not near: the
/// shortest of the last waits at this place says when that is. At a fixed 30 FPS a wait of 27 ms sleeps nearly all of it; at full speed the waits are short and it stays awake.
struct WaitPlace {
    std::array<u32, 4> last_us{}; ///< (one task at a time)
    u32 at{};
};
constexpr u32 AwakeBefore = 2000; ///< us before the expected end
template <typename Ready>
void NapUntil(WaitPlace& place, Ready&& ready, u32 setting) {
    const auto start = std::chrono::steady_clock::now();
    const auto waited = [&] { return static_cast<u32>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()); };
    const u32 expected = *std::min_element(place.last_us.begin(), place.last_us.end());
    const u32 nap_until = expected > AwakeBefore ? expected - AwakeBefore : 0;
    bool napped = false;
    while (!ready()) {
        if (setting == 1 ? waited() < nap_until : waited() >= setting) { // (another number: awake for so long, then naps to the end; for tests)
            napped = true;
            frame_naps.fetch_add(1, std::memory_order_relaxed);
            VkbVulkan::Nap();
            continue;
        }
        for (u32 i = 0; i < 32; ++i) {
            _mm_pause();
        }
    }
    place.last_us[place.at++ & 3] = waited();
    frame_waits_napped.fetch_add(napped ? 1 : 0, std::memory_order_relaxed);
}
/// 0x01d0afa0, whole (RenderFrameTask): the frame data goes to the render thread, and this task ends when that thread has begun with it (state 2 or more)
u64 PS4_SYSV_ABI FramePost(u64, u64, u64, u64, u64, u64, u64, u64) {
    const u64 app = R<u64>(Global(App));
    const u64 fd = R<u64>(app + 0x58 + 8ull * R<u32>(app + 0x88));
    W<u32>(fd + 0x31efc, 0);
    CallA(0x01c551a0, fd);
    std::atomic_ref<s32> state(*reinterpret_cast<s32*>(fd + 0x31ef8));
    const auto begun = [&] { return state.load(std::memory_order_acquire) > 1; };
    if (const u32 nap = Core::TestDelay::WaitNap(); nap != 0) {
        static WaitPlace place;
        NapUntil(place, begun, nap);
    } else {
        while (!begun()) { // (the game's loop: no pause)
        }
    }
    return R<u64>(R<u64>(Global(0x02700698))); // (what the game's own leaves in the register: its stack guard)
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
        const Timed timed{Part::WaitFrame};
        if (const u32 nap = Core::TestDelay::WaitNap(); nap != 0) {
            static WaitPlace place;
            NapUntil(place, [&] { return state.load(std::memory_order_acquire) == 3; }, nap);
        } else {
            while (state.load(std::memory_order_acquire) != 3) {
                _mm_pause();
            }
        }
    }
    state.store(1, std::memory_order_release);
    ObjectLogBegin(fd); // extra frames: this frame data's object blocks are logged again
    Core::NativeRenderScene::SampleObjectListAtSceneDraw(); // decoupling stage 2 census
    Core::NativeRenderScene::PublishObjectIds(side, fd); // decoupling stage 2: this frame's object ids, before the game rebuilds the list
    {
        const Timed timed{Part::Reset};
        CallA(0x01dfdea0, fd);
    }
    const u64 scene = R<u64>(R<u64>(Global(App)) + 0xa8);
    if (Off("body")) {
        CallA(0x01e15db0, scene, fd);
    } else {
        SceneSnapshot(scene, fd);
    }
    Core::TestDelay::XtickPublished(fd); // decoupling stage 2 cross-tick probe: generation fd published
    VkbVulkan::Reflex::NoteFrameData(fd); // F2b G4b: this FrameData holds this tick's frame (its Reflex id follows it to the render thread)
    return 1ull << 63;
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "frame_post") {
        return reinterpret_cast<u64>(&FramePost);
    }
    if (n == "scene_draw_task") {
        return reinterpret_cast<u64>(&SceneDrawTask);
    }
    if (n == "scene_draw_body") {
        return reinterpret_cast<u64>(&SceneDrawBody);
    }
    return 0;
}

void SetBatchCheck(bool on) {
    SceneBatches::check.store(on);
}
nlohmann::json Report() {
    nlohmann::json diff_at = nlohmann::json::array();
    for (u32 i = 0; i < 0x1f0 / 4; ++i) {
        if (const u32 n = light_diff_at[i].load(); n != 0) {
            diff_at.push_back({fmt::format("{:x}", i * 4), n});
        }
    }
    nlohmann::json view_diffs = nlohmann::json::array();
    for (u32 i = 0; i < (0xa60 + 0x1140) / 4; ++i) {
        if (const u32 k = view_diff_at[i].load(); k != 0) {
            view_diffs.push_back({i < 0xa60 / 4 ? fmt::format("r{:x}", i * 4) : fmt::format("b{:x}", i * 4 - 0xa60), k});
        }
    }
    nlohmann::json split_us;
    {
        static const double per_us = [] { // cycles a microsecond
            const auto t0 = std::chrono::steady_clock::now();
            const u64 c0 = __rdtsc();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2)) {
            }
            return static_cast<double>(__rdtsc() - c0) / (std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
        }();
        for (size_t i = 0; i < split.size(); ++i) {
            split_us[PartNames[i]] = static_cast<double>(split[i].load()) / per_us;
        }
    }
    return {{"frame_waits", {{"napped", frame_waits_napped.load()}, {"naps", frame_naps.load()}}},
            {"shared_out", SceneBatches::Report()}, {"split_us_sum", split_us}, {"batches", {{"runs", batch_runs.load()}, {"heads", batch_heads.load()}, {"render_objects_made", batch_objects.load()},
                         {"constants_ours", constants_ours.load()}, {"constants_engine", constants_engine.load()},
                         {"verify_runs", batch_verify_runs.load()}, {"verify_diffs", batch_verify_diffs.load()},
                         {"diff_kinds", {batch_diff_kind[0].load(), batch_diff_kind[1].load(), batch_diff_kind[2].load(), batch_diff_kind[3].load(), batch_diff_kind[4].load(), batch_diff_kind[5].load()}}}},
            {"prims", {{"runs", prim_runs.load()}, {"engine", prim_engine.load()}, {"quads", prim_quads.load()}, {"verify_runs", prim_verify_runs.load()},
                       {"verify_diffs", prim_verify_diffs.load()}, {"verify_skipped", prim_verify_skipped.load()},
                       {"diff_kinds", {prim_diff_kind[0].load(), prim_diff_kind[1].load(), prim_diff_kind[2].load(), prim_diff_kind[3].load()}}}},
            {"views", {{"runs", view_runs.load()}, {"found", view_found.load()}, {"verify_runs", view_verify_runs.load()},
                       {"verify_diffs", view_verify_diffs.load()}, {"diff_at", view_diffs}}},
            {"lights", {{"runs", light_runs.load()}, {"spots", light_spots.load()}, {"verify_runs", light_verify_runs.load()},
                        {"verify_diffs", light_verify_diffs.load()}, {"diff_at", diff_at}}},
            {"task_runs", task_runs.load()},   {"body_runs", body_runs.load()},     {"views", views.load()},
            {"main_views", main_views.load()}, {"extra_views", extra_views.load()}, {"spawners", spawners_stepped.load()},
            {"wind_sources", wind_sources.load()}};
}

} // namespace Core::NativeSceneDraw
