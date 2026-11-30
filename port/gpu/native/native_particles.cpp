// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17g: particle tasks done by our code. Written from the engine's code read in Ghidra (asm and decompile side by
// side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_PARTICLES=1, per part with TLG_PARTICLES_OFF=sim,colsim.

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <bit>
#include <chrono>
#include <cstdio>
#include <utility>
#include <immintrin.h>
#include <string_view>
#include <nlohmann/json.hpp>

#include "native/native_guest.h"
#include "native/native_particles.h"

namespace Core::NativeParticles {
using namespace Core::NativeGuest;
namespace {

bool Off(const char* part) {
    static const char* legacy = std::getenv("TLG_LEGACY_ENGINE_PARTICLES");
    static const char* parts = std::getenv("TLG_PARTICLES_OFF");
    return (legacy != nullptr && legacy[0] == '1') || (parts != nullptr && std::strstr(parts, part) != nullptr);
}

float FrameTime() {
    return R<float>(R<u64>(Global(App)) + 0x19c);
}

std::atomic<u64> sim_runs[2]{}, sim_listed[2]{}, sim_emitters[2]{}, sim_finished[2]{};

/// A name's reference count (name table + 0x10).
void NameRef(u32 id) {
    std::atomic_ref<s32>(*reinterpret_cast<s32*>(Global(NameTableAt) + 0x20ull * id + 0x10)).fetch_add(1);
}

/// An emitter that finished: the "finished" event (vtable 0x026ea9a0; + 0xc the event name 0x069a25ec, + 0x10 the emitter's name, + 0x14
/// name 0) posted to the event queue (App + 0xd0), made with the default allocator as the engine does (the thread's allocator slot is left
/// at the default when it was empty); then the emitter is stopped.
void PostFinished(u64 e) {
    const u32 event_name = R<u32>(Global(0x069a25ec));
    NameRef(event_name);
    const u32 emitter_name = R<u32>(e + 0xc);
    NameRef(emitter_name);
    NameRef(0);
    const u64 queue = R<u64>(R<u64>(Global(App)) + 0xd0);
    const u64 tcb = GuestTcb();
    const u64 fallback = R<u64>(Global(0x069ac2c0));
    u64 saved = R<u64>(tcb - 0x40);
    if (saved == 0) {
        W<u64>(tcb - 0x40, fallback);
        saved = fallback;
    }
    W<u64>(tcb - 0x40, fallback);
    const u64 ev = CallA(0x024bd918, u64{0x18}); // operator new
    W<u32>(ev + 8, 0);
    NameRef(event_name);
    W<u32>(ev + 0xc, event_name);
    NameRef(emitter_name);
    W<u32>(ev + 0x10, emitter_name);
    NameRef(0);
    W<u32>(ev + 0x14, 0);
    W<u64>(ev, Global(0x026ea9a0));
    CallA(0x01d2c2b0, queue, ev);
    if (const u32 refs = R<u32>(ev + 8); refs == 0 || refs == 0xdeadc0deu) {
        VcallVoid(ev, 8); // nobody kept it
    }
    W<u64>(tcb - 0x40, saved);
    CallA(0x01f708c0, e, u64{1});
    NameUnref(emitter_name);
    NameUnref(event_name);
}

/// The engine's 0x01d9c1e0: manager + 0x58 = |dt| >= [0x024f19a4]; with time running, the emitter list (+ 0x238) walked.
u64 Sim(u32 collision) {
    if (Off(collision != 0 ? "colsim" : "sim")) {
        return 0;
    }
    sim_runs[collision].fetch_add(1, std::memory_order_relaxed);
    const float dt = FrameTime();
    const u64 particles = R<u64>(R<u64>(Global(App)) + 0xf0);
    const u64 manager = R<u64>(particles);
    const bool running = std::fabs(dt) >= R<float>(Global(0x024f19a4));
    W<u32>(manager + 0x58, running ? 1u : 0u);
    if (!running) {
        return 1ull << 63;
    }
    for (u64 e = R<u64>(particles + 0x28); e != 0; e = R<u64>(e + 0x238)) {
        sim_listed[collision].fetch_add(1, std::memory_order_relaxed);
        if ((R<u8>(e + 0x32c) & 2) == 0 || (R<u8>(e + 0x24) & 1) == 0 || (R<u64>(e + 0x308) != 0 ? 1u : 0u) != collision) {
            continue;
        }
        sim_emitters[collision].fetch_add(1, std::memory_order_relaxed);
        const u32 alive = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, float)>(Global(0x01f71d50))(R<u64>(e + 0x318), e, dt));
        if (alive == 0) {
            sim_finished[collision].fetch_add(1, std::memory_order_relaxed);
            PostFinished(e);
        }
    }
    return 1ull << 63;
}

std::atomic<u64> gen_runs{0}, gen_commands{0}, gen_jobs{0};

/// The Trico particle manager ([0x06832568] + 0xa8).
u64 TricoParticles() {
    return R<u64>(R<u64>(Global(0x06832568)) + 0xa8);
}

/// The engine's 0x019ebb80 (rdi manager, esi mode): the command ring (+ 0x21c0, 2048 entries { counted object, op }, read + 0xa1c0,
/// write + 0xa1c4, spin lock + 0xa1c8) drained: for each Trico particle object (class 0x06889730) op 0 ends it (vtable + 0xc0 with 1, its
/// + 0x290 reference dropped), other ops refresh it (vtable + 0x98) when + 0x27c bit 3 and + 0x277 bit 5. Then, when no generation is in
/// flight (+ 0x2158 == 0), this frame's step (dt * [0x02714170]) is handed to jobs (0x019ec1b0) of 32 emitters each over the array + 0x58
/// under its lock; + 0x2154 says whether a step runs, + 0x2158 = 2 while the jobs are out.
void Gen(u64 m, u32 mode) {
    u64 held = 0;
    for (;;) {
        SpinLock(m + 0xa1c8);
        const u32 read = R<u32>(m + 0xa1c0);
        if (read == R<u32>(m + 0xa1c4)) {
            SpinUnlock(m + 0xa1c8);
            break;
        }
        const u64 slot = m + 0x21c0 + 0x10ull * (read & 0x7ff);
        const u64 o = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).load();
        if (o != held) {
            AddRef(o);
            Release(held);
        }
        held = o;
        const s32 op = R<s32>(slot + 8);
        W<u32>(m + 0xa1c0, read + 1);
        if (const u64 s = R<u64>(slot); s != 0) {
            W<u64>(slot, 0);
            Release(s);
        }
        SpinUnlock(m + 0xa1c8);
        if (held == 0 || !IsClass(held, 0x06889730)) {
            continue;
        }
        gen_commands.fetch_add(1, std::memory_order_relaxed);
        if (op == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(held, 0xc0))(held, 1); // esi = 1 (asm; the decompile hides it)
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(held + 0x290)).exchange(0));
        } else if ((R<u8>(held + 0x27c) & 8) != 0 && (R<u8>(held + 0x277) & 0x20) != 0) {
            VcallVoid(held, 0x98);
        }
    }
    if (held != 0) {
        Release(held);
    }
    if (R<u32>(m + 0x2158) != 0) {
        return;
    }
    W<u32>(m + 0x2158, 1);
    const float step = R<float>(Global(0x02714170)) * FrameTime();
    const bool still = std::fabs(step) < R<float>(Global(0x024eff6c));
    W<u32>(m + 0x2154, still ? 0u : 1u);
    if (still) {
        W<u32>(m + 0x2158, 0);
        return;
    }
    const u64 emitters = m + 0x58;
    ArrayLock(emitters);
    u32 left = R<u32>(m + 0x60), first = 0;
    while (left != 0) {
        const u32 n = left < 0x20 ? left : 0x20;
        Job(Global(0x019ec1b0), 0x20, 0x026dd2b8, [&](u64 job) {
            W<u64>(job + 0x40, emitters);
            W<u32>(job + 0x48, first);
            W<u32>(job + 0x4c, first + n);
            W<float>(job + 0x50, step);
            W<u32>(job + 0x54, mode);
        });
        gen_jobs.fetch_add(1, std::memory_order_relaxed);
        left -= n;
        first += n;
    }
    ArrayUnlock(emitters);
    W<u32>(m + 0x2158, 2);
}

std::atomic<u64> prep_runs{0}, prep_particles{0};

/// A render slot reset for the coming frame when it is in use (+ 0x40 is 1 or 2): + 0x48 = 0, + 0x80 bit 1 set.
void ResetSlot(u64 slot) {
    if (R<u32>(slot + 0x40) - 1 <= 1) {
        W<u32>(slot + 0x48, 0);
        W<u8>(slot + 0x80, R<u8>(slot + 0x80) | 2);
    }
}
/// Entry `k` of a buffer's slot list (+ 0x60, count + 0x68), the engine's "none" object (App + 0x38 -> + 0x20) as 0; 0 past the end.
u64 SlotOf(u64 buffer, u32 k) {
    if (k >= R<u32>(buffer + 0x68)) {
        return 0;
    }
    const u64 s = R<u64>(R<u64>(buffer + 0x60) + 8ull * k);
    return s == R<u64>(R<u64>(R<u64>(Global(App)) + 0x38) + 0x20) ? 0 : s;
}

/// The engine's 0x019ef060 (rdi = the Trico particle manager): the generic particle buffers flip (+ 0x54) and the new front's render
/// slots are reset; the global particle lists (0x069aeb00, index 0x069aeaf8) flip and the new one is emptied; the generic manager's
/// pending lists are cleared under its lock; then, when a step runs (+ 0x2154), every visible Trico particle prepares itself
/// (0x019ffc90) against the buffers and up to five slots; three per-frame lists are emptied.
void Prepare(u64 t) {
    const u64 m = R<u64>(R<u64>(R<u64>(Global(App)) + 0xf0));
    if (m == 0) {
        return;
    }
    if (R<u32>(m + 0x58) != 0) {
        const s32 front = R<s32>(m + 0x54) ^ 1;
        W<s32>(m + 0x54, front);
        for (const u64 b : {R<u64>(m + 8ull * front), R<u64>(m + 0x10 + 8ull * R<s32>(m + 0x54))}) {
            ResetSlot(R<u64>(b + 0x48));
            if (const u64 s = R<u64>(b + 0x50); s != 0) {
                ResetSlot(s);
            }
            if (const u64 s = R<u64>(b + 0x58); s != 0) {
                ResetSlot(s);
            }
        }
        for (u32 k = 0; k < 5; ++k) {
            ResetSlot(SlotOf(R<u64>(m + 8ull * R<s32>(m + 0x54)), k)); // the engine reads + 0x40 of a missing slot too (never seen)
        }
    }
    const u32 which = R<u32>(Global(0x069aeaf8)) ^ 1;
    W<u32>(Global(0x069aeaf8), which);
    ArrayLock(R<u64>(Global(0x069aeb00) + 8ull * which)); // 0x019efc40
    const u64 list = R<u64>(Global(0x069aeb00) + 8ull * R<u32>(Global(0x069aeaf8)));
    for (u32 i = 0; i < R<u32>(list + 8); ++i) {
        const u64 slot = R<u64>(list) + 0x18ull * i; // 24-byte entries, a counted object first
        if (const u64 o = R<u64>(slot); o != 0) {
            W<u64>(slot, 0);
            Release(o);
        }
    }
    W<u32>(list + 8, 0);
    W<u32>(Global(0x069aeaf0) + 4ull * R<u32>(Global(0x069aeaf8)), 0);
    ArrayUnlock(R<u64>(Global(0x069aeb00) + 8ull * R<u32>(Global(0x069aeaf8))));
    SpinLock(m + 0x50);
    for (u32 i = 0; i < R<u32>(m + 0x28); ++i) {
        CallA(0x019efd70, R<u64>(m + 0x20) + 0x50ull * i); // each pending entry (0x50 bytes) finished
    }
    ShrinkToNothing(m + 0x20);
    ReleaseAllAndShrink(m + 0x38);
    SpinUnlock(m + 0x50);
    W<u32>(t + 0xa1d0, 0);
    if (R<u32>(t + 0x2154) != 0) {
        const u64 particles = t + 0x40;
        ArrayLock(particles); // 0x019f0190
        const u32 n = R<u32>(t + 0x48);
        if (n != 0) {
            // the two buffers held for a moment (the engine takes and drops a reference on each)
            const u64 back = R<u64>(m + 8ull * R<s32>(m + 0x54));
            AddRef(back);
            Release(back);
            const u64 front = R<u64>(m + 0x10 + 8ull * R<s32>(m + 0x54));
            AddRef(front);
            Release(front);
            struct alignas(16) {
                u32 one;
                u32 pad[3];
                u64 slots[10]; // five 16-byte slots, the pointer first
            } view{};
            view.one = 1;
            const u32 count = R<u32>(back + 0x68);
            for (u32 k = 0; k < count && k < 5; ++k) {
                view.slots[2 * k] = SlotOf(back, k);
            }
            const u64 global = R<u64>(Global(0x069aeb00) + 8ull * R<u32>(Global(0x069aeaf8)));
            ArrayLock(global);
            for (u32 i = 0; i != n; ++i) {
                const u64 p = R<u64>(R<u64>(particles) + 8ull * i);
                const u64 body = R<u64>(p + 0x28);
                if (body == 0 || (R<u8>(body + 0x274) & 2) == 0 || (R<u8>(body + 0x24) & 1) == 0) {
                    continue;
                }
                CallA(0x019ffc90, p, R<u32>(p + 0x1f0) != 0 ? front : back, reinterpret_cast<u64>(&view), global,
                      reinterpret_cast<u64>(&view.slots[0]));
                prep_particles.fetch_add(1, std::memory_order_relaxed);
            }
            ArrayUnlock(global);
        }
        ArrayUnlock(particles);
    }
    for (const u32 at : {0x2160u, 0x2178u, 0x2190u}) {
        ArrayReleaseAll(t + at);
    }
}

} // namespace

