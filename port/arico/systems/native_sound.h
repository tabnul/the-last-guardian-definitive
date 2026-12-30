// SPDX-License-Identifier: GPL-2.0-or-later
// The game's sound engine ("sndx") done by our
// code.
//
// sndx globals: the output ports (count, byte PortCount; per port 0x20 bytes from PortKinds: + 0 its kind (0 = main), + 0x18 its mix buffer; per
// port 12 bytes from PortStates: + 0 its state (2 ready, 3 being output), + 8 its audio-out handle), the double-buffered mix memory MixMemory
// (0x4000 per port per half), the pad speaker port (on: byte PadOpened, handle PadHandle), the stream scheduler Scheduler.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativeSound {

/// A17c, the output thread "sndx_out" (rdi = its thread record, + 0x40 "quit"): per round the main port's and the pad
/// speaker's states are read, every port's mix buffer set to this half, the mixer run (Mixer), every ready port output at once
/// (sceAudioOutOutputs, which paces the thread), then the half flips. Call hook "sound_out_thread".
u64 PS4_SYSV_ABI OutputThread(u64 thread, u64, u64, u64, u64, u64, u64, u64);

/// A17c, the stream scheduler thread "sndx_stream_schedule": woken by its event flag, it runs every queued file job (0 open,
/// 1 close, 2 read: the file callbacks at scheduler + 0x168 / 0x170 / 0x178) in order. Call hook "sound_stream_thread".
u64 PS4_SYSV_ABI StreamThread(u64 thread, u64, u64, u64, u64, u64, u64, u64);

/// A17c, the bank loader thread "sndx_loader": woken by its event flag, it takes each waiting load job (state 2), opens and
/// loads its file (BankLoad; a bank too big for its memory gets its own block and a second try), and moves the job to the done list (state 3,
/// result + 0x44). Call hook "sound_loader_thread".
u64 PS4_SYSV_ABI LoaderThread(u64 thread, u64, u64, u64, u64, u64, u64, u64);

/// A17c, the frame's sound task (rdi = the sound task object; native_sound_task.cpp): the listener and the loudest emitters
/// near it, the emitter slots and their occlusion rays, Trico's tail and wetness, the camera's sound mode, the six sound object pools and their
/// ticks. Call hook "sound_task".
u64 PS4_SYSV_ABI SoundTask(u64 task, u64, u64, u64, u64, u64, u64, u64);
/// A17c, Task:SndTickSub : the sub emitters' occlusion rays and re-homing, the physics impact sounds.
/// Call hook "sound_tick_sub".
u64 PS4_SYSV_ABI SoundTickSub(u64, u64, u64, u64, u64, u64, u64, u64);
/// A17c, Task:SndDebugTick : the sound debug view. Call hook "sound_debug_tick".
u64 PS4_SYSV_ABI SoundDebugTick(u64, u64, u64, u64, u64, u64, u64, u64);
/// A17c, the sound manager's frame step (manager vtable + 0x20 = SoundManagerPreMethod, manager = app + 0x100): dead records swept,
/// new sound banks opened and the world's two bank slots loaded / started / stopped, sound placements copied from their objects, the listener's
/// scene, sound mode and parameters, the fades, the manager's tickers, the one-shot voices (started, gain set, ended ones removed), the master
/// gain. Call hook "sound_mgr_pre".
u64 PS4_SYSV_ABI SoundManagerPre(u64, u64, u64, u64, u64, u64, u64, u64);
/// A17c, the sound manager's tick (manager vtable + 0x28 = SoundManagerTickMethod): the sndx update with the frame time. Call hook "sound_mgr_tick".
u64 PS4_SYSV_ABI SoundManagerTick(u64, u64, u64, u64, u64, u64, u64, u64);
nlohmann::json TaskReport();

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativeSound
