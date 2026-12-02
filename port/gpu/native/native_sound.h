// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17c (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md): the game's sound engine ("sndx") done by our
// code. TLG_LEGACY_ENGINE_SOUND=1 gives it back to the engine.
//
// sndx globals: the output ports (count, byte 0x06805fe4; per port 0x20 bytes from 0x06806080: + 0 its kind (0 = main), + 0x18 its mix buffer; per
// port 12 bytes from 0x06805fec: + 0 its state (2 ready, 3 being output), + 8 its audio-out handle), the double-buffered mix memory 0x06806200
// (0x4000 per port per half), the pad speaker port (on: byte 0x06805fe8, handle 0x06806078), the stream scheduler 0x067f1df8.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeSound {

/// A17c, the output thread "sndx_out" (ghidra 0x011f2190, rdi = its thread record, + 0x40 "quit"): per round the main port's and the pad
/// speaker's states are read, every port's mix buffer set to this half, the mixer run (0x011b04f0), every ready port output at once
/// (sceAudioOutOutputs, which paces the thread), then the half flips. Call hook "sound_out_thread".
u64 PS4_SYSV_ABI OutputThread(u64 thread, u64, u64, u64, u64, u64, u64, u64);

/// A17c, the stream scheduler thread "sndx_stream_schedule" (ghidra 0x011e0dd0): woken by its event flag, it runs every queued file job (0 open,
/// 1 close, 2 read: the file callbacks at scheduler + 0x168 / 0x170 / 0x178) in order. Call hook "sound_stream_thread".
u64 PS4_SYSV_ABI StreamThread(u64 thread, u64, u64, u64, u64, u64, u64, u64);

/// A17c, the bank loader thread "sndx_loader" (ghidra 0x011f6f80): woken by its event flag, it takes each waiting load job (state 2), opens and
/// loads its file (0x011f7d20; a bank too big for its memory gets its own block and a second try), and moves the job to the done list (state 3,
/// result + 0x44). Call hook "sound_loader_thread".
u64 PS4_SYSV_ABI LoaderThread(u64 thread, u64, u64, u64, u64, u64, u64, u64);

/// A17c, the frame's sound task (ghidra 0x01ad77e0, rdi = the sound task object; native_sound_task.cpp): the listener and the loudest emitters
/// near it, the emitter slots and their occlusion rays, Trico's tail and wetness, the camera's sound mode, the six sound object pools and their
/// ticks. Call hook "sound_task".
u64 PS4_SYSV_ABI SoundTask(u64 task, u64, u64, u64, u64, u64, u64, u64);
/// A17c, Task:SndTickSub (ghidra 0x01252b20 -> 0x01af4120): the sub emitters' occlusion rays and re-homing, the physics impact sounds.
/// Call hook "sound_tick_sub".
u64 PS4_SYSV_ABI SoundTickSub(u64, u64, u64, u64, u64, u64, u64, u64);
/// A17c, Task:SndDebugTick (ghidra 0x01252950 -> 0x01af3dc0): the sound debug view. Call hook "sound_debug_tick".
u64 PS4_SYSV_ABI SoundDebugTick(u64, u64, u64, u64, u64, u64, u64, u64);
/// A17c, the sound manager's frame step (task 0x01d12c70 -> manager vtable + 0x20 = 0x01f9e4b0, manager = app + 0x100): dead records swept,
/// new sound banks opened and the world's two bank slots loaded / started / stopped, sound placements copied from their objects, the listener's
/// scene, sound mode and parameters, the fades, the manager's tickers, the one-shot voices (started, gain set, ended ones removed), the master
/// gain. Call hook "sound_mgr_pre".
u64 PS4_SYSV_ABI SoundManagerPre(u64, u64, u64, u64, u64, u64, u64, u64);
/// A17c, the sound manager's tick (task 0x01d12e50 -> + 0x28 = 0x01fa4ca0): the sndx update with the frame time. Call hook "sound_mgr_tick".
u64 PS4_SYSV_ABI SoundManagerTick(u64, u64, u64, u64, u64, u64, u64, u64);
nlohmann::json TaskReport();

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativeSound
