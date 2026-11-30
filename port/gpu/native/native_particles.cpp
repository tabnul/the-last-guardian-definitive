// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17g: particle tasks done by our code. Written from the engine's code read in Ghidra (asm and decompile side by
// side; no decompiler output copied). Off with TLG_LEGACY_ENGINE_PARTICLES=1, per part with TLG_PARTICLES_OFF=sim,colsim.

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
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
    out["trico_gen"] = {{"runs", gen_runs.load()}, {"commands", gen_commands.load()}, {"jobs", gen_jobs.load()}};
    return out;
}

} // namespace Core::NativeParticles
