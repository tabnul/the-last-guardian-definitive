// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17h (2026-11-30, documents/tlg/native plan/engine/engine-ownership-plan.md, a17-breakdown.md): game systems and
// UI tasks done by our code. TLG_LEGACY_ENGINE_SYSTEMS=1 gives them back to the engine; TLG_SYSTEMS_OFF=<part,...> per part.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeSystems {

/// Task:CondEvalTask (ghidra 0x012465c0): under the class lock, every condition evaluator (class 0x06890270) whose body is active and that
/// is not paused evaluates its conditions with the frame value (App + 0x1a8), then drops the finished ones only it still holds (our
/// callback for 0x01ad0ce0). Call hook "systems_cond_eval".
u64 PS4_SYSV_ABI CondEvalTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:TimerExtTick (ghidra 0x0124fad0): with time running, under the class lock, every active timer (class 0x06885660) stepped by its
/// vtable + 0x48 with the frame time (our callback for 0x018c9210). Call hook "systems_timer".
u64 PS4_SYSV_ABI TimerExtTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// _SubtitleSystemTask (ghidra 0x01b08fb0, rdi = the task): when subtitles are on (+ 0xa0), they are laid out (0x01c2f260) unless the
/// game is paused for a menu (App + 0x1bc), then drawn (0x01c30320). Call hook "systems_subtitle".
u64 PS4_SYSV_ABI SubtitleTick(u64 task, u64, u64, u64, u64, u64, u64, u64);

/// Task:SmallAnimalPrepareTick (ghidra 0x01248070): with time running, the small animals ([0x06832568] + 0xc8, array + 0xd8 under its
/// lock) prepare their frame (vtable + 0x98, dt in xmm0); hidden ones (+ 0x180) leave the world (0x01d1d1b0 on their node); the queued
/// refreshes (+ 0x150) set bit 0 of their state (vtable + 0x110 / + 0x118) and the queue is emptied. Call hook "systems_animal_prepare".
u64 PS4_SYSV_ABI SmallAnimalPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:FramerateLimitter (ghidra 0x0125c510): the frame's TSC stamp ([0x06832568] + 0x158); when the frame-rate mode bit (App + 0x50 ->
/// + 0x100 bit 3) changes, seven tasks' dependencies are rewired (Lua, script GC, behind-physics scripts, world transform, editor, object
/// manager, AI interests). Call hook "systems_limiter".
u64 PS4_SYSV_ABI FramerateLimitterTick(u64, u64, u64, u64, u64, u64, u64, u64);
/// TLG_SR2_EDGE=1 (@thearturord) orders Trico's attachment queries after DelayPrepareTick resets the item table.
void Sr2EdgeCycle();

/// mission_commands_break (ghidra 0x01960180): finished mission commands dropped from the list, then each remaining one gets its break
/// step (0x01953380) outside the list lock. Call hook "systems_mission_break".
u64 PS4_SYSV_ABI MissionCommandsBreakTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:SmallAnimalPreComputeFrameTick (ghidra 0x012484a0): the small animals' frame: draw list reset and filled, the flocks made once
/// around Trico and stepped, the visible animals' boxes or render instances queued. Call hook "systems_animal_precompute".
u64 PS4_SYSV_ABI SmallAnimalPreComputeTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// MenuManagerInstance (ghidra 0x01915320, rdi = the menu manager): pending paint request found, the menu state machine stepped, the HUD
/// mode set, Trico's paint colours applied in state 0. Frames with the debug treasure overlay on go to the engine. Call hook "systems_menu".
u64 PS4_SYSV_ABI MenuManagerTick(u64 menu, u64, u64, u64, u64, u64, u64, u64);

/// mission_commands (ghidra 0x0195dcf0, rdi = the mission command manager): queued commands added to the running list or moved to the
/// finishing list, link records rebuilt from the link list for links inside a group, groups cleared, the mission light blended (slerp,
/// colour, level; Lua MissionCallback_Tick_Light at its end), finishing / running / third-list commands stepped (vtable + 0x48) and the
/// finished ones dropped, timed entries counted down. Call hook "systems_missions".
u64 PS4_SYSV_ABI MissionCommandsTick(u64 mc, u64, u64, u64, u64, u64, u64, u64);

/// Task:BirdHeadPostAnimTick (ghidra 0x0125d170): for each live bird head with new animation data (+ 0x160 / + 0x168), the engine's
/// sampler (0x01a1b5e0) runs, the cell grid is (re)made, each cell gets distance, flags and its sphere direction, the neighbour weights
/// are set, contact probes stamp their distance into the cells they point at, then four jobs (0x01a20f20) and 0x01a20fc0 finish it and
/// the task waits for them. Call hook "systems_birdhead".
u64 PS4_SYSV_ABI BirdHeadPostAnimTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// DemoManager (ghidra 0x01879a40, rdi = the demo manager): demo lists settled; with time running: actor links refreshed by name, name
/// slots cleared, the sequence player fed, gone watched objects dropped, resource names without a live object handed on, and whether a
/// playing demo holds the player passed to the player's control component. Call hook "systems_demo".
u64 PS4_SYSV_ABI DemoManagerTick(u64 dm, u64, u64, u64, u64, u64, u64, u64);

