// SPDX-License-Identifier: GPL-2.0-or-later
// See native_camera.h. Written from the engine's code as it stands in the game program (no decompiler output copied);
// every float expression keeps the asm's order (the decompiler regrouped several sums and the fast 1/sqrt).

#pragma clang fp contract(off)

#include "arico/binding/game_addresses.h"
#include "platform/native_intrin.h"
#include "arico/diag/picks.h"

#include <atomic>
#include <bit>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <chrono>

#include "base/log.h"
#include "arico/binding/ai.h"
#include "arico/binding/animation.h"
#include "arico/binding/camera.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/delayed_tasks.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/physics_world.h"
#include "arico/binding/ray_probe.h"
#include "arico/binding/render_view.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/view_environment.h"
#include "arico/binding/world.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/systems/native_camera.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/native_hooks.h"

namespace Core::NativeCamera {
using namespace Core::Binding;
namespace {

namespace G = NativeGuest;
using At::App;
using G::CallA;
using G::Global;

// ---- switches ----
bool EnvHas(Core::Diag::Name var, const char* part) {
    const char* v = Core::Diag::Raw(var);
    return v != nullptr && (std::strstr(v, part) != nullptr || std::strstr(v, "all") != nullptr);
}
bool Verify(const char* part) {
    return EnvHas("TLG_VKB_CAMERA_VERIFY", part);
}

// ---- float helpers in the engine's order ----
float K(u64 address) {
    return G::R<float>(Global(address));
}
float Rsqrt(float s) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(s)));
}
/// The engine's length from a squared length: ((r*r)*s + K4f0) * ((r*K4f4)*s), 0 when s == 0 (r the hardware 1/sqrt estimate).
float Len(float s) {
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(At::NumberMinus3_10);
    float b = r * K(At::NumberMinus0_5_10);
    b = b * s;
    const float v = a * b;
    return s == 0.0f ? 0.0f : v;
}
/// The engine's 1/sqrt: ((r*r)*s + K4f0) * (r*K4f4).
float InvLen(float s) {
    const float r = Rsqrt(s);
    float a = r * r;
    a = a * s;
    a = a + K(At::NumberMinus3_10);
    const float b = r * K(At::NumberMinus0_5_10);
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
    return std::bit_cast<float>(std::bit_cast<u32>(v) & G::R<u32>(Global(At::CameraAbsMask)));
}
u32 SignMask(int lane) {
    return G::R<u32>(Global(At::CameraSignMasks) + 4ull * lane);
}
float Acos(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(At::LibArcCosine))(x);
}
float Sin(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(At::LibQuarterSine))(x, 0, 0);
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
    if (!(n2 > K(At::Number1EMinus10_2))) {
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
    const float one = K(At::Number1_11);
    const float lo = K(At::NumberMinus1_4);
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
    std::vector<std::map<u32, u8>> deltas; // dry: the camera bytes each engine ControllerRun call changed, in call order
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
        W<u64>(Binding::ItemAt<u64>(to, 1), R<u64>(Binding::ItemAt<u64>(from, 1)));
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
    const u64 hash = CallA(At::NameHash, Global(text));
    return static_cast<u32>(CallA(At::NameId, Global(text), hash & 0xffffffffu, u64{length}, u64{1}));
}
/// The live object behind `name` when it is of the class held in `class_global`, as the engine looks it up.
u64 NamedOfClass(u32 name, u64 class_global) {
    return G::NamedOfClass(name, class_global);
}
void Log(u64 cam, u32 level, u64 fmt_at, u64 a = 0, u64 b = 0) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64, ...)>(Global(At::CameraLog))(cam, level, Global(fmt_at), a, b);
}
void WorldWriteVcall28(u64 node, u64 arg) { // under the world write lock: node slot + 0x28 (node, arg)
    CallA(At::WorldWriteLock, G::R<u64>(G::R<u64>(Global(App)) + offsetof(GameApp, world)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(G::Vcall(node, offsetof(SceneNodeFunctions, attach)))(node, arg);
    G::WorldWriteUnlock();
}
/// The app render queue (app + 0xb0): a 0x30-byte record {vtable DebugRecordFunctions, 0x300000000d, pointer, 16 constant bytes, 0} under its recursive lock.
void PushRecord(u64 pointer, u64 constants) {
    const u64 q = G::R<u64>(G::R<u64>(Global(App)) + offsetof(GameApp, physics_manager));
    const u64 self = CallA(At::ThreadSelf);
    if (G::R<u64>(q + offsetof(PhysicsManager, command_lock.holder)) != self) {
        CallA(At::MutexLock, q + offsetof(PhysicsManager, command_lock));
        G::W<u64>(q + offsetof(PhysicsManager, command_lock.holder), self);
    }
    G::W<s32>(q + offsetof(PhysicsManager, command_lock.depth), G::R<s32>(q + offsetof(PhysicsManager, command_lock.depth)) + 1);
    const u64 used_cap = G::R<u64>(q + offsetof(PhysicsManager, command_bytes));
    const u32 used = static_cast<u32>(used_cap), next = used + u32{sizeof(RayProbeCommand)};
    if (next < static_cast<u32>(used_cap >> 32)) {
        const u64 rec = G::R<u64>(q + offsetof(PhysicsManager, command_data)) + used;
        G::W<u64>(rec + offsetof(RayProbeCommand, kind), 0x300000000dull);
        G::W<u64>(rec, Global(At::DebugRecordFunctions));
        G::W<u64>(rec + offsetof(RayProbeCommand, probes), pointer);
        G::W<u64>(rec + offsetof(RayProbeCommand, count), G::R<u64>(Global(constants)));
        G::W<u64>(rec + offsetof(RayProbeCommand, settings[1]), G::R<u64>(Binding::ItemAt<u64>(Global(constants), 1)));
        G::W<u32>(rec + offsetof(RayProbeCommand, settings[3]), 0);
        G::W<u32>(q + offsetof(PhysicsManager, command_bytes), next);
    }
    G::W<s32>(q + offsetof(PhysicsManager, command_lock.depth), G::R<s32>(q + offsetof(PhysicsManager, command_lock.depth)) - 1);
    if (G::R<s32>(q + offsetof(PhysicsManager, command_lock.depth)) == 0) {
        G::W<u64>(q + offsetof(PhysicsManager, command_lock.holder), 0);
        CallA(At::MutexUnlock, q + offsetof(PhysicsManager, command_lock));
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

// ---- verify plumbing: the engine helper ControllerRun's effect on the camera object, recorded while the engine runs under a check ----
thread_local u64 tl_verify_cam = 0;
thread_local std::vector<std::map<u32, u8>>* tl_deltas = nullptr;
constexpr u32 CamSize = 0x1230; // the camera object's fields go up to + 0x122c

// ===================================================================================================================================================
// CameraManager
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

    void RunController(u64 ctrl, u64 node) {
        if (!m.dry) {
            CallA(At::ControllerRun, ctrl, node);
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
        u32 name = Intern(At::TextGameGraphsCameraDemoCameraSingle, 0x25); // game/graphs/camera/demo_camera_single
        CallA(At::RequestResource, G::R<u64>(app + offsetof(GameApp, resource_manager)), reinterpret_cast<u64>(&res), reinterpret_cast<u64>(&name), u64{0});
        if (name != 0) {
            G::NameUnref(name);
        }
    }
    if (res != 0) {
        m.SwapRef(c + offsetof(CameraManager, single_demo_graph), res);
        const u32 clip = Intern(At::TextClipDemoCameraSinglePlay, 0x1a); // Clip_DemoCameraSingle_play
        SP(offsetof(CameraManager, single_demo_clip), NamedOfClass(clip, At::AnimChildClass));
        G::NameUnref(clip);
    }
    {
        u32 name = Intern(At::TextGameGraphsCameraDemoCamera, 0x1e); // game/graphs/camera/demo_camera
        CallA(At::RequestResource, G::R<u64>(G::R<u64>(Global(App)) + offsetof(GameApp, resource_manager)), reinterpret_cast<u64>(&res), reinterpret_cast<u64>(&name), u64{0});
        if (name != 0) {
            G::NameUnref(name);
        }
    }
    if (res != 0) {
        m.SwapRef(c + offsetof(CameraManager, demo_graph), res);
        const u64 graph = P(offsetof(CameraManager, demo_graph));
        for (const u32 o : {u32{offsetof(CameraManager, clips[0])}, u32{offsetof(CameraManager, clips[1])}, u32{offsetof(CameraManager, clips[2])}, u32{offsetof(CameraManager, clips[3])}}) {
            SP(o, 0);
            SP(o + offsetof(CameraClip, transition), 0);
            SP(o + offsetof(CameraClip, end_transition), 0);
        }
        SP(offsetof(CameraManager, clip_extra), 0);
        SP(offsetof(CameraManager, clip_index), 0);
        if (G::R<u32>(graph + offsetof(AnimationGraph, nodes.count)) != 0) {
            const u64 cls_a = G::R<u64>(Global(At::ClipNodeClassRecord));
            for (u32 i = 0; i < G::R<u32>(graph + offsetof(AnimationGraph, nodes.count)); ++i) {
                const u64 e = G::R<u64>(G::R<u64>(graph + offsetof(AnimationGraph, nodes.data)) + 8ull * static_cast<s32>(i));
                const u64 cls = G::R<u64>(e + offsetof(GraphNode, class_record));
                bool a = cls == cls_a;
                for (u64 k = cls; !a && k != 0;) {
                    k = G::R<u64>(k);
                    a = k == cls_a;
                }
                const char* name = G::NameTextOf(G::R<u32>(e + offsetof(GraphNode, name)));
                const char* end = reinterpret_cast<const char*>(Global(At::TextEnd));
                const char* play3 = reinterpret_cast<const char*>(Global(At::TextPlay3));
                const char* play2 = reinterpret_cast<const char*>(Global(At::TextPlay2));
                if (a) {
                    SP(std::strstr(name, end) != nullptr     ? offsetof(CameraManager, clips[3])
                       : std::strstr(name, play3) != nullptr ? offsetof(CameraManager, clips[2])
                       : std::strstr(name, play2) != nullptr ? offsetof(CameraManager, clips[1])
                                                             : offsetof(CameraManager, clips[0]),
                       e);
                    continue;
                }
                const u64 cls_b = G::R<u64>(Global(At::OtherClipNodeClassRecord));
                bool b = cls == cls_b;
                for (u64 k = cls; !b && k != 0;) {
                    k = G::R<u64>(k);
                    b = k == cls_b;
                }
                if (!b) {
                    continue;
                }
                const u64 slot = std::strstr(name, play3) != nullptr ? 2 : (std::strstr(name, play2) != nullptr ? 1 : 0);
                for (u32 j = 0; j < G::R<u32>(e + offsetof(GraphNode, transitions.count)); ++j) {
                    const u64 s = G::R<u64>(G::R<u64>(e + offsetof(GraphNode, transitions.data)) + 8ull * static_cast<s32>(j));
                    const bool is_end = std::strstr(G::NameTextOf(G::R<u32>(G::R<u64>(s + offsetof(GraphTransition, target)) + offsetof(GraphNode, name))), end) != nullptr;
                    SP(static_cast<u32>((is_end ? offsetof(CameraManager, clips[0].end_transition) : offsetof(CameraManager, clips[0].transition)) + slot * sizeof(CameraClip)), s);
                }
            }
        }
    }
    u64 shake = 0;
    u32 got;
    {
        u32 name = Intern(At::TextGameGraphsCameraShakeCamera, 0x1f); // game/graphs/camera/shake_camera
        got = static_cast<u32>(CallA(At::RequestResource, G::R<u64>(G::R<u64>(Global(App)) + offsetof(GameApp, resource_manager)), reinterpret_cast<u64>(&shake), reinterpret_cast<u64>(&name), u64{0}));
        if (name != 0) {
            G::NameUnref(name);
        }
    }
    if (got != 0) {
        m.SwapRef(c + offsetof(CameraManager, shake_graph), shake);
    }
    if (const u64 node = P(offsetof(CameraManager, game_camera)); node != 0) {
        if (const u64 a = P(offsetof(CameraManager, node_component)); a != 0) {
            WorldWriteVcall28(node, a);
        }
        if (const u64 listener = P(offsetof(CameraManager, listener_component)); listener != 0) {
            const u32 id = Intern(At::TextCameraSoundListener, 0x13); // CameraSoundListener
            G::NameSet(listener + offsetof(NamedComponent, name), id);
            G::NameUnref(id);
            WorldWriteVcall28(P(offsetof(CameraManager, game_camera)), P(offsetof(CameraManager, listener_component)));
        }
        const u64 game_camera = G::ClassDefault(At::GameCameraClass);
        const u32 id = Intern(At::TextGameCamera, 10); // GameCamera
        G::NameSet(game_camera + offsetof(NamedComponent, name), id);
        G::NameUnref(id);
        WorldWriteVcall28(P(offsetof(CameraManager, game_camera)), game_camera);
    }
    for (u32 o = offsetof(CameraManager, controllers[0]); o <= offsetof(CameraManager, controllers[4]); o += 8) {
        if (const u64 ctrl = P(o); ctrl != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(G::Vcall(ctrl, offsetof(CameraControllerFunctions, use_camera)))(ctrl, P(offsetof(CameraManager, game_camera)));
        }
    }
    Log(c, 0, At::TextWellcomeToTricoCameraLand); // "--[[ Wellcome to Trico Camera Land!! ]]--"
    m.W<u8>(c + offsetof(CameraManager, state_bits), static_cast<u8>(m.R<u8>(c + offsetof(CameraManager, state_bits)) & 0xfe));
}

void CamRun::Events() {
    if (m.dry) {
        return; // the engine took the events (the check compares the name list before and after and skips a frame that had any)
    }
    u64 ev = 0;
    const auto pop = [&] { return static_cast<u32>(CallA(At::PopEvent, P(offsetof(CameraManager, event_queue)), reinterpret_cast<u64>(&ev))) != 0; };
    while (pop()) {
        cam_events.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH_EXPECTED("a14_camera_event", "camera event kind {:#x}", G::R<u32>(ev + offsetof(CameraEvent, kind)));
        const u32 kind = G::R<u32>(ev + offsetof(CameraEvent, kind));
        if (kind == G::R<u32>(Global(At::CameraNameAddedEvent))) {
            CallA(At::NamesPushBack, c + offsetof(CameraManager, event_names), ev + offsetof(CameraEvent, name));
            continue;
        }
        if (kind != G::R<u32>(Global(At::CameraNameRemovedEvent))) {
            continue;
        }
        u32 n = U(offsetof(CameraManager, event_names.count));
        if (n == 0) {
            continue;
        }
        u64 list = P(offsetof(CameraManager, event_names.data));
        const u32 name = G::R<u32>(ev + offsetof(CameraEvent, name));
        for (u32 i = 0; i < n; ++i) {
            if (G::R<u32>(list + 4ull * i) != name) {
                continue;
            }
            if (name != 0) {
                if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(At::NameTable) + sizeof(NameEntry) * name + offsetof(NameEntry, references))).fetch_sub(1) == 1) {
                    CallA(At::NameFree, u64{G::R<u32>(list + 4ull * i)});
                }
                G::W<u32>(list + 4ull * i, 0);
                list = P(offsetof(CameraManager, event_names.data));
                n = U(offsetof(CameraManager, event_names.count));
            }
            std::memmove(reinterpret_cast<void*>(list + 4ull * i), reinterpret_cast<void*>(list + 4ull * i + 4), static_cast<u32>(n * 4 - (i + 1) * 4));
            SU(offsetof(CameraManager, event_names.count), U(offsetof(CameraManager, event_names.count)) - 1);
            break;
        }
    }
    if (ev != 0) {
        G::Release(ev);
    }
}

void CamRun::Players() {
    const u32 count = U(offsetof(CameraManager, player_entries.count));
    if (P(offsetof(CameraManager, players)) == 0 && count != 0) {
        u64 found = 0;
        for (u32 i = 0; i != count; ++i) {
            const u64 e = m.R<u64>(P(offsetof(CameraManager, player_entries.data)) + 8ull * static_cast<s32>(i));
            if (m.R<u32>(e + offsetof(PlayerEntry, kind)) == 0) {
                found = m.R<u64>(e + offsetof(PlayerEntry, node));
            }
        }
        if (found != 0) {
            if (m.dry) {
                m.Abort("player lookup");
                return;
            }
            SP(offsetof(CameraManager, main_player), found);
            SP(offsetof(CameraManager, players), found);
            u32 name = Intern(At::TextGameObjGcObjVolPlayer, 0x17); // GameObj_GcObjVol_Player
            const u64 vol = CallA(At::FindObjectByClassAndName, G::R<u64>(Global(At::ObjectManager)), G::R<u64>(Global(At::GameCameraClass)), reinterpret_cast<u64>(&name), u64{0});
            if (name != 0) {
                G::NameUnref(name);
            }
            G::NameSet(vol + offsetof(NamedComponent, name), G::R<u32>(Global(At::PlayerVolumeName)));
            const u32 player = Intern(At::TextPlayer, 6); // Player
            G::NameSet(vol + offsetof(NamedComponent, second_name), player);
            G::NameUnref(player);
            WorldWriteVcall28(found, vol);
        }
    }
    for (const u32 kind : {1u, 2u}) {
        const u32 slot = kind == 1 ? offsetof(CameraManager, players[1]) : offsetof(CameraManager, players[2]);
        const u32 n = U(offsetof(CameraManager, player_entries.count));
        if (P(slot) != 0 || n == 0) {
            continue;
        }
        u64 found = 0;
        for (u32 i = 0; i != n; ++i) {
            const u64 e = m.R<u64>(P(offsetof(CameraManager, player_entries.data)) + 8ull * static_cast<s32>(i));
            if (m.R<u32>(e + offsetof(PlayerEntry, kind)) == kind) {
                found = m.R<u64>(e + offsetof(PlayerEntry, node));
            }
        }
        if (found == 0) {
            continue;
        }
        if (m.dry) { // the engine helper's answer (it also binds the parts): as the engine's run left the slot
            SP(slot, G::R<u64>(m.real + slot));
            continue;
        }
        if (static_cast<u32>(CallA(At::ControllerListHas, P(offsetof(CameraManager, controllers)), found)) != 0) {
            SP(slot, found);
        }
    }
    if (P(offsetof(CameraManager, main_player)) == 0) {
        SP(offsetof(CameraManager, main_player), G::R<u64>(G::R<u64>(Global(App)) + offsetof(GameApp, world)));
    }
}

void CamRun::Shake() {
    const u64 app = G::R<u64>(Global(App));
    u64 index = 0;
    if (U(offsetof(CameraManager, mode)) == 2) {
        const s32 v = m.R<s32>(P(offsetof(CameraManager, controllers[2])) + offsetof(CameraController, pad_choice));
        index = v < 0 ? 0 : (v > 0 ? 1 : 0);
    }
    if ((m.R<u8>(m.R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, screen_effects)) + offsetof(ScreenEffects, state_bits)) & 2) == 0) {
        for (u32 i = 0; i < 4; ++i) {
            SP(offsetof(CameraManager, first_stick) + 8 * i, G::R<u64>(Global(At::ShakeStickDefaults) + 8ull * i));
        }
        return;
    }
    const float one = K(At::Number1_11);
    float threshold;
    if (const u64 ctrl = P(offsetof(CameraManager, controllers)); ctrl != 0) {
        const float s = m.R<float>(m.R<u64>(ctrl + offsetof(CameraController, settings)) + offsetof(CameraSettings, stick_threshold));
        threshold = 0.0f > s ? 0.0f : (s < one || s != s ? s : 1.0f);
    } else {
        threshold = K(At::Number0_25);
    }
    index <<= 5;
    const auto curve = [&](u32 field) -> float {
        if (U(offsetof(CameraManager, stick_curves.count)) < 3) {
            return 0.0f;
        }
        const u64 cv = m.R<u64>(Binding::ItemAt<u64>(P(offsetof(CameraManager, stick_curves.data)), 2));
        if (cv == 0) {
            return 0.0f;
        }
        const float v = G::R<float>(app + field + index);
        const float x = v < 0.0f ? 0.0f : MinSS(v, one);
        return reinterpret_cast<float(PS4_SYSV_ABI*)(u64, float)>(Global(At::ClipFloatAt))(cv, x);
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
        const float val = curve(offsetof(GameApp, second_stick_strength));
        if (!(val > threshold)) {
            SP(offsetof(CameraManager, second_stick), G::R<u64>(Global(At::SecondStickDefaultHead)));
            SP(offsetof(CameraManager, second_stick[2]), G::R<u64>(Global(At::SecondStickDefaultTail)));
        } else {
            const u64 settings = G::R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, hud));
            const float d = val - threshold;
            const float r = one - threshold;
            const float f = d / r;
            float a = f * m.R<float>(settings + offsetof(StickSettings, second_stick_speed));
            float b = f * m.R<float>(settings + offsetof(StickSettings, second_stick_speed[1]));
            a = a * G::R<float>(app + offsetof(GameApp, second_stick[1]) + index);
            b = b * G::R<float>(app + offsetof(GameApp, second_stick) + index);
            shaped(offsetof(CameraManager, second_stick), a, b);
        }
    }
    if ((m.R<u8>(c + offsetof(CameraManager, debug_bits)) & 1) != 0) {
        const float lo = K(At::NumberMinus1_4);
        const auto clamp = [&](float x) { return lo > x ? lo : (x < one || x != x ? x : 1.0f); };
        SF(offsetof(CameraManager, second_stick), clamp(F(offsetof(CameraManager, forced_stick))));
        SF(offsetof(CameraManager, second_stick[1]), clamp(F(offsetof(CameraManager, forced_stick[1]))));
    }
    {
        const float val = curve(offsetof(GameApp, first_stick_strength));
        if (!(val > threshold)) {
            SP(offsetof(CameraManager, first_stick), G::R<u64>(Global(At::SecondStickDefaultHead)));
            SP(offsetof(CameraManager, first_stick[2]), G::R<u64>(Global(At::SecondStickDefaultTail)));
        } else {
            const float d = val - threshold;
            const float r = one - threshold;
            const float f = d / r;
            const float a = f * G::R<float>(app + offsetof(GameApp, first_stick[1]) + index);
            const float b = f * G::R<float>(app + offsetof(GameApp, first_stick) + index);
            shaped(offsetof(CameraManager, first_stick), a, b);
        }
    }
}

void CamRun::ControllersAndBlend() {
    // controllers whose animation finished (graph state 2) leave the list (last first)
    for (s64 k = static_cast<s32>(U(offsetof(CameraManager, shake_nodes.count)) - 1); static_cast<s32>(k) >= 0; --k) {
        const u64 list = P(offsetof(CameraManager, shake_nodes.data));
        const u64 ctrl = m.R<u64>(list + 8ull * k);
        u32 next = 0;
        const u64 comp = G::NextComponent(ctrl, At::ShakeCameraClass, next);
        m.W<float>(comp + offsetof(ShakeCamera, time), m.R<float>(comp + offsetof(ShakeCamera, time)) + F(offsetof(CameraManager, step_time)));
        next = 0;
        const u64 ext = G::NextComponent(G::R<u64>(comp + offsetof(ShakeCamera, node)), At::TricoParticleOwnerClass, next);
        if (!m.dry) {
            G::SpinLock(ext + offsetof(CharacterAnimation, lock));
        }
        const u64 graph = G::R<u64>(ext + offsetof(CharacterAnimation, watched_clip));
        u64 out[2] = {0, 0};
        bool done = false;
        if (ext != 0 && graph != 0 && G::R<u64>(ext + offsetof(CharacterAnimation, new_graph)) != 0 && G::R<u64>(ext + offsetof(CharacterAnimation, graph)) != 0) {
            CallA(At::PlayerPosition, reinterpret_cast<u64>(out), G::R<u64>(ext + offsetof(CharacterAnimation, graph_state)), graph);
            if (out[1] != 0) {
                const u8 state = G::R<u8>(out[1]);
                if (!m.dry) {
                    G::SpinUnlock(ext + offsetof(CharacterAnimation, lock));
                }
                done = true;
                if (state == 2) {
                    if (m.dry) {
                        m.Abort("controller removed");
                        continue;
                    }
                    cam_ctrl_removed.fetch_add(1, std::memory_order_relaxed);
                    G::W<u32>(G::R<u64>(P(offsetof(CameraManager, shake_nodes.data)) + 8ull * k) + offsetof(SceneNode, state_flags), G::R<u32>(G::R<u64>(P(offsetof(CameraManager, shake_nodes.data)) + 8ull * k) + offsetof(SceneNode, state_flags)) | 0x80);
                    const u64 slot = P(offsetof(CameraManager, shake_nodes.data)) + 8ull * static_cast<u32>(k);
                    if (const u64 o = G::R<u64>(slot); o != 0) {
                        G::W<u64>(slot, 0);
                        G::Release(o);
                    }
                    const u64 l = P(offsetof(CameraManager, shake_nodes.data));
                    const u32 bytes = 8 * (U(offsetof(CameraManager, shake_nodes.count)) - static_cast<u32>(k)) - 8;
                    std::memmove(reinterpret_cast<void*>(l + 8ull * static_cast<u32>(k)), reinterpret_cast<void*>(l + 8ull * static_cast<u32>(k) + 8), bytes);
                    SU(offsetof(CameraManager, shake_nodes.count), U(offsetof(CameraManager, shake_nodes.count)) - 1);
                }
            }
        }
        if (!done && !m.dry) {
            G::SpinUnlock(ext + offsetof(CharacterAnimation, lock));
        }
    }

    // the controllers' blend of position offset and rotation, else the drift back to rest
    u64 zero[2] = {0, 0};
    float offset[4];
    CallA(At::CameraOffset, reinterpret_cast<u64>(offset), c, reinterpret_cast<u64>(zero));
    const u64 kq = Global(At::ShakeRestRotation);
    const Q rest{{G::R<float>(kq), G::R<float>(ItemAt<float>(kq, 1)), G::R<float>(ItemAt<float>(kq, 2)), G::R<float>(ItemAt<float>(kq, 3))}};
    const float x0 = F(offsetof(CameraManager, position)) + offset[0];
    const float y0 = F(offsetof(CameraManager, position[1])) + offset[1];
    const float z0 = offset[2] + F(offsetof(CameraManager, position[2]));
    if (U(offsetof(CameraManager, shake_nodes.count)) != 0) {
        const float half = K(At::Number0_5_5);
        const float px = x0 * half, py = y0 * half, pz = z0 * half;
        float acc[3] = {rest.v[0], rest.v[1], rest.v[2]};
        Q accq = rest;
        bool any = false;
        for (u32 k = 0; k < U(offsetof(CameraManager, shake_nodes.count)); ++k) {
            u32 next = 0;
            const u64 comp = G::NextComponent(m.R<u64>(P(offsetof(CameraManager, shake_nodes.data)) + 8ull * static_cast<s32>(k)), At::ShakeCameraClass, next);
            if (comp == 0) {
                continue;
            }
            const u64 dq = Global(At::ControllerRestRotation);
            const Q rest_ctl{{G::R<float>(dq), G::R<float>(ItemAt<float>(dq, 1)), G::R<float>(ItemAt<float>(dq, 2)), G::R<float>(ItemAt<float>(dq, 3))}};
            const float dx = px - m.R<float>(comp + offsetof(ShakeCamera, position));
            const float dy = py - m.R<float>(comp + offsetof(ShakeCamera, position[1]));
            const float dz = pz - m.R<float>(comp + offsetof(ShakeCamera, position[2]));
            float s = dx * dx;
            const float sy = dy * dy;
            s = sy + s;
            const float sz = dz * dz;
            s = s + sz;
            const float dist = Len(s);
            const float c64 = m.R<float>(comp + offsetof(ShakeCamera, full_distance));
            float w = c64 - dist;
            const float span = m.R<float>(comp + offsetof(ShakeCamera, end_distance)) - c64;
            w = w / span;
            const float one = K(At::Number1_11);
            w = w + one;
            w = w < 0.0f ? 0.0f : MinSS(w, one);
            const float a = w * m.R<float>(comp + offsetof(ShakeCamera, strength));
            if (!(a < 0.0f || a > 0.0f)) {
                continue;
            }
            cam_ctrl_blends.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
            const u64 node = G::R<u64>(G::R<u64>(G::R<u64>(comp + offsetof(ShakeCamera, node)) + offsetof(SceneNode, children.data)));
            float v[4] = {a * m.R<float>(node + offsetof(SceneNode, local_position)), a * m.R<float>(node + offsetof(SceneNode, local_position[1])), a * m.R<float>(node + offsetof(SceneNode, local_position[2])), m.R<float>(node + offsetof(SceneNode, local_position[3]))};
            float out[4];
            CallA(At::RotateVector, reinterpret_cast<u64>(out), reinterpret_cast<u64>(v), c + offsetof(CameraManager, rotation));
            Q to{{m.R<float>(node + offsetof(SceneNode, local_rotation)), m.R<float>(node + offsetof(SceneNode, local_rotation[1])), m.R<float>(node + offsetof(SceneNode, local_rotation[2])), m.R<float>(node + offsetof(SceneNode, local_rotation[3]))}};
            const float dot = Dot(to, rest_ctl);
            if (!(dot >= K(At::Number0_4))) {
                to = Neg(to);
            }
            const float adot = Abs(dot);
            Q blended;
            if (adot >= K(At::Number0_95_2)) {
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
            CallA(At::MulQuat, reinterpret_cast<u64>(&prod), reinterpret_cast<u64>(&accq), reinterpret_cast<u64>(&blended));
            accq = prod;
            any = true;
        }
        if (any) {
            SF(offsetof(CameraManager, blended_offset), acc[0]);
            SF(offsetof(CameraManager, blended_offset[1]), acc[1]);
            SF(offsetof(CameraManager, blended_offset[2]), acc[2]);
            SF(offsetof(CameraManager, blended_offset[3]), rest.v[3]);
            for (int i = 0; i < 4; ++i) {
                SF(offsetof(CameraManager, blended_rotation) + 4 * i, accq.v[i]);
            }
            m.W<u8>(c + offsetof(CameraManager, state_bits), static_cast<u8>(m.R<u8>(c + offsetof(CameraManager, state_bits)) | 0x10));
            return;
        }
    }
    const float one = K(At::Number1_11);
    const float t = MinSS(F(offsetof(CameraManager, step_time)), one);
    const float d0 = F(offsetof(CameraManager, blended_offset));
    const float n0 = (rest.v[0] - d0) * t + d0;
    const float d4 = F(offsetof(CameraManager, blended_offset[1]));
    const float n4 = (rest.v[1] - d4) * t + d4;
    SF(offsetof(CameraManager, blended_offset), n0);
    SF(offsetof(CameraManager, blended_offset[1]), n4);
    const float d8 = F(offsetof(CameraManager, blended_offset[2]));
    const float n8 = (rest.v[2] - d8) * t + d8;
    SF(offsetof(CameraManager, blended_offset[2]), n8);
    const Q cur{{F(offsetof(CameraManager, blended_rotation)), F(offsetof(CameraManager, blended_rotation[1])), F(offsetof(CameraManager, blended_rotation[2])), F(offsetof(CameraManager, blended_rotation[3]))}};
    const float dot = Dot(rest, cur);
    Q to = dot >= 0.0f ? rest : Neg(rest);
    const float adot = Abs(dot);
    Q result;
    if (adot >= K(At::Number0_95_2)) {
        if (!(Dot(to, cur) >= 0.0f)) {
            to = Neg(to);
        }
        result = Nlerp(cur, to, t, rest);
    } else {
        float s_from, s_to;
        SlerpWeights(adot, t, s_from, s_to);
        for (int i = 0; i < 4; ++i) {
            const float p = s_from * F(offsetof(CameraManager, blended_rotation) + 4 * i);
            const float q = s_to * to.v[i];
            result.v[i] = p + q;
        }
    }
    for (int i = 0; i < 4; ++i) {
        SF(offsetof(CameraManager, blended_rotation) + 4 * i, result.v[i]);
    }
    float s = n0 * n0;
    const float sy = n4 * n4;
    s = sy + s;
    const float sz = n8 * n8;
    s = s + sz;
    if (Len(s) > K(At::Number1EMinus05_11)) {
        m.W<u8>(c + offsetof(CameraManager, state_bits), static_cast<u8>(m.R<u8>(c + offsetof(CameraManager, state_bits)) | 0x10));
    }
}

void CamRun::Velocity() {
    const u64 kq = Global(At::ShakeRestRotation);
    const auto rest_velocity = [&] {
        SU(offsetof(CameraManager, ground_velocity), G::R<u32>(kq));
        SU(offsetof(CameraManager, ground_velocity[1]), G::R<u32>(Binding::ItemAt<u32>(kq, 1)));
        SU(offsetof(CameraManager, ground_velocity[2]), G::R<u32>(Binding::ItemAt<u32>(kq, 2)));
        SU(offsetof(CameraManager, ground_velocity[3]), G::R<u32>(Binding::ItemAt<u32>(kq, 3)));
    };
    if (const u64 player = P(offsetof(CameraManager, players)); player == 0) {
        m.Release(m.Exchange(c + offsetof(CameraManager, ground), 0));
        rest_velocity();
    } else {
        u32 next = 0;
        const u64 body = G::NextComponent(player, At::PlayerBodyClass, next);
        const u64 before = P(offsetof(CameraManager, ground));
        m.Release(m.Exchange(c + offsetof(CameraManager, ground), 0));
        if (body != 0) {
            const u64 world = G::R<u64>(G::R<u64>(Global(App)) + offsetof(GameApp, world));
            for (u64 p = G::R<u64>(body + offsetof(PlayerBody, ground)); p != 0 && p != world; p = G::R<u64>(p + offsetof(SceneNode, parent))) {
                if (!G::IsClass(p, At::AnimEntityClass)) {
                    continue;
                }
                m.SwapRef(c + offsetof(CameraManager, ground), p);
                if (p == before) {
                    const float step = F(offsetof(CameraManager, step_time));
                    if (!(step < 0.0f || step > 0.0f)) {
                        rest_velocity();
                    } else {
                        const float inv = K(At::Number1_11) / step;
                        SF(offsetof(CameraManager, ground_velocity), (m.R<float>(p + offsetof(SceneNode, position)) - F(offsetof(CameraManager, ground_position))) * inv);
                        SF(offsetof(CameraManager, ground_velocity[1]), (m.R<float>(p + offsetof(SceneNode, position[1])) - F(offsetof(CameraManager, ground_position[1]))) * inv);
                        SF(offsetof(CameraManager, ground_velocity[2]), (m.R<float>(p + offsetof(SceneNode, position[2])) - F(offsetof(CameraManager, ground_position[2]))) * inv);
                        SU(offsetof(CameraManager, ground_velocity[3]), m.R<u32>(p + offsetof(SceneNode, position[3])));
                    }
                }
                m.Copy16(c + offsetof(CameraManager, ground_position), p + offsetof(SceneNode, position));
                break;
            }
        }
    }
    float s = F(offsetof(CameraManager, ground_velocity)) * F(offsetof(CameraManager, ground_velocity));
    const float sy = F(offsetof(CameraManager, ground_velocity[1])) * F(offsetof(CameraManager, ground_velocity[1]));
    s = sy + s;
    const float sz = F(offsetof(CameraManager, ground_velocity[2])) * F(offsetof(CameraManager, ground_velocity[2]));
    s = s + sz;
    SF(offsetof(CameraManager, ground_speed), Len(s));
}

void CamRun::StepAndSpring() {
    const u64 app = G::R<u64>(Global(App));
    SU(offsetof(CameraManager, last_step_time), U(offsetof(CameraManager, step_time)));
    const u32 old_mode = U(offsetof(CameraManager, mode));
    const float step = G::R<float>(app + ((U(offsetof(CameraManager, option_bits)) & 8) != 0 ? offsetof(GameApp, real_step) : offsetof(GameApp, camera_step)));
    SF(offsetof(CameraManager, step_time), step);
    if (!(step < 0.0f || step > 0.0f) && old_mode != 2) {
        cam_paused.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
        if (const u64 ctrl = P(offsetof(CameraManager, controllers) + 8 * old_mode); ctrl != 0 && !m.dry) { // dry: the controller's pause call is not made (a write of it to the
            G::VcallVoid(ctrl, offsetof(CameraControllerFunctions, paused_step));                                          // camera object would show as a difference)
        }
        return;
    }
    SF(offsetof(CameraManager, total_time), step + F(offsetof(CameraManager, total_time)));
    u32 mode = old_mode;
    if (old_mode <= 4 && ((0x19u >> old_mode) & 1) != 0) {
        u32 target = 4;
        if ((m.R<u8>(c + offsetof(CameraManager, state_bits)) & 6) == 0) {
            u32 b = 0;
            const u64 ctrl = P(offsetof(CameraManager, controllers));
            const u64 flags = ctrl != 0 ? m.R<u64>(ctrl + offsetof(CameraController, hold_flags)) : 0;
            if (flags != 0 && (m.R<u8>(flags) & 4) != 0) {
                b = 0;
            } else if (const u64 player = P(offsetof(CameraManager, players)); player != 0) {
                u32 next = 0;
                const u64 comp = G::NextComponent(player, At::ContactHolderClass, next);
                if (comp != 0 && m.R<u64>(comp + offsetof(ContactHolder, contact_node)) != 0 && P(offsetof(CameraManager, controllers[3])) != 0) {
                    const u32 v = m.R<u32>(m.R<u64>(comp + offsetof(ContactHolder, contact_node)) + offsetof(ContactNode, contact_kind));
                    b = ((v & 0x43) != 0 || ((v >> 7) & 1) != 0) ? 1 : (m.R<s32>(P(offsetof(CameraManager, controllers[3])) + offsetof(CameraController, hold_state)) == 2 ? 1 : 0);
                }
                mode = U(offsetof(CameraManager, mode));
            } else {
                mode = U(offsetof(CameraManager, mode));
            }
            target = b * 3;
        }
        if (target != mode) {
            if (m.dry) {
                m.Abort("mode switch");
                return;
            }
            cam_mode_switches.fetch_add(1, std::memory_order_relaxed);
            CallA(At::SetCameraTarget, c, u64{target});
            mode = U(offsetof(CameraManager, mode));
        }
    }
    if ((mode == 0 || (m.R<u8>(c + offsetof(CameraManager, debug_bits)) & 2) == 0) && P(offsetof(CameraManager, controllers)) != 0 && !(0.0f >= F(offsetof(CameraManager, step_time)))) {
        RunController(P(offsetof(CameraManager, controllers)), P(offsetof(CameraManager, game_camera)));
        mode = U(offsetof(CameraManager, mode));
    }
    if (mode != 0) {
        if (mode == 5) {
            m.SwapRef(G::R<u64>(app + offsetof(GameApp, world)) + offsetof(World, active_camera), P(offsetof(CameraManager, demo_camera)));
            m.Copy16(c + offsetof(CameraManager, demo_rotation), P(offsetof(CameraManager, demo_camera)) + offsetof(SceneCamera, rotation));
        } else {
            if (mode != 4) {
                if (const u64 ctrl = P(offsetof(CameraManager, controllers) + 8 * mode); ctrl != 0) {
                    RunController(ctrl, P(offsetof(CameraManager, game_camera)));
                }
            }
            m.SwapRef(G::R<u64>(app + offsetof(GameApp, world)) + offsetof(World, active_camera), P(offsetof(CameraManager, game_camera)));
        }
    }
    if ((m.R<u8>(c + offsetof(CameraManager, debug_bits)) & 4) == 0) {
        const u64 ctrl = P(offsetof(CameraManager, controllers));
        const u64 settings = ctrl != 0 ? m.R<u64>(ctrl + offsetof(CameraController, settings)) : 0;
        float pos[4] = {F(offsetof(CameraManager, position)), F(offsetof(CameraManager, position[1])), F(offsetof(CameraManager, position[2])), F(offsetof(CameraManager, position[3]))};
        float rot[4] = {F(offsetof(CameraManager, rotation)), F(offsetof(CameraManager, rotation[1])), F(offsetof(CameraManager, rotation[2])), F(offsetof(CameraManager, rotation[3]))};
        if (settings != 0 && (m.R<u8>(settings + offsetof(CameraSettings, option_bits)) & 2) != 0) {
            cam_springs.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
            float dir[4];
            CallA(At::DirectionOf, reinterpret_cast<u64>(dir), c + offsetof(CameraManager, rotation));
            const float d = m.R<float>(settings + offsetof(CameraSettings, look_distance));
            const auto reset = [&](u64 settings_of) {
                float dir2[4];
                CallA(At::DirectionOf, reinterpret_cast<u64>(dir2), c + offsetof(CameraManager, rotation));
                const float d2 = m.R<float>(settings_of + offsetof(CameraSettings, look_distance));
                m.Copy16(c + offsetof(CameraManager, position_spring.place), c + offsetof(CameraManager, position));
                SF(offsetof(CameraManager, direction_spring.place), d2 * dir2[0]);
                SF(offsetof(CameraManager, direction_spring.place[1]), d2 * dir2[1]);
                SF(offsetof(CameraManager, direction_spring.place[2]), d2 * dir2[2]);
                SF(offsetof(CameraManager, direction_spring.place[3]), dir2[3]);
                for (u32 o : {u32{offsetof(CameraManager, position_spring.velocity[0])}, u32{offsetof(CameraManager, position_spring.velocity[1])}, u32{offsetof(CameraManager, position_spring.velocity[2])}, u32{offsetof(CameraManager, position_spring.velocity[3])}, u32{offsetof(CameraManager, direction_spring.velocity[0])}, u32{offsetof(CameraManager, direction_spring.velocity[1])}, u32{offsetof(CameraManager, direction_spring.velocity[2])}, u32{offsetof(CameraManager, direction_spring.velocity[3])}}) {
                    SU(o, 0);
                }
            };
            const u32 now = U(offsetof(CameraManager, mode));
            if (now != 0 && old_mode == 4 && now != 3) {
                reset(P(offsetof(CameraManager, controllers)) != 0 ? m.R<u64>(P(offsetof(CameraManager, controllers)) + offsetof(CameraController, settings)) : 0);
            } else {
                if (U(offsetof(CameraManager, springs_reset_wanted)) != 0) {
                    reset(P(offsetof(CameraManager, controllers)) != 0 ? m.R<u64>(P(offsetof(CameraManager, controllers)) + offsetof(CameraController, settings)) : 0);
                    SU(offsetof(CameraManager, springs_reset_wanted), 0);
                    m.W<u32>(app + offsetof(GameApp, camera_cut_wanted), 1);
                }
                const float tx = d * dir[0];
                const float ty = dir[1] * d;
                const float tz = dir[2] * d;
                const float pz0 = F(offsetof(CameraManager, position[2]));
                const float px0 = F(offsetof(CameraManager, position));
                const float ex = F(offsetof(CameraManager, position_spring.place)) - px0;
                float ey = F(offsetof(CameraManager, position_spring.place[1])) - F(offsetof(CameraManager, position[1]));
                float ez = F(offsetof(CameraManager, position_spring.place[2])) - pz0;
                const float lim = MinSS(m.R<float>(settings + offsetof(CameraSettings, max_spring_distance)), m.R<float>(settings + offsetof(CameraSettings, other_max_distance)));
                float s = ex * ex;
                const float sy = ey * ey;
                s = sy + s;
                const float sz = ez * ez;
                s = s + sz;
                const float len = Len(s);
                float d4 = F(offsetof(CameraManager, position_spring.place[1])), d8 = F(offsetof(CameraManager, position_spring.place[2]));
                if (!(lim >= len)) {
                    const float inv = K(At::Number1_11) / len;
                    const float ax = lim * ex;
                    const float ay = lim * ey;
                    const float az = lim * ez;
                    SF(offsetof(CameraManager, position_spring.place), px0 + ax * inv);
                    d4 = F(offsetof(CameraManager, position[1])) + ay * inv;
                    d8 = pz0 + az * inv;
                    SF(offsetof(CameraManager, position_spring.place[1]), d4);
                    SF(offsetof(CameraManager, position_spring.place[2]), d8);
                    SU(offsetof(CameraManager, position_spring.place[3]), U(offsetof(CameraManager, position[3])));
                }
                const float one = K(At::Number1_11);
                const float stiff = m.R<float>(settings + offsetof(CameraSettings, position_stiffness));
                SF(offsetof(CameraManager, position_spring.stiffness), stiff);
                m.Copy16(c + offsetof(CameraManager, position_spring.target), c + offsetof(CameraManager, position));
                const float st = F(offsetof(CameraManager, step_time));
                const float d0 = F(offsetof(CameraManager, position_spring.place));
                const float ex2 = F(offsetof(CameraManager, position_spring.target)) - d0;
                const float ey2 = F(offsetof(CameraManager, position_spring.target[1])) - F(offsetof(CameraManager, position_spring.place[1]));
                const float ez2 = F(offsetof(CameraManager, position_spring.target[2])) - d8;
                const float k1 = st * stiff;
                const float den = k1 + one;
                const float k = k1 * stiff;
                const float den2 = den * den;
                const float scale = one / den2;
                const float vx = (ex2 * k + F(offsetof(CameraManager, position_spring.velocity))) * scale;
                const float vy = (ey2 * k + F(offsetof(CameraManager, position_spring.velocity[1]))) * scale;
                const float vz = (ez2 * k + F(offsetof(CameraManager, position_spring.velocity[2]))) * scale;
                SF(offsetof(CameraManager, position_spring.velocity), vx);
                SF(offsetof(CameraManager, position_spring.velocity[1]), vy);
                SF(offsetof(CameraManager, position_spring.velocity[2]), vz);
                SF(offsetof(CameraManager, position_spring.place), vx * st + d0);
                SF(offsetof(CameraManager, position_spring.place[1]), d4 + vy * st);
                SF(offsetof(CameraManager, position_spring.place[2]), vz * st + d8);
                const float rstiff = m.R<float>(settings + offsetof(CameraSettings, direction_stiffness));
                SF(offsetof(CameraManager, direction_spring.stiffness), rstiff);
                SF(offsetof(CameraManager, direction_spring.target), tx);
                SF(offsetof(CameraManager, direction_spring.target[1]), ty);
                SF(offsetof(CameraManager, direction_spring.target[2]), tz);
                SF(offsetof(CameraManager, direction_spring.target[3]), dir[3]);
                const float rx = F(offsetof(CameraManager, direction_spring.place)), rz = F(offsetof(CameraManager, direction_spring.place[2]));
                const float rk1 = rstiff * st;
                const float rden = rk1 + one;
                const float rk = rk1 * rstiff;
                const float rden2 = rden * rden;
                const float rscale = one / rden2;
                const float wx = ((tx - rx) * rk + F(offsetof(CameraManager, direction_spring.velocity))) * rscale;
                const float wy = ((ty - F(offsetof(CameraManager, direction_spring.place[1]))) * rk + F(offsetof(CameraManager, direction_spring.velocity[1]))) * rscale;
                const float wz = ((tz - rz) * rk + F(offsetof(CameraManager, direction_spring.velocity[2]))) * rscale;
                SF(offsetof(CameraManager, direction_spring.velocity), wx);
                SF(offsetof(CameraManager, direction_spring.velocity[1]), wy);
                SF(offsetof(CameraManager, direction_spring.velocity[2]), wz);
                SF(offsetof(CameraManager, direction_spring.place), wx * st + rx);
                SF(offsetof(CameraManager, direction_spring.place[1]), wy * st + F(offsetof(CameraManager, direction_spring.place[1])));
                SF(offsetof(CameraManager, direction_spring.place[2]), wz * st + rz);
                for (int i = 0; i < 4; ++i) {
                    pos[i] = F(offsetof(CameraManager, position_spring.place) + 4 * i);
                }
                float origin[4] = {0, 0, 0, 0};
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float, float, float)>(Global(At::CameraMove))(
                    reinterpret_cast<u64>(rot), reinterpret_cast<u64>(origin), F(offsetof(CameraManager, direction_spring.place)), F(offsetof(CameraManager, direction_spring.place[1])), F(offsetof(CameraManager, direction_spring.place[2])));
            }
            if ((m.R<u8>(c + offsetof(CameraManager, state_bits)) & 0x10) != 0) {
                float aim[4] = {F(offsetof(CameraManager, blended_offset)) + pos[0], F(offsetof(CameraManager, blended_offset[1])) + pos[1], pos[2] + F(offsetof(CameraManager, blended_offset[2])), pos[3]};
                const u64 probe = P(offsetof(CameraManager, sweep.shape));
                const float want = m.R<float>(settings + offsetof(CameraSettings, probe_radius));
                if (Abs(m.R<float>(probe + offsetof(ProbeShape, radius)) - want) > K(At::Number0_0001_2)) {
                    m.W<float>(probe + offsetof(ProbeShape, radius), want);
                    m.W<u8>(probe + offsetof(ProbeShape, change_marks), static_cast<u8>(m.R<u8>(probe + offsetof(ProbeShape, change_marks)) | 1));
                }
                float restq[4];
                std::memcpy(restq, reinterpret_cast<const void*>(Global(At::ShakeRestRotation)), 16);
                if (!m.dry) {
                    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u32, u64, u32, u32)>(Global(At::CameraProbe))(
                        c + offsetof(CameraManager, sweep), reinterpret_cast<u64>(pos), reinterpret_cast<u64>(aim), reinterpret_cast<u64>(restq), 0x400, 0, 0, 1);
                } else { // the engine helper's own state: as the engine's call left it
                    std::memcpy(reinterpret_cast<void*>(c + offsetof(CameraManager, sweep)), reinterpret_cast<const void*>(m.real + offsetof(CameraManager, sweep)), sizeof(SweepProbe));
                m.MarkDirty(c + offsetof(CameraManager, sweep), sizeof(SweepProbe));
                }
                bool use;
                if (U(offsetof(CameraManager, sweep.uses_shape)) != 0) {
                    use = m.R<s32>(c + offsetof(CameraManager, sweep.nearest_hit)) >= 0;
                } else {
                    const float x = F(offsetof(CameraManager, sweep.hit_fraction));
                    use = false;
                    if (!(0.0f > x) && !(x > K(At::Number1_11))) {
                        const u64 hit = P(offsetof(CameraManager, sweep.result));
                        use = hit != 0 && m.R<u32>(hit + offsetof(ProbeResult, has_hit)) != 0;
                    }
                }
                if (!use) {
                    std::memcpy(pos, aim, 16);
                } else if (U(offsetof(CameraManager, sweep.uses_shape)) != 0) {
                    const float t = m.R<float>(P(offsetof(CameraManager, sweep.shape_hits)) + static_cast<s64>(sizeof(SweepHit)) * m.R<s32>(c + offsetof(CameraManager, sweep.nearest_hit)) + offsetof(SweepHit, fraction));
                    pos[0] = (F(offsetof(CameraManager, sweep.shape_end)) - F(offsetof(CameraManager, sweep.shape_start))) * t + F(offsetof(CameraManager, sweep.shape_start));
                    pos[1] = (F(offsetof(CameraManager, sweep.shape_end[1])) - F(offsetof(CameraManager, sweep.shape_start[1]))) * t + F(offsetof(CameraManager, sweep.shape_start[1]));
                    pos[2] = (F(offsetof(CameraManager, sweep.shape_end[2])) - F(offsetof(CameraManager, sweep.shape_start[2]))) * t + F(offsetof(CameraManager, sweep.shape_start[2]));
                    pos[3] = F(offsetof(CameraManager, sweep.shape_start[3]));
                } else {
                    const float t = F(offsetof(CameraManager, sweep.hit_fraction));
                    pos[0] = (F(offsetof(CameraManager, sweep.end)) - F(offsetof(CameraManager, sweep.start))) * t + F(offsetof(CameraManager, sweep.start));
                    pos[1] = (F(offsetof(CameraManager, sweep.end[1])) - F(offsetof(CameraManager, sweep.start[1]))) * t + F(offsetof(CameraManager, sweep.start[1]));
                    pos[2] = (F(offsetof(CameraManager, sweep.end[2])) - F(offsetof(CameraManager, sweep.start[2]))) * t + F(offsetof(CameraManager, sweep.start[2]));
                    pos[3] = F(offsetof(CameraManager, sweep.start[3]));
                }
                float q[4];
                CallA(At::MulQuat, reinterpret_cast<u64>(q), c + offsetof(CameraManager, rotation), c + offsetof(CameraManager, blended_rotation));
                for (int i = 0; i < 4; ++i) {
                    SF(offsetof(CameraManager, rotation) + 4 * i, q[i]);
                }
            }
        }
        u64 node = P(offsetof(CameraManager, game_camera));
        if (G::Differs(m.R<float>(node + offsetof(SceneNode, local_position)), pos[0]) || G::Differs(m.R<float>(node + offsetof(SceneNode, local_position[1])), pos[1]) || G::Differs(m.R<float>(node + offsetof(SceneNode, local_position[2])), pos[2])) {
            for (int i = 0; i < 4; ++i) {
                m.W<float>(node + offsetof(SceneNode, local_position) + 4 * i, pos[i]);
            }
            m.W<u8>(node + offsetof(SceneNode, dirty_bits), static_cast<u8>(m.R<u8>(node + offsetof(SceneNode, dirty_bits)) | 1));
            node = P(offsetof(CameraManager, game_camera));
        }
        if (G::Differs(m.R<float>(node + offsetof(SceneNode, local_rotation)), rot[0]) || G::Differs(m.R<float>(node + offsetof(SceneNode, local_rotation[1])), rot[1]) ||
            G::Differs(m.R<float>(node + offsetof(SceneNode, local_rotation[2])), rot[2]) || G::Differs(m.R<float>(node + offsetof(SceneNode, local_rotation[3])), rot[3])) {
            for (int i = 0; i < 4; ++i) {
                m.W<float>(node + offsetof(SceneNode, local_rotation) + 4 * i, rot[i]);
            }
            m.W<u8>(node + offsetof(SceneNode, dirty_bits), static_cast<u8>(m.R<u8>(node + offsetof(SceneNode, dirty_bits)) | 1));
        }
        if (U(offsetof(CameraManager, mode)) == 3 || U(offsetof(CameraManager, mode)) == 0) {
            if (!m.dry) {
                CallA(At::ControllerSetPosition, ctrl, reinterpret_cast<u64>(pos));
            }
        }
    }
    // the listener node (+ 0x1148) and the listener record
    const u64 ln = P(offsetof(CameraManager, listener_node));
    if (G::Differs(m.R<float>(ln + offsetof(SceneNode, local_position)), F(offsetof(CameraManager, listener_position))) || G::Differs(m.R<float>(ln + offsetof(SceneNode, local_position[1])), F(offsetof(CameraManager, listener_position[1]))) || G::Differs(m.R<float>(ln + offsetof(SceneNode, local_position[2])), F(offsetof(CameraManager, listener_position[2])))) {
        m.Copy16(ln + offsetof(SceneNode, local_position), c + offsetof(CameraManager, listener_position));
        m.W<u8>(ln + offsetof(SceneNode, dirty_bits), static_cast<u8>(m.R<u8>(ln + offsetof(SceneNode, dirty_bits)) | 1));
    }
    const u64 src = U(offsetof(CameraManager, mode)) == 5 ? P(offsetof(CameraManager, demo_camera)) : P(offsetof(CameraManager, game_camera));
    const float a = F(offsetof(CameraManager, listener_position)), b = F(offsetof(CameraManager, listener_position[1]));
    const u64 src_xy = m.R<u64>(src + offsetof(SceneNode, local_position));
    const u32 src_w = m.R<u32>(src + offsetof(SceneNode, local_position[3]));
    const float src_z = m.R<float>(src + offsetof(SceneNode, local_position[2]));
    const auto row = [&](u32 c0, u32 c1, u32 c2, u32 c3) {
        const float pa = a * m.R<float>(src + c0);
        const float pb = b * m.R<float>(src + c1);
        float s = pb + pa;
        const float pc = F(offsetof(CameraManager, listener_position[2])) * m.R<float>(src + c2);
        s = s + pc;
        return s + m.R<float>(src + c3);
    };
    const float mx = row(offsetof(SceneNode, local_to_world), offsetof(SceneNode, local_to_world[4]), offsetof(SceneNode, local_to_world[8]), offsetof(SceneNode, local_to_world[0xc]));
    const float my = row(offsetof(SceneNode, local_to_world[1]), offsetof(SceneNode, local_to_world[5]), offsetof(SceneNode, local_to_world[9]), offsetof(SceneNode, local_to_world[0xd]));
    const float mz = row(offsetof(SceneNode, local_to_world[2]), offsetof(SceneNode, local_to_world[6]), offsetof(SceneNode, local_to_world[0xa]), offsetof(SceneNode, local_to_world[0xe]));
    if (P(offsetof(CameraManager, listener_probe.result)) != 0 && m.R<s32>(c + offsetof(CameraManager, listener_probe.hit_triangle)) >= 0) {
        const u64 n = P(offsetof(CameraManager, listener_node));
        float v = F(offsetof(CameraManager, listener_probe.hit_corners[1][2])) + F(offsetof(CameraManager, listener_probe.hit_corners[0][2]));
        v = v + F(offsetof(CameraManager, listener_probe.hit_corners[2][2]));
        v = v * K(At::Number0_333333_2);
        v = v - src_z;
        v = Abs(v);
        v = K(At::Number1_11) - v;
        v = MinSS(0.0f, v);
        if (G::Differs(a, m.R<float>(n + offsetof(SceneNode, local_position))) || G::Differs(b, m.R<float>(n + offsetof(SceneNode, local_position[1]))) || G::Differs(v, m.R<float>(n + offsetof(SceneNode, local_position[2])))) {
            m.W<float>(n + offsetof(SceneNode, local_position), a);
            m.W<float>(n + offsetof(SceneNode, local_position[1]), b);
            m.W<float>(n + offsetof(SceneNode, local_position[2]), v);
            m.W<u32>(n + offsetof(SceneNode, local_position[3]), U(offsetof(CameraManager, listener_position[3])));
            m.W<u8>(n + offsetof(SceneNode, dirty_bits), static_cast<u8>(m.R<u8>(n + offsetof(SceneNode, dirty_bits)) | 1));
        }
    }
    SU(offsetof(CameraManager, listener_probe.hit_fraction), 0xbf800000u);
    m.Release(m.Exchange(c + offsetof(CameraManager, listener_probe.result), 0));
    SP(offsetof(CameraManager, listener_probe.hit_words), 0);
    SU(offsetof(CameraManager, listener_probe.hit_triangle), 0xffffffffu);
    SP(offsetof(CameraManager, listener_probe.asker), 0);
    SP(offsetof(CameraManager, listener_probe.start), src_xy);
    SF(offsetof(CameraManager, listener_probe.start[2]), src_z);
    SU(offsetof(CameraManager, listener_probe.start[3]), src_w);
    SF(offsetof(CameraManager, listener_probe.end), mx);
    SF(offsetof(CameraManager, listener_probe.end[1]), my);
    SF(offsetof(CameraManager, listener_probe.end[2]), mz);
    SU(offsetof(CameraManager, listener_probe.end[3]), 0x3f800000u);
    if (!m.dry) {
        PushRecord(c + offsetof(CameraManager, listener_probe), At::ListenerProbeRecord);
        cam_records.fetch_add(1, std::memory_order_relaxed);
    }
    if ((U(offsetof(CameraManager, option_bits)) & 1) != 0) {
        m.SwapRef(G::R<u64>(app + offsetof(GameApp, world)) + offsetof(World, active_camera), P(offsetof(CameraManager, demo_camera)));
        m.Copy16(c + offsetof(CameraManager, demo_rotation), P(offsetof(CameraManager, demo_camera)) + offsetof(SceneCamera, rotation));
    }
    const u32 now = U(offsetof(CameraManager, mode));
    m.W<u32>(Global(At::CameraModeIsFour), now == 4 ? 1 : 0);
    const u64 env = m.R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, screen_effects));
    if (static_cast<s8>(m.R<u8>(c + offsetof(CameraManager, option_bits))) < 0 && env != 0) {
        m.W<float>(env + offsetof(ScreenEffects, brightness), 1.0f);
    } else if (now <= 4 && ((0x19u >> now) & 1) != 0 && (m.R<u8>(c + offsetof(CameraManager, state_bits)) & 8) != 0) {
        float f = F(offsetof(CameraManager, fade_time)) / F(offsetof(CameraManager, fade_length));
        f = MinSS(f, K(At::Number1_11));
        SF(offsetof(CameraManager, fade_amount), f);
        if (env != 0) {
            m.W<float>(env + offsetof(ScreenEffects, brightness), f);
            f = F(offsetof(CameraManager, fade_amount));
        }
        if (!G::Differs(f, K(At::Number1_11))) {
            m.W<u8>(c + offsetof(CameraManager, state_bits), static_cast<u8>(m.R<u8>(c + offsetof(CameraManager, state_bits)) & 0xf7));
        }
        SF(offsetof(CameraManager, fade_time), F(offsetof(CameraManager, fade_time)) + F(offsetof(CameraManager, step_time)));
    }
}

