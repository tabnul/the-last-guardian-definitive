// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A14 rest part 2: see native_camera.h. Written from the engine's code read in Ghidra and its asm (no decompiler output copied);
// every float expression keeps the asm's order (the decompiler regrouped several sums and the fast 1/sqrt).

#pragma clang fp contract(off)

#include "native/picks.h"
#include "native/native_intrin.h"

#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <chrono>

#include "common/logging/log.h"
#include "native/native_c_path.h"
#include "native/native_camera.h"
#include "native/native_guest.h"
#include "native/native_hooks.h"

namespace Core::NativeCamera {
namespace {

namespace G = NativeGuest;
using G::App;
using G::CallA;
using G::Global;

constexpr u64 Mgr = 0x06832568;

// ---- switches ----
bool EnvHas(const char* var, const char* part) {
    const char* v = Core::Picks::EnvOnce(var);
    return v != nullptr && (std::strstr(v, part) != nullptr || std::strstr(v, "all") != nullptr);
}
bool Off(const char* part) {
    static const bool all = [] {
        const char* a = std::getenv("TLG_LEGACY_ENGINE_AI");
        const char* b = std::getenv("TLG_LEGACY_ENGINE_CAMERA");
        return (a != nullptr && a[0] == '1') || (b != nullptr && b[0] == '1');
    }();
    return all || EnvHas("TLG_CAMERA_OFF", part);
}
bool Verify(const char* part) {
    return EnvHas("TLG_VKB_CAMERA_VERIFY", part);
}

// ---- float helpers in the engine's order ----
float K(u64 ghidra) {
    return G::R<float>(Global(ghidra));
}
float Rsqrt(float s) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(s)));
}
/// The engine's length from a squared length: ((r*r)*s + K4f0) * ((r*K4f4)*s), 0 when s == 0 (r the hardware 1/sqrt estimate).
float Len(float s) {
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(0x024ee4f0);
    float b = r * K(0x024ee4f4);
    b = b * s;
    const float v = a * b;
    return s == 0.0f ? 0.0f : v;
}
/// The engine's 1/sqrt: ((r*r)*s + K4f0) * (r*K4f4).
float InvLen(float s) {
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(0x024ee4f0);
    const float b = r * K(0x024ee4f4);
    return a * b;
}
float MinSS(float a, float b) {
    return a < b ? a : b;
}
float MaxSS(float a, float b) {
    return a > b ? a : b;
}
float XorBits(float v, u32 m) {
    return std::bit_cast<float>(std::bit_cast<u32>(v) ^ m);
}
float Abs(float v) {
    return std::bit_cast<float>(std::bit_cast<u32>(v) & G::R<u32>(Global(0x02513680)));
}
u32 SignMask(int lane) {
    return G::R<u32>(Global(0x02513690) + 4ull * lane);
}
float Acos(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(0x024bda68))(x);
}
float Sin(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(0x024bda08))(x, 0, 0);
}
struct Q {
    float v[4];
};
/// The quaternion dot as the engine sums it: (y*y' + x*x') + (z*z' + w*w').
float Dot(const Q& a, const Q& b) {
    const float x = a.v[0] * b.v[0];
    const float y = a.v[1] * b.v[1];
    const float s1 = y + x;
    const float z = a.v[2] * b.v[2];
    const float w = a.v[3] * b.v[3];
    const float s2 = z + w;
    return s1 + s2;
}
Q Neg(const Q& a) {
    Q r;
    for (int i = 0; i < 4; ++i) {
        r.v[i] = XorBits(a.v[i], SignMask(i));
    }
    return r;
}
/// (to - from) * t + from per lane, normalised when its squared length is above K4fc; else `fallback`.
Q Nlerp(const Q& from, const Q& to, float t, const Q& fallback) {
    Q l;
    for (int i = 0; i < 4; ++i) {
        const float d = to.v[i] - from.v[i];
        const float m = d * t;
        l.v[i] = m + from.v[i];
    }
    const float x = l.v[0] * l.v[0];
    const float y = l.v[1] * l.v[1];
    const float s1 = y + x;
    const float z = l.v[2] * l.v[2];
    const float w = l.v[3] * l.v[3];
    const float s2 = z + w;
    const float n2 = s1 + s2;
    if (!(n2 > K(0x024ee4fc))) {
        return fallback;
    }
    const float inv = InvLen(n2);
    Q r;
    for (int i = 0; i < 4; ++i) {
        r.v[i] = inv * l.v[i];
    }
    return r;
}
/// acos of |dot| clamped to [K4e8, 1], the two sines over sqrt(1 - dot^2).
void SlerpWeights(float adot, float t, float& s_from, float& s_to) {
    const float one = K(0x024ee4e4);
    const float lo = K(0x024ee4e8);
    const float c = adot < lo ? lo : MinSS(adot, one);
    const float ang = Acos(c);
    const float sq = adot * adot;
    const float inv = InvLen(one - sq);
    s_from = Sin(ang * (one - t)) * inv;
    s_to = Sin(ang * t) * inv;
}

// ---- memory: real, or dry (verify) ----
/// Real: guest memory. Dry: the camera object is a copy (its address is the copy's), external bytes read as they were before the engine's run (pre
/// images) or as ours wrote them (log), else as the engine left them; external writes go to the log; engine calls with side effects are not made.
struct Mem {
    bool dry = false;
    u64 buf = 0, buf_end = 0, real = 0;
    std::vector<std::pair<u64, std::vector<u8>>> pre;
    std::map<u64, u8> log;
    std::string abort; // dry: a path this check cannot model was taken
    std::vector<std::map<u32, u8>> deltas; // dry: the camera bytes each engine 0x01ba2130 call changed, in call order
    u32 delta_next = 0;
    std::vector<bool> dirty; // dry: camera bytes ours wrote

    void MarkDirty(u64 a, u64 n) {
        if (dry && !dirty.empty()) {
            for (u64 i = 0; i < n; ++i) {
                dirty[a - buf + i] = true;
            }
        }
    }

    bool InBuf(u64 a, u64 n) const {
        return a >= buf && a + n <= buf_end;
    }
    u8 Byte(u64 a) const {
        if (const auto it = log.find(a); it != log.end()) {
            return it->second;
        }
        for (const auto& [start, bytes] : pre) {
            if (a >= start && a < start + bytes.size()) {
                return bytes[a - start];
            }
        }
        return G::R<u8>(a);
    }
    template <class T>
    T R(u64 a) const {
        if (!dry || InBuf(a, sizeof(T))) {
            return G::R<T>(a);
        }
        u8 b[sizeof(T)];
        for (u64 i = 0; i < sizeof(T); ++i) {
            b[i] = Byte(a + i);
        }
        T v;
        std::memcpy(&v, b, sizeof(T));
        return v;
    }
    template <class T>
    void W(u64 a, T v) {
        if (!dry || InBuf(a, sizeof(T))) {
            G::W<T>(a, v);
            if (dry) {
                MarkDirty(a, sizeof(T));
            }
            return;
        }
        u8 b[sizeof(T)];
        std::memcpy(b, &v, sizeof(T));
        for (u64 i = 0; i < sizeof(T); ++i) {
            log[a + i] = b[i];
        }
    }
    void Copy16(u64 to, u64 from) {
        W<u64>(to, R<u64>(from));
        W<u64>(to + 8, R<u64>(from + 8));
    }
    // counted pointers and names: the pointer / name slot always, the counts only for real
    void AddRef(u64 o) {
        if (!dry) {
            G::AddRef(o);
        }
    }
    void Release(u64 o) {
        if (!dry) {
            G::Release(o);
        }
    }
    u64 Exchange(u64 slot, u64 v) {
        if (!dry) {
            return std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(v);
        }
        const u64 old = R<u64>(slot);
        W<u64>(slot, v);
        return old;
    }
    void SwapRef(u64 slot, u64 o) {
        const u64 old = Exchange(slot, o);
        if (o != old) {
            AddRef(o);
            Release(old);
        }
    }
    void NameSet(u64 slot, u32 id) {
        if (!dry) {
            G::NameSet(slot, id);
        } else if (R<u32>(slot) != id) {
            W<u32>(slot, id);
        }
    }
    void NameUnref(u32 id) {
        if (!dry) {
            G::NameUnref(id);
        }
    }
    void Abort(const char* why) {
        if (dry && abort.empty()) {
            abort = why;
        }
    }
};

u32 Intern(u64 text, u32 length) { // the engine's lookup that creates the name (create = 1)
    const u64 hash = CallA(0x01e45080, Global(text));
    return static_cast<u32>(CallA(0x01e45240, Global(text), hash & 0xffffffffu, u64{length}, u64{1}));
}
/// The live object behind `name` when it is of the class held in `class_global`, as the engine looks it up.
u64 NamedOfClass(u32 name, u64 class_global) {
    return G::NamedOfClass(name, class_global);
}
void Log(u64 cam, u32 level, u64 fmt_ghidra, u64 a = 0, u64 b = 0) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64, ...)>(Global(0x0167e310))(cam, level, Global(fmt_ghidra), a, b);
}
void WorldWriteVcall28(u64 node, u64 arg) { // under the world write lock: node slot + 0x28 (node, arg)
    CallA(0x01e6f300, G::R<u64>(G::R<u64>(Global(App)) + 0x108));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(G::Vcall(node, 0x28))(node, arg);
    G::WorldWriteUnlock();
}
/// The app render queue (app + 0xb0): a 0x30-byte record {vtable 026d0f88, 0x300000000d, pointer, 16 constant bytes, 0} under its recursive lock.
void PushRecord(u64 pointer, u64 constants) {
    const u64 q = G::R<u64>(G::R<u64>(Global(App)) + 0xb0);
    const u64 self = CallA(G::PthreadSelf);
    if (G::R<u64>(q + 0x350) != self) {
        CallA(G::MutexLock, q + 0x348);
        G::W<u64>(q + 0x350, self);
    }
    G::W<s32>(q + 0x358, G::R<s32>(q + 0x358) + 1);
    const u64 used_cap = G::R<u64>(q + 0x390);
    const u32 used = static_cast<u32>(used_cap), next = used + 0x30;
    if (next < static_cast<u32>(used_cap >> 32)) {
        const u64 rec = G::R<u64>(q + 0x388) + used;
        G::W<u64>(rec + 8, 0x300000000dull);
        G::W<u64>(rec, Global(0x026d0f88));
        G::W<u64>(rec + 0x10, pointer);
        G::W<u64>(rec + 0x18, G::R<u64>(Global(constants)));
        G::W<u64>(rec + 0x20, G::R<u64>(Global(constants) + 8));
        G::W<u32>(rec + 0x28, 0);
        G::W<u32>(q + 0x390, next);
    }
    G::W<s32>(q + 0x358, G::R<s32>(q + 0x358) - 1);
    if (G::R<s32>(q + 0x358) == 0) {
        G::W<u64>(q + 0x350, 0);
        CallA(G::MutexUnlock, q + 0x348);
    }
}

// ---- counters ----
std::atomic<u64> cam_runs{0}, cam_inits{0}, cam_events{0}, cam_ctrl_blends{0}, cam_ctrl_removed{0}, cam_paused{0}, cam_mode_switches{0}, cam_springs{0},
    cam_probes{0}, cam_probes_removed{0}, cam_records{0};
std::atomic<u64> after_ctrl{0}, after_next{0}, after_reset{0}, after_clip_done{0}, bridge_copies{0};
std::atomic<u64> after_lock_waits{0}, after_lock_long_waits{0}, after_lock_wait_us_max{0};
std::atomic<u64> after_runs{0}, physics_runs{0}, physics_calls{0}, bridge_runs{0}, bridge_objects{0}, sensor_runs[4]{}, sensor_calls[4]{};
std::mutex vlock;
struct VerifyCount {
    u64 same = 0, differ = 0;
    std::map<std::string, u64> skipped;
    std::string first;
    std::map<std::string, u64> where; // the first difference of each differing run, by place
};
std::map<std::string, VerifyCount> vcounts;
void VNote(const char* part, bool same, const std::string& detail, const std::string& place = {}) {
    std::scoped_lock l(vlock);
    auto& v = vcounts[part];
    (same ? v.same : v.differ)++;
    if (!same && v.first.empty()) {
        v.first = detail;
    }
    if (!same && !place.empty() && v.where.size() < 64) {
        v.where[place]++;
    } else if (!same && !place.empty() && v.where.contains(place)) {
        v.where[place]++;
    }
}
void VSkip(const char* part, const std::string& why) {
    std::scoped_lock l(vlock);
    vcounts[part].skipped[why]++;
}

// ---- verify plumbing: the engine helper 0x01ba2130's effect on the camera object, recorded while the engine runs under a check ----
thread_local u64 tl_verify_cam = 0;
thread_local std::vector<std::map<u32, u8>>* tl_deltas = nullptr;
constexpr u32 CamSize = 0x1230; // the camera object's fields go up to + 0x122c

// ===================================================================================================================================================
// CameraManager (0x01679e70)
// ===================================================================================================================================================
struct CamRun {
    Mem& m;
    const u64 c;
    float F(u32 o) const {
        return m.R<float>(c + o);
    }
    u32 U(u32 o) const {
        return m.R<u32>(c + o);
    }
    u64 P(u32 o) const {
        return m.R<u64>(c + o);
    }
    void SF(u32 o, float v) {
        m.W<float>(c + o, v);
    }
    void SU(u32 o, u32 v) {
        m.W<u32>(c + o, v);
    }
    void SP(u32 o, u64 v) {
        m.W<u64>(c + o, v);
    }
    float XF(u64 a) const {
        return m.R<float>(a);
    }

    void Controller01ba2130(u64 ctrl, u64 node) {
        if (!m.dry) {
            CallA(0x01ba2130, ctrl, node);
            return;
        }
        if (m.delta_next >= m.deltas.size()) {
            m.Abort("controller update count");
            return;
        }
        for (const auto& [off, byte] : m.deltas[m.delta_next]) {
            G::W<u8>(c + off, byte);
        }
        ++m.delta_next;
    }

    void Run();
    void Init();
    void Events();
    void Players();
    void Shake();
    void ControllersAndBlend();
    void Velocity();
    void StepAndSpring();
    void Probes();
    void Tail();
};

void CamRun::Init() {
    if (m.dry) {
        m.Abort("init");
        return;
    }
    cam_inits.fetch_add(1, std::memory_order_relaxed);
    const u64 app = G::R<u64>(Global(App));
    u64 res = 0; // one resource slot for the two demo graphs (the engine reuses it and never releases it)
    {
        u32 name = Intern(0x02569060, 0x25); // game/graphs/camera/demo_camera_single
        CallA(0x01e1f190, G::R<u64>(app + 0x38), reinterpret_cast<u64>(&res), reinterpret_cast<u64>(&name), u64{0});
        if (name != 0) {
            G::NameUnref(name);
        }
    }
    if (res != 0) {
        m.SwapRef(c + 0x2a0, res);
        const u32 clip = Intern(0x02569086, 0x1a); // Clip_DemoCameraSingle_play
        SP(0x2a8, NamedOfClass(clip, 0x0691f218));
        G::NameUnref(clip);
    }
    {
        u32 name = Intern(0x025690a1, 0x1e); // game/graphs/camera/demo_camera
        CallA(0x01e1f190, G::R<u64>(G::R<u64>(Global(App)) + 0x38), reinterpret_cast<u64>(&res), reinterpret_cast<u64>(&name), u64{0});
        if (name != 0) {
            G::NameUnref(name);
        }
    }
    if (res != 0) {
        m.SwapRef(c + 0x2b0, res);
        const u64 graph = P(0x2b0);
        for (const u32 o : {0x720u, 0x7b0u, 0x840u, 0x8d0u}) {
            SP(o, 0);
            SP(o + 8, 0);
            SP(o + 0x10, 0);
        }
        SP(0x960, 0);
        SP(0x968, 0);
        if (G::R<u32>(graph + 0x50) != 0) {
            const u64 cls_a = G::R<u64>(Global(0x06864d88));
            for (u32 i = 0; i < G::R<u32>(graph + 0x50); ++i) {
                const u64 e = G::R<u64>(G::R<u64>(graph + 0x48) + 8ull * static_cast<s32>(i));
                const u64 cls = G::R<u64>(e + 0x18);
                bool a = cls == cls_a;
                for (u64 k = cls; !a && k != 0;) {
                    k = G::R<u64>(k);
                    a = k == cls_a;
                }
                const char* name = G::NameTextOf(G::R<u32>(e + 0xc));
                const char* end = reinterpret_cast<const char*>(Global(0x024da3e5));
                const char* play3 = reinterpret_cast<const char*>(Global(0x02576ab2));
                const char* play2 = reinterpret_cast<const char*>(Global(0x02576ab8));
                if (a) {
                    SP(std::strstr(name, end) != nullptr     ? 0x8d0
                       : std::strstr(name, play3) != nullptr ? 0x840
                       : std::strstr(name, play2) != nullptr ? 0x7b0
                                                             : 0x720,
                       e);
                    continue;
                }
                const u64 cls_b = G::R<u64>(Global(0x0691f890));
                bool b = cls == cls_b;
                for (u64 k = cls; !b && k != 0;) {
                    k = G::R<u64>(k);
                    b = k == cls_b;
                }
                if (!b) {
                    continue;
                }
                const u64 slot = std::strstr(name, play3) != nullptr ? 2 : (std::strstr(name, play2) != nullptr ? 1 : 0);
                for (u32 j = 0; j < G::R<u32>(e + 0x30); ++j) {
                    const u64 s = G::R<u64>(G::R<u64>(e + 0x28) + 8ull * static_cast<s32>(j));
                    const bool is_end = std::strstr(G::NameTextOf(G::R<u32>(G::R<u64>(s + 0x40) + 0xc)), end) != nullptr;
                    SP(static_cast<u32>((is_end ? 0x730 : 0x728) + slot * 0x90), s);
                }
            }
        }
    }
    u64 shake = 0;
    u32 got;
    {
        u32 name = Intern(0x025690c0, 0x1f); // game/graphs/camera/shake_camera
        got = static_cast<u32>(CallA(0x01e1f190, G::R<u64>(G::R<u64>(Global(App)) + 0x38), reinterpret_cast<u64>(&shake), reinterpret_cast<u64>(&name), u64{0}));
        if (name != 0) {
            G::NameUnref(name);
        }
    }
    if (got != 0) {
        m.SwapRef(c + 0x970, shake);
    }
    if (const u64 node = P(0x98); node != 0) {
        if (const u64 a = P(0xff8); a != 0) {
            WorldWriteVcall28(node, a);
        }
        if (const u64 listener = P(0x1000); listener != 0) {
            const u32 id = Intern(0x025690e0, 0x13); // CameraSoundListener
            G::NameSet(listener + 0x54, id);
            G::NameUnref(id);
            WorldWriteVcall28(P(0x98), P(0x1000));
        }
        const u64 game_camera = G::ClassDefault(0x06884450);
        const u32 id = Intern(0x0256b3ea, 10); // GameCamera
        G::NameSet(game_camera + 0x54, id);
        G::NameUnref(id);
        WorldWriteVcall28(P(0x98), game_camera);
    }
    for (u32 o = 0x1a0; o <= 0x1c0; o += 8) {
        if (const u64 ctrl = P(o); ctrl != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(G::Vcall(ctrl, 0x38))(ctrl, P(0x98));
        }
    }
    Log(c, 0, 0x025690f4); // "--[[ Wellcome to Trico Camera Land!! ]]--"
    m.W<u8>(c + 0x194, static_cast<u8>(m.R<u8>(c + 0x194) & 0xfe));
}

void CamRun::Events() {
    if (m.dry) {
        return; // the engine took the events (the check compares the name list before and after and skips a frame that had any)
    }
    u64 ev = 0;
    const auto pop = [&] { return static_cast<u32>(CallA(0x013c8d70, P(0xff0), reinterpret_cast<u64>(&ev))) != 0; };
    while (pop()) {
        cam_events.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a14_camera_event", "camera event kind {:#x}", G::R<u32>(ev + 0xc));
        const u32 kind = G::R<u32>(ev + 0xc);
        if (kind == G::R<u32>(Global(0x06876f20))) {
            CallA(0x0127f000, c + 0x1220, ev + 0x14);
            continue;
        }
        if (kind != G::R<u32>(Global(0x06876f24))) {
            continue;
        }
        u32 n = U(0x1228);
        if (n == 0) {
            continue;
        }
        u64 list = P(0x1220);
        const u32 name = G::R<u32>(ev + 0x14);
        for (u32 i = 0; i < n; ++i) {
            if (G::R<u32>(list + 4ull * i) != name) {
                continue;
            }
            if (name != 0) {
                if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(G::NameTableAt) + 0x20ull * name + 0x10)).fetch_sub(1) == 1) {
                    CallA(0x01e45a60, u64{G::R<u32>(list + 4ull * i)});
                }
                G::W<u32>(list + 4ull * i, 0);
                list = P(0x1220);
                n = U(0x1228);
            }
            std::memmove(reinterpret_cast<void*>(list + 4ull * i), reinterpret_cast<void*>(list + 4ull * i + 4), static_cast<u32>(n * 4 - (i + 1) * 4));
            SU(0x1228, U(0x1228) - 1);
            break;
        }
    }
    if (ev != 0) {
        G::Release(ev);
    }
}

void CamRun::Players() {
    const u32 count = U(0x1d8);
    if (P(0x1e8) == 0 && count != 0) {
        u64 found = 0;
        for (u32 i = 0; i != count; ++i) {
            const u64 e = m.R<u64>(P(0x1d0) + 8ull * static_cast<s32>(i));
            if (m.R<u32>(e + 0x34) == 0) {
                found = m.R<u64>(e + 0x28);
            }
        }
        if (found != 0) {
            if (m.dry) {
                m.Abort("player lookup");
                return;
            }
            SP(0x210, found);
            SP(0x1e8, found);
            u32 name = Intern(0x02569139, 0x17); // GameObj_GcObjVol_Player
            const u64 vol = CallA(0x01d8ed90, G::R<u64>(Global(G::ClassTable)), G::R<u64>(Global(0x06884450)), reinterpret_cast<u64>(&name), u64{0});
            if (name != 0) {
                G::NameUnref(name);
            }
            G::NameSet(vol + 0x54, G::R<u32>(Global(0x0687c608)));
            const u32 player = Intern(0x025a8330, 6); // Player
            G::NameSet(vol + 0x58, player);
            G::NameUnref(player);
            WorldWriteVcall28(found, vol);
        }
    }
    for (const u32 kind : {1u, 2u}) {
        const u32 slot = kind == 1 ? 0x1f0 : 0x1f8;
        const u32 n = U(0x1d8);
        if (P(slot) != 0 || n == 0) {
            continue;
        }
        u64 found = 0;
        for (u32 i = 0; i != n; ++i) {
            const u64 e = m.R<u64>(P(0x1d0) + 8ull * static_cast<s32>(i));
            if (m.R<u32>(e + 0x34) == kind) {
                found = m.R<u64>(e + 0x28);
            }
        }
        if (found == 0) {
            continue;
        }
        if (m.dry) { // the engine helper's answer (it also binds the parts): as the engine's run left the slot
            SP(slot, G::R<u64>(m.real + slot));
            continue;
        }
        if (static_cast<u32>(CallA(0x016d24f0, P(0x1a0), found)) != 0) {
            SP(slot, found);
        }
    }
    if (P(0x210) == 0) {
        SP(0x210, G::R<u64>(G::R<u64>(Global(App)) + 0x108));
    }
}

void CamRun::Shake() {
    const u64 app = G::R<u64>(Global(App));
    u64 index = 0;
    if (U(0x18c) == 2) {
        const s32 v = m.R<s32>(P(0x1b0) + 0xcc);
        index = v < 0 ? 0 : (v > 0 ? 1 : 0);
    }
    if ((m.R<u8>(m.R<u64>(G::R<u64>(Global(Mgr)) + 0xb8) + 0x60) & 2) == 0) {
        for (u32 i = 0; i < 4; ++i) {
            SP(0x160 + 8 * i, G::R<u64>(Global(0x024fbee0) + 8ull * i));
        }
        return;
    }
    const float one = K(0x024ee4e4);
    float threshold;
    if (const u64 ctrl = P(0x1a0); ctrl != 0) {
        const float s = m.R<float>(m.R<u64>(ctrl + 0x60) + 0x48);
        threshold = 0.0f > s ? 0.0f : (s < one || s != s ? s : 1.0f);
    } else {
        threshold = K(0x024ee4e0);
    }
    index <<= 5;
    const auto curve = [&](u32 field) -> float {
        if (U(0x1030) < 3) {
            return 0.0f;
        }
        const u64 cv = m.R<u64>(P(0x1028) + 0x10);
        if (cv == 0) {
            return 0.0f;
        }
        const float v = G::R<float>(app + field + index);
        const float x = v < 0.0f ? 0.0f : MinSS(v, one);
        return reinterpret_cast<float(PS4_SYSV_ABI*)(u64, float)>(Global(0x0120ce20))(cv, x);
    };
    const auto shaped = [&](u32 at, float a, float b) {
        const float abs_a = Abs(a);
        const float t = abs_a * a;
        SF(at, 0.0f < abs_a ? t : 0.0f);
        const float abs_b = Abs(b);
        if (abs_b > 0.0f) {
            SF(at + 4, XorBits(b * abs_b, SignMask(0)));
        } else {
            SU(at + 4, 0);
        }
    };
    {
        const float val = curve(0xe4c);
        if (!(val > threshold)) {
            SP(0x170, G::R<u64>(Global(0x02513670)));
            SP(0x178, G::R<u64>(Global(0x02513678)));
        } else {
            const u64 settings = G::R<u64>(G::R<u64>(Global(Mgr)) + 0x100);
            const float d = val - threshold;
            const float r = one - threshold;
            const float f = d / r;
            float a = f * m.R<float>(settings + 0x40);
            float b = f * m.R<float>(settings + 0x44);
            a = a * G::R<float>(app + 0xe48 + index);
            b = b * G::R<float>(app + 0xe44 + index);
            shaped(0x170, a, b);
        }
    }
    if ((m.R<u8>(c + 0x1139) & 1) != 0) {
        const float lo = K(0x024ee4e8);
        const auto clamp = [&](float x) { return lo > x ? lo : (x < one || x != x ? x : 1.0f); };
        SF(0x170, clamp(F(0x1140)));
        SF(0x174, clamp(F(0x1144)));
    }
    {
        const float val = curve(0xe40);
        if (!(val > threshold)) {
            SP(0x160, G::R<u64>(Global(0x02513670)));
            SP(0x168, G::R<u64>(Global(0x02513678)));
        } else {
            const float d = val - threshold;
            const float r = one - threshold;
            const float f = d / r;
            const float a = f * G::R<float>(app + 0xe3c + index);
            const float b = f * G::R<float>(app + 0xe38 + index);
            shaped(0x160, a, b);
        }
    }
}

