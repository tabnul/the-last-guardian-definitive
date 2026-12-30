// SPDX-License-Identifier: GPL-2.0-or-later
// Particle tasks
// done by our code.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativeParticles {

/// Task:ParticleSim / Task:ParticleColSim (the same body): the particle manager learns
/// whether time runs (+ 0x58); then every visible, enabled emitter of the kind (with a collision body + 0x308 for ColSim, without for
/// Sim) is stepped; one that finishes posts its "finished" event and is stopped. Call hooks "particles_sim",
/// "particles_colsim".
u64 PS4_SYSV_ABI SimTick(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI ColSimTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:TricoParticleGen (mode 0): the Trico particle command ring drained (ends and
/// refreshes), then the frame's generation step handed to jobs of 32 emitters. Call hook "particles_trico_gen".
u64 PS4_SYSV_ABI TricoGenTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:TricoParticlePrepare: particle buffers and global lists flipped and emptied, the
/// generic manager's pending lists cleared, every visible Trico particle prepared (TestTricoParticles). Call hook "particles_trico_prepare".
u64 PS4_SYSV_ABI TricoPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// The generic particle process (rdi = the process): emitter lists settled (managed lists + 0x18 .. + 0x30, link
/// + 0x238), each live emitter started once (system [ParticleSystemClass] + draw manager [ParticleManagerClass]), curve changes passed on, its command run
/// (1 allocate the particle arrays and attach the "<name>_btch" batch, 2 / 3 / 6 pause bits, 5 restart, 7 stop), then running systems
/// stepped. Call hook "particles_proc".
u64 PS4_SYSV_ABI ProcTick(u64 proc, u64, u64, u64, u64, u64, u64, u64);

/// The Trico particle process (rdi = the Trico particle manager): camera copied, named-group events run, new
/// particles moved into the 0x800-slot table, every slot dropped / set up (first frames, at most 30 a frame) / run (timed end, velocity,
/// camera-distance fade, speed start / stop), user lists rebuilt, pending starts and stops, draw-list jobs of 64.
/// Call hook "particles_trico_proc".
u64 PS4_SYSV_ABI TricoProcTick(u64 t, u64, u64, u64, u64, u64, u64, u64);

/// The Trico particle process (rdi = the Trico particle manager): camera copied, named-group events run, new
/// particles moved into the 0x800-slot table, every slot dropped / set up (first frames, at most 30 a frame) / run (timed end, velocity,
/// camera-distance fade, speed start / stop), user lists rebuilt, pending starts and stops, draw-list jobs of 64.
/// Call hook "particles_trico_step".
u64 PS4_SYSV_ABI TricoProcTick(u64 t, u64, u64, u64, u64, u64, u64, u64);

/// The Trico particle step (rdi = the Trico particle manager, esi = mode for the jobs): step jobs of 32 over the draw
/// list, then every Trico body (class [SplashBodyClassRecord]) set up once (bone names, three splash emitters, a sphere per bone mesh) with splash
/// pools, and each frame its bone vertices moved and splashes started where they meet water fast enough. Call hook "particles_trico_step".
u64 PS4_SYSV_ABI TricoSimTick(u64 t, u64 mode, u64, u64, u64, u64, u64, u64);

/// Job ParticleRangeJobEntry (rdi = job: + 0x10 -> array, + 0x18 begin, + 0x1c end, + 0x20 dt): each object's vt + 0x98(dt) steps the index by its
/// result (an empty slot by 1). Call hook "particles_step_range".
u64 PS4_SYSV_ABI StepRangeJob(u64, u64, u64, u64, u64, u64, u64, u64);

/// The hook handler for a name, or 0.
u64 FindHandler(const char* name);

/// Counters for the zpassgen report ("particles").
nlohmann::json Report();

} // namespace Core::NativeParticles