namespace {
std::atomic<u64> pp_runs{0}, pp_emitters{0}, pp_started{0}, pp_commands{0}, pp_alloc{0}, pp_restart{0}, pp_fail{0};

/// A block from the thread's allocator (made the default one when empty; vtable + 0x20, 32-byte aligned), or the C library with the
/// engine's block header when there is no allocator at all; 0 for size 0 or on failure.
u64 ThreadBlock(u32 size) {
    if (size == 0) {
        return 0;
    }
    const u64 tcb = GuestTcb();
    u64 a = R<u64>(tcb - 0x40);
    if (a == 0) {
        a = AllocatorAt(0);
        W<u64>(tcb - 0x40, a);
    }
    if (a != 0) {
        return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, 0x20))(a, size, 0x20, 1);
    }
    const u64 p = CallA(0x024bdc18, u64{size} + 0x10);
    if (p == 0) {
        return 0;
    }
    W<u8>(p, 0xc);
    W<u8>(p + 1, 0);
    W<u16>(p + 2, 0);
    W<u32>(p + 4, size);
    W<u32>(p + 8, size + 0x10);
    return p + 0x10;
}
/// vtable + 0x28 of the emitter (attach a part) under the world write lock.
void EmitterAttach(u64 e, u64 part) {
    CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(e, 0x28))(e, part);
    WorldWriteUnlock();
}
/// The free-slot chain of the particle array (0x50 bytes each, next index at + 0x44, -1 ends it).
void ParticleChain(u64 a, u32 count) {
    u32 i = 0;
    for (; i + 1 < count; ++i) {
        W<s32>(a + 0x50ull * i + 0x44, static_cast<s32>(i + 1));
    }
    W<s32>(a + 0x50ull * i + 0x44, -1);
}
/// The batch holder (0x90 bytes, + 0x88 the default of class [069a14c8]) made for an emitter whose flags ask for one (+ 0x248 bit 0x40).
void BatchHolder(u64 e, u64 sys) {
    const u64 o = CallA(0x024bd918, u64{0x90});
    W<u64>(o + 0x80, 0);
    W<u64>(o + 0x88, 0);
    W<u64>(sys + 0x98, o);
    const u64 part = ClassDefault(0x069a14c8);
    W<u64>(o + 0x88, part);
    EmitterAttach(e, part);
    const u64 shape = R<u64>(e + 0x310);
    W<u32>(shape + 0x20, R<u32>(shape + 0x20) | 0x40);
}
/// The emitter's draw part: batch "<name>_btch" (class [069b1080]) given material "<name>_mtrl" (class [069a3998]) and handed to the
/// draw manager (+ 0x320, 0x01dfb730); false when either is missing or the manager already has one.
bool EmitterDraw(u64 e) {
    const u64 mgr = R<u64>(e + 0x320);
    if (R<u64>(mgr + 0x28) != 0) {
        return false;
    }
    const char* name = NameTextOf(R<u32>(e + 0xc));
    const auto find = [&](const char* suffix, u64 class_global) {
        char text[0x1000];
        std::snprintf(text, sizeof(text), "%s%s", name, suffix);
        u32 id = 0;
        if (text[0] != 0) {
            id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
        }
        u32 key = id;
        const u64 o = CallA(0x01d8ed90, R<u64>(Global(ClassTable)), R<u64>(Global(class_global)), reinterpret_cast<u64>(&key), u64{0});
        return std::pair{o, id};
    };
    const auto [batch, batch_id] = find("_btch", 0x069b1080);
    AddRef(batch);
    NameUnref(batch_id);
    if (batch == 0) {
        return false;
    }
    const auto [material, material_id] = find("_mtrl", 0x069a3998);
    NameUnref(material_id);
    bool ok = false;
    if (material != 0) {
        SwapRef(batch + 0x50, material);
        W<u64>(batch + 0x58, 3);
        W<u32>(batch + 0x60, 0);
        u64 list = batch;
        CallA(0x01dfb730, mgr, u64{0}, reinterpret_cast<u64>(&list), u64{1}, u64{0}, u64{0}, u64{0}, u64{0});
        W<u8>(mgr + 0x38, R<u8>(mgr + 0x38) | 1);
        CallA(0x01f70450, mgr, e);
        EmitterAttach(e, mgr);
        ok = true;
    }
    Release(batch);
    return ok;
}
/// Command 1: the particle system's arrays sized from the emission rate (particles, 0x50 each; 0x30 each; colours when the emitter has
/// a colour curve (+ 0x300), 0x70 each; sizes when it has a size curve (+ 0x2f8), 4 + 8 each), its counters reset, then the draw part.
void EmitterAllocate(u64 e) {
    const u64 sys = R<u64>(e + 0x318);
    if (R<u64>(sys + 0x28) != 0 || R<u64>(sys + 0x38) != 0) {
        return;
    }
    const u32 flags = R<u32>(e + 0x248);
    const float rate = R<float>(e + 0x24c), cap = R<float>(e + 0x254);
    float life = R<float>(Global(0x024f199c));
    if ((flags & 2) == 0) {
        life = R<float>(Global(0x024f19a0));
        if ((flags & 0x100) == 0) {
            life = R<float>(e + 0x26c) + R<float>(e + 0x268);
            if ((flags & 1) == 0) {
                life = life < cap ? life : cap;
            }
        }
    }
    const float want = life * rate;
    if (!(want >= R<float>(Global(0x024f199c)))) {
        return;
    }
    u32 n = static_cast<u32>(_mm_cvttss_si64(_mm_set_ss(std::ceil(want))));
    n = n >= 10000 ? 10000 : n;
    const u64 a = ThreadBlock(n * 0x50);
    W<u64>(sys + 0x38, a);
    if (a == 0) {
        return;
    }
    const u64 b = ThreadBlock(n * 0x30);
    W<u64>(sys + 0x40, b);
    if (b == 0) {
        FreeBlock(a);
        W<u64>(sys + 0x38, 0);
        return;
    }
    W<u64>(sys + 0xac, 0xffffffffull);
    ParticleChain(a, n);
    if (R<u64>(sys + 0x48) == 0 && R<u64>(e + 0x300) != 0) {
        W<u64>(sys + 0x48, ThreadBlock(n * 0x70));
    }
    if (R<u64>(sys + 0x88) == 0 && R<u64>(e + 0x2f8) != 0) {
        const u64 d = ThreadBlock(n * 4);
        W<u64>(sys + 0x88, d);
        if (d != 0) {
            const u64 f = ThreadBlock(n * 8);
            W<u64>(sys + 0x90, f);
            if (f == 0) {
                FreeBlock(d);
                W<u64>(sys + 0x88, 0);
            }
        }
    }
    if ((flags & 0x40) != 0 && R<u64>(sys + 0x98) == 0) {
        BatchHolder(e, sys);
    }
    W<u32>(sys + 0xa0, 0);
    W<u32>(sys + 0xa4, n);
    W<u32>(sys + 0xa8, 0);
    W<float>(sys + 0xb4, 1.f);
    W<u32>(sys + 0xb8, 0);
    W<float>(sys + 0xbc, cap);
    AddRef(sys);
    EmitterAttach(e, sys);
    pp_alloc.fetch_add(1, std::memory_order_relaxed);
    if (EmitterDraw(e)) {
        W<u32>(e + 0x32c, 3);
    } else {
        pp_fail.fetch_add(1, std::memory_order_relaxed);
        CallA(0x01f70cf0, R<u64>(e + 0x318));
    }
}
/// Command 5: a running system restarted (free chain rebuilt, counters reset) and its draw part's batch rewound.
void EmitterRestart(u64 e) {
    pp_restart.fetch_add(1, std::memory_order_relaxed);
    const u64 sys = R<u64>(e + 0x318);
    if (const u64 a = R<u64>(sys + 0x38); a != 0) {
        W<u64>(sys + 0xac, 0xffffffffull);
        ParticleChain(a, R<u32>(sys + 0xa4));
        W<u32>(sys + 0x68, 0);
        if (R<u64>(sys + 0x98) == 0 && (R<u32>(e + 0x248) & 0x40) != 0) {
            BatchHolder(e, sys);
        }
        W<u32>(sys + 0xa0, 0);
        W<u32>(sys + 0xa8, 0);
        W<u64>(sys + 0xb4, 0);
        W<u32>(sys + 0xbc, R<u32>(e + 0x254));
    }
    const u64 mgr = R<u64>(e + 0x320);
    const u64 batch = R<u64>(R<u64>(mgr + 0x68));
    AddRef(batch);
    W<u64>(batch + 0x5c, 0);
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + 0x80)).exchange(0));
    W<u8>(mgr + 0x38, R<u8>(mgr + 0x38) | 1);
    CallA(0x01f70450, mgr, e);
    Release(batch);
}
/// The emitter's shape part (default of class [06af64e0]) set when its flags ask for one and none is set.
void EmitterShape(u64 e) {
    if (R<u64>(e + 0x310) == 0 && (R<u8>(e + 0x248) & 0x40) != 0) {
        SwapRef(e + 0x310, ClassDefault(0x06af64e0));
    }
}
} // namespace