void CamRun::ControllersAndBlend() {
    // controllers whose animation finished (graph state 2) leave the list (last first)
    for (s64 k = static_cast<s32>(U(0xdb8) - 1); static_cast<s32>(k) >= 0; --k) {
        const u64 list = P(0xdb0);
        const u64 ctrl = m.R<u64>(list + 8ull * k);
        u32 next = 0;
        const u64 comp = G::NextComponent(ctrl, 0x068777c0, next);
        m.W<float>(comp + 0x84, m.R<float>(comp + 0x84) + F(0x180));
        next = 0;
        const u64 ext = G::NextComponent(G::R<u64>(comp + 0x28), 0x06843fa0, next);
        if (!m.dry) {
            G::SpinLock(ext + 0x94);
        }
        const u64 graph = G::R<u64>(ext + 0x4dd8);
        u64 out[2] = {0, 0};
        bool done = false;
        if (ext != 0 && graph != 0 && G::R<u64>(ext + 0x60) != 0 && G::R<u64>(ext + 0x68) != 0) {
            CallA(0x01601730, reinterpret_cast<u64>(out), G::R<u64>(ext + 0x188), graph);
            if (out[1] != 0) {
                const u8 state = G::R<u8>(out[1]);
                if (!m.dry) {
                    G::SpinUnlock(ext + 0x94);
                }
                done = true;
                if (state == 2) {
                    if (m.dry) {
                        m.Abort("controller removed");
                        continue;
                    }
                    cam_ctrl_removed.fetch_add(1, std::memory_order_relaxed);
                    G::W<u32>(G::R<u64>(P(0xdb0) + 8ull * k) + 0x24, G::R<u32>(G::R<u64>(P(0xdb0) + 8ull * k) + 0x24) | 0x80);
                    const u64 slot = P(0xdb0) + 8ull * static_cast<u32>(k);
                    if (const u64 o = G::R<u64>(slot); o != 0) {
                        G::W<u64>(slot, 0);
                        G::Release(o);
                    }
                    const u64 l = P(0xdb0);
                    const u32 bytes = 8 * (U(0xdb8) - static_cast<u32>(k)) - 8;
                    std::memmove(reinterpret_cast<void*>(l + 8ull * static_cast<u32>(k)), reinterpret_cast<void*>(l + 8ull * static_cast<u32>(k) + 8), bytes);
                    SU(0xdb8, U(0xdb8) - 1);
                }
            }
        }
        if (!done && !m.dry) {
            G::SpinUnlock(ext + 0x94);
        }
    }

    // the controllers' blend of position offset and rotation, else the drift back to rest
    u64 zero[2] = {0, 0};
    float offset[4];
    CallA(0x0167e6e0, reinterpret_cast<u64>(offset), c, reinterpret_cast<u64>(zero));
    const u64 kq = Global(0x06876f30);
    const Q rest{{G::R<float>(kq), G::R<float>(kq + 4), G::R<float>(kq + 8), G::R<float>(kq + 12)}};
    const float x0 = F(0xb0) + offset[0];
    const float y0 = F(0xb4) + offset[1];
    const float z0 = offset[2] + F(0xb8);
    if (U(0xdb8) != 0) {
        const float half = K(0x024ee4ec);
        const float px = x0 * half, py = y0 * half, pz = z0 * half;
        float acc[3] = {rest.v[0], rest.v[1], rest.v[2]};
        Q accq = rest;
        bool any = false;
        for (u32 k = 0; k < U(0xdb8); ++k) {
            u32 next = 0;
            const u64 comp = G::NextComponent(m.R<u64>(P(0xdb0) + 8ull * static_cast<s32>(k)), 0x068777c0, next);
            if (comp == 0) {
                continue;
            }
            const u64 dq = Global(0x06877880);
            const Q rest_ctl{{G::R<float>(dq), G::R<float>(dq + 4), G::R<float>(dq + 8), G::R<float>(dq + 12)}};
            const float dx = px - m.R<float>(comp + 0x50);
            const float dy = py - m.R<float>(comp + 0x54);
            const float dz = pz - m.R<float>(comp + 0x58);
            float s = dx * dx;
            const float sy = dy * dy;
            s = sy + s;
            const float sz = dz * dz;
            s = s + sz;
            const float dist = Len(s);
            const float c64 = m.R<float>(comp + 0x64);
            float w = c64 - dist;
            const float span = m.R<float>(comp + 0x68) - c64;
            w = w / span;
            const float one = K(0x024ee4e4);
            w = w + one;
            w = w < 0.0f ? 0.0f : MinSS(w, one);
            const float a = w * m.R<float>(comp + 0x60);
            if (!(a < 0.0f || a > 0.0f)) {
                continue;
            }
            cam_ctrl_blends.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
            const u64 node = G::R<u64>(G::R<u64>(G::R<u64>(comp + 0x28) + 0x40));
            float v[4] = {a * m.R<float>(node + 0xf0), a * m.R<float>(node + 0xf4), a * m.R<float>(node + 0xf8), m.R<float>(node + 0xfc)};
            float out[4];
            CallA(0x01272150, reinterpret_cast<u64>(out), reinterpret_cast<u64>(v), c + 0xc0);
            Q to{{m.R<float>(node + 0x110), m.R<float>(node + 0x114), m.R<float>(node + 0x118), m.R<float>(node + 0x11c)}};
            const float dot = Dot(to, rest_ctl);
            if (!(dot >= K(0x024ee50c))) {
                to = Neg(to);
            }
            const float adot = Abs(dot);
            Q blended;
            if (adot >= K(0x024ee4f8)) {
                if (!(Dot(to, rest_ctl) >= 0.0f)) {
                    to = Neg(to);
                }
                blended = Nlerp(rest_ctl, to, a, rest_ctl);
            } else {
                float s_from, s_to;
                SlerpWeights(adot, a, s_from, s_to);
                for (int i = 0; i < 4; ++i) {
                    const float p = s_from * rest_ctl.v[i];
                    const float q = s_to * to.v[i];
                    blended.v[i] = q + p;
                }
            }
            acc[0] = out[0] + acc[0];
            acc[1] = out[1] + acc[1];
            acc[2] = out[2] + acc[2];
            Q prod;
            CallA(0x01270d70, reinterpret_cast<u64>(&prod), reinterpret_cast<u64>(&accq), reinterpret_cast<u64>(&blended));
            accq = prod;
            any = true;
        }
        if (any) {
            SF(0xdd0, acc[0]);
            SF(0xdd4, acc[1]);
            SF(0xdd8, acc[2]);
            SF(0xddc, rest.v[3]);
            for (int i = 0; i < 4; ++i) {
                SF(0xde0 + 4 * i, accq.v[i]);
            }
            m.W<u8>(c + 0x194, static_cast<u8>(m.R<u8>(c + 0x194) | 0x10));
            return;
        }
    }
    const float one = K(0x024ee4e4);
    const float t = MinSS(F(0x180), one);
    const float d0 = F(0xdd0);
    const float n0 = (rest.v[0] - d0) * t + d0;
    const float d4 = F(0xdd4);
    const float n4 = (rest.v[1] - d4) * t + d4;
    SF(0xdd0, n0);
    SF(0xdd4, n4);
    const float d8 = F(0xdd8);
    const float n8 = (rest.v[2] - d8) * t + d8;
    SF(0xdd8, n8);
    const Q cur{{F(0xde0), F(0xde4), F(0xde8), F(0xdec)}};
    const float dot = Dot(rest, cur);
    Q to = dot >= 0.0f ? rest : Neg(rest);
    const float adot = Abs(dot);
    Q result;
    if (adot >= K(0x024ee4f8)) {
        if (!(Dot(to, cur) >= 0.0f)) {
            to = Neg(to);
        }
        result = Nlerp(cur, to, t, rest);
    } else {
        float s_from, s_to;
        SlerpWeights(adot, t, s_from, s_to);
        for (int i = 0; i < 4; ++i) {
            const float p = s_from * F(0xde0 + 4 * i);
            const float q = s_to * to.v[i];
            result.v[i] = p + q;
        }
    }
    for (int i = 0; i < 4; ++i) {
        SF(0xde0 + 4 * i, result.v[i]);
    }
    float s = n0 * n0;
    const float sy = n4 * n4;
    s = sy + s;
    const float sz = n8 * n8;
    s = s + sz;
    if (Len(s) > K(0x024ee500)) {
        m.W<u8>(c + 0x194, static_cast<u8>(m.R<u8>(c + 0x194) | 0x10));
    }
}

void CamRun::Velocity() {
    const u64 kq = Global(0x06876f30);
    const auto rest_velocity = [&] {
        SU(0x250, G::R<u32>(kq));
        SU(0x254, G::R<u32>(kq + 4));
        SU(0x258, G::R<u32>(kq + 8));
        SU(0x25c, G::R<u32>(kq + 12));
    };
    if (const u64 player = P(0x1e8); player == 0) {
        m.Release(m.Exchange(c + 0x230, 0));
        rest_velocity();
    } else {
        u32 next = 0;
        const u64 body = G::NextComponent(player, 0x0687dd48, next);
        const u64 before = P(0x230);
        m.Release(m.Exchange(c + 0x230, 0));
        if (body != 0) {
            const u64 world = G::R<u64>(G::R<u64>(Global(App)) + 0x108);
            for (u64 p = G::R<u64>(body + 0x2078); p != 0 && p != world; p = G::R<u64>(p + 0x38)) {
                if (!G::IsClass(p, 0x069ae2e0)) {
                    continue;
                }
                m.SwapRef(c + 0x230, p);
                if (p == before) {
                    const float step = F(0x180);
                    if (!(step < 0.0f || step > 0.0f)) {
                        rest_velocity();
                    } else {
                        const float inv = K(0x024ee4e4) / step;
                        SF(0x250, (m.R<float>(p + 0x120) - F(0x240)) * inv);
                        SF(0x254, (m.R<float>(p + 0x124) - F(0x244)) * inv);
                        SF(0x258, (m.R<float>(p + 0x128) - F(0x248)) * inv);
                        SU(0x25c, m.R<u32>(p + 0x12c));
                    }
                }
                m.Copy16(c + 0x240, p + 0x120);
                break;
            }
        }
    }
    float s = F(0x250) * F(0x250);
    const float sy = F(0x254) * F(0x254);
    s = sy + s;
    const float sz = F(0x258) * F(0x258);
    s = s + sz;
    SF(0x260, Len(s));
}

void CamRun::StepAndSpring() {
    const u64 app = G::R<u64>(Global(App));
    SU(0x184, U(0x180));
    const u32 old_mode = U(0x18c);
    const float step = G::R<float>(app + ((U(0x1138) & 8) != 0 ? 0x194 : 0x1a0));
    SF(0x180, step);
    if (!(step < 0.0f || step > 0.0f) && old_mode != 2) {
        cam_paused.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
        if (const u64 ctrl = P(0x1a0 + 8 * old_mode); ctrl != 0 && !m.dry) { // dry: the controller's pause call is not made (a write of it to the
            G::VcallVoid(ctrl, 0x60);                                          // camera object would show as a difference)
        }
        return;
    }
    SF(0x188, step + F(0x188));
    u32 mode = old_mode;
    if (old_mode <= 4 && ((0x19u >> old_mode) & 1) != 0) {
        u32 target = 4;
        if ((m.R<u8>(c + 0x194) & 6) == 0) {
            u32 b = 0;
            const u64 ctrl = P(0x1a0);
            const u64 flags = ctrl != 0 ? m.R<u64>(ctrl + 0x20d8) : 0;
            if (flags != 0 && (m.R<u8>(flags) & 4) != 0) {
                b = 0;
            } else if (const u64 player = P(0x1e8); player != 0) {
                u32 next = 0;
                const u64 comp = G::NextComponent(player, 0x0683c710, next);
                if (comp != 0 && m.R<u64>(comp + 0x570) != 0 && P(0x1b8) != 0) {
                    const u32 v = m.R<u32>(m.R<u64>(comp + 0x570) + 0x28c);
                    b = ((v & 0x43) != 0 || ((v >> 7) & 1) != 0) ? 1 : (m.R<s32>(P(0x1b8) + 0x304) == 2 ? 1 : 0);
                }
                mode = U(0x18c);
            } else {
                mode = U(0x18c);
            }
            target = b * 3;
        }
        if (target != mode) {
            if (m.dry) {
                m.Abort("mode switch");
                return;
            }
            cam_mode_switches.fetch_add(1, std::memory_order_relaxed);
            CallA(0x0167ea10, c, u64{target});
            mode = U(0x18c);
        }
    }
    if ((mode == 0 || (m.R<u8>(c + 0x1139) & 2) == 0) && P(0x1a0) != 0 && !(0.0f >= F(0x180))) {
        Controller01ba2130(P(0x1a0), P(0x98));
        mode = U(0x18c);
    }
    if (mode != 0) {
        if (mode == 5) {
            m.SwapRef(G::R<u64>(app + 0x108) + 0x2c8, P(0xa0));
            m.Copy16(c + 0x220, P(0xa0) + 0x140);
        } else {
            if (mode != 4) {
                if (const u64 ctrl = P(0x1a0 + 8 * mode); ctrl != 0) {
                    Controller01ba2130(ctrl, P(0x98));
                }
            }
            m.SwapRef(G::R<u64>(app + 0x108) + 0x2c8, P(0x98));
        }
    }
    if ((m.R<u8>(c + 0x1139) & 4) == 0) {
        const u64 ctrl = P(0x1a0);
        const u64 settings = ctrl != 0 ? m.R<u64>(ctrl + 0x60) : 0;
        float pos[4] = {F(0xb0), F(0xb4), F(0xb8), F(0xbc)};
        float rot[4] = {F(0xc0), F(0xc4), F(0xc8), F(0xcc)};
        if (settings != 0 && (m.R<u8>(settings + 0x24) & 2) != 0) {
            cam_springs.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
            float dir[4];
            CallA(0x01372f50, reinterpret_cast<u64>(dir), c + 0xc0);
            const float d = m.R<float>(settings + 0xa4);
            const auto reset = [&](u64 settings_of) {
                float dir2[4];
                CallA(0x01372f50, reinterpret_cast<u64>(dir2), c + 0xc0);
                const float d2 = m.R<float>(settings_of + 0xa4);
                m.Copy16(c + 0xd0, c + 0xb0);
                SF(0x110, d2 * dir2[0]);
                SF(0x114, d2 * dir2[1]);
                SF(0x118, d2 * dir2[2]);
                SF(0x11c, dir2[3]);
                for (u32 o : {0xf0u, 0xf4u, 0xf8u, 0xfcu, 0x130u, 0x134u, 0x138u, 0x13cu}) {
                    SU(o, 0);
                }
            };
            const u32 now = U(0x18c);
            if (now != 0 && old_mode == 4 && now != 3) {
                reset(P(0x1a0) != 0 ? m.R<u64>(P(0x1a0) + 0x60) : 0);
            } else {
                if (U(0x150) != 0) {
                    reset(P(0x1a0) != 0 ? m.R<u64>(P(0x1a0) + 0x60) : 0);
                    SU(0x150, 0);
                    m.W<u32>(app + 0xf80, 1);
                }
                const float tx = d * dir[0];
                const float ty = dir[1] * d;
                const float tz = dir[2] * d;
                const float pz0 = F(0xb8);
                const float px0 = F(0xb0);
                const float ex = F(0xd0) - px0;
                float ey = F(0xd4) - F(0xb4);
                float ez = F(0xd8) - pz0;
                const float lim = MinSS(m.R<float>(settings + 0x98), m.R<float>(settings + 0x110));
                float s = ex * ex;
                const float sy = ey * ey;
                s = sy + s;
                const float sz = ez * ez;
                s = s + sz;
                const float len = Len(s);
                float d4 = F(0xd4), d8 = F(0xd8);
                if (!(lim >= len)) {
                    const float inv = K(0x024ee4e4) / len;
                    const float ax = lim * ex;
                    const float ay = lim * ey;
                    const float az = lim * ez;
                    SF(0xd0, px0 + ax * inv);
                    d4 = F(0xb4) + ay * inv;
                    d8 = pz0 + az * inv;
                    SF(0xd4, d4);
                    SF(0xd8, d8);
                    SU(0xdc, U(0xbc));
                }
                const float one = K(0x024ee4e4);
                const float stiff = m.R<float>(settings + 0x9c);
                SF(0x100, stiff);
                m.Copy16(c + 0xe0, c + 0xb0);
                const float st = F(0x180);
                const float d0 = F(0xd0);
                const float ex2 = F(0xe0) - d0;
                const float ey2 = F(0xe4) - F(0xd4);
                const float ez2 = F(0xe8) - d8;
                const float k1 = st * stiff;
                const float den = k1 + one;
                const float k = k1 * stiff;
                const float den2 = den * den;
                const float scale = one / den2;
                const float vx = (ex2 * k + F(0xf0)) * scale;
                const float vy = (ey2 * k + F(0xf4)) * scale;
                const float vz = (ez2 * k + F(0xf8)) * scale;
                SF(0xf0, vx);
                SF(0xf4, vy);
                SF(0xf8, vz);
                SF(0xd0, vx * st + d0);
                SF(0xd4, d4 + vy * st);
                SF(0xd8, vz * st + d8);
                const float rstiff = m.R<float>(settings + 0xa0);
                SF(0x140, rstiff);
                SF(0x120, tx);
                SF(0x124, ty);
                SF(0x128, tz);
                SF(0x12c, dir[3]);
                const float rx = F(0x110), rz = F(0x118);
                const float rk1 = rstiff * st;
                const float rden = rk1 + one;
                const float rk = rk1 * rstiff;
                const float rden2 = rden * rden;
                const float rscale = one / rden2;
                const float wx = ((tx - rx) * rk + F(0x130)) * rscale;
                const float wy = ((ty - F(0x114)) * rk + F(0x134)) * rscale;
                const float wz = ((tz - rz) * rk + F(0x138)) * rscale;
                SF(0x130, wx);
                SF(0x134, wy);
                SF(0x138, wz);
                SF(0x110, wx * st + rx);
                SF(0x114, wy * st + F(0x114));
                SF(0x118, wz * st + rz);
                for (int i = 0; i < 4; ++i) {
                    pos[i] = F(0xd0 + 4 * i);
                }
                float origin[4] = {0, 0, 0, 0};
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float, float, float)>(Global(0x0167ecb0))(
                    reinterpret_cast<u64>(rot), reinterpret_cast<u64>(origin), F(0x110), F(0x114), F(0x118));
            }
            if ((m.R<u8>(c + 0x194) & 0x10) != 0) {
                float aim[4] = {F(0xdd0) + pos[0], F(0xdd4) + pos[1], pos[2] + F(0xdd8), pos[3]};
                const u64 probe = P(0xfe0);
                const float want = m.R<float>(settings + 0xc0);
                if (Abs(m.R<float>(probe + 0xc8) - want) > K(0x024ee504)) {
                    m.W<float>(probe + 0xc8, want);
                    m.W<u8>(probe + 0x20, static_cast<u8>(m.R<u8>(probe + 0x20) | 1));
                }
                float restq[4];
                std::memcpy(restq, reinterpret_cast<const void*>(Global(0x06876f30)), 16);
                if (!m.dry) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32, u64, u32, u32)>(Global(0x0167f0e0))(
                        c + 0xe00, reinterpret_cast<u64>(pos), reinterpret_cast<u64>(aim), reinterpret_cast<u64>(restq), 0x400, 0, 0, 1);
                } else { // the engine helper's own state: as the engine's call left it
                    std::memcpy(reinterpret_cast<void*>(c + 0xe00), reinterpret_cast<const void*>(m.real + 0xe00), 0x1e8);
                m.MarkDirty(c + 0xe00, 0x1e8);
                }
                bool use;
                if (U(0xfc4) != 0) {
                    use = m.R<s32>(c + 0xfd8) >= 0;
                } else {
                    const float x = F(0xe70);
                    use = false;
                    if (!(0.0f > x) && !(x > K(0x024ee4e4))) {
                        const u64 hit = P(0xe88);
                        use = hit != 0 && m.R<u32>(hit + 0x30) != 0;
                    }
                }
                if (!use) {
                    std::memcpy(pos, aim, 16);
                } else if (U(0xfc4) != 0) {
                    const float t = m.R<float>(P(0xee0) + 0x40ll * m.R<s32>(c + 0xfd8) + 0x20);
                    pos[0] = (F(0xec0) - F(0xeb0)) * t + F(0xeb0);
                    pos[1] = (F(0xec4) - F(0xeb4)) * t + F(0xeb4);
                    pos[2] = (F(0xec8) - F(0xeb8)) * t + F(0xeb8);
                    pos[3] = F(0xebc);
                } else {
                    const float t = F(0xe70);
                    pos[0] = (F(0xe30) - F(0xe20)) * t + F(0xe20);
                    pos[1] = (F(0xe34) - F(0xe24)) * t + F(0xe24);
                    pos[2] = (F(0xe38) - F(0xe28)) * t + F(0xe28);
                    pos[3] = F(0xe2c);
                }
                float q[4];
                CallA(0x01270d70, reinterpret_cast<u64>(q), c + 0xc0, c + 0xde0);
                for (int i = 0; i < 4; ++i) {
                    SF(0xc0 + 4 * i, q[i]);
                }
            }
        }
        u64 node = P(0x98);
        if (G::Differs(m.R<float>(node + 0xf0), pos[0]) || G::Differs(m.R<float>(node + 0xf4), pos[1]) || G::Differs(m.R<float>(node + 0xf8), pos[2])) {
            for (int i = 0; i < 4; ++i) {
                m.W<float>(node + 0xf0 + 4 * i, pos[i]);
            }
            m.W<u8>(node + 0x20, static_cast<u8>(m.R<u8>(node + 0x20) | 1));
            node = P(0x98);
        }
        if (G::Differs(m.R<float>(node + 0x110), rot[0]) || G::Differs(m.R<float>(node + 0x114), rot[1]) ||
            G::Differs(m.R<float>(node + 0x118), rot[2]) || G::Differs(m.R<float>(node + 0x11c), rot[3])) {
            for (int i = 0; i < 4; ++i) {
                m.W<float>(node + 0x110 + 4 * i, rot[i]);
            }
            m.W<u8>(node + 0x20, static_cast<u8>(m.R<u8>(node + 0x20) | 1));
        }
        if (U(0x18c) == 3 || U(0x18c) == 0) {
            if (!m.dry) {
                CallA(0x016d3cf0, ctrl, reinterpret_cast<u64>(pos));
            }
        }
    }
    // the listener node (+ 0x1148) and the listener record
    const u64 ln = P(0x1148);
    if (G::Differs(m.R<float>(ln + 0xf0), F(0x1160)) || G::Differs(m.R<float>(ln + 0xf4), F(0x1164)) || G::Differs(m.R<float>(ln + 0xf8), F(0x1168))) {
        m.Copy16(ln + 0xf0, c + 0x1160);
        m.W<u8>(ln + 0x20, static_cast<u8>(m.R<u8>(ln + 0x20) | 1));
    }
    const u64 src = U(0x18c) == 5 ? P(0xa0) : P(0x98);
    const float a = F(0x1160), b = F(0x1164);
    const u64 src_xy = m.R<u64>(src + 0xf0);
    const u32 src_w = m.R<u32>(src + 0xfc);
    const float src_z = m.R<float>(src + 0xf8);
    const auto row = [&](u32 c0, u32 c1, u32 c2, u32 c3) {
        const float pa = a * m.R<float>(src + c0);
        const float pb = b * m.R<float>(src + c1);
        float s = pb + pa;
        const float pc = F(0x1168) * m.R<float>(src + c2);
        s = s + pc;
        return s + m.R<float>(src + c3);
    };
    const float mx = row(0x70, 0x80, 0x90, 0xa0);
    const float my = row(0x74, 0x84, 0x94, 0xa4);
    const float mz = row(0x78, 0x88, 0x98, 0xa8);
    if (P(0x1208) != 0 && m.R<s32>(c + 0x11a4) >= 0) {
        const u64 n = P(0x1148);
        float v = F(0x11c8) + F(0x11b8);
        v = v + F(0x11d8);
        v = v * K(0x024ee508);
        v = v - src_z;
        v = Abs(v);
        v = K(0x024ee4e4) - v;
        v = MinSS(0.0f, v);
        if (G::Differs(a, m.R<float>(n + 0xf0)) || G::Differs(b, m.R<float>(n + 0xf4)) || G::Differs(v, m.R<float>(n + 0xf8))) {
            m.W<float>(n + 0xf0, a);
            m.W<float>(n + 0xf4, b);
            m.W<float>(n + 0xf8, v);
            m.W<u32>(n + 0xfc, U(0x116c));
            m.W<u8>(n + 0x20, static_cast<u8>(m.R<u8>(n + 0x20) | 1));
        }
    }
    SU(0x11a0, 0xbf800000u);
    m.Release(m.Exchange(c + 0x1208, 0));
    SP(0x11f0, 0);
    SU(0x11a4, 0xffffffffu);
    SP(0x1210, 0);
    SP(0x1170, src_xy);
    SF(0x1178, src_z);
    SU(0x117c, src_w);
    SF(0x1180, mx);
    SF(0x1184, my);
    SF(0x1188, mz);
    SU(0x118c, 0x3f800000u);
    if (!m.dry) {
        PushRecord(c + 0x1170, 0x025136a0);
        cam_records.fetch_add(1, std::memory_order_relaxed);
    }
    if ((U(0x1138) & 1) != 0) {
        m.SwapRef(G::R<u64>(app + 0x108) + 0x2c8, P(0xa0));
        m.Copy16(c + 0x220, P(0xa0) + 0x140);
    }
    const u32 now = U(0x18c);
    m.W<u32>(Global(0x069ae4bc), now == 4 ? 1 : 0);
    const u64 env = m.R<u64>(G::R<u64>(Global(Mgr)) + 0xb8);
    if (static_cast<s8>(m.R<u8>(c + 0x1138)) < 0 && env != 0) {
        m.W<float>(env + 0x24, 1.0f);
    } else if (now <= 4 && ((0x19u >> now) & 1) != 0 && (m.R<u8>(c + 0x194) & 8) != 0) {
        float f = F(0x100c) / F(0x1010);
        f = MinSS(f, K(0x024ee4e4));
        SF(0x1008, f);
        if (env != 0) {
            m.W<float>(env + 0x24, f);
            f = F(0x1008);
        }
        if (!G::Differs(f, K(0x024ee4e4))) {
            m.W<u8>(c + 0x194, static_cast<u8>(m.R<u8>(c + 0x194) & 0xf7));
        }
        SF(0x100c, F(0x100c) + F(0x180));
    }
}

void CamRun::Probes() {
    const u64 app = G::R<u64>(Global(App));
    if (!m.dry) {
        G::SpinLock(c + 0x1054);
    }
    for (s64 k = static_cast<s32>(U(0x1048) - 1); static_cast<s32>(k) >= 0; --k) {
        const u64 e = m.R<u64>(P(0x1040) + 8ull * static_cast<u64>(k));
        if (m.R<u32>(e + 0xdc) != 0) {
            const u32 left = m.R<u32>(e + 0xe0) - 1;
            m.W<u32>(e + 0xe0, left);
            if (left != 0) {
                continue;
            }
            cam_probes_removed.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
            const u32 last = U(0x1048) - 1;
            if (last > static_cast<u32>(k)) {
                const u64 l = P(0x1040);
                m.SwapRef(l + 8ull * static_cast<u32>(k), m.R<u64>(l + 8ull * last));
            }
            const u64 slot = P(0x1040) + 8ull * (U(0x1048) - 1);
            if (const u64 o = m.R<u64>(slot); o != 0) {
                m.W<u64>(slot, 0);
                m.Release(o);
            }
            SU(0x1048, U(0x1048) - 1);
            continue;
        }
        cam_probes.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
        const u64 node = P(0x98);
        const u64 pxy = m.R<u64>(node + 0x120), pzw = m.R<u64>(node + 0x128);
        const float px = std::bit_cast<float>(static_cast<u32>(pxy)), py = std::bit_cast<float>(static_cast<u32>(pxy >> 32));
        const float pz = std::bit_cast<float>(static_cast<u32>(pzw));
        const u64 target = m.R<u64>(e + 0x10);
        const float tx = m.R<float>(target + 0x120), ty = m.R<float>(target + 0x124), tz = m.R<float>(target + 0x128);
        const float dx = px - tx, dz = pz - tz, dy = py - ty;
        float s = dx * dx;
        const float sz = dz * dz;
        const float sy = dy * dy;
        s = s + sz;
        s = s + sy;
        const float dist = Len(s);
        m.W<float>(e + 0xe8, dist);
        const float u = m.R<float>(e + 0x50);
        const float near = m.R<float>(e + 0xd0);
        bool blocked = false;
        if (!(0.0f > u) && !(u > K(0x024ee4e4))) {
            const u64 hit = m.R<u64>(e + 0xb8);
            blocked = hit != 0 && m.R<u32>(hit + 0x30) != 0;
        }
        const u64 view = m.R<u64>(m.R<u64>(app + 0x108) + 0x2c8);
        const auto vf = [&](u32 o) { return m.R<float>(view + o); };
        bool visible = false;
        float wv = tx * vf(0xbc);
        const float wz = tz * vf(0xdc);
        const float wy = ty * vf(0xcc);
        wv = wv + wz;
        wv = wy + wv;
        wv = wv + vf(0xec);
        const float winv = K(0x024ee4e4) / wv;
        float zv = tx * vf(0xb8);
        zv = zv + tz * vf(0xd8);
        zv = ty * vf(0xc8) + zv;
        zv = zv + vf(0xe8);
        const float depth = zv * winv;
        float vis_word = 0;
        bool tick = false;
        if (!(depth >= 0.0f)) {
            float hw = tx * vf(0x28c);
            const float hz = tz * vf(0x2ac);
            const float hy = ty * vf(0x29c);
            hw = hw + hz;
            hw = hy + hw;
            hw = hw + vf(0x2bc);
            const float half = K(0x024ee4ec);
            const float inv = half / hw;
            float sy2 = tx * vf(0x284);
            sy2 = sy2 + tz * vf(0x2a4);
            sy2 = ty * vf(0x294) + sy2;
            sy2 = sy2 + vf(0x2b4);
            float sx = tx * vf(0x280);
            sx = sx + tz * vf(0x2a0);
            sx = ty * vf(0x290) + sx;
            sx = sx + vf(0x2b0);
            sx = sx * inv;
            sy2 = sy2 * inv;
            const u64 vp = G::R<u64>(app + 0x118);
            const u32 w = G::R<u32>(vp + 0x4c), h = G::R<u32>(vp + 0x50);
            const u32 lo_mask = G::R<u32>(Global(0x025136b0)), lo_mask1 = G::R<u32>(Global(0x025136b4));
            const float wf = static_cast<float>(static_cast<s32>(w >> 16)) * G::R<float>(Global(0x025136c0)) + static_cast<float>(static_cast<s32>(w & lo_mask));
            const float hf = static_cast<float>(static_cast<s32>(h >> 16)) * G::R<float>(Global(0x025136c4)) + static_cast<float>(static_cast<s32>(h & lo_mask1));
            const float fx = (sx + half) * wf;
            const float fy = (half - sy2) * hf;
            const s64 ix = static_cast<s64>(fx), iy = static_cast<s64>(fy);
            const float hwf = wf * G::R<float>(Global(0x025136d0));
            const float hhf = hf * G::R<float>(Global(0x025136d4));
            const float nx = (static_cast<float>(static_cast<s32>(ix)) - hwf) / hwf;
            const float ny = (static_cast<float>(static_cast<s32>(iy)) - hhf) / hhf;
            const float ax = 0.0f < nx ? nx : XorBits(nx, SignMask(0));
            const float ay = 0.0f < ny ? ny : XorBits(ny, SignMask(1));
            const float lim = m.R<float>(e + 0xd4);
            if (!(ay >= lim) && !(ax >= lim)) {
                m.W<float>(e + 0xe4, MaxSS(ax, ay));
                vis_word = 1;
                tick = !(dist >= near) && !blocked;
            }
        }
        visible = vis_word != 0;
        if (tick) {
            m.W<float>(e + 0xd8, m.R<float>(e + 0xd8) + F(0x180));
        } else {
            m.W<u32>(e + 0xd8, 0);
        }
        m.W<u32>(e + 0x50, 0xbf800000u);
        m.Release(m.Exchange(e + 0xb8, 0));
        m.W<u64>(e + 0xa0, 0);
        m.W<u32>(e + 0x54, 0xffffffffu);
        m.W<u64>(e + 0xc0, 0);
        m.W<u64>(e + 0x20, pxy);
        m.W<u64>(e + 0x28, pzw);
        m.Copy16(e + 0x30, target + 0x120);
        if (!m.dry) {
            PushRecord(e + 0x20, 0x025136e0);
        }
        m.W<u64>(e + 0xdc, 0x200000001ull);
        if ((m.R<u8>(c + 0x113c) & 1) != 0 && !m.dry) { // debug view: the probe's screen box
            TLG_C_PATH("a14_camera_debug_boxes", "camera debug probe boxes");
            const u32 vis_color = visible ? 0xffffb010u : 0xffff0000u;
            u32 color = blocked ? 0xfff050ffu : 0xff00ff00u;
            if (dist >= near) {
                color = vis_color;
            }
            if (!visible) {
                color = vis_color;
            }
            const u64 vp = G::R<u64>(app + 0x118);
            const float half = K(0x024ee4ec);
            const float hw = static_cast<float>(static_cast<s64>(G::R<u32>(vp + 0x4c))) * half;
            const float hh = static_cast<float>(static_cast<s64>(G::R<u32>(vp + 0x50))) * half;
            const float lim = m.R<float>(e + 0xd4);
            const float bw = hw * lim, bh = hh * lim;
            const float x0 = hw - bw, x1 = bw + hw, y0 = hh - bh, y1 = bh + hh;
            const auto origin = [&](float& ox, float& oy) {
                ox = 0;
                oy = 0;
                if (G::R<u32>(G::R<u64>(Global(App)) + 0x200) == 0) {
                    const u64 v = G::R<u64>(G::R<u64>(Global(App)) + 0x118);
                    ox = static_cast<float>(G::R<s32>(v + 0x44));
                    oy = static_cast<float>(G::R<s32>(v + 0x48));
                }
            };
            const auto line = [&](float ax, float ay, float bx, float by) {
                float pa[4] = {ax, ay, 0, 0}, pb[4] = {bx, by, 0, 0};
                const u64 a2 = G::R<u64>(Global(App));
                CallA(0x01cecae0, G::R<u64>(a2 + 0x68 + 8ull * G::R<u32>(a2 + 0x8c)), reinterpret_cast<u64>(pa), reinterpret_cast<u64>(pb), u64{color});
            };
            float ox, oy;
            origin(ox, oy);
            line(x0 + ox, y0 + oy, x1 + ox, y0 + oy);
            origin(ox, oy);
            line(ox + x0, oy + y0, ox + x0, y1 + oy);
            origin(ox, oy);
            line(ox + x1, oy + y1, ox + x0, oy + y1);
            origin(ox, oy);
            line(ox + x1, oy + y1, ox + x1, oy + y0);
        }
    }
    if (!m.dry) {
        G::SpinUnlock(c + 0x1054);
    }
}

void CamRun::Tail() {
    if (const u64 list = P(0x1120); list != 0 && m.R<u32>(list + 0x30) != 0) {
        for (u32 i = 0; i < m.R<u32>(list + 0x30); ++i) {
            const u64 o = m.R<u64>(m.R<u64>(list + 0x28) + 8ull * static_cast<s32>(i));
            if (const u64 t = m.R<u64>(o + 0x28); t != 0) {
                m.W<u32>(t + 0x48, 0x10 - ((m.R<u32>(t + 0x100) >> 1) & 1));
            }
            if (m.dry) {
                continue;
            }
            if (static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(G::Vcall(o, 0x30))(o)) != 0) {
                G::VcallVoid(o, 0x38);
                if (G::R<u64>(o + 0x28) != 0) {
                    G::VcallVoid(o, 0x40);
                }
            }
        }
    }
    const u64 env = m.R<u64>(G::R<u64>(Global(Mgr)) + 0xb8);
    if (env != 0 && (m.R<u8>(env + 0x60) & 1) == 0) {
        const auto E = [&](u32 o) { return m.R<float>(env + o); };
        const float one = K(0x024ee4e4);
        const float a = E(0x3c);
        const float m30 = a * E(0x30);
        const float m38 = a * E(0x38);
        const float m34 = a * E(0x34);
        float br = E(0x28) * E(0x24);
        br = br * E(0x2c);
        const float inv_a = one - a;
        const float t = E(0x4c);
        const u64 target = G::R<u64>(G::R<u64>(G::R<u64>(G::R<u64>(Global(App)) + 0x108) + 0x2e0) + 0x2b0);
        const bool bright = br > K(0x024ee500);
        const float c0 = t * (E(0x40) - m30) + m30;
        const float c2 = (E(0x48) - m38) * t + m38;
        const float c1 = t * (E(0x44) - m34) + m34;
        const float tm1 = t - one;
        const float k8 = tm1 * inv_a;
        const float u = E(0x5c);
        m.W<float>(target + 0x24c, br);
        m.W<float>(target + 0x30, u * (E(0x50) - c0) + c0);
        m.W<float>(target + 0x34, u * (E(0x54) - c1) + c1);
        m.W<float>(target + 0x38, (E(0x58) - c2) * u + c2);
        const float v = k8 * (one - u) + one;
        m.W<float>(target + 0x3c, v);
        const bool dim = !(v >= one) && bright;
        u32 flags = m.R<u32>(env + 0x60);
        flags = dim ? (flags | 2) : (flags & ~2u);
        if (br >= one && !(v > K(0x024ee500))) {
            flags &= ~4u;
        } else {
            flags |= 4;
        }
        m.W<u32>(env + 0x60, flags);
    }
    SU(0x1118, (U(0x18c) == 2 && (m.R<u8>(P(0x1b0) + 0xc8) & 1) != 0) ? 1 : 0);
    if (const u64 lockobj = P(0x2c0); lockobj != 0) {
        if (!m.dry) {
            G::SpinUnlock(lockobj + 0x90);
        }
        m.Release(m.Exchange(c + 0x2c0, 0));
    }
    float r = 0.0f;
    const float x = F(0x1024);
    if (!(0.0f >= x)) {
        r = K(0x024ee4e8) / x;
        r = r * F(0x180);
        r = r + F(0x1020);
        r = MaxSS(r, 0.0f);
    }
    SF(0x1020, r);
}

