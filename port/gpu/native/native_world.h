// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17d (2026-11-29, documents/tlg/native plan/engine/engine-ownership-plan.md, a17-breakdown.md): the game world's
// per-frame tasks done by our code. TLG_LEGACY_ENGINE_WORLD=1 gives them back to the engine; TLG_WORLD_OFF=<part,...> per part for debugging.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeWorld {

/// A17d, Task:GameObjectManagerTick (ghidra 0x01249170 -> 0x018b38a0 on the object manager, sound config 0x06832568 + 0x48): the queued
/// objects filed into their name buckets, then every filed object re-filed when its name changed or dropped when only the manager holds it,
/// its "moved" flag from its body's position (+ 0x120 + 0x140) and its life timer. Call hook "world_gom_tick".
u64 PS4_SYSV_ABI GameObjectManagerTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// A17d, Task:RegionTick (ghidra 0x01250990): one queued region request (ring 0x06884db0, 128 entries) taken under its lock and run: a load
/// (0x018c7bf0) or an unload (0x018c4eb0). Call hook "world_region_tick".
u64 PS4_SYSV_ABI RegionTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// A17d, Task:World (ghidra 0x01d0c790 -> 0x01e6f5c0 on the world, app + 0x108): five object classes gathered (each into its world list),
/// one update job per gathered object of the first class, a step for each of the second, the third's frame values carried, then a pass over
/// the last class. Call hook "world_step".
u64 PS4_SYSV_ABI WorldStep(u64, u64, u64, u64, u64, u64, u64, u64);

/// A17d, Task:WorldTransform (ghidra 0x01d0c5b0 -> 0x01e6d7e0 on the world): the queued attachments attached (by class) and the queue
/// emptied; then under the world read lock every transform tree updated, smallest first: trees under 6 nodes here, the others as jobs; a
/// root of over 1000 nodes split into its children. Call hook "world_transform".
u64 PS4_SYSV_ABI WorldTransform(u64, u64, u64, u64, u64, u64, u64, u64);

/// A17d, Task:WorldVolumes (ghidra 0x01d0c990 -> 0x01e6dff0 on the world): every transform tree's volumes updated by this thread and three
/// helper jobs taking trees from one shared list (big roots by their children, then their own node), the total node count (+ 0x28), then the
/// pending ring finished under the world write lock. Call hook "world_volumes".
u64 PS4_SYSV_ABI WorldVolumes(u64, u64, u64, u64, u64, u64, u64, u64);

/// A17d, the frame's allocator sweep (ghidra 0x01d71f80, edi != 0: the caller holds the class lock): allocators held only by the allocator
/// table are dropped from it. Call hook "world_allocator_sweep".
u64 PS4_SYSV_ABI AllocatorSweep(u64 classes_held, u64, u64, u64, u64, u64, u64, u64);

/// A17d, Task:Event (ghidra 0x01d0bd70 -> 0x01d2ab50(event manager app + 0xd0, phase 0)): the manager's handler lists settled (dropped
/// handlers end, new ones go live, live ones only the manager holds are dropped), then the phase-0 handlers run. Call hook "world_event".
u64 PS4_SYSV_ABI EventTask(u64, u64, u64, u64, u64, u64, u64, u64);

/// A17d, Task:Modifier (ghidra 0x01d0db00 -> 0x01d78420 on the modifier manager, app + 0xf8): its two managed lists settled (modifiers;
/// stepped objects), each live modifier's entries settled and run by their requests, then the stepped objects stepped. Call hook
/// "world_modifier".
u64 PS4_SYSV_ABI ModifierTask(u64, u64, u64, u64, u64, u64, u64, u64);

/// A17d, the deferred-delete drain the main loop runs (ghidra 0x01cd5a40, edi: time budget in us): objects queued by the deferred delete
/// (0x01cd54c0) are released on this thread, within the budget (no budget: all, plus the held list); returns how many are left. Call hook
/// "world_deferred_drain".
u64 PS4_SYSV_ABI DeferredDrain(u64 budget_us, u64, u64, u64, u64, u64, u64, u64);

/// A17d, the event handler run (ghidra 0x01d27c60, rdi = the handler), called by the three event phases: the handler's bindings kept
/// subscribed to its event source, then each queued event offered to the matching bindings (registered callbacks, messages to named objects,
/// Lua chunks and functions through Havok Script). Call hook "world_event_handler".
u64 PS4_SYSV_ABI EventHandlerRun(u64 handler, u64, u64, u64, u64, u64, u64, u64);

/// A17d, region load (ghidra 0x018c7bf0, rdi = the region), run by RegionTick: placed objects get the region's tag (parented to the region
/// root or the shared-items region), other objects are queued, connected objects listed, then the script's RegionSetting.<name>.OnConnect.
/// Call hook "world_region_load".
u64 PS4_SYSV_ABI RegionLoad(u64 region, u64, u64, u64, u64, u64, u64, u64);

/// A17d, the game step (ghidra 0x0126b200, rdi = the game object at app + 0x30), run by Task:Game: start-up regions and the title screen,
/// the PlayGo dialog, play time, the save countdown, the command queue, the blocking-overlay mode and the input repeat. Call hook
/// "world_game_step".
u64 PS4_SYSV_ABI GameStep(u64 game, u64, u64, u64, u64, u64, u64, u64);

/// A17d, region unload (ghidra 0x018c4eb0, rdi = the region), run by RegionTick: parts leave the active list, the region's root and node
/// go, on a full unload (state 3) the script's OnDisconnect, shared items lose stale region tags and move home or detach, own objects lose
/// their region tags; then the sub-parts. Call hook "world_region_unload".
u64 PS4_SYSV_ABI RegionUnload(u64 region, u64, u64, u64, u64, u64, u64, u64);

/// A17d, Task:WorldPostAnim (ghidra 0x01e6f490(world, a, b), the World task's second method): per phase, three class walks, then the
/// world transform, the scene update and its listeners. Call hook "world_post_anim".
u64 PS4_SYSV_ABI WorldPostAnim(u64 world, u64 a, u64 b, u64, u64, u64, u64, u64);

/// A17d, Task:EventPrePhysics / Task:EventBeginFrame (ghidra 0x01d0bf50 / 0x01d0c180): every event handler of that phase (+ 0x68 == 1 / 2)
/// of the event manager (app + 0xd0, list + 0x30) run (0x01d27c60). Call hooks "world_event_pre_physics", "world_event_begin_frame".
u64 PS4_SYSV_ABI EventPrePhysics(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI EventBeginFrame(u64, u64, u64, u64, u64, u64, u64, u64);

u64 FindHandler(const char* name);
nlohmann::json Report();

} // namespace Core::NativeWorld
