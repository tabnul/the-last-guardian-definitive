// SPDX-License-Identifier: GPL-2.0-or-later
// The render device's post effects done by our code, each engine
// function whole (call hooks).

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativePostEffects {

/// A10a, the tile light cull (TileLightCull): cull constants, the clear dispatch, the per-tile cull, the indirect list pass.
/// Arguments: tile cull set, device context, 3 depth / light inputs, view, the frame's view constants (7th, on the stack). Call hook "post_tile_cull".
u64 PS4_SYSV_ABI TileLightCull(u64 cull, u64 ctx, u64 in0, u64 in1, u64 in2, u64 view, u64 return_address, u64 caller_rsp);

/// A10b, the shadow views' compute pass (not SSAO): the frame's points (frame + 0x29e20) mapped into the pass
/// buffer, the environment textures, per shadow view the inverse of its 4x4 and its size words, then one dispatch over the points. Call hook "post_shadow_views";
/// verify mode TLG_VKB_PE_VERIFY=sv (mid hook "post_shadow_views_verify" compares our rows with the engine's).
u64 PS4_SYSV_ABI ShadowViewPass(u64 pass, u64 ctx, u64 frame, u64 view, u64 scene, u64, u64 return_address, u64 caller_rsp);

/// A10c, the volume list's compute pass (StartAmbientOcclusion): the global volume list (LightVolumeList) kept (free / new /
/// active objects, the active array), then when anything changed its constant row and one dispatch. Call hook "post_volume_list"; verify TLG_VKB_PE_VERIFY=vl.
u64 PS4_SYSV_ABI VolumeListPass(u64 ctx, u64 scene, u64, u64, u64, u64, u64 return_address, u64 caller_rsp);

/// A10d, the post filter driver (PostFilterDriver): mode 0 the luminance histogram, the bloom chain and the exposure passes; every
/// mode the final filter variant into the target, three fences. Arguments: fences out (3), render device, context, view, mode, second eye. A variant not built yet
/// leaves the call to the engine. Call hook "post_filter"; verify TLG_VKB_PE_VERIFY=pf (end hook "post_filter_end").
u64 PS4_SYSV_ABI PostFilterDriver(u64 out, u64 device, u64 ctx, u64 view, u64 mode, u64 second, u64 return_address, u64 caller_rsp);

/// A10e, the stencil-masked light / projector volumes (ForwardListWithTargets): per volume of the view's list (+ 0x2e0 + 0x18 eye)
/// its constants, a stencil pass of the volume and a lit pass, written into the engine context's state as the engine writes it, then DrawAuto. Arguments: render
/// device, G-buffer set, target set, depth target, view, depth view, eye (7th, on the stack). Call hook "post_light_volumes"; verify TLG_VKB_PE_VERIFY=lv (the state
/// at each draw compared: snapshot hooks).
u64 PS4_SYSV_ABI DrawLightVolumes(u64 device, u64 gbuffer, u64 targets, u64 depth, u64 view, u64 depth_view, u64 return_address, u64 caller_rsp);

/// The handler for a hooks.json name, 0 when the name is not one of ours.
u64 FindHandler(const char* name);

[[nodiscard]] nlohmann::json Report();

} // namespace Core::NativePostEffects