void CamRun::Run() {
    for (const u32 o : {0x1128u, 0x1130u}) {
        if (const u64 t = P(o); t != 0) {
            m.W<u32>(t + 0x48, 0x10 - ((m.R<u32>(t + 0x100) >> 1) & 1));
        }
    }
    if ((m.R<u8>(c + 0x194) & 1) != 0) {
        Init();
        if (!m.abort.empty()) {
            return;
        }
    }
    if ((G::R<u8>(G::R<u64>(Global(Mgr)) + 0x184) & 1) != 0 && !m.dry) {
        CallA(0x0167e530, c);
    }
    Events();
    Players();
    if (!m.abort.empty()) {
        return;
    }
    Shake();
    m.W<u8>(c + 0x194, static_cast<u8>(m.R<u8>(c + 0x194) & 0xef));
    ControllersAndBlend();
    if (!m.abort.empty()) {
        return;
    }
    Velocity();
    StepAndSpring();
    if (!m.abort.empty()) {
        return;
    }
    Probes();
    Tail();
}

// ===================================================================================================================================================
// CameraManagerAfterAnimeTick's body (0x01697800)
// ===================================================================================================================================================
struct AfterRun {
    Mem& m;
    const u64 c;
    std::vector<u32> names[6]; // dry: the six name lists ours would fill
    void NameSlot(u64 slot, u32 id) {
        m.NameSet(slot, id);
    }
    /// The camera lock hand-over: this body locks the camera animation (+ 0x2c0 -> + 0x90) at its end, and CameraManager (0x01679e70, CamRun::Tail)
    /// unlocks it and clears + 0x2c0 in the next tick. That only holds when CameraManager runs BEFORE this task in every tick. The engine's task graph
    /// does not say so: no path between CameraManager and CameraManagerAfterAnimeTick in either direction (live graphs 2026-11-19, engine.db
    /// history big2/live_edges*.json; this task waits only for CharacterAnimationUpdateBonesTask, CameraManager for DelayAnimWorldUpdateTick and
    /// others). It relies on timing (CameraManager ~9.9 ms on the physics chain, this task ~11.4 ms on the animation chain). A tick where this task
    /// runs first or alongside (owner 2026-12-08: Enter during the spear cutscene) re-locks the animation that CameraManager is releasing, CameraManager
    /// then clears + 0x2c0, nobody unlocks it again, and the next tick's lock spins forever (seen live: + 0x2c0 == + 0x2b8, its + 0x90 == 1, the
    /// worker in this lock). So the order the engine assumes is restored here: while last tick's lock is still handed over (+ 0x2c0 set), wait until
    /// CameraManager has released it. CameraManager never waits for this task (no path), so the wait always ends; in the assumed order + 0x2c0 is
    /// already 0 here and nothing waits.
    void WaitForCameraRelease() {
        std::atomic_ref<u64> slot(*reinterpret_cast<u64*>(c + 0x2c0));
        if (slot.load(std::memory_order_acquire) == 0) {
            return;
        }
        after_lock_waits.fetch_add(1, std::memory_order_relaxed);
        const auto start = std::chrono::steady_clock::now();
        bool told = false;
        u32 tries = 0;
        while (slot.load(std::memory_order_acquire) != 0) {
            G::Backoff(tries);
            if (!told && tries % 1024 == 0 && std::chrono::steady_clock::now() - start > std::chrono::milliseconds(100)) {
                told = true;
                after_lock_long_waits.fetch_add(1, std::memory_order_relaxed);
                LOG_WARNING(Render, "camera: CameraManagerAfterAnimeTick waits over 100 ms for CameraManager to release the camera lock (+ 0x2c0 = {:#x})",
                            slot.load(std::memory_order_relaxed));
            }
        }
        const u64 us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
        for (u64 prev = after_lock_wait_us_max.load(std::memory_order_relaxed); us > prev && !after_lock_wait_us_max.compare_exchange_weak(prev, us);) {
        }
    }
    void Run() {
        if ((m.R<u8>(c + 0x194) & 2) == 0) {
            const u64 node = m.R<u64>(c + 0x98);
            m.W<u32>(c + 0x2d0, m.R<u32>(node + 0x400));
            m.W<u32>(c + 0x2d4, m.R<u32>(node + 0x4dc));
            m.Copy16(c + 0x2e0, node + 0x460);
        }
        u64 anim = 0;
        if (m.R<u64>(c + 0x298) != 0 && (anim = m.R<u64>(c + 0x2b8)) != 0) {
            if (m.R<u32>(c + 0x18c) == 4) {
                if (!m.dry) {
                    after_ctrl.fetch_add(1, std::memory_order_relaxed);
                    CallA(0x01ba2130, m.R<u64>(c + 0x1c0), m.R<u64>(c + 0x98));
                } else if (m.delta_next < m.deltas.size()) { // the engine helper's writes to the camera object, as its call made them
                    for (const auto& [off, byte] : m.deltas[m.delta_next++]) {
                        G::W<u8>(c + off, byte);
                        m.MarkDirty(c + off, 1);
                    }
                } else {
                    m.Abort("controller update count");
                    return;
                }
                anim = m.R<u64>(c + 0x2b8);
            }
            m.W<u32>(c + 0x718, 0);
            const u64 clip = m.R<u64>(anim + 0x4a20);
            u64 out[2] = {0, 0};
            bool to_next = true; // the engine's "or bit 2, maybe next clip" path
            u32 flags = m.R<u32>(c + 0x194);
            if (anim != 0 && clip != 0 && m.R<u64>(anim + 0x60) != 0 && m.R<u64>(anim + 0x68) != 0) {
                CallA(0x01601730, reinterpret_cast<u64>(out), m.R<u64>(anim + 0x188), clip);
                if (out[1] != 0) {
                    flags = m.R<u32>(c + 0x194);
                    if (G::R<u8>(out[1]) == 2) {
                        to_next = false;
                        after_clip_done.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
                        if (!m.dry) {
                            TLG_C_PATH("a14_camera_clip_done", "camera clip done");
                        }
                        if ((flags & 2) != 0) {
                            if ((flags & 4) != 0) {
                                m.W<u32>(c + 0x194, flags & ~4u);
                                if (!m.dry) {
                                    Log(c, 1, 0x02569774); // "[NextAnime]"
                                }
                            } else if (!m.dry) {
                                CallA(0x01698170, c);
                            } else {
                                m.Abort("anim next");
                                return;
                            }
                        }
                    }
                } else {
                    flags = m.R<u32>(c + 0x194);
                }
            } else {
                flags = m.R<u32>(c + 0x194);
            }
            if (to_next) {
                m.W<u32>(c + 0x194, flags | 2);
                u32 cur = m.R<u32>(c + 0x710);
                const u64 prev = m.R<u64>(c + 0x2c8);
                if ((cur == G::R<u32>(Global(0x0687709c)) || (m.R<u8>(c + 0x96c) & 1) != 0) && prev != 0 && prev != clip) {
                    if (m.dry) {
                        m.Abort("cam anim next");
                        return;
                    }
                    after_next.fetch_add(1, std::memory_order_relaxed);
                    TLG_C_PATH("a14_camera_anim_next", "CamAnimNext");
                    const u32 pick = (m.R<u8>(c + 0x96c) & 1) != 0 ? 3 : (m.R<u32>(c + 0x968) + 1) % 3;
                    m.W<u32>(c + 0x968, pick);
                    m.W<u32>(c + 0x718, 1);
                    const u32 want = G::R<u32>(Global(0x06877098));
                    if (cur != want) {
                        G::NameSet(c + 0x710, want);
                        cur = want;
                    }
                    G::NameSet(m.R<u64>(c + 0x2b8) + 0x88, cur);
                    CallA(0x01ba1880, m.R<u64>(c + 0x1c0), c + 0x770 + 0x90ull * m.R<u32>(c + 0x968));
                    Log(c, 1, 0x02569793, reinterpret_cast<u64>(G::NameTextOf(m.R<u32>(m.R<u64>(c + 0x2c8) + 0x28))),
                        reinterpret_cast<u64>(G::NameTextOf(m.R<u32>(clip + 0x28)))); // "[CamAnimNext] %s -> %s"
                }
                if ((m.R<u8>(c + 0x198) & 1) != 0) {
                    if (m.dry) {
                        m.Abort("anim reset");
                        return;
                    }
                    after_reset.fetch_add(1, std::memory_order_relaxed);
                    TLG_C_PATH("a14_camera_anim_reset", "camera anim reset");
                    const u32 want = G::R<u32>(Global(0x068770a4));
                    G::NameSet(c + 0x710, want);
                    G::NameSet(m.R<u64>(c + 0x2b8) + 0x88, want);
                    m.W<u8>(c + 0x198, static_cast<u8>(m.R<u8>(c + 0x198) & 0xfe));
                    CallA(0x01698170, c);
                }
            }
            m.W<u64>(c + 0x2c8, clip);
        }
        // the two anim-ext name lists (player, Condor), each three lists; both names are looked up first
        u64 exts[2];
        for (int who = 0; who < 2; ++who) {
            const u32 id = Intern(who == 0 ? 0x0258bf15 : 0x025697ab, 0xf); // Player_anim-ext / Condor_anim-ext
            exts[who] = NamedOfClass(id, 0x06843fa0);
            G::NameUnref(id);
        }
        for (int who = 0; who < 2; ++who) {
            const u64 ext = exts[who];
            const u32 base = who == 0 ? 0x1088 : 0x10d0;
            for (int l = 0; l < 3; ++l) {
                if (!m.dry) {
                    CallA(0x0127a110, c + base + 0x18 * l, u64{0});
                }
                names[who * 3 + l].clear();
            }
            if (ext == 0) {
                continue;
            }
            for (int l = 0; l < 3; ++l) {
                const u32 at = 0x47d8 + 0x18 * l;
                for (u32 i = 0; i < G::R<u32>(ext + at + 8); ++i) {
                    const u64 item = G::R<u64>(G::R<u64>(ext + at) + 8ull * static_cast<s32>(i));
                    if (!m.dry) {
                        CallA(0x0127f000, c + base + 0x18 * l, item + 0xc);
                    }
                    names[who * 3 + l].push_back(G::R<u32>(item + 0xc));
                }
            }
        }
        if (!m.dry) {
            CallA(0x01889530, G::R<u64>(G::R<u64>(Global(Mgr)) + 0x70));
        }
        if (const u32 id = m.R<u32>(c + 0x714); id != 0) {
            m.NameUnref(id);
            m.W<u32>(c + 0x714, 0);
        }
        if (!m.dry) {
            WaitForCameraRelease();
        }
        m.SwapRef(c + 0x2c0, m.R<u64>(c + 0x2b8));
        if (const u64 lockobj = m.R<u64>(c + 0x2c0); lockobj != 0 && !m.dry) {
            G::SpinLock(lockobj + 0x90);
        }
    }
};

// ---- the camera checks: the engine's run, then ours dry on the state before it ----
struct PreState {
    std::vector<u8> cam;
    std::vector<std::pair<u64, std::vector<u8>>> ext;
};
void Snapshot(u64 a, u64 n, std::vector<std::pair<u64, std::vector<u8>>>& out) {
    std::vector<u8> b(n);
    std::memcpy(b.data(), reinterpret_cast<const void*>(a), n);
    out.emplace_back(a, std::move(b));
}
/// `outputs` (when given): the camera fields the engine function itself writes (from its asm). A byte that differs, that ours did not write and that
/// lies outside them was changed by another thread during the engine's run: noted in `foreign`, not a difference.
std::string Compare(const char* part, const Mem& m, u64 real, const std::vector<std::pair<u32, u32>>& skip, std::string& place,
                    const std::vector<std::pair<u32, u32>>* outputs = nullptr, std::string* foreign = nullptr) {
    for (u32 o = 0; o < CamSize; ++o) {
        bool skipped = false;
        for (const auto& [s, e] : skip) {
            skipped = skipped || (o >= s && o < e);
        }
        if (skipped) {
            continue;
        }
        const u8 ours = G::R<u8>(m.buf + o), engine = G::R<u8>(real + o);
        if (ours != engine && outputs != nullptr && !m.dirty[o]) {
            bool output = false;
            for (const auto& [s, e] : *outputs) {
                output = output || (o >= s && o < e);
            }
            if (!output) {
                if (foreign != nullptr && foreign->empty()) {
                    *foreign = fmt::format("cam+{:#x}", o & ~3u);
                }
                continue;
            }
        }
        if (ours != engine) {
            const u32 at = o & ~3u;
            place = fmt::format("cam+{:#x}", at);
            return fmt::format("{} cam+{:#x}: ours {:#010x} engine {:#010x}", part, at, G::R<u32>(m.buf + at), G::R<u32>(real + at));
        }
    }
    for (const auto& [a, b] : m.log) {
        if (G::R<u8>(a) != b) {
            place = fmt::format("write {:#x}", a & ~3ull);
            return fmt::format("{} write {:#x} (byte {:#04x} ours, {:#04x} engine)", part, a, b, G::R<u8>(a));
        }
    }
    return {};
}