void CamRun::Probes() {
    const u64 app = G::R<u64>(Global(App));
    if (!m.dry) {
        G::SpinLock(c + offsetof(CameraManager, probes.lock));
    }
    for (s64 k = static_cast<s32>(U(offsetof(CameraManager, probes.count)) - 1); static_cast<s32>(k) >= 0; --k) {
        const u64 e = m.R<u64>(P(offsetof(CameraManager, probes.data)) + 8ull * static_cast<u64>(k));
        if (m.R<u32>(e + offsetof(CameraProbe, asked)) != 0) {
            const u32 left = m.R<u32>(e + offsetof(CameraProbe, frames_left)) - 1;
            m.W<u32>(e + offsetof(CameraProbe, frames_left), left);
            if (left != 0) {
                continue;
            }
            cam_probes_removed.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
            const u32 last = U(offsetof(CameraManager, probes.count)) - 1;
            if (last > static_cast<u32>(k)) {
                const u64 l = P(offsetof(CameraManager, probes.data));
                m.SwapRef(l + 8ull * static_cast<u32>(k), m.R<u64>(l + 8ull * last));
            }
            const u64 slot = P(offsetof(CameraManager, probes.data)) + 8ull * (U(offsetof(CameraManager, probes.count)) - 1);
            if (const u64 o = m.R<u64>(slot); o != 0) {
                m.W<u64>(slot, 0);
                m.Release(o);
            }
            SU(offsetof(CameraManager, probes.count), U(offsetof(CameraManager, probes.count)) - 1);
            continue;
        }
        cam_probes.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
        const u64 node = P(offsetof(CameraManager, game_camera));
        const u64 pxy = m.R<u64>(node + offsetof(SceneNode, position)), pzw = m.R<u64>(node + offsetof(SceneNode, position[2]));
        const float px = std::bit_cast<float>(static_cast<u32>(pxy)), py = std::bit_cast<float>(static_cast<u32>(pxy >> 32));
        const float pz = std::bit_cast<float>(static_cast<u32>(pzw));
        const u64 target = m.R<u64>(e + offsetof(CameraProbe, target));
        const float tx = m.R<float>(target + offsetof(SceneNode, position)), ty = m.R<float>(target + offsetof(SceneNode, position[1])), tz = m.R<float>(target + offsetof(SceneNode, position[2]));
        const float dx = px - tx, dz = pz - tz, dy = py - ty;
        float s = dx * dx;
        const float sz = dz * dz;
        const float sy = dy * dy;
        s = s + sz;
        s = s + sy;
        const float dist = Len(s);
        m.W<float>(e + offsetof(CameraProbe, distance), dist);
        const float u = m.R<float>(e + offsetof(CameraProbe, ray.hit_fraction));
        const float near = m.R<float>(e + offsetof(CameraProbe, near_distance));
        bool blocked = false;
        if (!(0.0f > u) && !(u > K(At::Number1_11))) {
            const u64 hit = m.R<u64>(e + offsetof(CameraProbe, ray.result));
            blocked = hit != 0 && m.R<u32>(hit + offsetof(ProbeResult, has_hit)) != 0;
        }
        const u64 view = m.R<u64>(m.R<u64>(app + offsetof(GameApp, world)) + offsetof(World, active_camera));
        const auto vf = [&](u32 o) { return m.R<float>(view + o); };
        bool visible = false;
        float wv = tx * vf(offsetof(SceneCamera, world_to_local[3]));
        const float wz = tz * vf(offsetof(SceneCamera, world_to_local[11]));
        const float wy = ty * vf(offsetof(SceneCamera, world_to_local[7]));
        wv = wv + wz;
        wv = wy + wv;
        wv = wv + vf(offsetof(SceneCamera, world_to_local[15]));
        const float winv = K(At::Number1_11) / wv;
        float zv = tx * vf(offsetof(SceneCamera, world_to_local[2]));
        zv = zv + tz * vf(offsetof(SceneCamera, world_to_local[10]));
        zv = ty * vf(offsetof(SceneCamera, world_to_local[6])) + zv;
        zv = zv + vf(offsetof(SceneCamera, world_to_local[14]));
        const float depth = zv * winv;
        float vis_word = 0;
        bool tick = false;
        if (!(depth >= 0.0f)) {
            float hw = tx * vf(offsetof(SceneCamera, view_projection[3]));
            const float hz = tz * vf(offsetof(SceneCamera, view_projection[11]));
            const float hy = ty * vf(offsetof(SceneCamera, view_projection[7]));
            hw = hw + hz;
            hw = hy + hw;
            hw = hw + vf(offsetof(SceneCamera, view_projection[15]));
            const float half = K(At::Number0_5_5);
            const float inv = half / hw;
            float sy2 = tx * vf(offsetof(SceneCamera, view_projection[1]));
            sy2 = sy2 + tz * vf(offsetof(SceneCamera, view_projection[9]));
            sy2 = ty * vf(offsetof(SceneCamera, view_projection[5])) + sy2;
            sy2 = sy2 + vf(offsetof(SceneCamera, view_projection[13]));
            float sx = tx * vf(offsetof(SceneCamera, view_projection));
            sx = sx + tz * vf(offsetof(SceneCamera, view_projection[8]));
            sx = ty * vf(offsetof(SceneCamera, view_projection[4])) + sx;
            sx = sx + vf(offsetof(SceneCamera, view_projection[12]));
            sx = sx * inv;
            sy2 = sy2 * inv;
            const u64 vp = G::R<u64>(app + offsetof(GameApp, screen_target));
            const u32 w = G::R<u32>(vp + offsetof(ViewOutput, width)), h = G::R<u32>(vp + offsetof(ViewOutput, height));
            const u32 lo_mask = G::R<u32>(Global(At::ProbeMaskLow)), lo_mask1 = G::R<u32>(Global(At::ProbeMaskHigh));
            const float wf = static_cast<float>(static_cast<s32>(w >> 16)) * G::R<float>(Global(At::Number65536_2)) + static_cast<float>(static_cast<s32>(w & lo_mask));
            const float hf = static_cast<float>(static_cast<s32>(h >> 16)) * G::R<float>(Global(At::Number65536_3)) + static_cast<float>(static_cast<s32>(h & lo_mask1));
            const float fx = (sx + half) * wf;
            const float fy = (half - sy2) * hf;
            const s64 ix = static_cast<s64>(fx), iy = static_cast<s64>(fy);
            const float hwf = wf * G::R<float>(Global(At::Number0_5_15));
            const float hhf = hf * G::R<float>(Global(At::Number0_5_16));
            const float nx = (static_cast<float>(static_cast<s32>(ix)) - hwf) / hwf;
            const float ny = (static_cast<float>(static_cast<s32>(iy)) - hhf) / hhf;
            const float ax = 0.0f < nx ? nx : XorBits(nx, SignMask(0));
            const float ay = 0.0f < ny ? ny : XorBits(ny, SignMask(1));
            const float lim = m.R<float>(e + offsetof(CameraProbe, screen_limit));
            if (!(ay >= lim) && !(ax >= lim)) {
                m.W<float>(e + offsetof(CameraProbe, screen_place), MaxSS(ax, ay));
                vis_word = 1;
                tick = !(dist >= near) && !blocked;
            }
        }
        visible = vis_word != 0;
        if (tick) {
            m.W<float>(e + offsetof(CameraProbe, seen_time), m.R<float>(e + offsetof(CameraProbe, seen_time)) + F(offsetof(CameraManager, step_time)));
        } else {
            m.W<u32>(e + offsetof(CameraProbe, seen_time), 0);
        }
        m.W<u32>(e + offsetof(CameraProbe, ray.hit_fraction), 0xbf800000u);
        m.Release(m.Exchange(e + offsetof(CameraProbe, ray.result), 0));
        m.W<u64>(e + offsetof(CameraProbe, ray.hit_words[0]), 0);
        m.W<u32>(e + offsetof(CameraProbe, ray.hit_triangle), 0xffffffffu);
        m.W<u64>(e + offsetof(CameraProbe, ray.asker), 0);
        m.W<u64>(e + offsetof(CameraProbe, ray.start), pxy);
        m.W<u64>(e + offsetof(CameraProbe, ray.start[2]), pzw);
        m.Copy16(e + offsetof(CameraProbe, ray.end), target + offsetof(SceneNode, position));
        if (!m.dry) {
            PushRecord(e + offsetof(CameraProbe, ray), At::CameraProbeRecord);
        }
        m.W<u64>(e + offsetof(CameraProbe, asked), 0x200000001ull);
        if ((m.R<u8>(c + offsetof(CameraManager, debug_view_bits)) & 1) != 0 && !m.dry) { // debug view: the probe's screen box
            TLG_C_PATH("a14_camera_debug_boxes", "camera debug probe boxes");
            const u32 vis_color = visible ? 0xffffb010u : 0xffff0000u;
            u32 color = blocked ? 0xfff050ffu : 0xff00ff00u;
            if (dist >= near) {
                color = vis_color;
            }
            if (!visible) {
                color = vis_color;
            }
            const u64 vp = G::R<u64>(app + offsetof(GameApp, screen_target));
            const float half = K(At::Number0_5_5);
            const float hw = static_cast<float>(static_cast<s64>(G::R<u32>(vp + offsetof(ViewOutput, width)))) * half;
            const float hh = static_cast<float>(static_cast<s64>(G::R<u32>(vp + offsetof(ViewOutput, height)))) * half;
            const float lim = m.R<float>(e + offsetof(CameraProbe, screen_limit));
            const float bw = hw * lim, bh = hh * lim;
            const float x0 = hw - bw, x1 = bw + hw, y0 = hh - bh, y1 = bh + hh;
            const auto origin = [&](float& ox, float& oy) {
                ox = 0;
                oy = 0;
                if (G::R<u32>(G::R<u64>(Global(App)) + offsetof(GameApp, no_screen_origin)) == 0) {
                    const u64 v = G::R<u64>(G::R<u64>(Global(App)) + offsetof(GameApp, screen_target));
                    ox = static_cast<float>(G::R<s32>(v + offsetof(ViewOutput, origin)));
                    oy = static_cast<float>(G::R<s32>(v + offsetof(ViewOutput, origin[1])));
                }
            };
            const auto line = [&](float ax, float ay, float bx, float by) {
                float pa[4] = {ax, ay, 0, 0}, pb[4] = {bx, by, 0, 0};
                const u64 a2 = G::R<u64>(Global(App));
                CallA(At::FrameRecordCamera, G::R<u64>(a2 + offsetof(GameApp, frame_records) + 8ull * G::R<u32>(a2 + offsetof(GameApp, frame_index))), reinterpret_cast<u64>(pa), reinterpret_cast<u64>(pb), u64{color});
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
        G::SpinUnlock(c + offsetof(CameraManager, probes.lock));
    }
}

void CamRun::Tail() {
    if (const u64 list = P(offsetof(CameraManager, node_tasks)); list != 0 && m.R<u32>(list + offsetof(NodeTaskList, tasks.count)) != 0) {
        for (u32 i = 0; i < m.R<u32>(list + offsetof(NodeTaskList, tasks.count)); ++i) {
            const u64 o = m.R<u64>(m.R<u64>(list + offsetof(NodeTaskList, tasks.data)) + 8ull * static_cast<s32>(i));
            if (const u64 t = m.R<u64>(o + offsetof(NodeTask, shown_object)); t != 0) {
                m.W<u32>(t + offsetof(ShownObject, pass_count), 0x10 - ((m.R<u32>(t + offsetof(ShownObject, option_bits)) >> 1) & 1));
            }
            if (m.dry) {
                continue;
            }
            if (static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(G::Vcall(o, offsetof(NodeTaskFunctions, has_work)))(o)) != 0) {
                G::VcallVoid(o, offsetof(NodeTaskFunctions, run));
                if (G::R<u64>(o + offsetof(NodeTask, shown_object)) != 0) {
                    G::VcallVoid(o, offsetof(NodeTaskFunctions, run_shown));
                }
            }
        }
    }
    const u64 env = m.R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, screen_effects));
    if (env != 0 && (m.R<u8>(env + offsetof(ScreenEffects, state_bits)) & 1) == 0) {
        const auto E = [&](u32 o) { return m.R<float>(env + o); };
        const float one = K(At::Number1_11);
        const float a = E(offsetof(ScreenEffects, first_amount));
        const float m30 = a * E(offsetof(ScreenEffects, first_color));
        const float m38 = a * E(offsetof(ScreenEffects, first_color[2]));
        const float m34 = a * E(offsetof(ScreenEffects, first_color[1]));
        float br = E(offsetof(ScreenEffects, brightness_scales)) * E(offsetof(ScreenEffects, brightness));
        br = br * E(offsetof(ScreenEffects, brightness_scales[1]));
        const float inv_a = one - a;
        const float t = E(offsetof(ScreenEffects, second_amount));
        const u64 target = G::R<u64>(G::R<u64>(G::R<u64>(G::R<u64>(Global(App)) + offsetof(GameApp, world)) + offsetof(World, settings_resource)) + offsetof(ViewEnvironment, settings));
        const bool bright = br > K(At::Number1EMinus05_11);
        const float c0 = t * (E(offsetof(ScreenEffects, second_color)) - m30) + m30;
        const float c2 = (E(offsetof(ScreenEffects, second_color[2])) - m38) * t + m38;
        const float c1 = t * (E(offsetof(ScreenEffects, second_color[1])) - m34) + m34;
        const float tm1 = t - one;
        const float k8 = tm1 * inv_a;
        const float u = E(offsetof(ScreenEffects, third_amount));
        m.W<float>(target + offsetof(EnvironmentSettings, brightness), br);
        m.W<float>(target + offsetof(EnvironmentSettings, fade_color), u * (E(offsetof(ScreenEffects, third_color)) - c0) + c0);
        m.W<float>(target + offsetof(EnvironmentSettings, fade_color[1]), u * (E(offsetof(ScreenEffects, third_color[1])) - c1) + c1);
        m.W<float>(target + offsetof(EnvironmentSettings, fade_color[2]), (E(offsetof(ScreenEffects, third_color[2])) - c2) * u + c2);
        const float v = k8 * (one - u) + one;
        m.W<float>(target + offsetof(EnvironmentSettings, fade_color[3]), v);
        const bool dim = !(v >= one) && bright;
        u32 flags = m.R<u32>(env + offsetof(ScreenEffects, state_bits));
        flags = dim ? (flags | 2) : (flags & ~2u);
        if (br >= one && !(v > K(At::Number1EMinus05_11))) {
            flags &= ~4u;
        } else {
            flags |= 4;
        }
        m.W<u32>(env + offsetof(ScreenEffects, state_bits), flags);
    }
    SU(offsetof(CameraManager, pad_mode_on), (U(offsetof(CameraManager, mode)) == 2 && (m.R<u8>(P(offsetof(CameraManager, controllers[2])) + offsetof(CameraController, pad_bits)) & 1) != 0) ? 1 : 0);
    if (const u64 lockobj = P(offsetof(CameraManager, locked_animation)); lockobj != 0) {
        if (!m.dry) {
            G::SpinUnlock(lockobj + offsetof(CharacterAnimation, camera_lock));
        }
        m.Release(m.Exchange(c + offsetof(CameraManager, locked_animation), 0));
    }
    float r = 0.0f;
    const float x = F(offsetof(CameraManager, countdown_length));
    if (!(0.0f >= x)) {
        r = K(At::NumberMinus1_4) / x;
        r = r * F(offsetof(CameraManager, step_time));
        r = r + F(offsetof(CameraManager, countdown));
        r = MaxSS(r, 0.0f);
    }
    SF(offsetof(CameraManager, countdown), r);
}