/// SmallAnimalNaviPointManager (ghidra 0x01582100, rdi = the manager): debug child made / taken down; with time running: queued point
/// requests answered (navigation points or curve frames, with the frame rotation as a quaternion), listeners told the area, animals and
/// live points stepped (vtable + 0x48 / + 0x50, dt in xmm0), blocking boxes rebuilt, cooldown and clock run. Call hook "systems_navipoint".
u64 PS4_SYSV_ABI SmallAnimalNaviPointTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64);

/// EnvironmentMgr (ghidra 0x018e4ed0, rdi = the manager): environment volume enter / leave events (live parameters from the volume's
/// overrides or the area defaults), the eye adaptation level, then the blend toward the current volume's look (0x018e6d90 / 0x018e76d0)
/// or, once settled, its overrides written into the area defaults. Call hook "systems_environment".
u64 PS4_SYSV_ABI EnvironmentMgrTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64);

/// _GuideSystemTask (ghidra 0x0190fdf0, rdi = the guide system): the on-screen controller guides: fades and state machine per guide
/// (callbacks are C++ pointers to members), finished guides leave (Lua GuideSystem.CallExit / CallOutOfView), the shown guide chosen by
/// priority, side guides by group, shown counts run down, then each guide's 9-slice panel, parts and button icons drawn.
/// Call hook "systems_guide".
u64 PS4_SYSV_ABI GuideSystemTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64);

/// _FurControlManager (ghidra 0x015ad5f0, no arguments): every fur control (class [06844270]) of a live body: whose fur it is (Trico
/// "Condor" / bird "Arico"), its six fur slots and the mask that shows them, owner parts (wind, shape weights, skin set), fur parameter
/// objects, the fur buffers handed to the GPU side on their timers, then each fur part's material constants. Call hook "systems_fur".
u64 PS4_SYSV_ABI FurControlTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// OverlayScreenTick (ghidra 0x0127a200, rdi = overlay screen): states 0, 1 (fade list), 2 (loading screen) and 7 (spinner) ours, 3-6 the engine's.
/// Call hook "systems_overlay".
u64 PS4_SYSV_ABI OverlayTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// _SpellSystemTask (ghidra 0x01af8f20, rdi = spell system): the idle frame is ours (gate, timer + 0x110, the boy's skin material
/// value); a spell that is on, a waiting message or uninitialised static names hand the frame to the engine. Call hook "systems_spell".
u64 PS4_SYSV_ABI SpellTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Callback 0x013d9f70 (rdi = object, rsi = &float): the body's shape component (class [068445e8]) handed to 0x013d8650 with the value;
/// returns 1. Call hook "systems_shape_cb".
u64 PS4_SYSV_ABI ShapeCallback(u64, u64, u64, u64, u64, u64, u64, u64);

/// Callback 0x013da030 (rdi = object, rsi = &dt): the shape step (0x013d72e0), + 0x40 step, the fade factor + 0x4c (mode + 0x48: 0 down,
/// 1 up, time + 0x50) and two ARGB + float blends written at + 0x78 / + 0x80 targets' + 0x98; returns 1. Call hook "systems_fade_cb".
u64 PS4_SYSV_ABI FadeCallback(u64, u64, u64, u64, u64, u64, u64, u64);

/// Callback 0x018a4d30 (rdi = area effect owner, rsi = &dt): emitter cooldowns, spawn rates, bursts and spawned world objects handed to the
/// emitter target and Lua AreaFx.fire; returns 1. Call hook "systems_areafx".
u64 PS4_SYSV_ABI AreaFxEmitters(u64, u64, u64, u64, u64, u64, u64, u64);

/// Callback 0x01e68040 (rdi = swing, xmm0 = dt): a hanging object swung by its holder's motion, wind and gravity: segment limits, angle
/// limits with bounce, a new rotation blended into the body, Lua Swing.Hit.enter / leave. Call hook "systems_swing".
u64 PS4_SYSV_ABI SwingTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Callback 0x01953380 (rdi = breakable marker): the per-frame part under the body's write lock (gate, delay, pending-name lists, marker
/// sends); set-up, tear-down and state changes go to the engine. Call hook "systems_marker".
u64 PS4_SYSV_ABI MarkerTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// The hook handler for a name, or 0.
u64 FindHandler(const char* name);

/// Counters for the zpassgen report ("systems").
nlohmann::json Report();

} // namespace Core::NativeSystems