void VerifyManager(u64 cam) {
    static const u64 original = Core::GuestHooks::OriginalEntry("CameraManager");
    // before the engine: the camera object and the external fields this run both reads and writes
    std::vector<u8> pre(CamSize);
    std::memcpy(pre.data(), reinterpret_cast<const void*>(cam), CamSize);
    std::vector<std::pair<u64, std::vector<u8>>> ext;
    for (u32 k = 0; k < G::R<u32>(cam + 0xdb8); ++k) {
        u32 next = 0;
        if (const u64 comp = G::NextComponent(G::R<u64>(G::R<u64>(cam + 0xdb0) + 8ull * k), 0x068777c0, next); comp != 0) {
            Snapshot(comp + 0x84, 4, ext);
        }
    }
    if (const u32 n = G::R<u32>(cam + 0x1048); n != 0) {
        Snapshot(G::R<u64>(cam + 0x1040), 8ull * n, ext);
        for (u32 k = 0; k < n; ++k) {
            Snapshot(G::R<u64>(G::R<u64>(cam + 0x1040) + 8ull * k), 0xf0, ext);
        }
    }
    if (const u64 env = G::R<u64>(G::R<u64>(Global(Mgr)) + 0xb8); env != 0) {
        Snapshot(env + 0x60, 4, ext);
    }
    std::vector<std::map<u32, u8>> deltas;
    tl_verify_cam = cam;
    tl_deltas = &deltas;
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(original)(cam);
    tl_verify_cam = 0;
    tl_deltas = nullptr;
    // paths this check does not model
    const auto changed = [&](u32 o, u32 n) { return std::memcmp(pre.data() + o, reinterpret_cast<const void*>(cam + o), n) != 0; };
    if ((pre[0x194] & 1) != 0) {
        return VSkip("manager", "init");
    }
    if (changed(0x18c, 4)) {
        return VSkip("manager", "mode switch");
    }
    if (changed(0x1220, 0xc) || changed(0xdb8, 4)) {
        return VSkip("manager", "list changed");
    }
    thread_local std::vector<u8> buf;
    buf = pre;
    Mem m;
    m.dry = true;
    m.buf = reinterpret_cast<u64>(buf.data());
    m.buf_end = m.buf + CamSize;
    m.real = cam;
    m.pre = std::move(ext);
    m.deltas = std::move(deltas);
    CamRun run{m, m.buf};
    run.Run();
    if (!m.abort.empty()) {
        return VSkip("manager", m.abort);
    }
    if (m.delta_next != m.deltas.size()) {
        return VNote("manager", false, fmt::format("controller updates ours {} engine {}", m.delta_next, m.deltas.size()));
    }
    // not compared: [0, 0x98) the task header (the scheduler / job system: pending count + 0x78, + 0x90), + 0x1054 the probe list's spin lock
    std::string place;
    const std::string diff = Compare("manager", m, cam, {{0, 0x98}, {0x1054, 0x1058}}, place);
    VNote("manager", diff.empty(), diff, place);
}

void VerifyAfter(u64 cam) {
    static const u64 original = Core::GuestHooks::OriginalEntry("CameraAfterAnime");
    std::vector<u8> pre(CamSize);
    std::memcpy(pre.data(), reinterpret_cast<const void*>(cam), CamSize);
    std::vector<std::map<u32, u8>> deltas;
    tl_verify_cam = cam;
    tl_deltas = &deltas;
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(original)(cam);
    tl_verify_cam = 0;
    tl_deltas = nullptr;
    thread_local std::vector<u8> buf;
    buf = pre;
    Mem m;
    m.dry = true;
    m.buf = reinterpret_cast<u64>(buf.data());
    m.buf_end = m.buf + CamSize;
    m.real = cam;
    m.deltas = std::move(deltas);
    m.dirty.assign(CamSize, false);
    AfterRun run{m, m.buf};
    run.Run();
    if (!m.abort.empty()) {
        return VSkip("after", m.abort);
    }
    if (m.delta_next != m.deltas.size()) {
        return VNote("after", false, fmt::format("controller updates ours {} engine {}", m.delta_next, m.deltas.size()), "controller updates");
    }
    // the six name lists (data + 0, count + 8, each 0x18) the engine helpers filled: compared by content
    for (int l = 0; l < 6; ++l) {
        const u32 at = (l < 3 ? 0x1088 : 0x10d0) + 0x18 * (l % 3);
        const u32 n = G::R<u32>(cam + at + 8);
        bool same = n == run.names[l].size();
        for (u32 i = 0; same && i < n; ++i) {
            same = G::R<u32>(G::R<u64>(cam + at) + 4ull * i) == run.names[l][i];
        }
        if (!same) {
            return VNote("after", false, fmt::format("name list {} count engine {} ours {}", l, n, run.names[l].size()));
        }
    }
    // not compared: the task header [0, 0x98), the camera clip records + 0x770 + 0x90 k (k 0..3, live state of the demo camera controller; this
    // function only hands one to 0x01ba1880 on the CamAnimNext path, which the check skips), the name lists (compared by content above)
    // its own writes (asm 0x01697800): + 0x194, + 0x198, + 0x2c0 .. + 0x2ef, + 0x710 .. + 0x71b, + 0x968
    static const std::vector<std::pair<u32, u32>> outputs = {{0x194, 0x199}, {0x2c0, 0x2f0}, {0x710, 0x71c}, {0x968, 0x96c}};
    std::string place, foreign;
    const std::string diff = Compare("after", m, cam, {{0, 0x98}, {0x770, 0x9b0}, {0x1088, 0x1118}}, place, &outputs, &foreign);
    VNote("after", diff.empty(), diff, place);
    if (!foreign.empty()) {
        VSkip("after_foreign_bytes", foreign);
    }
}

// ---- dispatch tasks: the objects ours would call against the ones the engine called (mid hooks at its call sites) ----
thread_local std::vector<u64>* tl_called = nullptr;
void Record(u64 object) {
    if (tl_called != nullptr) {
        tl_called->push_back(object);
    }
}
void VerifyCalls(const char* part, const char* hook, const std::vector<u64>& ours) {
    const u64 original = Core::GuestHooks::OriginalEntry(hook);
    std::vector<u64> engine;
    tl_called = &engine;
    reinterpret_cast<void(PS4_SYSV_ABI*)()>(original)();
    tl_called = nullptr;
    const bool same = engine == ours;
    VNote(part, same, same ? std::string{} : fmt::format("{} calls engine {} ours {}", part, engine.size(), ours.size()));
}

bool SensorPicked(u64 s, int which) {
    switch (which) {
    case 0:
        return (G::R<u8>(s + 0x40) & 1) == 0 && (G::R<u8>(s + 0x48) & 1) == 0;
    case 2:
        return (G::R<u8>(s + 0x40) & 2) == 0 && (G::R<u8>(s + 0x48) & 4) == 0;
    default: {
        const u64 info = G::R<u64>(s + 0x28);
        return info != 0 && (G::R<u8>(info + 0x24) & 1) != 0 && (G::R<u8>(s + 0x48) & 4) == 0;
    }
    }
}
/// The sensor set's two arrays (SensorPrePhysicsTick, 0x0184fc30): active + 0x10 (count + 0x18, capacity + 0x1c, allocator index + 0x20; a sensor's
/// place + 0x38) and inactive + 0x28 (+ 0x30, + 0x34, + 0x38; place + 0x3c). Active = info (+ 0x28) + 0x24 bit 0. Real lists or a dry model.
struct SensorLists {
    u64 set;
    bool dry;
    std::vector<u64> list[2];
    std::map<u64, s32> place[2];
    std::vector<u64> ticks;
    u64 Base(int l) const {
        return set + (l == 0 ? 0x10 : 0x28);
    }
    u32 Count(int l) const {
        return dry ? static_cast<u32>(list[l].size()) : G::R<u32>(Base(l) + 8);
    }
    void SetCount(int l, u32 v) {
        if (dry) {
            list[l].resize(v);
        } else {
            G::W<u32>(Base(l) + 8, v);
        }
    }
    u64 At(int l, u64 i) const {
        return dry ? list[l][i] : G::R<u64>(G::R<u64>(Base(l)) + 8 * i);
    }
    void Set(int l, u64 i, u64 v) {
        if (dry) {
            list[l][i] = v;
        } else {
            G::W<u64>(G::R<u64>(Base(l)) + 8 * i, v);
        }
    }
    s32 Place(u64 s, int l) const {
        if (dry) {
            if (const auto it = place[l].find(s); it != place[l].end()) {
                return it->second;
            }
        }
        return G::R<s32>(s + (l == 0 ? 0x38 : 0x3c));
    }
    void SetPlace(u64 s, int l, s32 v) {
        if (dry) {
            place[l][s] = v;
        } else {
            G::W<s32>(s + (l == 0 ? 0x38 : 0x3c), v);
        }
    }
    u32 Push(int l, u64 v) {
        if (dry) {
            list[l].push_back(v);
            return static_cast<u32>(list[l].size() - 1);
        }
        const u64 base = Base(l);
        const u64 count_capacity = G::R<u64>(base + 8);
        const u32 old = static_cast<u32>(count_capacity), count = old + 1;
        G::W<u32>(base + 8, count);
        u64 items;
        if (count > static_cast<u32>(count_capacity >> 32)) {
            u32 capacity = (count >> 1) + 1;
            capacity = capacity >= 0x80000 ? 0x80000 : capacity;
            capacity += count;
            capacity = capacity >= 0x1fffffff ? 0x1fffffff : capacity;
            G::W<u32>(base + 0xc, capacity);
            const u64 bytes = static_cast<u32>(capacity << 3);
            if (const u64 storage = G::R<u64>(base); storage != 0) {
                u64 allocator;
                if (l == 0) { // the active array checks the block kind (10); the inactive one takes the index (header + 2) as it is
                    const u32 header = G::R<u32>(storage - 0x10);
                    allocator = (header & 0xff) == 10 ? G::AllocatorAt(header >> 16) : 0;
                } else {
                    allocator = G::AllocatorAt(G::R<u16>(storage - 0xe));
                }
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(allocator, 0x28))(allocator, storage, bytes, 8, 1);
            } else {
                const u64 allocator = G::AllocatorAt(G::R<u32>(base + 0x10));
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(allocator, 0x20))(allocator, bytes, 8, 1);
            }
            G::W<u64>(base, items);
        } else {
            items = G::R<u64>(base);
        }
        G::W<u64>(items + 8ull * old, v);
        return old;
    }
    /// The engine's removal by place: the count compared with the place (not count - 1), the last one moved in, the count down, the place -1.
    void Remove(int l, u64 s) {
        const s32 place_now = Place(s, l);
        u32 count = Count(l);
        if (static_cast<s32>(count) >= 2 && static_cast<s32>(count) != place_now) {
            SetPlace(At(l, static_cast<u64>(static_cast<s32>(count)) - 1), l, place_now);
            count = Count(l);
        }
        const u32 at = static_cast<u32>(Place(s, l));
        if (count - 1 > at) {
            Set(l, at, At(l, count - 1));
            count = Count(l);
        }
        SetCount(l, count - 1);
        SetPlace(s, l, -1);
    }
    static bool Active(u64 s) {
        const u64 info = G::R<u64>(s + 0x28);
        return info != 0 && (G::R<u8>(info + 0x24) & 1) != 0;
    }
    void Step(float step) {
        for (u32 i = 0; i < Count(1);) {
            const u64 s = At(1, i);
            if (!Active(s)) {
                ++i;
                continue;
            }
            SetPlace(s, 0, static_cast<s32>(Push(0, s)));
            Remove(1, s);
        }
        for (u32 i = 0; i < Count(0);) {
            const u64 s = At(0, i);
            if (Active(s)) {
                if ((G::R<u8>(s + 0x48) & 2) == 0) {
                    ticks.push_back(s);
                    if (!dry) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(G::Vcall(s, 0x58))(s, step);
                    }
                }
                ++i;
                continue;
            }
            SetPlace(s, 1, static_cast<s32>(Push(1, s)));
            if (Place(s, 0) >= 0) {
                Remove(0, s);
            }
        }
    }
};