void CamRun::Run() {
    for (const u32 o : {u32{offsetof(CameraManager, shown_objects[0])}, u32{offsetof(CameraManager, shown_objects[1])}}) {
        if (const u64 t = P(o); t != 0) {
            m.W<u32>(t + offsetof(ShownObject, pass_count), 0x10 - ((m.R<u32>(t + offsetof(ShownObject, option_bits)) >> 1) & 1));
        }
    }
    if ((m.R<u8>(c + offsetof(CameraManager, state_bits)) & 1) != 0) {
        Init();
        if (!m.abort.empty()) {
            return;
        }
    }
    if ((G::R<u8>(G::R<u64>(Global(At::Game)) + offsetof(GameState, play_bits)) & 1) != 0 && !m.dry) {
        CallA(At::CameraBegin, c);
    }
    Events();
    Players();
    if (!m.abort.empty()) {
        return;
    }
    Shake();
    m.W<u8>(c + offsetof(CameraManager, state_bits), static_cast<u8>(m.R<u8>(c + offsetof(CameraManager, state_bits)) & 0xef));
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
// CameraManagerAfterAnimeTick's body
// ===================================================================================================================================================
struct AfterRun {
    Mem& m;
    const u64 c;
    std::vector<u32> names[6]; // dry: the six name lists ours would fill
    void NameSlot(u64 slot, u32 id) {
        m.NameSet(slot, id);
    }
    /// The camera lock hand-over: this body locks the camera animation (+ 0x2c0 -> + 0x90) at its end, and CameraManager (CamRun::Tail)
    /// unlocks it and clears + 0x2c0 in the next tick. That only holds when CameraManager runs BEFORE this task in every tick. The engine's task graph
    /// does not say so: no path between CameraManager and CameraManagerAfterAnimeTick in either direction (live graphs 2026-11-19
    /// history big2/live_edges*.json; this task waits only for CharacterAnimationUpdateBonesTask, CameraManager for DelayAnimWorldUpdateTick and
    /// others). It relies on timing (CameraManager ~9.9 ms on the physics chain, this task ~11.4 ms on the animation chain). A tick where this task
    /// runs first or alongside (owner 2026-12-08: Enter during the spear cutscene) re-locks the animation that CameraManager is releasing, CameraManager
    /// then clears + 0x2c0, nobody unlocks it again, and the next tick's lock spins forever (seen live: + 0x2c0 == + 0x2b8, its + 0x90 == 1, the
    /// worker in this lock). So the order the engine assumes is restored here: while last tick's lock is still handed over (+ 0x2c0 set), wait until
    /// CameraManager has released it. CameraManager never waits for this task (no path), so the wait always ends; in the assumed order + 0x2c0 is
    /// already 0 here and nothing waits.
    void WaitForCameraRelease() {
        std::atomic_ref<u64> slot(*reinterpret_cast<u64*>(c + offsetof(CameraManager, locked_animation)));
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
        if ((m.R<u8>(c + offsetof(CameraManager, state_bits)) & 2) == 0) {
            const u64 node = m.R<u64>(c + offsetof(CameraManager, game_camera));
            m.W<u32>(c + offsetof(CameraManager, field_of_view), m.R<u32>(node + offsetof(SceneCamera, field_of_view)));
            m.W<u32>(c + offsetof(CameraManager, lens_word), m.R<u32>(node + offsetof(SceneCamera, extra_rows[7])));
            m.Copy16(c + offsetof(CameraManager, camera_row[0]), node + offsetof(SceneCamera, extra_row[0]));
        }
        u64 anim = 0;
        if (m.R<u64>(c + offsetof(CameraManager, demo_owner)) != 0 && (anim = m.R<u64>(c + offsetof(CameraManager, camera_animation))) != 0) {
            if (m.R<u32>(c + offsetof(CameraManager, mode)) == 4) {
                if (!m.dry) {
                    after_ctrl.fetch_add(1, std::memory_order_relaxed);
                    CallA(At::ControllerRun, m.R<u64>(c + offsetof(CameraManager, controllers[4])), m.R<u64>(c + offsetof(CameraManager, game_camera)));
                } else if (m.delta_next < m.deltas.size()) { // the engine helper's writes to the camera object, as its call made them
                    for (const auto& [off, byte] : m.deltas[m.delta_next++]) {
                        G::W<u8>(c + off, byte);
                        m.MarkDirty(c + off, 1);
                    }
                } else {
                    m.Abort("controller update count");
                    return;
                }
                anim = m.R<u64>(c + offsetof(CameraManager, camera_animation));
            }
            m.W<u32>(c + offsetof(CameraManager, clip_switched), 0);
            const u64 clip = m.R<u64>(anim + offsetof(CharacterAnimation, pose_clip));
            u64 out[2] = {0, 0};
            bool to_next = true; // the engine's "or bit 2, maybe next clip" path
            u32 flags = m.R<u32>(c + offsetof(CameraManager, state_bits));
            if (anim != 0 && clip != 0 && m.R<u64>(anim + offsetof(CharacterAnimation, new_graph)) != 0 && m.R<u64>(anim + offsetof(CharacterAnimation, graph)) != 0) {
                CallA(At::PlayerPosition, reinterpret_cast<u64>(out), m.R<u64>(anim + offsetof(CharacterAnimation, graph_state)), clip);
                if (out[1] != 0) {
                    flags = m.R<u32>(c + offsetof(CameraManager, state_bits));
                    if (G::R<u8>(out[1]) == 2) {
                        to_next = false;
                        after_clip_done.fetch_add(m.dry ? 0 : 1, std::memory_order_relaxed);
                        if (!m.dry) {
                            TLG_C_PATH_EXPECTED("a14_camera_clip_done", "camera clip done");
                        }
                        if ((flags & 2) != 0) {
                            if ((flags & 4) != 0) {
                                m.W<u32>(c + offsetof(CameraManager, state_bits), flags & ~4u);
                                if (!m.dry) {
                                    Log(c, 1, At::TextNextAnime); // "[NextAnime]"
                                }
                            } else if (!m.dry) {
                                CallA(At::CameraFinish, c);
                            } else {
                                m.Abort("anim next");
                                return;
                            }
                        }
                    }
                } else {
                    flags = m.R<u32>(c + offsetof(CameraManager, state_bits));
                }
            } else {
                flags = m.R<u32>(c + offsetof(CameraManager, state_bits));
            }
            if (to_next) {
                m.W<u32>(c + offsetof(CameraManager, state_bits), flags | 2);
                u32 cur = m.R<u32>(c + offsetof(CameraManager, animation_state));
                const u64 prev = m.R<u64>(c + offsetof(CameraManager, last_clip));
                if ((cur == G::R<u32>(Global(At::CameraStateReplaceable)) || (m.R<u8>(c + offsetof(CameraManager, clip_bits)) & 1) != 0) && prev != 0 && prev != clip) {
                    if (m.dry) {
                        m.Abort("cam anim next");
                        return;
                    }
                    after_next.fetch_add(1, std::memory_order_relaxed);
                    TLG_C_PATH_EXPECTED("a14_camera_anim_next", "CamAnimNext");
                    const u32 pick = (m.R<u8>(c + offsetof(CameraManager, clip_bits)) & 1) != 0 ? 3 : (m.R<u32>(c + offsetof(CameraManager, clip_index)) + 1) % 3;
                    m.W<u32>(c + offsetof(CameraManager, clip_index), pick);
                    m.W<u32>(c + offsetof(CameraManager, clip_switched), 1);
                    const u32 want = G::R<u32>(Global(At::CameraStatePlaying));
                    if (cur != want) {
                        G::NameSet(c + offsetof(CameraManager, animation_state), want);
                        cur = want;
                    }
                    G::NameSet(m.R<u64>(c + offsetof(CameraManager, camera_animation)) + offsetof(CharacterAnimation, state_name), cur);
                    CallA(At::ControllerFourthRun, m.R<u64>(c + offsetof(CameraManager, controllers[4])), c + offsetof(CameraManager, clips[0].play_record) + sizeof(CameraClip) * m.R<u32>(c + offsetof(CameraManager, clip_index)));
                    Log(c, 1, At::TextAnimeState, reinterpret_cast<u64>(G::NameTextOf(m.R<u32>(m.R<u64>(c + offsetof(CameraManager, last_clip)) + offsetof(AnimationClip, name)))),
                        reinterpret_cast<u64>(G::NameTextOf(m.R<u32>(clip + offsetof(AnimationClip, name))))); // "[CamAnimNext] %s -> %s"
                }
                if ((m.R<u8>(c + offsetof(CameraManager, animation_bits)) & 1) != 0) {
                    if (m.dry) {
                        m.Abort("anim reset");
                        return;
                    }
                    after_reset.fetch_add(1, std::memory_order_relaxed);
                    TLG_C_PATH("a14_camera_anim_reset", "camera anim reset");
                    const u32 want = G::R<u32>(Global(At::CameraStateReset));
                    G::NameSet(c + offsetof(CameraManager, animation_state), want);
                    G::NameSet(m.R<u64>(c + offsetof(CameraManager, camera_animation)) + offsetof(CharacterAnimation, state_name), want);
                    m.W<u8>(c + offsetof(CameraManager, animation_bits), static_cast<u8>(m.R<u8>(c + offsetof(CameraManager, animation_bits)) & 0xfe));
                    CallA(At::CameraFinish, c);
                }
            }
            m.W<u64>(c + offsetof(CameraManager, last_clip), clip);
        }
        // the two anim-ext name lists (player, Condor), each three lists; both names are looked up first
        u64 exts[2];
        for (int who = 0; who < 2; ++who) {
            const u32 id = Intern(who == 0 ? At::TextPlayerAnimExt : At::TextCondorAnimExt, 0xf); // Player_anim-ext / Condor_anim-ext
            exts[who] = NamedOfClass(id, At::TricoParticleOwnerClass);
            G::NameUnref(id);
        }
        for (int who = 0; who < 2; ++who) {
            const u64 ext = exts[who];
            const u32 base = who == 0 ? offsetof(CameraManager, player_clip_names) : offsetof(CameraManager, condor_clip_names);
            for (int l = 0; l < 3; ++l) {
                if (!m.dry) {
                    CallA(At::ResetAnimationAreaB, c + base + sizeof(GameArray) * l, u64{0});
                }
                names[who * 3 + l].clear();
            }
            if (ext == 0) {
                continue;
            }
            for (int l = 0; l < 3; ++l) {
                const u32 at = offsetof(CharacterAnimation, clip_items) + sizeof(GameArray) * l;
                for (u32 i = 0; i < G::R<u32>(ext + at + offsetof(GameArray, count)); ++i) {
                    const u64 item = G::R<u64>(G::R<u64>(ext + at) + 8ull * static_cast<s32>(i));
                    if (!m.dry) {
                        CallA(At::NamesPushBack, c + base + sizeof(GameArray) * l, item + offsetof(ClipItem, name));
                    }
                    names[who * 3 + l].push_back(G::R<u32>(item + offsetof(ClipItem, name)));
                }
            }
        }
        if (!m.dry) {
            CallA(At::GameStateCameraNote, G::R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, guide_world)));
        }
        if (const u32 id = m.R<u32>(c + offsetof(CameraManager, name_to_drop)); id != 0) {
            m.NameUnref(id);
            m.W<u32>(c + offsetof(CameraManager, name_to_drop), 0);
        }
        if (!m.dry) {
            WaitForCameraRelease();
        }
        m.SwapRef(c + offsetof(CameraManager, locked_animation), m.R<u64>(c + offsetof(CameraManager, camera_animation)));
        if (const u64 lockobj = m.R<u64>(c + offsetof(CameraManager, locked_animation)); lockobj != 0 && !m.dry) {
            G::SpinLock(lockobj + offsetof(CharacterAnimation, camera_lock));
        }
    }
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
    for (u32 k = 0; k < G::R<u32>(cam + offsetof(CameraManager, shake_nodes.count)); ++k) {
        u32 next = 0;
        if (const u64 comp = G::NextComponent(G::R<u64>(G::R<u64>(cam + offsetof(CameraManager, shake_nodes.data)) + 8ull * k), At::ShakeCameraClass, next); comp != 0) {
            Snapshot(comp + offsetof(ShakeCamera, time), 4, ext);
        }
    }
    if (const u32 n = G::R<u32>(cam + offsetof(CameraManager, probes.count)); n != 0) {
        Snapshot(G::R<u64>(cam + offsetof(CameraManager, probes.data)), 8ull * n, ext);
        for (u32 k = 0; k < n; ++k) {
            Snapshot(G::R<u64>(G::R<u64>(cam + offsetof(CameraManager, probes.data)) + 8ull * k), sizeof(CameraProbe), ext);
        }
    }
    if (const u64 env = G::R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, screen_effects)); env != 0) {
        Snapshot(env + offsetof(ScreenEffects, state_bits), 4, ext);
    }
    std::vector<std::map<u32, u8>> deltas;
    tl_verify_cam = cam;
    tl_deltas = &deltas;
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(original)(cam);
    tl_verify_cam = 0;
    tl_deltas = nullptr;
    // paths this check does not model
    const auto changed = [&](u32 o, u32 n) { return std::memcmp(pre.data() + o, reinterpret_cast<const void*>(cam + o), n) != 0; };
    if ((pre[offsetof(CameraManager, state_bits)] & 1) != 0) {
        return VSkip("manager", "init");
    }
    if (changed(offsetof(CameraManager, mode), 4)) {
        return VSkip("manager", "mode switch");
    }
    if (changed(offsetof(CameraManager, event_names), 0xc) || changed(offsetof(CameraManager, shake_nodes.count), 4)) {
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
    const std::string diff = Compare("manager", m, cam, {{0, offsetof(CameraManager, game_camera)}, {offsetof(CameraManager, probes.lock), offsetof(CameraManager, probes.lock) + sizeof(u32)}}, place);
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
        const u32 at = (l < 3 ? offsetof(CameraManager, player_clip_names) : offsetof(CameraManager, condor_clip_names)) + sizeof(GameArray) * (l % 3);
        const u32 n = G::R<u32>(cam + at + offsetof(GameArray, count));
        bool same = n == run.names[l].size();
        for (u32 i = 0; same && i < n; ++i) {
            same = G::R<u32>(G::R<u64>(cam + at) + 4ull * i) == run.names[l][i];
        }
        if (!same) {
            return VNote("after", false, fmt::format("name list {} count engine {} ours {}", l, n, run.names[l].size()));
        }
    }
    // not compared: the task header [0, 0x98), the camera clip records + 0x770 + 0x90 k (k 0..3, live state of the demo camera controller; this
    // function only hands one to ControllerFourthRun on the CamAnimNext path, which the check skips), the name lists (compared by content above)
    // its own writes (asm): + 0x194, + 0x198, + 0x2c0 .. + 0x2ef, + 0x710 .. + 0x71b, + 0x968
    static const std::vector<std::pair<u32, u32>> outputs = {
        {offsetof(CameraManager, state_bits), offsetof(CameraManager, animation_bits) + sizeof(u8)},
        {offsetof(CameraManager, locked_animation), offsetof(CameraManager, camera_row) + sizeof(CameraManager::camera_row)},
        {offsetof(CameraManager, animation_state), offsetof(CameraManager, clip_switched) + sizeof(u32)},
        {offsetof(CameraManager, clip_index), offsetof(CameraManager, clip_index) + sizeof(u32)}};
    std::string place, foreign;
    const std::string diff = Compare("after", m, cam,
                                     {{0, offsetof(CameraManager, game_camera)},
                                      {offsetof(CameraManager, clips[0].play_record), offsetof(CameraManager, clips[0].play_record) + sizeof(CameraManager::clips)},
                                      {offsetof(CameraManager, player_clip_names), offsetof(CameraManager, pad_mode_on)}},
                                     place, &outputs, &foreign);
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
        return (G::R<u8>(s + offsetof(Sensor, gather_marks)) & 1) == 0 && (G::R<u8>(s + offsetof(Sensor, skip_bits)) & 1) == 0;
    case 2:
        return (G::R<u8>(s + offsetof(Sensor, gather_marks)) & 2) == 0 && (G::R<u8>(s + offsetof(Sensor, skip_bits)) & 4) == 0;
    default: {
        const u64 info = G::R<u64>(s + offsetof(Sensor, node));
        return info != 0 && (G::R<u8>(info + offsetof(SceneNode, state_flags)) & 1) != 0 && (G::R<u8>(s + offsetof(Sensor, skip_bits)) & 4) == 0;
    }
    }
}
/// The sensor set's two arrays (SensorPrePhysicsTick): active + 0x10 (count + 0x18, capacity + 0x1c, allocator index + 0x20; a sensor's
/// place + 0x38) and inactive + 0x28 (+ 0x30, + 0x34, + 0x38; place + 0x3c). Active = info (+ 0x28) + 0x24 bit 0. Real lists or a dry model.
struct SensorLists {
    u64 set;
    bool dry;
    std::vector<u64> list[2];
    std::map<u64, s32> place[2];
    std::vector<u64> ticks;
    u64 Base(int l) const {
        return set + (l == 0 ? offsetof(SensorSet, active) : offsetof(SensorSet, inactive));
    }
    u32 Count(int l) const {
        return dry ? static_cast<u32>(list[l].size()) : G::R<u32>(Base(l) + offsetof(GameArray, count));
    }
    void SetCount(int l, u32 v) {
        if (dry) {
            list[l].resize(v);
        } else {
            G::W<u32>(Base(l) + offsetof(GameArray, count), v);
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
        return G::R<s32>(s + (l == 0 ? offsetof(Sensor, active_place) : offsetof(Sensor, inactive_place)));
    }
    void SetPlace(u64 s, int l, s32 v) {
        if (dry) {
            place[l][s] = v;
        } else {
            G::W<s32>(s + (l == 0 ? offsetof(Sensor, active_place) : offsetof(Sensor, inactive_place)), v);
        }
    }
    u32 Push(int l, u64 v) {
        if (dry) {
            list[l].push_back(v);
            return static_cast<u32>(list[l].size() - 1);
        }
        const u64 base = Base(l);
        const u64 count_capacity = G::R<u64>(base + offsetof(GameArray, count));
        const u32 old = static_cast<u32>(count_capacity), count = old + 1;
        G::W<u32>(base + offsetof(GameArray, count), count);
        u64 items;
        if (count > static_cast<u32>(count_capacity >> 32)) {
            u32 capacity = (count >> 1) + 1;
            capacity = capacity >= 0x80000 ? 0x80000 : capacity;
            capacity += count;
            capacity = capacity >= 0x1fffffff ? 0x1fffffff : capacity;
            G::W<u32>(base + offsetof(GameArray, capacity), capacity);
            const u64 bytes = static_cast<u32>(capacity << 3);
            if (const u64 storage = G::R<u64>(base); storage != 0) {
                u64 allocator;
                if (l == 0) { // the active array checks the block kind (10); the inactive one takes the index (header + 2) as it is
                    allocator = G::AllocatorOf(storage);
                } else {
                    allocator = G::AllocatorAt(G::AllocatorIndexOf(storage));
                }
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(G::Vcall(allocator, offsetof(AllocatorFunctions, resize)))(allocator, storage, bytes, 8, 1);
            } else {
                const u64 allocator = G::AllocatorAt(G::R<u32>(base + offsetof(GameArray, allocator)));
                items = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(G::Vcall(allocator, offsetof(AllocatorFunctions, allocate)))(allocator, bytes, 8, 1);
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
        const u64 info = G::R<u64>(s + offsetof(Sensor, node));
        return info != 0 && (G::R<u8>(info + offsetof(SceneNode, state_flags)) & 1) != 0;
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
                if ((G::R<u8>(s + offsetof(Sensor, skip_bits)) & 2) == 0) {
                    ticks.push_back(s);
                    if (!dry) {
                        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(G::Vcall(s, offsetof(SensorFunctions, step)))(s, step);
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
    return G::R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, sensors));
}
float Step() {
    return G::R<float>(G::R<u64>(Global(App)) + offsetof(GameApp, scaled_step));
}
/// SensorPrepare (which 0, slot + 0x50), SensorPost (2, + 0x60): the set's active list (+ 0x10, count + 0x18 re-read after each call), the step read once.
void SensorLoop(int which, bool dry, std::vector<u64>& picked) {
    const u64 set = SetOf();
    u32 n = G::R<u32>(set + offsetof(SensorSet, active.count));
    if (n == 0) {
        return;
    }
    const float step = Step();
    for (u32 i = 0; i < n; ++i) {
        const u64 s = G::R<u64>(G::R<u64>(set + offsetof(SensorSet, active.data)) + 8ull * static_cast<s32>(i));
        if (!SensorPicked(s, which)) {
            continue;
        }
        picked.push_back(s);
        if (!dry) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(G::Vcall(s, which == 0 ? offsetof(SensorFunctions, prepare) : offsetof(SensorFunctions, after_step)))(s, step);
        }
        n = G::R<u32>(set + offsetof(SensorSet, active.count));
    }
}
void DelayLoop(bool dry, std::vector<u64>& picked) {
    const u64 obj = G::R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, delayed_tasks));
    if (!dry) {
        G::SpinLock(obj + offsetof(DelayedTasks, tasks_lock));
    }
    u32 n = G::R<u32>(obj + offsetof(DelayedTasks, sensors.count));
    if (n != 0) {
        const float step = G::R<float>(obj + offsetof(DelayedTasks, step_time));
        for (u32 i = 0; i < n; ++i) {
            const u64 s = G::R<u64>(G::R<u64>(obj + offsetof(DelayedTasks, sensors.data)) + 8ull * static_cast<s32>(i));
            if (!SensorPicked(s, 3)) {
                continue;
            }
            picked.push_back(s);
            if (!dry) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(G::Vcall(s, offsetof(SensorFunctions, after_step)))(s, step);
            }
            n = G::R<u32>(obj + offsetof(DelayedTasks, sensors.count));
        }
    }
    if (!dry) {
        G::SpinUnlock(obj + offsetof(DelayedTasks, tasks_lock));
    }
}
void PhysicsLoop(bool dry, std::vector<u64>& picked) {
    const float step = Step();
    if (0.0f >= step) {
        return;
    }
    const u64 manager = G::R<u64>(G::R<u64>(Global(At::Game)) + offsetof(GameState, ai_world));
    const u32 n = G::R<u32>(manager + offsetof(AiManager, entities.count));
    for (u32 i = 0; i != n; ++i) {
        const u64 e = G::R<u64>(G::R<u64>(manager + offsetof(AiManager, entities.data)) + 8ull * static_cast<s32>(i));
        if (G::R<u32>(e + offsetof(AiEntity, enabled)) == 0) {
            continue;
        }
        const u64 info = G::R<u64>(e + offsetof(AiEntity, node));
        const u32 flags = G::R<u32>(info + offsetof(SceneNode, state_flags));
        if (static_cast<s8>(flags) < 0 || ((flags & 0x40) != 0 && G::R<u32>(info + offsetof(SceneNode, children.count)) == 0)) {
            continue;
        }
        picked.push_back(e);
        if (!dry) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(G::Vcall(e, offsetof(AiEntityFunctions, physics_step)))(e, step);
        }
    }
}
/// Ai2PlayerEntityBridgeTick's per-object step (the engine's own): the object's + 0x30 .. + 0x4f from its body's (+ 0x28) + 0x120 ..
/// + 0x14f (two 16-byte rows: + 0x120 -> + 0x30, + 0x140 -> + 0x40). Returns 1 (go on).
u64 PS4_SYSV_ABI BridgeCopy(u64 o, u64) {
    if (const u64 body = G::R<u64>(o + offsetof(BridgeObject, node)); body != 0) {
        bridge_copies.fetch_add(1, std::memory_order_relaxed);
        TLG_C_PATH("a14_bridge_body", "bridge object {:#x} with body {:#x}", o, body);
        G::W<u64>(o + offsetof(BridgeObject, position), G::R<u64>(body + offsetof(SceneNode, position)));
        G::W<u64>(o + offsetof(BridgeObject, position[2]), G::R<u64>(body + offsetof(SceneNode, position[2])));
        G::W<u64>(o + offsetof(BridgeObject, rotation), G::R<u64>(body + offsetof(SceneNode, rotation)));
        G::W<u64>(o + offsetof(BridgeObject, rotation[2]), G::R<u64>(body + offsetof(SceneNode, rotation[2])));
    }
    bridge_objects.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
std::atomic<u64> bridge_checked{0}, bridge_bad{0};
u64 PS4_SYSV_ABI BridgeCheck(u64 o, u64) {
    if (const u64 body = G::R<u64>(o + offsetof(BridgeObject, node)); body != 0) {
        const bool same = G::R<u64>(o + offsetof(BridgeObject, position)) == G::R<u64>(body + offsetof(SceneNode, position)) && G::R<u64>(o + offsetof(BridgeObject, position[2])) == G::R<u64>(body + offsetof(SceneNode, position[2])) &&
                          G::R<u64>(o + offsetof(BridgeObject, rotation)) == G::R<u64>(body + offsetof(SceneNode, rotation)) && G::R<u64>(o + offsetof(BridgeObject, rotation[2])) == G::R<u64>(body + offsetof(SceneNode, rotation[2]));
        (same ? bridge_checked : bridge_bad).fetch_add(1, std::memory_order_relaxed);
    }
    return 1;
}
void BridgeWalk(u64 callback) {
    float step = Step();
    G::ClassLock();
    CallA(At::Gather, G::R<u64>(Global(At::BridgeWalkClassRecord)), callback, reinterpret_cast<u64>(&step));
    G::ClassUnlock();
}

} // namespace

// ---- hooks ----
u64 PS4_SYSV_ABI Manager(u64 cam, u64, u64, u64, u64, u64, u64, u64) {
    // A14 rest part 2 (task CameraManager): shake, controllers' blend, player velocity, mode, camera spring, listener, probes, environment.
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
    // A14 rest part 2 (from task CameraManagerAfterAnimeTick): node copies, the camera animation's next clip, the anim-ext name lists,
    // the camera lock (+ 0x2c0 + 0x90, released by CameraManager).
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
    // A14 rest part 2 (task Ai2PhysicsTick): each active AI entity's slot + 0x68 with the step (when the step is above 0 or NaN).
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
    // A14 rest part 2 (task Ai2PlayerEntityBridgeTick): when the step reaches Number1EMinus05 (or is NaN), the bridge objects' copies of their
    // body's position rows, through the engine's registry walk with our callback under the class lock.
    if (K(At::Number1EMinus05) > Step()) {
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
    const float step = Step();
    if (Verify("sensors")) {
        SensorLists dry{set, true};
        for (int l = 0; l < 2; ++l) {
            for (u32 i = 0; i < G::R<u32>(dry.Base(l) + offsetof(GameArray, count)); ++i) {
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
            same = G::R<u32>(dry.Base(l) + offsetof(GameArray, count)) == dry.list[l].size();
            for (u32 i = 0; same && i < dry.list[l].size(); ++i) {
                same = G::R<u64>(G::R<u64>(dry.Base(l)) + 8ull * i) == dry.list[l][i];
            }
            for (const auto& [s, p] : dry.place[l]) {
                same = same && G::R<s32>(s + (l == 0 ? offsetof(Sensor, active_place) : offsetof(Sensor, inactive_place))) == p;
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
// verify-only: the engine helper ControllerRun (a controller's update) run for the check, its writes to the camera object noted per call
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
    return {{"manager", {{"enabled", true}, {"runs", cam_runs.load()}, {"inits", cam_inits.load()}, {"events", cam_events.load()},
                         {"controller_blends", cam_ctrl_blends.load()}, {"controllers_removed", cam_ctrl_removed.load()}, {"paused", cam_paused.load()},
                         {"mode_switches", cam_mode_switches.load()}, {"springs", cam_springs.load()}, {"probes", cam_probes.load()},
                         {"probes_removed", cam_probes_removed.load()}, {"records", cam_records.load()}}},
            {"after", {{"enabled", true}, {"runs", after_runs.load()}, {"controller_updates", after_ctrl.load()}, {"clip_done", after_clip_done.load()},
                       {"cam_anim_next", after_next.load()}, {"anim_reset", after_reset.load()},
                       {"lock_waits", after_lock_waits.load()}, {"lock_long_waits", after_lock_long_waits.load()}, {"lock_wait_us_max", after_lock_wait_us_max.load()}}},
            {"physics", {{"enabled", true}, {"runs", physics_runs.load()}, {"calls", physics_calls.load()}}},
            {"bridge", {{"enabled", true}, {"runs", bridge_runs.load()}, {"objects", bridge_objects.load()}, {"copies", bridge_copies.load()}, {"checked", bridge_checked.load()},
                        {"bad", bridge_bad.load()}}},
            {"sensors", {{"enabled", true},
                         {"runs", {sensor_runs[0].load(), sensor_runs[1].load(), sensor_runs[2].load(), sensor_runs[3].load()}},
                         {"calls", {sensor_calls[0].load(), sensor_calls[1].load(), sensor_calls[2].load(), sensor_calls[3].load()}}}},
            {"verify", verify}};
}

} // namespace Core::NativeCamera