u64 PS4_SYSV_ABI ProcTick(u64 proc, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("genproc")) {
        return 0;
    }
    pp_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. the emitter lists settled under the owner's mutex and the live array's lock
    CallA(MutexLock, proc + 8);
    W<u32>(proc + 0x10, 1);
    ArrayLock(proc + 0x30);
    Settle(proc, ListSet{0x18, 0x20, 0x28, 0x30, 0x4c, 0x238}, [](u64 node) { Release(node); }, [](u64) {});
    W<u32>(proc + 0x48, R<u32>(proc + 0x38));
    ArrayUnlock(proc + 0x30);
    W<u32>(proc + 0x10, 0);
    CallA(MutexUnlock, proc + 8);
    // 2. every live emitter: started once (system + draw manager), curve changes, then its command (+ 0x328)
    for (u64 e = R<u64>(proc + 0x28); e != 0; e = R<u64>(e + 0x238)) {
        pp_emitters.fetch_add(1, std::memory_order_relaxed);
        if ((R<u8>(e + 0x32c) & 1) == 0) {
            W<u8>(e + 0x24, R<u8>(e + 0x24) & 0xef);
            const u64 sys = ClassDefault(0x06af64d8);
            AddRef(sys);
            const u64 mgr = ClassDefault(0x06af6120);
            bool ok = false;
            if (mgr != 0) {
                AddRef(mgr);
                if (sys != 0) {
                    SwapRef(e + 0x318, sys);
                    SwapRef(e + 0x320, mgr);
                    if ((R<u8>(e + 0x248) & 8) != 0) {
                        W<u32>(e + 0x328, 1);
                    }
                    ok = true;
                    W<u32>(e + 0x32c, 1);
                }
                Release(mgr);
            }
            Release(sys);
            if (!ok) {
                continue;
            }
            pp_started.fetch_add(1, std::memory_order_relaxed);
        }
        if ((R<u8>(e + 0x24) & 1) == 0) {
            continue;
        }
        u32 changed = R<u32>(e + 0x20);
        W<u32>(e + 0x20, changed & ~0x30u);
        for (const u32 at : {0x2f8u, 0x300u, 0x308u}) {
            if (const u64 c = R<u64>(e + at); c != 0) {
                const u32 v = R<u32>(c + 0x20);
                changed |= v;
                W<u32>(c + 0x20, v & ~0x30u);
            }
        }
        if ((changed & 0x30) != 0 && (R<u32>(e + 0x32c) & 2) != 0) {
            if ((changed & 0x20) != 0 && R<u64>(e + 0x320) != 0) {
                CallA(0x01f70450, R<u64>(e + 0x320), e);
            }
            if ((changed & 0x10) != 0) {
                CallA(0x01f708c0, e, u64{1});
                W<u32>(e + 0x328, 1);
            }
        }
        if ((R<u8>(e + 0x24) & 1) == 0) {
            continue;
        }
        const u64 cmd = R<u64>(e + 0x328);
        const u32 state = static_cast<u32>(cmd >> 32);
        pp_commands.fetch_add(static_cast<u32>(cmd) != 0 ? 1 : 0, std::memory_order_relaxed);
        switch (static_cast<u32>(cmd)) {
        case 1:
            if ((state & 2) == 0) {
                EmitterShape(e);
                EmitterAllocate(e);
            }
            break;
        case 2:
            if ((state & 2) != 0) {
                W<u32>(e + 0x32c, state | 0xc);
            }
            break;
        case 3:
            if ((state & 2) != 0) {
                W<u32>(e + 0x32c, state & ~0xcu);
            }
            break;
        case 5:
            if ((state & 2) != 0) {
                W<u32>(e + 0x32c, state & ~0xcu);
                EmitterShape(e);
                EmitterRestart(e);
            }
            break;
        case 6:
            if ((state & 2) != 0) {
                W<u32>(e + 0x32c, (state & ~0xcu) | 4);
            }
            break;
        case 7:
            CallA(0x01f708c0, e, u64{1});
            break;
        default:
            break;
        }
        W<u32>(e + 0x328, 0);
    }
    // 3. running systems stepped (0x01f71470) when the owner asks for it
    if (R<u32>(R<u64>(proc) + 0x58) != 0) {
        for (u64 e = R<u64>(proc + 0x28); e != 0; e = R<u64>(e + 0x238)) {
            if ((R<u8>(e + 0x32c) & 2) != 0 && (R<u8>(e + 0x24) & 1) != 0) {
                CallA(0x01f71470, R<u64>(e + 0x318), e);
            }
        }
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> tp_ns{0}, tp_runs{0}, tp_events{0}, tp_slots{0}, tp_dropped{0}, tp_setups{0}, tp_running{0}, tp_overflow{0};

float Kf(u64 ghidra) {
    return R<float>(Global(ghidra));
}
/// The engine's length from a squared length: rsqrtss plus one Newton step, 0 for a zero input.
float NewtonLength(float sq) {
    const float y = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
    const float a = (y * y) * sq + Kf(0x024eff58);
    const float b = (y * Kf(0x024eff5c)) * sq;
    return sq == Kf(0x024eff64) ? 0.f : a * b;
}
/// A name-keyed group (hash of 0x400 chains at + 0x90: {u32 key, u32 key, value, next}) of the manager: its array, or 0.
u64 GroupOf(u64 table, u32 id) {
    for (u64 n = R<u64>(table + 0x90 + 8ull * (id & 0x3ff)); n != 0; n = R<u64>(n + 0x10)) {
        if (R<u32>(n) == id && R<u32>(n + 4) == id) {
            return R<u64>(n + 8);
        }
    }
    return 0;
}
template <class F>
void EachInGroup(u64 table, u32 id, F f) {
    if (id == 0) {
        return;
    }
    if (const u64 a = GroupOf(table, id); a != 0) {
        for (u32 k = 0, n = R<u32>(a + 8); k != n; ++k) {
            f(R<u64>(R<u64>(a) + 8ull * k));
        }
    }
}
void VcallArg(u64 o, u32 slot, u64 arg) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, slot))(o, arg);
}
u32 VcallU32(u64 o, u32 slot) {
    return static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(o, slot))(o));
}
/// A particle registered in the effect manager's group of its name (+ 0x270): pushed to the group's array, or a new array and chain node
/// (from the manager's node pool: free list + 0x2098, blocks + 0x2090, per block + 0x20a0, node size + 0x20a4, count + 0x20a8).
void GroupAdd(u64 m, u32 id, u64 p) {
    const u64 bucket = m + 0x90 + 8ull * (id & 0x3ff);
    for (u64 n = R<u64>(bucket); n != 0; n = R<u64>(n + 0x10)) {
        if (R<u32>(n) == id && R<u32>(n + 4) == id) {
            ArrayPush8(R<u64>(n + 8), p);
            return;
        }
    }
    const u64 a = CallA(0x024bd918, u64{0x18});
    W<u64>(a, 0);
    W<u64>(a + 8, 0);
    W<u32>(a + 0x10, ThreadAllocatorIndex());
    W<u32>(a + 0x14, 0);
    ArrayPush8(a, p);
    for (u64 n = R<u64>(bucket); n != 0; n = R<u64>(n + 0x10)) {
        if (R<u32>(n) == id && R<u32>(n + 4) == id) {
            W<u64>(n + 8, a);
            return;
        }
    }
    u64 node = R<u64>(m + 0x2098), link;
    if (node != 0) {
        link = node + 0x10;
        W<u64>(m + 0x2098, R<u64>(node + 0x10));
    } else {
        const u32 bytes = R<u32>(m + 0x20a0) * R<u32>(m + 0x20a4);
        u64 block = CallA(0x024bdc18, u64{bytes + 0x20u});
        if (block != 0) {
            W<u8>(block, 0xc);
            W<u8>(block + 1, 0);
            W<u16>(block + 2, 0);
            W<u32>(block + 4, bytes + 0x10);
            W<u32>(block + 8, bytes + 0x20);
            block += 0x10;
        }
        W<u64>(block + 8, R<u64>(m + 0x2090));
        W<u64>(m + 0x2090, block);
        node = block + 0x10;
        W<u64>(block, node);
        const u32 per = R<u32>(m + 0x20a0);
        if (per != 0) {
            u32 last = 0;
            if (per != 1) {
                u32 k = 0;
                do {
                    const u32 size = R<u32>(m + 0x20a4);
                    W<u64>(node + u64{k * size} + 0x10, node + u64{(k + 1) * size});
                    ++k;
                } while (k < R<u32>(m + 0x20a0) - 1);
                last = R<u32>(m + 0x20a0) - 1;
            }
            W<u64>(node + 0x18ull * last + 0x10, 0);
        }
        W<u64>(m + 0x2098, node);
        W<u64>(m + 0x2098, R<u64>(node + 0x10));
        link = node + 0x10;
    }
    W<u32>(node, id);
    W<u32>(node + 4, id);
    W<u64>(node + 8, a);
    W<u64>(link, R<u64>(bucket));
    W<u64>(bucket, node);
    W<u32>(m + 0x20a8, R<u32>(m + 0x20a8) + 1);
}
/// First frames of a Trico particle (at most 30 per frame): old owner parts dropped, its owner component found up the parent chain, its
/// group joined, the effect started (vtable + 0x68 of + 0x258), and its rotation mirrored when the owner is flipped.
void TricoSetup(u64 p) {
    W<u8>(p + 0x20, R<u8>(p + 0x20) & 0xcf);
    if (R<u64>(p + 0x268) != 0) {
        for (;;) {
            u32 next = 0;
            const u64 c = NextComponent(p, 0x069f2f38, next);
            if (c == 0) {
                break;
            }
            Expire(c);
        }
        const u64 x = R<u64>(p + 0x268);
        W<u32>(x + 0x34, R<u32>(x + 0x34) & ~0x2000u);
        CallA(0x01e6f300, R<u64>(R<u64>(Global(App)) + 0x108));
        VcallArg(p, 0x28, R<u64>(p + 0x268));
        WorldWriteUnlock();
    }
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(p + 0x290)).exchange(0));
    for (u64 n = R<u64>(p + 0x38); n != 0 && R<u64>(n + 0x38) != 0; n = R<u64>(n + 0x38)) {
        if (!IsClass(R<u64>(n + 0x38), 0x069b1a20)) {
            break;
        }
        u32 next = 0;
        if (const u64 c = NextComponent(n, 0x06843fa0, next); c != 0) {
            SwapRef(p + 0x290, R<u64>(c + 0x28));
            break;
        }
    }
    if ((R<u8>(p + 0x27c) & 8) != 0 && R<u32>(p + 0x3a0) == 0) {
        VcallVoid(p, 0x50);
    }
    if (R<u64>(p + 0x258) == 0) {
        return;
    }
    if (const u64 m = R<u64>(R<u64>(Global(0x06832568)) + 0xa8); m != 0) {
        if (const u32 id = R<u32>(p + 0x270); id != 0) {
            GroupAdd(m, id, p);
        }
    }
    VcallVoid(R<u64>(p + 0x258), 0x68);
    W<u8>(p + 0x277, R<u8>(p + 0x277) | 0x20);
    if ((R<u8>(p + 0x280) & 1) != 0) {
        W<u8>(p + 0x25, R<u8>(p + 0x25) | 8);
    }
    const u64 n = R<u64>(p + 0x38);
    if (n == 0) {
        return;
    }
    bool flipped = 0.f > R<float>(n + 0x108);
    if (!flipped) {
        const u64 n2 = R<u64>(n + 0x38);
        flipped = n2 != 0 && 0.f > R<float>(n2 + 0x108);
    }
    if (!flipped) {
        return;
    }
    alignas(16) float euler[4]{}, q[4]{};
    CallA(0x0131dfb0, reinterpret_cast<u64>(euler), p + 0x110);
    euler[1] = std::bit_cast<float>(std::bit_cast<u32>(euler[1]) ^ 0x80000000u);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float)>(Global(0x01275af0))(reinterpret_cast<u64>(q), euler[0], euler[1], euler[2]);
    bool differs = false;
    for (u32 k = 0; k < 4; ++k) {
        differs = differs || Differs(R<float>(p + 0x110 + 4 * k), q[k]);
    }
    if (differs) {
        std::memcpy(reinterpret_cast<void*>(p + 0x110), q, 16);
        W<u8>(p + 0x20, R<u8>(p + 0x20) | 1);
    }
}
/// A Trico particle's frame: vtable + 0xe0, its timed end (+ 0x484 .. + 0x494), 0x01d1c3b0 under the world read lock, its velocity
/// (+ 0x440), the camera-distance fade (+ 0x4b4, state + 0x4bc) and the speed-driven start / stop (mode + 0x478).
void TricoRun(u64 p, float dt) {
    VcallVoid(p, 0xe0);
    if (R<u32>(p + 0x494) != 0 && !(Kf(0x024eff48) > R<float>(p + 0x484)) && R<u32>(p + 0x4bc) != 2) {
        const float end = R<float>(p + 0x484);
        const float t = dt + R<float>(p + 0x48c);
        W<float>(p + 0x48c, t);
        if (R<u32>(p + 0x490) != 0) {
            const float at = R<float>(p + 0x488);
            if (!(0.f > at) && t >= at) {
                CallA(0x019d0390, p);
                W<u32>(p + 0x48c, 0);
            }
        } else if (t >= end) {
            CallA(0x019d0390, p);
            W<u64>(p + 0x48c, 0x100000000ull);
        }
    }
    const u64 world = R<u64>(R<u64>(Global(App)) + 0x108);
    WorldReadLock(world);
    CallA(0x01d1c3b0, p);
    WorldReadUnlock(R<u64>(R<u64>(Global(App)) + 0x108));
    const float x = R<float>(p + 0x120), y = R<float>(p + 0x124), z = R<float>(p + 0x128);
    const u32 w = R<u32>(p + 0x12c);
    const float vx = x - R<float>(p + 0x450), vz = z - R<float>(p + 0x458), vy = y - R<float>(p + 0x454);
    W<float>(p + 0x440, vx);
    W<float>(p + 0x444, vy);
    W<float>(p + 0x448, vz);
    W<u32>(p + 0x44c, w);
    W<float>(p + 0x450, x);
    W<float>(p + 0x454, y);
    W<float>(p + 0x458, z);
    W<u32>(p + 0x45c, w);
    if ((R<u8>(p + 0x27c) & 8) != 0) {
        float r = R<float>(p + 0x4b8);
        if (0.f >= r) {
            r = R<float>(p + 0x4b0);
        }
        const u64 m = R<u64>(R<u64>(Global(0x06832568)) + 0xa8);
        const u64 cam = m != 0 ? m + 0x20f0 : Global(0x0688a0b0);
        if (const u32 state = R<u32>(p + 0x4bc); state <= 3) {
            const float dx = x - R<float>(cam + 0x30), dz = z - R<float>(cam + 0x38), dy = R<float>(p + 0x124) - R<float>(cam + 0x34);
            const float far_at = r + Kf(0x024eff50);
            const float dist = NewtonLength((dy * dy + dx * dx) + dz * dz);
            const float ratio = (dist - r) * Kf(0x024eff60);
            const auto go_far = [&] {
                if ((R<u8>(p + 0x274) & 2) != 0) {
                    VcallArg(p, 0xc0, 0);
                    VcallVoid(p, 0x90);
                }
                W<u32>(p + 0x4bc, 2);
            };
            const auto fade = [&] {
                const float v = Kf(0x024eff48) - ratio;
                float a = (v < Kf(0x024eff48) || v != v) ? v : 1.f;
                if (v < Kf(0x024eff64) || v != v) {
                    a = 0.f;
                }
                W<float>(p + 0x4b4, a);
                W<u32>(p + 0x4bc, 1);
            };
            const auto show = [&] {
                if ((R<u8>(p + 0x274) & 2) == 0) {
                    VcallVoid(p, 0x50);
                }
            };
            W<float>(p + 0x4b4, state == 0 ? 1.f : 0.f);
            if (!(far_at > dist)) {
                W<float>(p + 0x4b4, 0.f);
                go_far();
            } else if (state == 0) {
                if (!(r > dist)) {
                    fade();
                }
            } else if (state == 1) {
                if (!(r > dist)) {
                    fade();
                } else {
                    W<float>(p + 0x4b4, 1.f);
                    W<u32>(p + 0x4bc, 0);
                    show();
                }
            } else if (state == 2) {
                if (!(dist >= r + Kf(0x024eff54))) {
                    show();
                    W<u32>(p + 0x4bc, 3);
                }
            } else if (!(dist >= r + Kf(0x024eff4c))) {
                fade();
            }
        }
    }
    if (const u32 mode = R<u32>(p + 0x478); mode != 0) {
        const float limit = R<float>(p + 0x47c);
        const float speed = NewtonLength((vx * vx + vz * vz) + vy * vy);
        W<float>(p + 0x480, speed);
        const float t = dt + R<float>(p + 0x4ac);
        W<float>(p + 0x4ac, t);
        const u32 f = R<u32>(p + 0x274);
        const auto start = [&] {
            if ((f & 0xe) != 2) {
                VcallVoid(p, 0x50);
            }
        };
        if (mode == 3) {
            if (speed >= limit) {
                start();
            } else if ((f & 2) != 0) {
                VcallVoid(p, 0x58);
            }
        } else if (mode == 2) {
            if (speed >= limit) {
                if ((f & 2) != 0 && t > R<float>(p + 0x4a8)) {
                    VcallArg(p, 0x70, 0);
                }
            } else if ((f & 2) == 0) {
                VcallVoid(p, 0x50);
            }
        } else if (mode == 1) {
            if (!(speed >= limit)) {
                start();
            } else if ((f & 2) != 0 && t > R<float>(p + 0x4a8)) {
                VcallVoid(p, 0x58);
            }
        }
    }
}
/// The frame's events (queue + 0x88) for the named particle groups.
void TricoEvents(u64 t) {
    u64 ev = 0;
    while (static_cast<u32>(CallA(0x013c8d70, R<u64>(t + 0x88), reinterpret_cast<u64>(&ev))) != 0) {
        tp_events.fetch_add(1, std::memory_order_relaxed);
        const u32 type = R<u32>(ev + 0xc), group = R<u32>(ev + 0x14);
        const bool quiet = 0.f >= R<float>(t + 0xa1d4);
        if (type == R<u32>(Global(0x06889f30))) {
            EachInGroup(t, group, [](u64 o) { VcallVoid(o, 0x50); });
        } else if (type == R<u32>(Global(0x06889f38))) {
            if (quiet) {
                EachInGroup(t, group, [](u64 o) {
                    if (o != 0 && (R<u8>(o + 0x277) & 0x40) == 0) {
                        CallA(0x019d0390, o);
                    }
                });
            }
        } else if (type == R<u32>(Global(0x06889f40))) {
            if (quiet) {
                const u32 name = R<u32>(ev + 0x10);
                EachInGroup(t, group, [name](u64 o) {
                    if (o != 0 && (R<u8>(o + 0x277) & 0x40) == 0 && (R<u64>(o + 0x290) == 0 || name == R<u32>(R<u64>(o + 0x290) + 0xc))) {
                        CallA(0x019d0390, o);
                    }
                });
            }
        } else if (type == R<u32>(Global(0x06889f48))) {
            EachInGroup(t, group, [](u64 o) { VcallArg(o, 0x70, 0); });
        } else if (type == R<u32>(Global(0x06889f50))) {
            const u64 owner = NamedOfClass(R<u32>(ev + 0x10), 0x069a1f80);
            if (owner == 0) {
                continue;
            }
            if (group == 0) {
                CallA(0x019eac50, owner);
            } else if (GroupOf(t, group) != 0 && R<u64>(R<u64>(Global(App)) + 0x108) != 0) {
                EachInGroup(t, group, [owner](u64 o) {
                    for (u64 up = R<u64>(o + 0x38); up != 0; up = R<u64>(up + 0x38)) {
                        if (up == owner) {
                            VcallArg(o, 0x70, 0);
                            break;
                        }
                    }
                });
            }
        } else if (type == R<u32>(Global(0x06889f58))) {
            EachInGroup(t, group, [](u64 o) { VcallVoid(o, 0x90); });
        } else if (type == R<u32>(Global(0x06889f68))) {
            W<s32>(t + 0x21a8, R<s32>(t + 0x21a8) + 1);
        } else if (type == R<u32>(Global(0x06889f6c))) {
            const u64 a = NamedOfClass(R<u32>(ev + 0x10), 0x06885aa0);
            const u64 text = Global(0x025a8330); // "Player"
            const u32 player = static_cast<u32>(CallA(0x01e45240, text, CallA(0x01e45080, text) & 0xffffffffu, u64{6}, u64{1}));
            const u64 b = NamedOfClass(player, 0x06885aa0);
            NameUnref(player);
            if (a != 0 && b != 0 && reinterpret_cast<u32(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(a, 0x68))(a, b, 0) == 0) {
                continue;
            }
            const s32 v = R<s32>(t + 0x21a8) - 1;
            W<s32>(t + 0x21a8, v < 0 ? 0 : v);
        }
    }
    if (ev != 0) {
        const u64 last = ev;
        ev = 0;
        Release(last);
    }
}
} // namespace