u64 SetOf() {
    return G::R<u64>(G::R<u64>(Global(Mgr)) + 0x20);
}
float Step() {
    return G::R<float>(G::R<u64>(Global(App)) + 0x19c);
}
/// SensorPrepare (which 0, slot + 0x50), SensorPost (2, + 0x60): the set's active list (+ 0x10, count + 0x18 re-read after each call), the step read once.
void SensorLoop(int which, bool dry, std::vector<u64>& picked) {
    const u64 set = SetOf();
    u32 n = G::R<u32>(set + 0x18);
    if (n == 0) {
        return;
    }
    const float step = Step();
    for (u32 i = 0; i < n; ++i) {
        const u64 s = G::R<u64>(G::R<u64>(set + 0x10) + 8ull * static_cast<s32>(i));
        if (!SensorPicked(s, which)) {
            continue;
        }
        picked.push_back(s);
        if (!dry) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(G::Vcall(s, which == 0 ? 0x50 : 0x60))(s, step);
        }
        n = G::R<u32>(set + 0x18);
    }
}
void DelayLoop(bool dry, std::vector<u64>& picked) {
    const u64 obj = G::R<u64>(G::R<u64>(Global(Mgr)) + 0x98);
    if (!dry) {
        G::SpinLock(obj + 0x38);
    }
    u32 n = G::R<u32>(obj + 0x90);
    if (n != 0) {
        const float step = G::R<float>(obj + 0x24);
        for (u32 i = 0; i < n; ++i) {
            const u64 s = G::R<u64>(G::R<u64>(obj + 0x88) + 8ull * static_cast<s32>(i));
            if (!SensorPicked(s, 3)) {
                continue;
            }
            picked.push_back(s);
            if (!dry) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(G::Vcall(s, 0x60))(s, step);
            }
            n = G::R<u32>(obj + 0x90);
        }
    }
    if (!dry) {
        G::SpinUnlock(obj + 0x38);
    }
}
void PhysicsLoop(bool dry, std::vector<u64>& picked) {
    const float step = Step();
    if (0.0f >= step) {
        return;
    }
    const u64 manager = G::R<u64>(G::R<u64>(Global(Mgr)) + 0x38);
    const u32 n = G::R<u32>(manager + 0x30);
    for (u32 i = 0; i != n; ++i) {
        const u64 e = G::R<u64>(G::R<u64>(manager + 0x28) + 8ull * static_cast<s32>(i));
        if (G::R<u32>(e + 0x30) == 0) {
            continue;
        }
        const u64 info = G::R<u64>(e + 0x28);
        const u32 flags = G::R<u32>(info + 0x24);
        if (static_cast<s8>(flags) < 0 || ((flags & 0x40) != 0 && G::R<u32>(info + 0x48) == 0)) {
            continue;
        }
        picked.push_back(e);
        if (!dry) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(G::Vcall(e, 0x68))(e, step);
        }
    }
}
/// Ai2PlayerEntityBridgeTick's per-object step (the engine's callback 0x01499f20): the object's + 0x30 .. + 0x4f from its body's (+ 0x28) + 0x120 ..
/// + 0x14f (two 16-byte rows: + 0x120 -> + 0x30, + 0x140 -> + 0x40). Returns 1 (go on).
u64 PS4_SYSV_ABI BridgeCopy(u64 o, u64) {
    if (const u64 body = G::R<u64>(o + 0x28); body != 0) {
        bridge_copies.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a14_bridge_body", "bridge object {:#x} with body {:#x}", o, body);
        G::W<u64>(o + 0x30, G::R<u64>(body + 0x120));
        G::W<u64>(o + 0x38, G::R<u64>(body + 0x128));
        G::W<u64>(o + 0x40, G::R<u64>(body + 0x140));
        G::W<u64>(o + 0x48, G::R<u64>(body + 0x148));
    }
    bridge_objects.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
std::atomic<u64> bridge_checked{0}, bridge_bad{0};
u64 PS4_SYSV_ABI BridgeCheck(u64 o, u64) {
    if (const u64 body = G::R<u64>(o + 0x28); body != 0) {
        const bool same = G::R<u64>(o + 0x30) == G::R<u64>(body + 0x120) && G::R<u64>(o + 0x38) == G::R<u64>(body + 0x128) &&
                          G::R<u64>(o + 0x40) == G::R<u64>(body + 0x140) && G::R<u64>(o + 0x48) == G::R<u64>(body + 0x148);
        (same ? bridge_checked : bridge_bad).fetch_add(1, std::memory_order_relaxed);
    }
    return 1;
}
void BridgeWalk(u64 callback) {
    float step = Step();
    G::ClassLock();
    CallA(G::Gather, G::R<u64>(Global(0x0683cc30)), callback, reinterpret_cast<u64>(&step));
    G::ClassUnlock();
}

} // namespace

// ---- hooks ----
u64 PS4_SYSV_ABI Manager(u64 cam, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest part 2 (0x01679e70, task CameraManager): shake, controllers' blend, player velocity, mode, camera spring, listener, probes, environment.
    if (Off("manager")) {
        return 0;
    }
    if (Verify("manager")) {
        VerifyManager(cam);
        return 1;
    }
    Mem m;
    CamRun run{m, cam};
    run.Run();
    cam_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI AfterAnime(u64 cam, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest part 2 (0x01697800, from task CameraManagerAfterAnimeTick): node copies, the camera animation's next clip, the anim-ext name lists,
    // the camera lock (+ 0x2c0 + 0x90, released by CameraManager).
    if (Off("after")) {
        return 0;
    }
    if (Verify("after")) {
        VerifyAfter(cam);
        return 1;
    }
    Mem m;
    AfterRun run{m, cam};
    run.Run();
    after_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI Ai2Physics(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest part 2 (0x01247b80, task Ai2PhysicsTick): each active AI entity's slot + 0x68 with the step (when the step is above 0 or NaN).
    if (Off("physics")) {
        return 0;
    }
    std::vector<u64> picked;
    if (Verify("physics")) {
        PhysicsLoop(true, picked);
        VerifyCalls("physics", "Ai2PhysicsTick", picked);
        return 1;
    }
    PhysicsLoop(false, picked);
    physics_runs.fetch_add(1, std::memory_order_relaxed);
    physics_calls.fetch_add(picked.size(), std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI Ai2Bridge(u64, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest part 2 (0x01247de0, task Ai2PlayerEntityBridgeTick): when the step reaches 0x024eafd0 (or is NaN), the bridge objects' copies of their
    // body's position rows, through the engine's registry walk with our callback under the class lock.
    if (Off("bridge")) {
        return 0;
    }
    if (K(0x024eafd0) > Step()) {
        return 1;
    }
    if (Verify("bridge")) {
        static const u64 original = Core::GuestHooks::OriginalEntry("Ai2PlayerEntityBridgeTick");
        reinterpret_cast<void(PS4_SYSV_ABI*)()>(original)();
        const u64 before = bridge_bad.load();
        BridgeWalk(reinterpret_cast<u64>(&BridgeCheck));
        VNote("bridge", bridge_bad.load() == before, "bridge object rows differ");
        return 1;
    }
    BridgeWalk(reinterpret_cast<u64>(&BridgeCopy));
    bridge_runs.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI SensorPrepare(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("sensors")) {
        return 0;
    }
    std::vector<u64> picked;
    if (Verify("sensors")) {
        SensorLoop(0, true, picked);
        VerifyCalls("sensor_prepare", "SensorPrepareTick", picked);
        return 1;
    }
    SensorLoop(0, false, picked);
    sensor_runs[0].fetch_add(1, std::memory_order_relaxed);
    sensor_calls[0].fetch_add(picked.size(), std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI SensorPrePhysics(u64 set, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("sensors")) {
        return 0;
    }
    const float step = Step();
    if (Verify("sensors")) {
        SensorLists dry{set, true};
        for (int l = 0; l < 2; ++l) {
            for (u32 i = 0; i < G::R<u32>(dry.Base(l) + 8); ++i) {
                dry.list[l].push_back(G::R<u64>(G::R<u64>(dry.Base(l)) + 8ull * i));
            }
        }
        dry.Step(step);
        static const u64 original = Core::GuestHooks::OriginalEntry("SensorPrePhysicsBody");
        std::vector<u64> engine;
        tl_called = &engine;
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(original)(set);
        tl_called = nullptr;
        bool same = engine == dry.ticks;
        for (int l = 0; l < 2 && same; ++l) {
            same = G::R<u32>(dry.Base(l) + 8) == dry.list[l].size();
            for (u32 i = 0; same && i < dry.list[l].size(); ++i) {
                same = G::R<u64>(G::R<u64>(dry.Base(l)) + 8ull * i) == dry.list[l][i];
            }
            for (const auto& [s, p] : dry.place[l]) {
                same = same && G::R<s32>(s + (l == 0 ? 0x38 : 0x3c)) == p;
            }
        }
        VNote("sensor_prephysics", same, same ? std::string{} : fmt::format("ticks engine {} ours {}", engine.size(), dry.ticks.size()));
        return 1;
    }
    SensorLists real{set, false};
    real.Step(step);
    sensor_runs[1].fetch_add(1, std::memory_order_relaxed);
    sensor_calls[1].fetch_add(real.ticks.size(), std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI SensorPost(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("sensors")) {
        return 0;
    }
    std::vector<u64> picked;
    if (Verify("sensors")) {
        SensorLoop(2, true, picked);
        VerifyCalls("sensor_post", "SensorPostPhysicsTick", picked);
        return 1;
    }
    SensorLoop(2, false, picked);
    sensor_runs[2].fetch_add(1, std::memory_order_relaxed);
    sensor_calls[2].fetch_add(picked.size(), std::memory_order_relaxed);
    return 1;
}

u64 PS4_SYSV_ABI SensorDelayPost(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("sensors")) {
        return 0;
    }
    std::vector<u64> picked;
    if (Verify("sensors")) {
        DelayLoop(true, picked);
        VerifyCalls("sensor_delay_post", "DelaySensorPostPhysicsTick", picked);
        return 1;
    }
    DelayLoop(false, picked);
    if (!picked.empty()) {
        TLG_C_PATH("a14_delay_sensor", "delay sensors {}", picked.size());
    }
    sensor_runs[3].fetch_add(1, std::memory_order_relaxed);
    sensor_calls[3].fetch_add(picked.size(), std::memory_order_relaxed);
    return 1;
}

namespace {
// verify-only: the engine helper 0x01ba2130 (a controller's update) run for the check, its writes to the camera object noted per call
u64 PS4_SYSV_ABI ControllerUpdate(u64 ctrl, u64 node, u64, u64, u64, u64, u64, u64) {
    if (tl_verify_cam == 0 || tl_deltas == nullptr) {
        return 0;
    }
    static const u64 original = Core::GuestHooks::OriginalEntry("CameraControllerUpdate");
    std::vector<u8> before(CamSize);
    std::memcpy(before.data(), reinterpret_cast<const void*>(tl_verify_cam), CamSize);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(original)(ctrl, node);
    std::map<u32, u8> delta;
    for (u32 o = 0; o < CamSize; ++o) {
        if (const u8 now = G::R<u8>(tl_verify_cam + o); now != before[o]) {
            delta[o] = now;
        }
    }
    tl_deltas->push_back(std::move(delta));
    return 1;
}
u64 PS4_SYSV_ABI CallSiteRdi(GuestHooks::MidContext* c) {
    Record(c->rdi);
    return 0;
}
u64 PS4_SYSV_ABI CallSiteRbx(GuestHooks::MidContext* c) {
    Record(c->rbx);
    return 0;
}
} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "camera_manager") {
        return reinterpret_cast<u64>(&Manager);
    }
    if (n == "camera_after_anime") {
        return reinterpret_cast<u64>(&AfterAnime);
    }
    if (n == "camera_controller_update") {
        return reinterpret_cast<u64>(&ControllerUpdate);
    }
    if (n == "ai2_physics") {
        return reinterpret_cast<u64>(&Ai2Physics);
    }
    if (n == "ai2_bridge") {
        return reinterpret_cast<u64>(&Ai2Bridge);
    }
    if (n == "sensor_prepare") {
        return reinterpret_cast<u64>(&SensorPrepare);
    }
    if (n == "sensor_prephysics") {
        return reinterpret_cast<u64>(&SensorPrePhysics);
    }
    if (n == "sensor_post") {
        return reinterpret_cast<u64>(&SensorPost);
    }
    if (n == "sensor_delay_post") {
        return reinterpret_cast<u64>(&SensorDelayPost);
    }
    if (n == "camera_call_rdi") {
        return reinterpret_cast<u64>(&CallSiteRdi);
    }
    if (n == "camera_call_rbx") {
        return reinterpret_cast<u64>(&CallSiteRbx);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json verify = nlohmann::json::object();
    {
        std::scoped_lock l(vlock);
        for (const auto& [part, v] : vcounts) {
            verify[part] = {{"same", v.same}, {"differ", v.differ}, {"skipped", v.skipped}, {"first", v.first}, {"where", v.where}};
        }
    }
    return {{"manager", {{"enabled", !Off("manager")}, {"runs", cam_runs.load()}, {"inits", cam_inits.load()}, {"events", cam_events.load()},
                         {"controller_blends", cam_ctrl_blends.load()}, {"controllers_removed", cam_ctrl_removed.load()}, {"paused", cam_paused.load()},
                         {"mode_switches", cam_mode_switches.load()}, {"springs", cam_springs.load()}, {"probes", cam_probes.load()},
                         {"probes_removed", cam_probes_removed.load()}, {"records", cam_records.load()}}},
            {"after", {{"enabled", !Off("after")}, {"runs", after_runs.load()}, {"controller_updates", after_ctrl.load()}, {"clip_done", after_clip_done.load()},
                       {"cam_anim_next", after_next.load()}, {"anim_reset", after_reset.load()},
                       {"lock_waits", after_lock_waits.load()}, {"lock_long_waits", after_lock_long_waits.load()}, {"lock_wait_us_max", after_lock_wait_us_max.load()}}},
            {"physics", {{"enabled", !Off("physics")}, {"runs", physics_runs.load()}, {"calls", physics_calls.load()}}},
            {"bridge", {{"enabled", !Off("bridge")}, {"runs", bridge_runs.load()}, {"objects", bridge_objects.load()}, {"copies", bridge_copies.load()}, {"checked", bridge_checked.load()},
                        {"bad", bridge_bad.load()}}},
            {"sensors", {{"enabled", !Off("sensors")},
                         {"runs", {sensor_runs[0].load(), sensor_runs[1].load(), sensor_runs[2].load(), sensor_runs[3].load()}},
                         {"calls", {sensor_calls[0].load(), sensor_calls[1].load(), sensor_calls[2].load(), sensor_calls[3].load()}}}},
            {"verify", verify}};
}

} // namespace Core::NativeCamera
