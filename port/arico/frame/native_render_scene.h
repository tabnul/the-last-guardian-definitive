// SPDX-License-Identifier: GPL-2.0-or-later
// The render device's RenderScene (RenderSceneCall, 79 kB of code)
// taken over section by section through mid hooks, like RenderFrame (native_render_frame.h). Its inner loops are the site generators' (A6, native_site_gen.cpp);
// this file takes the code between them.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::GuestHooks {
struct MidContext;
}

namespace Core::NativeRenderScene {

/// Two lanes on the card: the first post stage of the picture before, made in front of the new picture's first shadows. `second`: RenderScene's fourth argument.
/// From the lamp shadows of RenderFrame, or from S1 when that was not reached; S5 takes its labels
void PostBeforeShadows(u64 rd, u64 view, u32 second);

/// S1, the cascade shadow maps: mid hook (after the prologue), continues at CascadeShadowsEnd.
u64 PS4_SYSV_ABI CascadeShadows(GuestHooks::MidContext* context);

/// S2, the scene setup: mid hook at CascadeShadowsEnd (S1's end), continues at SceneSetupEnd.
u64 PS4_SYSV_ABI SceneSetup(GuestHooks::MidContext* context);

/// S3, the light records: mid hook at SceneSetupEnd (S2's end), continues at SceneLightRecordsEnd. With TLG_VKB_RS_VERIFY=s3 the engine's code runs and ours is compared with it
/// (S3VerifyEnd, a mid hook at SceneLightRecordsEnd).
u64 PS4_SYSV_ABI LightRecords(GuestHooks::MidContext* context);
u64 PS4_SYSV_ABI LightRecordsVerifyEnd(GuestHooks::MidContext* context);

/// S4, probes / items / decals and the scene constant block: mid hook at SceneLightRecordsEnd (S3's end), continues at SceneRecordsEnd.
u64 PS4_SYSV_ABI SceneRecords(GuestHooks::MidContext* context);
/// TLG_VKB_RS_VERIFY=s4: the engine's probe / item buffers as mapped (mid hooks, right after the maps).
u64 PS4_SYSV_ABI SceneRecordsProbeMapped(GuestHooks::MidContext* context);
u64 PS4_SYSV_ABI SceneRecordsItemsMapped(GuestHooks::MidContext* context);

/// S5, the async post kick, the depth pre-passes and the first G-buffer passes: mid hook at ObjectIdBuffersEnd (A6b-a's end), continues at GBufferFirstEnd. The two label waits
/// inside (the engine's WAIT_REG_MEM packets, hooks InlineWaitA / B) become direct calls: no packet is written.
u64 PS4_SYSV_ABI GBufferFirst(GuestHooks::MidContext* context);

/// S6, the scene-textured G-buffer list, the env depth copy and the second depth pre-pass: mid hook at GBufferFirstEnd (S5's end), continues at GBufferSecondEnd.
u64 PS4_SYSV_ABI GBufferSecond(GuestHooks::MidContext* context);

/// S7, the deferred decals: mid hook at GBufferSecondEnd (S6's end), continues at DeferredDecalsEnd.
u64 PS4_SYSV_ABI DeferredDecals(GuestHooks::MidContext* context);

/// S8, the cascade shadow constants: mid hook at DeferredDecalsEnd (S7's end), continues at CascadeConstantsStart. TLG_VKB_RS_VERIFY=s8: the engine's code runs and ours is compared
/// at CascadeConstantsStart (CascadeConstantsEnd). TLG_VKB_RS_DUMP=s8: inputs and the engine's block of a few frames into user/log/s8_dump.bin (the study that found the formulas).
u64 PS4_SYSV_ABI CascadeConstantsStart(GuestHooks::MidContext* context);
u64 PS4_SYSV_ABI CascadeConstantsEnd(GuestHooks::MidContext* context);

/// S9, the graphics -> async label: mid hook at CascadeConstantsStart (S8's end), continues at AsyncLabelEnd. No PS4 packet: the backend fence (InlineFenceA's) directly.
u64 PS4_SYSV_ABI AsyncLabel(GuestHooks::MidContext* context);

/// S10, the GPU particles on the async context (setup, emitter uploads, the per-group simulation dispatches with the compute variant cache): mid hook at AsyncLabelEnd
/// (S9's end), continues at ParticleSetupEnd.
u64 PS4_SYSV_ABI ParticleSetup(GuestHooks::MidContext* context);
/// (TLG_TRIMS 2048 / 4096) UpdateSubresource of a whole plain dynamic constant buffer, done by us. False: not such a buffer or context, the engine has to.
bool PlainConstantsWrite(std::uint64_t ctx, std::uint64_t buffer, std::uint64_t source);

/// S11, the async wait, the cascade shadow mask and the spot shadow boxes: mid hook at ParticleSetupEnd (S10's end), continues at ShadowMasksEnd.
u64 PS4_SYSV_ABI ShadowMasks(GuestHooks::MidContext* context);

/// S12, the sky (no sky object, the sky mesh, the atmosphere with its clouds): mid hook at ShadowMasksEnd (S11's end), continues at SkyEnd. TLG_VKB_RS_VERIFY=s12:
/// the engine runs and our atmosphere constant block is compared at SkyEnd.
u64 PS4_SYSV_ABI Sky(GuestHooks::MidContext* context);
u64 PS4_SYSV_ABI SkyEnd(GuestHooks::MidContext* context);

/// S13, the depth-flag passes, the custom render callbacks, the tile light culling and the second graphics -> async label: mid hook at SkyEnd (S12's end, also
/// S12's verify end), continues at TileLightsEnd. No PS4 packet.
u64 PS4_SYSV_ABI LightCull(GuestHooks::MidContext* context);

/// S14, the deferred lighting (both light sets, compute and pixel paths): mid hook at TileLightsEnd (S13's end), continues at DeferredLightingEnd.
u64 PS4_SYSV_ABI DeferredLighting(GuestHooks::MidContext* context);

/// S15, the second-list lighting pass, SSAO and AO on the async context and the graphics wait for it: mid hook at DeferredLightingEnd (S14's end), continues at AmbientOcclusionEnd.
/// No PS4 packet.
u64 PS4_SYSV_ABI AmbientOcclusion(GuestHooks::MidContext* context);

/// S16, the SSAO chain, the forward passes, the third graphics label and the fullscreen pass sequence: mid hook at AmbientOcclusionEnd (S15's end), continues at ForwardPassesEnd.
/// No PS4 packet.
u64 PS4_SYSV_ABI ForwardPasses(GuestHooks::MidContext* context);

/// S17a, the volumetric fog constants: mid hook at ForwardPassesEnd (S16's end), continues (fog on) or FogConstantsEnd (fog off).
u64 PS4_SYSV_ABI FogConstants(GuestHooks::MidContext* context);

/// S17b, the volumetric fog passes (tile resources, light march, half-res pass, blurs, composite): run from S17a (the place in between takes no hook), continues at FogConstantsEnd.
u64 PS4_SYSV_ABI FogPasses(GuestHooks::MidContext* context);

/// S18a, the fog apply (or the fog-off copy): mid hook at FogConstantsEnd (S17's join), continues at FogApplyEnd.
u64 PS4_SYSV_ABI FogApply(GuestHooks::MidContext* context);

/// S18b, the depth-flag decal set after lighting (cascade shadow mask, spot shadow decal boxes, the two forward lists): mid hook at FogApplyEnd (S18a's end),
/// continues at FogPassEnd.
u64 PS4_SYSV_ABI LateDecals(GuestHooks::MidContext* context);

/// S19, the custom callbacks (bit 2), the lit view export, the async / graphics label exchange, the engine's GPU job callbacks and the first transparent
/// list pass: mid hook at FogPassEnd (S18b's end), continues at TransparentsEnd. No PS4 packet.
u64 PS4_SYSV_ABI Transparents(GuestHooks::MidContext* context);

/// S20, the view + 0x780 forward list and the temporal resolve: mid hook at TransparentsEnd (S19's end), continues at TemporalResolveEnd.
u64 PS4_SYSV_ABI TemporalResolve(GuestHooks::MidContext* context);

/// S21, the bit-3 callbacks, the second fullscreen sequence, the second transparent list pass, the bit-4 callbacks, the post states and the velocity clear on
/// cuts: mid hook at TemporalResolveEnd (S20's end), continues at ResolvePassEnd.
u64 PS4_SYSV_ABI LateCallbacks(GuestHooks::MidContext* context);

/// S22, the bent-normal / AO object (clear once, or the pixel or async compute passes): mid hook at ResolvePassEnd (S21's end), continues at BentNormalsEnd.
u64 PS4_SYSV_ABI BentNormals(GuestHooks::MidContext* context);

/// S23, the lit scene export, the post filters and the final target set: mid hook at BentNormalsEnd (S22's end), continues at PostFiltersEnd.
u64 PS4_SYSV_ABI PostFilters(GuestHooks::MidContext* context);

/// S24, the final anti-aliasing pass (modes 0 / 1 / 4: one fullscreen pass; modes 2 / 3: SMAA, with the T2x resolve for SMAA kind 3; the Pro
/// checkerboard stays with the engine): mid hook at PostFiltersEnd (S23's end), continues at FinalAaEnd.
u64 PS4_SYSV_ABI FinalAa(GuestHooks::MidContext* context);

/// S25, the async AO label wait, the post chain after AA with the final copy, the view constants: mid hook at FinalAaEnd (S24's end), continues at
/// FinalCopyEnd (the UI lists); HDR output, the Pro checkerboard and the debug views return to the engine. No PS4 packet.
u64 PS4_SYSV_ABI FinalCopy(GuestHooks::MidContext* context);

/// S26, the screen-space overlay lists (view + 0x618 / + 0x690 / + 0x630): mid hook at FinalCopyEnd (S25's end), continues at OverlayItemsEnd.
u64 PS4_SYSV_ABI OverlayItems(GuestHooks::MidContext* context);

/// S27, the in-world overlay lists view + 0x648 / + 0x5d0 / + 0x5e8: mid hook at OverlayItemsEnd (S26's end), continues at OverlayListsEnd; the probe debug spheres
/// (render device + 0x12c bit 5) stay with the engine (ProbeDebugSpheres).
u64 PS4_SYSV_ABI OverlayLists(GuestHooks::MidContext* context);

/// S28, the view + 0x600 list, the display targets (and their clear), the UI sprite batches: mid hook at OverlayListsEnd (S27's end), continues at UiSpritesEnd
/// (the HDR output, which stays with the engine, and the return).
u64 PS4_SYSV_ABI UiSprites(GuestHooks::MidContext* context);

/// The object id buffers (A6b-a): mid hook at SceneRecordsEnd, continues at ObjectIdBuffersEnd.
u64 PS4_SYSV_ABI ObjectIdBuffers(GuestHooks::MidContext* context);

[[nodiscard]] nlohmann::json Report();
/// Decoupling stage 1: true while an image that is not the tick's last renders (S26 / S28 keep the frame's references for the last one).
void SetDeferConsume(bool defer);
/// Decoupling stage 1: true while an image that is not the tick's first renders (tick-owned work such as S10's particle simulation is skipped).
void SetExtraImage(bool extra);
/// Decoupling prototype: the releases RenderScene's S26 / S28 make (each drawn item drops the frame's reference) are kept instead of made (`collect`, the tick's real
/// image) while SetDeferConsume is on, and made by ReleaseCollected after the tick's last frame
void SetCollectConsume(bool collect);
void ReleaseCollected();
/// Decoupling stage 2 census: the engine object system's item list count at the tick's start (game thread, LoopBody top).
void SampleObjectListAtTick(bool twin);
void SampleObjectListAtSceneDraw(); ///< the same, at the SceneDraw snapshot (game worker)
/// Decoupling stage 2: the object ids of the engine object list computed for frame data `fd` (side 0 / 1) at its SceneDraw (game worker).
void PublishObjectIds(u32 side, u64 fd);

} // namespace Core::NativeRenderScene