u64 TricoProcBody(u64 t);
u64 PS4_SYSV_ABI TricoProcTick(u64 t, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("tricoproc")) {
        return 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const u64 r = TricoProcBody(t);
    tp_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    return r;
}
u64 TricoProcBody(u64 t) {
    tp_runs.fetch_add(1, std::memory_order_relaxed);
    W<u32>(t + 0x2158, 3);
    const float scale = R<float>(Global(0x02714174));
    W<float>(Global(0x02714170), scale);
    if (R<u32>(t + 0x2154) == 0) {
        W<u32>(t + 0x2158, 0);
        return 1ull << 63;
    }
    const float dt = scale * R<float>(R<u64>(Global(App)) + 0x19c);
    // 1. the camera (world + 0x2c8): its matrices and position step
    if (const u64 cam = R<u64>(R<u64>(R<u64>(Global(App)) + 0x108) + 0x2c8); cam != 0) {
        std::memcpy(reinterpret_cast<void*>(t + 0x20b0), reinterpret_cast<const void*>(cam + 0xb0), 0x40);
        std::memcpy(reinterpret_cast<void*>(t + 0x20f0), reinterpret_cast<const void*>(cam + 0x70), 0x40);
        W<u32>(t + 0x2150, R<u32>(cam + 0x418));
        const float x = R<float>(cam + 0xb8), y = R<float>(cam + 0xc8), z = R<float>(cam + 0xd8);
        W<float>(t + 0x2140, x - R<float>(t + 0x2130));
        W<float>(t + 0x2144, y - R<float>(t + 0x2134));
        W<float>(t + 0x2148, z - R<float>(t + 0x2138));
        W<float>(t + 0x214c, 1.f);
        W<float>(t + 0x2130, x);
        W<float>(t + 0x2134, y);
        W<float>(t + 0x2138, z);
        W<float>(t + 0x213c, 1.f);
    }
    // 2. events, the quiet timer
    TricoEvents(t);
    if (const float q = R<float>(t + 0xa1d4); !(0.f >= q)) {
        W<float>(t + 0xa1d4, q - dt);
    }
    // 3. new particles (+ 0x10) into the slot table (+ 0x28, 0x800 slots, used count in [06889f70]); the ones that do not fit are marked
    ArrayLock(t + 0x10);
    const u32 base = R<u32>(Global(0x06889f70));
    u32 stored = 0;
    for (u32 j = R<u32>(t + 0x18); j-- > 0;) {
        const u64 fresh = R<u64>(R<u64>(t + 0x10) + 8ull * j);
        if (base + stored > 0x7ff) {
            W<u32>(fresh + 0x24, R<u32>(fresh + 0x24) | 0x80);
            tp_overflow.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        SwapRef(R<u64>(t + 0x28) + 8ull * (base + stored), fresh);
        ++stored;
    }
    W<u32>(Global(0x06889f70), base + stored);
    ArrayReleaseAll(t + 0x10);
    ArrayUnlock(t + 0x10);
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(t + 0x21ac)).exchange(0);
    // 4. every slot from the top: empty slots and particles only the table holds leave; the rest set up (first frames) and run
    bool dropped = false;
    s32 setups = 0;
    for (u32 i = R<u32>(Global(0x06889f70)); i-- > 0;) {
        tp_slots.fetch_add(1, std::memory_order_relaxed);
        const u64 at = R<u64>(t + 0x28) + 8ull * i;
        const u64 p = R<u64>(at);
        if (p == 0) {
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(at)).exchange(0));
            dropped = true;
            continue;
        }
        if (R<u32>(p + 8) == 1 && (R<u8>(p + 0x16) & 2) != 0) {
            W<u8>(p + 0x24, R<u8>(p + 0x24) | 0x80);
            VcallArg(R<u64>(R<u64>(t + 0x28) + 8ull * i), 0xc0, 1);
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(R<u64>(t + 0x28) + 8ull * i)).exchange(0));
            dropped = true;
            tp_dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (R<u64>(p + 0x260) == 0 || (R<u8>(p + 0x24) & 1) == 0) {
            continue;
        }
        if ((R<u8>(p + 0x277) & 0x20) == 0) {
            if (setups > 0x1d || R<u64>(p + 0x38) == 0) {
                continue;
            }
            if (VcallU32(p, 0xd8) != 0) {
                tp_setups.fetch_add(1, std::memory_order_relaxed);
                TricoSetup(p);
            }
            ++setups;
        }
        tp_running.fetch_add(1, std::memory_order_relaxed);
        TricoRun(p, dt);
    }
    // 5. the frame's lists of particle users rebuilt when asked (+ 0x21b4: two classes, + 0x21b0: one)
    for (const u32 at : {0x2160u, 0x2178u, 0x2190u}) {
        ArrayReleaseAll(t + at);
    }
    if (R<u32>(t + 0x21b4) != 0) {
        GatherClass(t + 0x2160, 0x069a35c0, 0x019eacd0);
        GatherClass(t + 0x2178, 0x069a3830, 0x019eade0);
    }
    if (R<u32>(t + 0x21b0) != 0) {
        GatherClass(t + 0x2190, 0x069ae320, 0x019eafa0);
    }
    W<u64>(t + 0x21b0, 0);
    // 6. pending starts (+ 0x274 bit 29, once: + 0x4c0) and stops (sign bit)
    for (u32 i = 0; i < R<u32>(Global(0x06889f70)); ++i) {
        const u64 p = R<u64>(R<u64>(t + 0x28) + 8ull * i);
        if (p == 0) {
            continue;
        }
        if ((R<u32>(p + 0x274) & 0x20000000) != 0) {
            const u64 once = R<u64>(p + 0x4c0);
            if (static_cast<u32>(once) == 0) {
                if (const u64 s = R<u64>(p + 0x258); s != 0) {
                    if (VcallU32(s, 0xb8) != 0) {
                        CallA(0x019ce830, p);
                    }
                    if (R<u32>(p + 0x334) != 0 || (R<u8>(p + 0x278) & 1) != 0) {
                        CallA(0x019cf7f0, p);
                    }
                    W<u32>(p + 0x4c0, 1);
                }
            } else if (R<u32>(t + 0x21b8) != 0 && (once >> 32) != 0) {
                if (const u64 s = R<u64>(p + 0x258); s != 0 && VcallU32(s, 0xb8) != 0) {
                    CallA(0x019ce830, p);
                }
            }
        }
        if (const u32 f = R<u32>(p + 0x274); static_cast<s32>(f) < 0) {
            W<u32>(p + 0x274, f & 0x7fffffff);
            W<u8>(p + 0x20, R<u8>(p + 0x20) & 0xcf);
            if (const u64 s = R<u64>(p + 0x258); s != 0) {
                VcallVoid(s, 0xd8);
            }
        }
    }
    W<u32>(t + 0x21b8, 0);
    if (dropped) {
        CallA(0x019eb1f0, t);
    }
    CallA(0x019eb420, t);
    // 7. the draw lists (+ 0x58) built by jobs of 64
    CallA(0x019e8420, t + 0x58);
    if (u32 left = R<u32>(t + 0x60); left != 0 && R<u32>(t + 0x2154) != 0) {
        u32 from = 0;
        while (left != 0) {
            const u32 chunk = left > 0x40 ? 0x40 : left;
            Job(Global(0x019eb880), 0x20, 0x026dd298, [&](u64 job) {
                W<u64>(job + 0x40, t + 0x58);
                W<u32>(job + 0x48, from);
                W<u32>(job + 0x4c, from + chunk);
            });
            from += chunk;
            left -= chunk;
        }
    }
    ArrayUnlock(t + 0x58);
    W<u32>(t + 0x2158, 0);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TricoPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("tricoprepare")) {
        return 0;
    }
    prep_runs.fetch_add(1, std::memory_order_relaxed);
    Prepare(TricoParticles());
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TricoGenTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    if (Off("tricogen")) {
        return 0;
    }
    gen_runs.fetch_add(1, std::memory_order_relaxed);
    Gen(TricoParticles(), 0);
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SimTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Sim(0);
}

