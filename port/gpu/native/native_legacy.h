// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <nlohmann/json_fwd.hpp>

/// THE INDEX OF OLD-PATH SWITCHES (design review 89). Every switch that brings an old, emulator-shaped path back is listed here, so a long play can be bisected
/// without searching the code. All of them are read once at startup (environment variable, or the overlay the launcher passes). Each site the switch gates in the
/// code carries a comment `LEGACY(<name>)` so `grep -rn "LEGACY(" port/gpu` finds them all.
///
/// The engine-to-Vulkan backend's (TLG_VKB=1) step switches were deleted for good on 2026-11-16 (engine-vulkan-backend note 80): TLG_LEGACY_CLEAR_FILLS (notes 50, 67),
/// TLG_LEGACY_GENERATORS (57), TLG_LEGACY_BIND_BY_ADDRESS (56), TLG_LEGACY_RESOLVE_AT_CAPTURE (64), TLG_LEGACY_ONE_RECORDER (65; TLG_VKB_RECORDERS=1 is the single
/// recorder), TLG_LEGACY_ENGINE_PS4_CALLS (76), TLG_LEGACY_TARGET_WORDS (77), TLG_LEGACY_LAYOUT_AT_BIND (66). Each passed its picture check; the old code is in git
/// (bisect by commit). The whole PS4 backend path (TLG_VKB unset) stays until the owner's long play.
///
/// Engine ownership plan (2026-11-28, branches own-a<N>-*): TLG_LEGACY_ENGINE_PASS_LOOPS=1 (A5) gives the forward / decal / skinning / wet / instancing loops and Z views
/// 0 / 5 / 6 / 7 back to the engine.
/// Engine ownership plan (2026-11-28, branches own-a<N>-*): TLG_LEGACY_ENGINE_SCENE_LOOPS=1 (A6) gives RenderScene's async job loop and the site loops (scene passes,
/// begin recording, vertex clusters, emitters) back to the engine.
/// Open backend switch (2026-11-17, api-contract.md W5 / L5 / L6 / L8, until its picture check): TLG_LEGACY_UPLOAD_BATCH=1 uploads a texture's new contents in the batch that
/// runs before the frame (no order with the frame's work) instead of a job of the frame stream at the engine's call, and moved textures are not followed.
/// Open backend switch (2026-11-17, api-contract.md Y6, until its picture check): TLG_LEGACY_ASYNCMAP_DEVICE=1 keeps our device copy of a buffer the engine hands the CPU
/// through AsyncMap (the records BeginRecording writes into renderDev + 0x2790 then never reach the GPU).
/// Open backend switch (2026-11-17, api-contract.md W5b): TLG_LEGACY_MOVE_IN_STREAM=1 copies a buffer the engine's heap mover moves only in the frame stream (a frame or
/// more after the engine already reads the new memory; the crash after the shield cutscene, FUN_01d7a890).
/// Open backend switch (2026-11-18, api-contract.md K1): TLG_LEGACY_LABEL_UNITS=1 lets an older compute submit unit's end records write a shared label after a newer submit.
/// Deleted 2026-11-19 (api-contract.md K2): the AABB reader guard (TLG_LEGACY_AABB_GUARD) and the pass flags (TLG_READBACK_PASS_FLAGS): fix A (AnimQueryOrder, default)
/// removed the soldiers' late readback queries behind the crash after the shield flashback.
/// 2026-11-23: three speed changes of 2026-11-21 were turned OFF (each the lead for an open picture bug). Two are default again since 2026-11-27 (issue 130 fixed:
/// PR 14 + 98552398); off with:
///   TLG_VKB_PAR_GBUFFER=0  the G-buffer passes on the workers (issue 130: black floors / rooms)
///   TLG_VKB_RECORD_ALL=0   record mode and batches for every pass (issue 130: the coloured glass lost in a batch)
/// Still off: TLG_VKB_QUERY_CARRY=1  K2 fix B, late query groups carried to the next recording (issue 1: the light patch on headless guards)
/// Old path (2026-11-27, api-contract.md K2 step 7): TLG_LEGACY_ANIM_QUERY_WAIT=1 = K2 fix A (the query recording waits for the soldiers' jobs); the default puts
/// every readback-group producer on the engine's own query lock list (LockList, native_draw.cpp), same order, no wait.
/// The state before is kept in branch 4090.
/// Old path (2026-12-13, work issue 326): TLG_LEGACY_SHARED_BUFFER_BLOCKS=1 makes the engine's device buffers and device copies in the allocator's shared blocks
/// again (the default: a pool of their own, so textures freed at a stage change can give their blocks back).
/// Old path (2026-12-02, cpu-census-2026-12-02.md): TLG_LEGACY_GC_BUDGET=1 gives the Lua GC the engine's per-frame budget (sized for 30 fps: ~2.1 ms every frame in
/// Unlocked); the default scales it by the real frame time (the same per second as at 30; equal to gc_budget_120 at 120).
/// Old path (2026-11-27, research section 15 / K2 step 7): TLG_LEGACY_WORKER_WAITRENDER=1 lets engine worker 1 wait for the render thread before every job (a PS4 core
/// share); the default returns at once (mid hook WaitRenderChain).
/// Open backend switch (2026-11-27, issue 130, api-contract.md W5): TLG_LEGACY_MOVER_IN_STREAM=1 puts the heap mover's copies into the stream where it runs (behind an
/// open worker pass whose later draws already read the moved resource); default: into the oldest open worker pass.
/// Old path (2026-11-28, open item D4-10): TLG_LEGACY_QUERY_CUT=1 ends an occlusion query at an engine submit inside it (the query counts only that submission's
/// draws, and the engine's end finds no query); default: the next submission carries it on in a chained query (native_vkb_stream.cpp, QueryCarryOn).
/// Old path (2026-12-07, issue 261): TLG_LEGACY_READS_AT_DELETED=1 lets a texture the engine deleted still take file reads into its old memory until its entry is
/// erased in stream order (the next texture's data read at that address was refused for it: rare event a18_upload_unmatched); default: not from the delete call on.
/// Open backend switch (2026-12-08, issue 259): TLG_LEGACY_TEXTURE_MAPS=1 leaves a texture the CPU filled through Map (types 2, 3, 4: the engine's linear block and
/// its GPU copy, which the new engine never runs) without the CPU's contents (the water height maps: rocks under the water's rest height wet and dark).
/// Open backend switch (2026-11-18, api-contract.md S10): TLG_LEGACY_DEPTH_BIAS=1 applies the rasterizer description's depth bias (the engine never enables polygon offset).
/// Open backend switch (2026-11-18, api-contract.md R8): TLG_LEGACY_VIEW_IDENTITY=1 creates every view with the identity channel mapping instead of the T#'s selects.
/// Open engine switch (2026-11-19, issue 36 log cause E): TLG_AABB_TABLE_LOCK=0 lets the AABB checks read the engine's group table without the engine's own lock (a group
/// being added could make valid records look foreign in the K2 census (the guard itself was deleted 2026-11-19, see above)).
/// (`TLG_LEGACY_GEOMETRY_ROWS`, note 122) were deleted for good in note 141: they had rotted once the writers left the batch (note 140).
///
/// Steps whose old path is the switch's `=0` (each default on; listed so the whole set is in one place):
///   TLG_EPOCH_PLANNER=0        the barrier planner's per-flush maps (design review 72-74)
///   TLG_BARRIER_GUARD=0        the barrier query on every read binding (67-69)
///   TLG_DROP_DIRTY_APPLIES=0   the light and slot writes' dirty-set work (81-82)
///   TLG_HOOK_OWNED=0           the light and slot writes announced and applied on the raster thread, one batch entry per write (90-94)
///   TLG_VKB_AA_PASS_FRAME=0    AA jitter: a pass worker reads the render thread's live jitter state and one shared mesh set (crash in Aa::OnCombineQueued)
///   TLG_HOOK_OWNED_RECORDING=0 the three BeginRecording buffers announced whole and applied on the raster thread every frame (129-131)
///   TLG_INSTANCE_SCRATCH=0     the instance uploader's double buffer (CPU scratch, no GPU reader) applied on the raster thread at every group bind (132-135)
///   TLG_VIEW_TABLE=0           every image binding found by its T# words (set memo key, lookup cache, B3, FindImage) instead of by the engine view id (95-99)
///   TLG_TARGET_TABLE=0         every render and depth target found by its register words (register cache, image generation, decode, FindImage) instead of by the view id (102-106)
///   TLG_WRITTEN_NO_IMAGE=0     every written buffer binding walks the texture cache for images based in its memory, even where the buffer's id says there is none (107-110)
///   TLG_OWN_IMMUTABLE=0        immutable buffers bound through rows and `ObtainBuffer` (83-84)
///   TLG_OWN_MUTABLE=0          default and dynamic buffers bound through rows and `ObtainBuffer` (85-86)
///   TLG_OWN_CLOSE=0            no lazy own pointer (87-88)
///   TLG_OWN_LARGE=0            default and dynamic engine buffers above the resident cap bound through ObtainBuffer (117-119)
///   TLG_OWN_GEOMETRY=0         index and vertex reads through the geometry rows and ObtainBuffer instead of the buffer's own memory by id (117-119)
///   TLG_OWN_RANGE=0            bindings their record does not hold (caller memory, moved dynamic buffers) through ObtainBuffer (120, 123-124)
///   TLG_OWN_PLACE=0            small reads of buffers with no own block copied into the stream ring at every bind (121, 123-124)
///   TLG_OWN_EXACT_END=0        own blocks found only by the rounded end: buffers whose size is not a multiple of 4 miss them (122-124)
///   TLG_ID_MARKS=0             light and slot applies by address (49-51)
///   TLG_IMAGE_BY_ID=0          the image step by address (63-65)
///   TLG_ROW_VERSION=0, TLG_STATIC_ROWS=0, TLG_WRITTEN_ROWS=0, TLG_WIDE_ROWS=0, TLG_TEXSET_BY_ID=0, TLG_HOOK_RING=0 (sections 13-47)
///
/// The play set, default on since 2026-11-11 (review notes A3: every fast-lane check and play ran with them, so the code default is now what was tested; before, only
/// play_start.ps1 set them):
///   TLG_MAP_RING=0             dynamic buffers the bind code never stamps written in place by the game's Map while the raster thread may read them
///   TLG_LIGHT_RING=0           the light constants read from the engine's three-buffer ring instead of a frame-ring copy
///   TLG_SLOT_RING=0            the scene slots read from their own memory instead of a frame-ring copy
///   TLG_SKIN_RING=0            the skinning matrices written into the slot's own memory instead of a frame-ring block
///   TLG_RECORDING_RING=0       the BeginRecording buffers written in place instead of renamed onto frame-ring blocks
///   TLG_FREE_HOLD=0            engine frees run at once instead of after the raster thread is done (TLG_FREE_HOLD_FRAMES default 3, =0 no frame rule)
///   TLG_ORDERED_VIEW=0         the buffer index without the ordered create and delete view
///
/// F1's last writers and leftover bindings, default on since 2026-11-11 (note 138):
///   TLG_COMPUTE_CONST_RING=0   writer 3's constants inside the compute command buffer announced and applied on the raster thread
///   TLG_SKIN_RING_OUT=0        writer 1's skinning matrices (frame-ring blocks) announced and applied on the raster thread
///   TLG_RING_OUT_UNSAMPLED=0   one ring write in 64 still applied in the batch as a check
///   TLG_OWN_GEOMETRY_RANGE=0   index reads that run past their buffer's end through ObtainBuffer
///   TLG_OWN_VERTEX_SPLIT=0     merged vertex ranges through ObtainBuffer instead of each member buffer's own memory
///   TLG_OWN_VERTEX_RANGE=0     merged vertex ranges past their buffer's end through ObtainBuffer (note 139)
///   TLG_OWN_VERTEX_SLACK=0     merged vertex ranges ending up to 64 bytes past their buffer (fetch rounding) through ObtainBuffer (note 139)
///   TLG_PROGRAM_CONSTS=0       constants inside shader memory (reads offset by the program base) copied into the stream ring at every bind (note 144)
///   TLG_OWN_INDEX_BY_ADDRESS=0 index lists of draws that name no geometry id copied into the stream ring at every draw (note 145)
///   TLG_TEXTURE_AT_CREATION=0  a texture enters the engine object table only at its first view (notes 114 to 116, 147)
///   TLG_STORAGE_TABLE=0        storage (written) images found by their T# words at every bind, outside the view table (notes 111, 112, 147)
///   TLG_HOOK_DIFF=0            every draw record looks its fixed state up in the shared cache under its lock (notes 153, 157)
///   TLG_DISPATCH_EXECUTOR=0    every buffer binding of a dispatch through the old body (BindBufferLegacy) instead of the executor's native sources (note 159)
///   TLG_TARGET_TAIL=0          a sampled render target of the draw (a feedback loop) is not learnt by the view table and is bound by the old texture path (note 160)
///   TLG_LEAN_DRAW=0            every depth and g-buffer draw through the binder instead of the lean draw from its template (track L, note 208; default 2 since 2026-11-13)
///   TLG_PLAN_POINTERS=0        every draw plan copies the record's fixed state (about 1 KB) instead of pointing at the cached state (note 161)
///   TLG_OWN_SYNC=0             a dispatch read of an engine buffer with CPU bytes waiting goes to the old body (the R1b copy of the object in the stream ring) (note 162)
///   TLG_DYNAMIC_TEXTURES=0     a dynamic texture (Map discard every frame) found by its T# address in the texture cache instead of its own image by id (note 163)
///   TLG_DRAW_EXECUTOR=0        every buffer binding of a draw through the old body (BindBufferLegacy) instead of the executor's native sources (note 165)
///   TLG_RESOLVED_ANSWERS=2     the R1b / R2 answers back: the front resolves an engine object per read binding, the binder takes its stream copy or resident arena (note 166)
///   TLG_WIDE_PAST_END=0        4 MB windows that start in the frame ring and run past its end through ObtainBuffer instead of the hook ring (note 167)
///   TLG_OPEN_MAP_GUARD=0       small hook ring answers over memory the game still has mapped are given (note 168)
///   TLG_OBTAIN_CACHES=2        the bind memo, the obtain memo and the mutable resident answer in front of ObtainBuffer (note 169)
///   TLG_TWICE_TAIL=0           stages that bind the same image twice (one binding written) refused to the old binder (note 170)
///   TLG_TYPED_BUFFERS=0        the front and the executor decode every buffer binding's V# instead of the typed address and size from the engine's objects (note 176)
///   TLG_MAP_UPLOAD_COPY=0      the Map upload runs the PS4 copy program over a source image made at the scratch address instead of a buffer-to-image copy (note 177)
///   TLG_SKIP_USER_DATA=0       the hook writes every stage's descriptor user data and tables (the constant update engine's emulation) instead of skipping covered shaders (note 180)
///   TLG_PURE_PLAN=0            the typed planner uses the shared shader infos as scratch (user data, program base, flat user data) (note 182)
///   TLG_PUBLISHED_PLAN=0       the typed plan reads the front's own caches (exec_inputs, exec_pipelines) instead of the published read-only copies (note 184)
///   TLG_HOOK_PLAN              default 0 since note 193 (the front plans; R7 measured the hook's planning as a cost on the game's thread); =2 the hook plans at record time (note 185)
///   TLG_PLANNER_THREAD (off, not a gain)  1: a planner thread makes the hook's plans instead of the game's thread (note 192; correct, the frame got slower)
///   TLG_CROSS_WAIT=0           the asynchronous stream waits for every graphics submission before its entry instead of the graphics ticks its accesses need (note 189)
///   TLG_ASC_LANE=0             queue 1 operations run in push order behind the graphics ones instead of in the compute lane (note 188)
///   TLG_COMPACT_TAKE=0         a hook-planned draw is taken with its whole record (binding list copy, register grouping, inputs hash) instead of its header and user data (note 186)
///   TLG_VKB_SPLICE_AHEAD=0     the resolver waits at a worker pass's placeholder until the pass is made, instead of a runner thread taking it (2026-12-02, parallel-passes-research.md)
///   TLG_VKB_PAR_GSPLIT=0       a G-buffer worker pass stays whole on one worker instead of two chunks (2026-12-02)
///   TLG_LEGACY_FILL_DOUBLING=1 our pattern fill copies the pattern once and doubles it (about 20 barriers, 2 ms a frame) instead of one dispatch of fill_pattern.comp (note 30)
/// Old path (2026-12-03, issue 188): TLG_LEGACY_ENGINE_CALL_ARGS=1 calls three game functions from the native particle and animation code without arguments they
/// read (the particle node hook's matrix without the scale, the rotation and colour key blends without the second key), as the author's code did.
/// 2026-12-10 (argument audit): also the skin palette reset without its source (native_scene_prep) and Trico's tail sound slot 0xa0 without the
/// hit count (native_sound_task). The forward passes' 0x01c44560 has no old path since tabnul PR 40: the engine makes that call itself (hook after it).
/// 2026-12-25 (issue 61): also the two slot writers 0x01e05330 without their distance (xmm0) and 0x01e07330 without the first vertex (the seventh, on the stack).
/// Old path (2026-12-05, issue 227): TLG_LEGACY_UNDEFINED_IMAGES=1 leaves an image made without contents undefined instead of zeros (the water simulation then read
/// leftover NaN values; the camera and the boy went wrong in the water scenes).
namespace Core::Legacy {


/// Every switch of the index with its value as read at startup ("unset" = the default), and whether a deleted path is back. Published as `legacy`.
[[nodiscard]] nlohmann::json Report();

} // namespace Core::Legacy