u64 PS4_SYSV_ABI ColSimTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    return Sim(1);
}

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n == "particles_sim") {
        return reinterpret_cast<u64>(&SimTick);
    }
    if (n == "particles_colsim") {
        return reinterpret_cast<u64>(&ColSimTick);
    }
    if (n == "particles_proc") {
        return reinterpret_cast<u64>(&ProcTick);
    }
    if (n == "particles_trico_proc") {
        return reinterpret_cast<u64>(&TricoProcTick);
    }
    if (n == "particles_trico_prepare") {
        return reinterpret_cast<u64>(&TricoPrepareTick);
    }
    if (n == "particles_trico_gen") {
        return reinterpret_cast<u64>(&TricoGenTick);
    }
    return 0;
}

nlohmann::json Report() {
    nlohmann::json out = nlohmann::json::object();
    const char* names[2] = {"sim", "colsim"};
    for (u32 k = 0; k < 2; ++k) {
        out[names[k]] = {{"runs", sim_runs[k].load()}, {"listed", sim_listed[k].load()}, {"emitters", sim_emitters[k].load()}, {"finished", sim_finished[k].load()}};
    }
    out["trico_prepare"] = {{"runs", prep_runs.load()}, {"particles", prep_particles.load()}};
    out["trico_proc"] = {{"runs", tp_runs.load()},       {"events", tp_events.load()},   {"slots", tp_slots.load()},
                         {"dropped", tp_dropped.load()}, {"setups", tp_setups.load()},   {"running", tp_running.load()},
                         {"overflow", tp_overflow.load()}, {"us_per_run", tp_runs.load() ? tp_ns.load() / 1000 / tp_runs.load() : 0}};
    out["proc"] = {{"runs", pp_runs.load()},         {"emitters", pp_emitters.load()}, {"started", pp_started.load()},
                   {"commands", pp_commands.load()}, {"allocated", pp_alloc.load()},   {"restarted", pp_restart.load()},
                   {"draw_missing", pp_fail.load()}};
    out["trico_gen"] = {{"runs", gen_runs.load()}, {"commands", gen_commands.load()}, {"jobs", gen_jobs.load()}};
    return out;
}

} // namespace Core::NativeParticles
